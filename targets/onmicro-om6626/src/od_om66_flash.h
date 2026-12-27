/* Guarded access to the internal flash.
 *
 * Every store erase and program is checked against the writable range in od_om66_layout.h and
 * refused outside it. od_om66_flash.c is the only caller of the SDK's flash write primitives, so
 * OTA uses a separate range guard for the high slot and boot tables. The
 * interface is plain C so the store can be host-tested against a simulated flash
 * (tests/host/om66_store_test.c); the guard itself is inline here so that test runs the real one. */
#ifndef OD_OM66_FLASH_H
#define OD_OM66_FLASH_H

#include "od_om66_layout.h"

#include <stdbool.h>
#include <stdint.h>

/* true when [addr, addr+len) is non-empty and lies inside the writable range. */
static inline bool od_om66_flash_writable(uint32_t addr, uint32_t len)
{
    uint32_t end = addr + len;

    return len != 0u && end > addr && addr >= OD_OM66_WR_START && end <= OD_OM66_WR_END;
}

/* Erase the 4 KB sector at addr (sector-aligned). false when refused. */
bool od_om66_flash_erase(uint32_t addr);

/* Program len bytes (any alignment; split at page boundaries here). Programming only clears
 * bits, so the target range must be erased or hold a superset of the new bits. */
bool od_om66_flash_program(uint32_t addr, const uint8_t *data, uint32_t len);

/* Read any address, including the read-only regions. */
void od_om66_flash_read(uint32_t addr, uint8_t *buf, uint32_t len);

/* false while the measured supply is below OD_OM66_FLASH_MIN_MV: an erase or program on a
 * sagging coin cell can corrupt the data, so the store refuses to start one then. */
#define OD_OM66_FLASH_MIN_MV 2100u
bool od_om66_flash_supply_ok(void);

/* The updater's own floor, checked before each staging or boot-record write. The reading is
 * about 0.2 V below the cell on the one board measured (2770 mV at 3.00 V), so 2400 mV is
 * roughly a 2.6 V cell. */
#define OD_OM66_OTA_MIN_MV 2400u

#endif /* OD_OM66_FLASH_H */
