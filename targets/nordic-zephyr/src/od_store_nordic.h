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
 * retired when the legacy mount or config changes, and the carrier's when its session faults or
 * cannot be closed, or, under QUALIFIED, when adoption's recheck reads different identity or
 * layout bytes. A session that cannot be restored also retires it, except under QUALIFIED, where
 * that is an I/O error and the proof stands. Under QUALIFIED a config write that leaves the layout
 * inputs (and, for the carrier, its declared pins) unchanged keeps both proofs and nonces. Without
 * CONFIG_OD_NORDIC_STORE_QUALIFIED there is no adoption, initialization, upload, erase or display:
 * the INFO flags offer SLOT_LIST only.
 *
 * QUALIFIED (CONFIG_OD_NORDIC_STORE_QUALIFIED, a test build). Adds adoption, owner-confirmed
 * initialization, uploads, erase, display and the physical factory reset for both stores.
 * Initialization is offered for a part with a unique ID whose format sector reads alike twice and
 * is erased (BLANK), FOREIGN or INCOMPATIBLE, while the store records admit it (otherwise the
 * part is QUARANTINED); it formats the layout this config mounts and adopts it.
 *
 *   - Evidence: each part's 128-bit factory unique ID (4Bh) is its identity, the whole part its
 *     bounds, and the CRC of the 32-byte layout prefix its layout key. Adoption is kept in the
 *     durable store records (od_hal_nvs_records.c).
 *   - Identification: JEDEC identity, unique ID and prefix are read when the module is mounted
 *     or requalified (an inventory snapshot does that once its proof is retired), when an
 *     inventory snapshot reads U5, and again at adoption's recheck; the factory-reset probe reads
 *     them fresh as record evidence. Both parts are soldered, so the part is trusted in between:
 *     the start of an upload, erase, listing or display does not identify it. Every U5
 *     transaction checks that the session it was set up in is still open in the same rail power
 *     epoch, with no abort pending, and fails as an I/O error otherwise. The module shares the
 *     MCU's supply.
 *   - Verification: a commit reads the payload back against the bytes sent before the header
 *     publishes it; an erase reads every erased byte back as FF; a display refreshes only if the
 *     bytes the panel took, in order, match the slot's digest.
 *   - Quarantine (protocol 13.4): records that block the module, or that cannot be read, also
 *     unmount its legacy layout, at mount, at the end of a reset lease and when an inventory
 *     sees them, so legacy upload, erase, listing and playback find no store until a later mount
 *     reads records that allow it. The reset inventory includes the module whenever any of its
 *     bytes is not erased, whatever its layout.
 *   - U5 is programmed through od_flash_nor on the open session's pins (od_carrier_nor_lend()).
 *     od_flash_nor's module singleton excludes every device, so it is parked (deinitialized)
 *     while U5 is driven and restored by the next od_flash_store_wake(). One od_hal_spi bus and
 *     one loop thread: at most one of the two parts is ever selected.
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

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
/* For od_flash_store_wake(): whether the module singleton is parked for U5, and its restore,
 * which leaves the bus open and the part awake. A failed restore retires the module's proof and
 * leaves the module unusable until the next mount. */
bool od_store_nordic_module_parked(void);
bool od_store_nordic_module_unpark(void);

/* od_cmd_flash.c: whether od_flash_store_wake() has the module bus open, and the legacy
 * layout's unmount, for a module the store records quarantine. */
bool od_flash_store_awake(void);
void od_flash_store_unmount(void);
/* od_cmd_flash.c: the legacy layout was just mounted with the bus open; as after its own mount,
 * the part is put to sleep and the bus closed. */
void od_flash_store_mounted(void);

/* The staged image of a qualified display, for opendisplay_display_draw_staged(): read in order
 * from offset 0, then od_store_nordic_staged_verified() before the refresh, which is skipped
 * unless it returns true. */
bool od_store_nordic_staged_read(uint32_t offset, uint8_t *dst, uint32_t len);
bool od_store_nordic_staged_verified(void);

/* For od_flash_store_mount() on a config write: true when the module's layout stays mounted under
 * these layout inputs, keeping its proof and nonce, and the carrier's while the declared carrier
 * pins are unchanged too. Issued bindings expire. False: mount afresh. */
bool od_store_nordic_keep(uint32_t identity_crc, uint32_t frame_bytes);

/* Ordered navigation, loop: open around od_action_service(). Inside, a slideshow step's cached read of a store with
 * no current evidence takes one full snapshot first: the module's records lookup after a mount,
 * or a U5 session after boot or a lost proof. Outside, cached reads never touch a part. */
void od_store_nordic_step_window(bool open);
#endif

#ifdef __cplusplus
}
#endif

#endif
