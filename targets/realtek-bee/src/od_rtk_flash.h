/* Guarded access to the RTL8752H's internal flash for the record store.
 *
 * Every erase and program is checked against [OD_RTK_WR_START, OD_RTK_WR_END)
 * (od_rtk_layout.h) and refused outside it; this file is the only caller of the SDK's flash
 * write primitives. Plain C interface, the same shape as telink's od_tlsr_flash.h, so the store
 * above it is the same code. */
#ifndef OD_RTK_FLASH_H
#define OD_RTK_FLASH_H

#include <stdbool.h>
#include <stdint.h>

/* true when [addr, addr+len) lies inside one writable range (od_rtk_layout.h). */
bool od_rtk_flash_writable(uint32_t addr, uint32_t len);

/* Erase the 4 KB sector at addr (sector-aligned). false when refused or failed. */
bool od_rtk_flash_erase(uint32_t addr);

/* Program len bytes (any alignment; split at page boundaries here). Programming only clears
 * bits, so the target range must be erased or hold a superset of the new bits. */
bool od_rtk_flash_program(uint32_t addr, const uint8_t *data, uint32_t len);

/* One read of any address. */
bool od_rtk_flash_read(uint32_t addr, uint8_t *buf, uint32_t len);

/* Read twice and compare; false when a read failed or the two disagree. */
bool od_rtk_flash_checked(uint32_t addr, uint8_t *buf, uint32_t len);

/* The flash is free for a store operation. The SDK serialises its own users behind the
 * locked API, so there is no pending state of this target's to wait for. */
bool od_rtk_flash_idle(void);

/* false while VBAT is below OD_RTK_FLASH_MIN_MV (od_rtk_hal.c, read at most once a second):
 * an erase or program that browns out can corrupt the record being written. True when no
 * reading could be taken. */
#define OD_RTK_FLASH_MIN_MV 2000u
bool od_rtk_flash_supply_ok(void);

/* Boot log: the block-protect level the SDK left set. */
void od_rtk_flash_report(void);

#endif /* OD_RTK_FLASH_H */
