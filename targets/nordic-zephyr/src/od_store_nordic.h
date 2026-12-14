/* od_store_nordic -- the nRF52840's image stores in the shared registry, read only.
 *
 * Built only with CONFIG_OD_NORDIC_STORE_REGISTRY, a test build. Two stable locations:
 *
 *   1  the module's SPI NOR, the legacy store, always the legacy selection. Its evidence is
 *      taken when od_flash_store_mount() calls od_store_nordic_mount(), and cached.
 *   2  the carrier's SPI NOR (EN04 U5), never selected by the legacy contract. Read through
 *      od_carrier_nor sessions only: JEDEC identity and capacity from the restore, then the
 *      layout prefix and slot headers with 03h.
 *
 * Both are soldered parts, so a proof stands for the part across sleep and rail cycles. It is
 * retired when the legacy mount or config changes, and the carrier's when a session cannot be
 * restored or re-reads different identity or layout bytes. No adoption, initialization, upload,
 * erase or display: the INFO flags offer SLOT_LIST only.
 *
 * Loop thread only. */
#ifndef OD_STORE_NORDIC_H
#define OD_STORE_NORDIC_H

#include <stdbool.h>
#include <stdint.h>

#include "od_hal_spi.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
	OD_STORE_NORDIC_MODULE_ID = 1u,
	OD_STORE_NORDIC_CARRIER_ID = 2u,
};

/* The legacy store has no layout to mount (both zero), or was erased. Retires every proof and
 * every issued binding. */
void od_store_nordic_reload(uint32_t identity_crc, uint32_t frame_bytes);

/* This build's legacy mount, for a config whose first display has this replay identity and frame
 * size. Mounts only a layout that matches and never programs or erases: a part holding anything
 * else is left as it is, read-only, and described from its prefix. Then as reload. True when
 * mounted, with the bus left open; false with the part in deep power-down and the bus closed. */
bool od_store_nordic_mount(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
			   uint32_t frame_bytes);

/* The JEDEC bytes and byte capacity of the approved part at the location, when it last answered
 * with them. False otherwise. */
bool od_store_nordic_identity(uint8_t id, uint8_t jedec[3], uint32_t *capacity);

#ifdef __cplusplus
}
#endif

#endif
