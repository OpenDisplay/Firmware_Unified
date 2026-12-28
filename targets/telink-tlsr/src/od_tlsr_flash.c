#include "od_tlsr_sdk.h"

#include "od_tlsr_flash.h"
#include "od_tlsr_layout.h"

#if OD_CAP_BLE_CLAIM
#include <string.h>

/* Main-loop writers are synchronous, but the SDK can return on a WIP timeout. Reading needs no
 * known chip: the ID only has to be there and to stay the one read at boot, which also selects
 * the unlock handler. Repeated matching bad reads remain outside this diagnostic fault model. */
bool od_tlsr_flash_idle(void)
{
    uint32_t mid;

    if (flash_read_status(FLASH_READ_STATUS_CMD_LOWBYTE) & 1u) return false;
    mid = flash_read_mid();
    return mid != 0u && mid != 0xffffffu && mid == blc_flash_mid && mid == flash_read_mid() &&
           !(flash_read_status(FLASH_READ_STATUS_CMD_LOWBYTE) & 1u);
}

/* Not declared in flash_prot.h. */
extern flash_get_lock_status_t flash_get_lock_status_mid;
extern u16 flash_unlock_status;

static bool s_probed;

/* A chip the SDK has no driver for. Its status register is only read: a wrong write could lock it.
 * A set block-protect bit (BP0 to BP3) refuses it, because one good sector then says nothing
 * about the others. Otherwise a sector no image reaches has to take zeros and an erase. That is
 * one erase, at most once per boot, and only when something is to be written. */
static bool probe(void)
{
    uint8_t buf[64];

    if (s_probed || !od_tlsr_flash_supply_ok() ||
        (flash_read_status(FLASH_READ_STATUS_CMD_LOWBYTE) & 0x3cu)) return false;
    s_probed = true;
    for (unsigned pass = 0; pass < 2u; ++pass) {
        const uint8_t want = pass ? 0xffu : 0u;
        if (pass) {
            flash_erase_sector(OD_TLSR_PROBE_SECTOR);
        } else {
            memset(buf, 0, sizeof buf);
            flash_page_program(OD_TLSR_PROBE_SECTOR, sizeof buf, buf);
        }
        if (!od_tlsr_flash_checked(OD_TLSR_PROBE_SECTOR, buf, sizeof buf)) return false;
        for (unsigned i = 0; i < sizeof buf; ++i) {
            if (buf[i] != want) return false;
        }
    }
    return true;
}

/* flash_unlock() returns at once on a chip that flash_protection_init() has no handler for
 * (init_err), although the SDK ships a driver for four of them. Those whose status has the same
 * layout as MID136085 share its driver. Any other chip has to prove that it can be written. */
static bool chip_unlock(void)
{
    if (!blc_flashProt.init_err) {
        flash_unlock();
        return flash_get_lock_status_mid() == flash_unlock_status;
    }
    switch (blc_flash_mid) {
    case MID134051:
        return flash_unlock_mid134051();
    case MID136085: case MID1360EB: case MID011460C8:
        return flash_unlock_mid136085();
    default:
        return probe();
    }
}

bool od_tlsr_flash_checked(uint32_t addr, uint8_t *buf, uint32_t len)
{
    uint8_t again[64];

    if (!od_tlsr_flash_idle()) return false;
    while (len) {
        uint32_t n = len < sizeof again ? len : sizeof again;
        /* Different fills also catch a void read that leaves both buffers untouched. */
        memset(buf, 0, n);
        memset(again, 0xff, n);
        flash_read_data(addr, n, buf);
        flash_read_data(addr, n, again);
        if (memcmp(buf, again, n) != 0) return false;
        addr += n;
        buf += n;
        len -= n;
    }
    return od_tlsr_flash_idle();
}
#endif

static bool s_unlocked;

bool od_tlsr_flash_writable(uint32_t addr, uint32_t len)
{
    uint32_t end = addr + len;

    if (len == 0u || end < addr) {
        return false;
    }
    return (addr >= OD_TLSR_WR0_START && end <= OD_TLSR_WR0_END) ||
           (addr >= OD_TLSR_WR1_START && end <= OD_TLSR_WR1_END);
}

/* The tag's previous firmware, or a factory image, may leave status-register block protection
 * set; an erase under it fails silently. Clear it once, on the first write or claim this boot. */
bool od_tlsr_flash_unlock(void)
{
#if OD_CAP_BLE_CLAIM
    if (!od_tlsr_flash_idle()) return false;
#endif
    if (!s_unlocked) {
#if OD_CAP_BLE_CLAIM
        if (!chip_unlock() || !od_tlsr_flash_idle()) return false;
#else
        flash_unlock();
#endif
        s_unlocked = true;
    }
    return true;
}

bool od_tlsr_flash_erase(uint32_t addr)
{
    if ((addr & (OD_TLSR_SECTOR - 1u)) != 0u || !od_tlsr_flash_writable(addr, OD_TLSR_SECTOR)) {
        return false;
    }
    if (!od_tlsr_flash_unlock()) return false;
    flash_erase_sector(addr);
#if OD_CAP_BLE_CLAIM
    return od_tlsr_flash_idle();
#else
    return true;
#endif
}

bool od_tlsr_flash_program(uint32_t addr, const uint8_t *data, uint32_t len)
{
    if (data == NULL || !od_tlsr_flash_writable(addr, len)) {
        return false;
    }
    if (!od_tlsr_flash_unlock()) return false;
#if OD_CAP_BLE_CLAIM
    while (len) {
        uint32_t n = OD_TLSR_PAGE - (addr % OD_TLSR_PAGE);
        if (n > len) n = len;
        flash_page_program(addr, n, (unsigned char *)data);
        if (!od_tlsr_flash_idle()) return false;
        addr += n;
        data += n;
        len -= n;
    }
#else
    /* flash_page_program splits at page boundaries; a source in flash is copied to the stack
     * there, so callers pass RAM buffers. */
    flash_page_program(addr, len, (unsigned char *)data);
#endif
    return true;
}

void od_tlsr_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    if (buf != NULL && len != 0u) {
        flash_read_data(addr, len, buf);
    }
}
