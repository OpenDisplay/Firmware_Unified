/* od_om66_flash.h over the internal flash, offsets into the flash.
 *
 * Erase and program go through one routine in SRAM (flash_op), not the SDK's drv_sf_erase /
 * drv_sf_write. flash_op fetches nothing from flash while it is busy: it calls only ROM code
 * (drv_sfb_write_nodma) and SRAM code (drv_sfb_write_dma, drv_sf_read_sr), and it masks
 * interrupts so no handler can either.
 *
 * It must not keep them masked for the whole operation, though. The BLE controller's timer
 * interrupt (obc_llt_timer_event_start_isr) has no late path: when it runs after the event it
 * was programmed for, it spins forever in the handler and the watchdog resets the chip 30 s
 * later. A page program (about 1.8 ms) or a sector erase (about 17 ms) with interrupts masked
 * does exactly that whenever a radio event falls inside it, which on a 45 ms connection was
 * roughly one page in twenty. So flash_op does what the SDK's
 * drv_sf_wait_sr_no_busy_with_suspend does: when an enabled interrupt is pending it suspends
 * the erase or program (0x75), lets the handlers run (a suspended flash reads normally, so
 * they may fetch from XIP), then resumes (0x7A). A handler usually waits one status poll plus
 * the suspend latency (about 0.15 ms), and about 0.3 ms when it arrives right after a resume.
 *
 * Suspending stops after OD_OM66_FLASH_SUSPEND_BUDGET so an interrupt storm cannot keep the
 * flash busy forever; a flash that stays busy past OD_OM66_FLASH_TIMEOUT ends the wait with an
 * error instead of a hang.
 *
 * Reads go through the flash controller rather than the XIP window, so they never see a cache
 * line from before a program. */
#include "od_om66_flash.h"

#include "od_om66_sdk.h"
#include "od_om66_target.h"

#include "od_log.h"

#include <stddef.h>
#include <string.h>


#define SPI_CMD_WREN 0x06u
#define SPI_CMD_PP   0x02u
#define SPI_CMD_SE   0x20u
#define SPI_CMD_SUSPEND 0x75u
#define SPI_CMD_RESUME  0x7Au
#define SR_WIP       0x01u
/* PMU timer ticks (32768 Hz). Suspending is allowed for two seconds, far beyond the part's
 * worst-case sector erase plus the handlers that interrupt it; one more second with interrupts
 * masked lets a starved operation finish before the wait gives up. */
#define OD_OM66_FLASH_SUSPEND_BUDGET (2u * 32768u)
#define OD_OM66_FLASH_TIMEOUT        (3u * 32768u)
/* CS high to the next command after a suspend: 30 us (Puya tPSL), 40 us (GD tSUS). Three ticks
 * are 61 to 92 us. Resume to the next suspend: 20 us (Puya tPRS), 100 us (GD tRS). Five ticks
 * are 122 to 153 us. */
#define OD_OM66_FLASH_SUSPEND_TICKS 3u
#define OD_OM66_FLASH_RESUME_TICKS  5u


/* At least n whole PMU timer ticks. SRAM only: runs while the flash is busy or suspended. */
__attribute__((always_inline)) static inline void flash_wait_ticks(uint32_t n)
{
    const uint32_t t0 = drv_pmu_timer_cnt_get();

    while ((uint32_t)(drv_pmu_timer_cnt_get() - t0) <= n) {
    }
}

/* Write enable, then cmd (with its 24-bit address and n data bytes), then wait for the flash to
 * go idle, suspending for pending interrupts. 0 when it did, -1 on timeout; *sr is the last
 * status read. A caller that already runs with interrupts masked keeps them masked throughout. */
