/* od_om66_flash.h over the SDK's internal-flash driver (drv_sfs_*, offsets into the flash).
 *
 * The driver masks interrupts around each erase and program and splits programs at page
 * boundaries itself. Reads go through the flash controller rather than the XIP window, so they
 * never see a cache line from before a program. */
#include "od_om66_flash.h"

#include "od_om66_sdk.h"

#include <stddef.h>

bool od_om66_flash_erase(uint32_t addr)
{
    if ((addr & (OD_OM66_SECTOR - 1u)) != 0u || !od_om66_flash_writable(addr, OD_OM66_SECTOR) ||
        !od_om66_flash_supply_ok()) {
        return false;
    }
    drv_sfs_erase_sector(addr);
    return true;
}

bool od_om66_flash_program(uint32_t addr, const uint8_t *data, uint32_t len)
{
    if (data == NULL || !od_om66_flash_writable(addr, len) || !od_om66_flash_supply_ok()) {
        return false;
    }
    drv_sfs_write(addr, data, len);
    return true;
}

void od_om66_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    drv_sfs_read(addr, buf, len);
}

/* No supply measurement yet: the battery reading arrives with the button and battery support. */
bool od_om66_flash_supply_ok(void)
{
    return true;
}
