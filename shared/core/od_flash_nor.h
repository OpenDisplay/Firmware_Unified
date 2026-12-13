/* od_flash_nor -- a real SPI NOR driver: identify, read, program, erase.
 *
 * Portable C over od_hal_spi. No part numbers compiled in: capacity comes from the JEDEC id,
 * and 4 KB sector erase / 256 B page program are asserted rather than parsed from SFDP,
 * because every part in this class agrees on them and SFDP is a lot of code for a value that
 * does not vary here.
 *
 * PROGRAM AND ERASE CAN BE SLOW -- a 4 KB sector erase is tens of milliseconds.
 * od_flash_nor_ready() is separate from the operations that start them so a caller on a
 * superloop can yield between passes instead of spinning past its watchdog. The convenience
 * wrappers that wait inline are marked, and are only for boot-time use.
 */
#ifndef OD_FLASH_NOR_H
#define OD_FLASH_NOR_H

#include <stdbool.h>
#include <stdint.h>

#include "od_hal_spi.h"
#include "od_span.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OD_NOR_PAGE_SIZE    256u
#define OD_NOR_SECTOR_SIZE  4096u

typedef struct {
    uint8_t  manufacturer;
    uint8_t  mem_type;
    uint8_t  capacity_code;   /* size is 1 << capacity_code bytes */
    uint32_t size_bytes;
    bool     present;
} od_flash_nor_info_t;

/* The SPI route and geometry belong to one chip. Zero-initialize before first use and
 * deinit before rebinding. The caller serializes each complete operation with all other SPI
 * users, including direct HAL users, and keeps every other chip select inactive. A live NOR
 * singleton excludes device calls that would open the bus.
 *
 * Each operation closes the bus if it opened it. Keep a bound chip awake and reserve it
 * for its device context until od_flash_nor_device_deinit() succeeds. This excludes use
 * through the singleton and sleep commands from other SPI users. After a failed probe,
 * the caller handles rail power for that route. After confirmed power loss or removal,
 * zero the context before probing again. */
typedef struct {
    od_hal_spi_pins_t pins;
    od_flash_nor_info_t info;
} od_flash_nor_device_t;

bool od_flash_nor_device_init(od_flash_nor_device_t *dev, const od_hal_spi_pins_t *pins);
/* Sleep and invalidate this device. A busy chip or SPI error leaves it bound for retry. */
bool od_flash_nor_device_deinit(od_flash_nor_device_t *dev);
bool od_flash_nor_device_ready(const od_flash_nor_device_t *dev);
/* Reads and mutations require a ready chip. Poll ready after starting a program or erase. */
bool od_flash_nor_device_read(const od_flash_nor_device_t *dev, uint32_t addr, od_mut_span_t dst);
bool od_flash_nor_device_erase_sector(const od_flash_nor_device_t *dev, uint32_t addr);
bool od_flash_nor_device_program_page(const od_flash_nor_device_t *dev, uint32_t addr,
                                      od_span_t src);
bool od_flash_nor_device_erase_sector_sync(const od_flash_nor_device_t *dev, uint32_t addr,
                                           uint32_t timeout_ms);
bool od_flash_nor_device_program_page_sync(const od_flash_nor_device_t *dev, uint32_t addr,
                                           od_span_t src, uint32_t timeout_ms);

/* Successful singleton init keeps the bus open until deinit, including for direct NOR
 * transfers. A failed wake or JEDEC probe releases an opened bus. */
bool od_flash_nor_init(const od_hal_spi_pins_t *pins, od_flash_nor_info_t *out);

/* Put the chip back to sleep, release the pins and invalidate the singleton info. */
void od_flash_nor_deinit(void);

const od_flash_nor_info_t *od_flash_nor_info(void);

/* Read is the only operation with no wait: NOR reads are combinatorial. */
bool od_flash_nor_read(uint32_t addr, uint8_t *dst, uint32_t len);

/* True when the chip has finished the last program or erase (status bit 0 clear). */
bool od_flash_nor_ready(void);

/* Start a 4 KB sector erase. Returns false if the address is unaligned or out of range.
 * Does NOT wait -- poll od_flash_nor_ready(). */
bool od_flash_nor_erase_sector(uint32_t addr);

/* Program up to one page, and NEVER ACROSS A PAGE BOUNDARY: a NOR page program that crosses
 * one wraps to the start of the same page and silently overwrites what was just written. The
 * caller splits; this refuses rather than wrapping. Does NOT wait. */
bool od_flash_nor_program_page(uint32_t addr, const uint8_t *src, uint32_t len);

/* Boot-time convenience: start and spin until ready, bounded. Not for the superloop. */
bool od_flash_nor_erase_sector_sync(uint32_t addr, uint32_t timeout_ms);
bool od_flash_nor_program_page_sync(uint32_t addr, const uint8_t *src, uint32_t len,
                                    uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
#endif /* OD_FLASH_NOR_H */