__attribute__((section(".ram_code"), noinline))
static int flash_op(OM_SF_Type *sf, uint32_t cs, uint32_t cmdword, const uint8_t *data,
                    uint32_t n, uint32_t *sr)
{
    drv_sfb_rw_params_t wren = { { { SPI_CMD_WREN << 24, 0u } }, 8u, NULL, 0u };
    drv_sfb_rw_params_t op = { { { cmdword, 0u } }, 32u, data, n };
    drv_sfb_rw_params_t suspend = { { { SPI_CMD_SUSPEND << 24, 0u } }, 8u, NULL, 0u };
    drv_sfb_rw_params_t resume = { { { SPI_CMD_RESUME << 24, 0u } }, 8u, NULL, 0u };
    const uint32_t primask = __get_PRIMASK();
    uint32_t t0;
    int rc = 0;

    __disable_irq();
    drv_sfb_write_nodma(sf, cs, &wren);
    /* Page data goes out through the controller's DMA path, as in the SDK's drv_sf_write_page_dma
     * (its non-DMA page write is compiled out). drv_sfb_write_nodma sends data as 8-byte
     * "command" chunks, and on this chip certain chunk-leading bytes hang it right after the
     * program completes (found on the bench, 2026-12-19: 24 bytes in an otherwise blank page). */
    if (n != 0u) {
        drv_sfb_write_dma(sf, cs, &op);
    } else {
        drv_sfb_write_nodma(sf, cs, &op);
    }
    t0 = drv_pmu_timer_cnt_get();
    for (;;) {
        uint32_t elapsed;

        *sr = drv_sf_read_sr(sf, cs);
        if ((*sr & SR_WIP) == 0u) {
            break;
        }
        elapsed = (uint32_t)(drv_pmu_timer_cnt_get() - t0);
        if (elapsed > OD_OM66_FLASH_TIMEOUT) {
            rc = -1;
            break;
        }
        if (primask == 0u && elapsed <= OD_OM66_FLASH_SUSPEND_BUDGET &&
            drv_irq_is_any_ext_pending()) {
            drv_sfb_write_nodma(sf, cs, &suspend);
            flash_wait_ticks(OD_OM66_FLASH_SUSPEND_TICKS);
            __enable_irq();
            __ISB();
            __disable_irq();
            drv_sfb_write_nodma(sf, cs, &resume);
            flash_wait_ticks(OD_OM66_FLASH_RESUME_TICKS);
        }
    }
    if (primask == 0u) {
        __enable_irq();
    }
    return rc;
}

static bool flash_cmd(uint8_t cmd, uint32_t addr, const uint8_t *data, uint32_t n)
{
    uint32_t sr = 0u;

    if (flash_op(drv_sfs_cur_obj(), (uint32_t)drv_sfs_located(),
                 ((uint32_t)cmd << 24) | (addr & 0xFFFFFFu), data, n, &sr) != 0) {
        od_log_error("flash %02x at 0x%05lx timed out, status %02lx", cmd, (unsigned long)addr,
                     (unsigned long)sr);
        return false;
    }
    return true;
}

bool od_om66_flash_erase(uint32_t addr)
{
    if ((addr & (OD_OM66_SECTOR - 1u)) != 0u || !od_om66_flash_writable(addr, OD_OM66_SECTOR) ||
        !od_om66_flash_supply_ok()) {
        return false;
    }
    return flash_cmd(SPI_CMD_SE, addr, NULL, 0u);
}

/* The flash controller reads the source while the flash is busy programming, so a source in
 * flash (a const table, a record read back through the XIP window) would be programmed as
 * garbage: every byte goes through this SRAM buffer, one page at a time. */
bool od_om66_flash_program(uint32_t addr, const uint8_t *data, uint32_t len)
{
    static uint8_t bounce[OD_OM66_PAGE] __attribute__((aligned(4))); /* DMA source */

    if (data == NULL || !od_om66_flash_writable(addr, len) || !od_om66_flash_supply_ok()) {
        return false;
    }
    while (len != 0u) {
        uint32_t n = OD_OM66_PAGE - (addr % OD_OM66_PAGE);

        if (n > len) {
            n = len;
        }
        memcpy(bounce, data, n);
        if (!flash_cmd(SPI_CMD_PP, addr, bounce, n)) {
            return false;
        }
        addr += n;
        data += n;
        len -= n;
    }
    return true;
}

void od_om66_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    drv_sfs_read(addr, buf, len);
}

/* No reading (0) is not a low supply: it is a supply that could not be measured. */
bool od_om66_flash_supply_ok(void)
{
    const uint16_t mv = od_om66_battery_mv();

    return mv == 0u || mv >= OD_OM66_FLASH_MIN_MV;
}

#ifdef OD_OM66_OTA
#include "ota/ota12.h"

/* Kept separate from the config store's write permissions. */
static bool ota_writable(uint32_t a, unsigned n)
{
    if (!n || n > SECTOR ||
        !((a >= 0x1000 && a <= 0x3000-n) || (a >= HIGH && a <= HIGH+LIMIT-n)))
        return false;
    /* As od_om66_flash_supply_ok(): 0 is a supply that could not be measured, which must not
     * lock a tag out of updates. */
    const uint16_t mv = od_om66_battery_mv();

    return (mv == 0u || mv >= OD_OM66_OTA_MIN_MV) && mapping_ok() && geometry();
}

bool erase_sector(uint32_t a)
{
    if (a % SECTOR || !ota_writable(a, SECTOR)) return false;
    bool ok = flash_cmd(SPI_CMD_SE,a,NULL,0);
    return ok;
}

bool program(uint32_t a, const uint8_t *data, unsigned n)
{
    static uint32_t page[OD_OM66_PAGE / 4];
    if (!data || n > OD_OM66_PAGE - a % OD_OM66_PAGE || !ota_writable(a,n)) return false;
    memcpy(page,data,n);
    bool ok = flash_cmd(SPI_CMD_PP,a,(const uint8_t *)page,n);
    return ok;
}
#endif
