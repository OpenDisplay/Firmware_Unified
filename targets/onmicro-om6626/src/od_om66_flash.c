/* od_om66_flash.h over the internal flash, offsets into the flash.
 *
 * Erase and program go through one routine in SRAM (flash_op), not the SDK's drv_sf_erase /
 * drv_sf_write. The SDK path suspends a busy erase whenever an interrupt is pending and lets the
 * handler run from flash; on this board, with the BLE stack running, that hangs the chip at
 * random. flash_op instead keeps interrupts masked for the whole operation (a 4 KB sector
 * erase measured about 20 ms, a page program under 1 ms) and fetches nothing from flash while it
 * is busy: it calls only ROM code (drv_sfb_write_nodma) and SRAM code (drv_sf_read_sr). A flash
 * that stays busy past OD_OM66_FLASH_TIMEOUT ends the wait with an error instead of a hang.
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
#define SR_WIP       0x01u
/* PMU timer ticks (32768 Hz): one second, far beyond the part's worst-case sector erase. */
#define OD_OM66_FLASH_TIMEOUT 32768u

/* Write enable, then cmd (with its 24-bit address and n data bytes), then wait for the flash to
 * go idle. 0 when it did, -1 on timeout; *sr is the last status read. */
__attribute__((section(".ram_code"), noinline))
static int flash_op(OM_SF_Type *sf, uint32_t cs, uint32_t cmdword, const uint8_t *data,
                    uint32_t n, uint32_t *sr)
{
    drv_sfb_rw_params_t wren = { { { SPI_CMD_WREN << 24, 0u } }, 8u, NULL, 0u };
    drv_sfb_rw_params_t op = { { { cmdword, 0u } }, 32u, data, n };
    const uint32_t primask = __get_PRIMASK();
    uint32_t t0;
    int rc = 0;

    __disable_irq();
    drv_sfb_write_nodma(sf, cs, &wren);
    drv_sfb_write_nodma(sf, cs, &op);
    t0 = drv_pmu_timer_cnt_get();
    do {
        *sr = drv_sf_read_sr(sf, cs);
        if ((uint32_t)(drv_pmu_timer_cnt_get() - t0) > OD_OM66_FLASH_TIMEOUT) {
            rc = -1;
            break;
        }
    } while ((*sr & SR_WIP) != 0u);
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
    static uint8_t bounce[OD_OM66_PAGE];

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
