#include "od_rtk_flash.h"

#include "od_rtk_layout.h"
#include "od_rtk_log.h"

#include "flash_device.h"

#include <string.h>

bool od_rtk_flash_writable(uint32_t addr, uint32_t len)
{
    uint32_t end = addr + len;

    return len != 0u && end >= addr &&
           ((addr >= OD_RTK_WR_START && end <= OD_RTK_WR_END) ||
            (addr >= OD_RTK_STAGE_BASE && end <= OD_RTK_STAGE_BASE + OD_RTK_STAGE_SIZE));
}

bool od_rtk_flash_erase(uint32_t addr)
{
    if ((addr & (OD_RTK_SECTOR - 1u)) != 0u || !od_rtk_flash_writable(addr, OD_RTK_SECTOR)) {
        od_rtk_log("od: flash erase 0x%06lX refused\n", (unsigned long)addr);
        return false;
    }
    if (!flash_erase_locked(FLASH_ERASE_SECTOR, addr)) {
        od_rtk_log("od: flash erase 0x%06lX failed\n", (unsigned long)addr);
        return false;
    }
    return true;
}

bool od_rtk_flash_program(uint32_t addr, const uint8_t *data, uint32_t len)
{
    if (data == NULL || !od_rtk_flash_writable(addr, len)) {
        od_rtk_log("od: flash write 0x%06lX+%lu refused\n", (unsigned long)addr,
                   (unsigned long)len);
        return false;
    }
    while (len != 0u) {
        uint32_t room = OD_RTK_PAGE - (addr & (OD_RTK_PAGE - 1u));
        uint32_t n = len < room ? len : room;

        if (!flash_write_locked(addr, n, (uint8_t *)data)) {
            od_rtk_log("od: flash write 0x%06lX+%lu failed\n", (unsigned long)addr,
                       (unsigned long)n);
            return false;
        }
        addr += n;
        data += n;
        len -= n;
    }
    return true;
}

bool od_rtk_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    return flash_read_locked(addr, len, buf);
}

bool od_rtk_flash_checked(uint32_t addr, uint8_t *buf, uint32_t len)
{
    uint8_t again[64];

    while (len != 0u) {
        uint32_t n = len < sizeof again ? len : sizeof again;

        /* Different fills also catch a void read that leaves both buffers untouched. */
        memset(buf, 0, n);
        memset(again, 0xff, n);
        if (!flash_read_locked(addr, n, buf) || !flash_read_locked(addr, n, again) ||
            memcmp(buf, again, n) != 0) {
            return false;
        }
        addr += n;
        buf += n;
        len -= n;
    }
    return true;
}

bool od_rtk_flash_idle(void)
{
    return true;
}

void od_rtk_flash_report(void)
{
    uint8_t bp = 0xFFu;

    (void)flash_get_block_protect_locked(&bp);
    /* The update's install needs it 0 (od_rtk_install.c). */
    od_rtk_log("od: flash bp %u; writes only to staging 0x%06lX-0x%06lX and store 0x%06lX-0x%06lX\n",
               (unsigned)bp, (unsigned long)OD_RTK_STAGE_BASE,
               (unsigned long)(OD_RTK_STAGE_BASE + OD_RTK_STAGE_SIZE),
               (unsigned long)OD_RTK_WR_START, (unsigned long)OD_RTK_WR_END);
}
