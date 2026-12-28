/* od_rail -- one owner for the switched panel rail (SystemConfig.pwr_pin).
 *
 * On the EN04 the rail also powers the carrier's SPI NOR (od_board_carrier_nor()), so the display
 * and storage hold it by reference. The rail goes up when the first user acquires it and down
 * only when the last one releases it. The nRF52840 cold on-off-on conditioning runs on the first
 * power-up of the boot, which is always an acquire from zero users: no storage user can exist
 * while the rail cycles.
 *
 * The carrier flash's four pins are parked (disconnected inputs, through PIN_CNF) before every
 * power-up, on every storage release and before every power-down, so nothing drives them into an
 * unpowered part.
 * Storage I/O is admitted only while storage holds the rail and the rail has been up for
 * OD_RAIL_SETTLE_MS plus the part's 1 ms VCC-to-select delay.
 *
 * Callers: the display, from the loop or the boot render thread; storage, from the loop.
 * Every entry point takes the rail lock. */
#ifndef OD_RAIL_H
#define OD_RAIL_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The settle the panel path has always waited after the rail comes up. Storage waits for the
 * same figure: it is the only one this rail has been run with. */
#define OD_RAIL_SETTLE_MS 800u
/* Each half of the nRF52840 board's one-time cold on-off-on conditioning. */
#define OD_RAIL_COLD_CYCLE_MS 50u
/* ZB25VQ32D tVSL: VCC at 2.3 V to the first chip select, at least 1 ms. */
#define OD_RAIL_STORAGE_TVSL_MS 1u

typedef enum {
	OD_RAIL_DISPLAY = 1u << 0,
	OD_RAIL_STORAGE = 1u << 1,
} od_rail_user_t;

/* Take a reference on the rail driven by `pin` (absolute pin code, not 0xFF). Powers it up when
 * no user holds it, running the board's cold cycle on the first power-up of the boot. Refuses a
 * pin other than the one current users hold. Idempotent per user. */
bool od_rail_acquire(od_rail_user_t user, uint8_t pin);

/* Drop `user`'s reference. A storage release parks the carrier flash pins first. With no user
 * left the display and carrier flash pins are parked and `pin` switches the rail off, also when `user`
 * held nothing, which is how the panel path has always forced the rail off. With another user
 * left nothing else changes. */
void od_rail_release(od_rail_user_t user, uint8_t pin);

/* A user other than `user` holds the rail. */
bool od_rail_held_by_other(od_rail_user_t user);

/* Milliseconds until the rail has been up OD_RAIL_SETTLE_MS; 0 when off or settled. */
uint32_t od_rail_settle_remaining_ms(void);

/* Milliseconds until storage I/O is admitted (settle plus tVSL, plus one for the truncated
 * clock); 0 when admitted or off. */
uint32_t od_rail_storage_admit_remaining_ms(void);

/* Storage holds the rail and it has been up long enough to select the carrier flash. */
bool od_rail_storage_io_allowed(void);

/* Disconnect the carrier flash pins of the board the config names. No-op without one. */
void od_rail_park_carrier_pins(void);

/* Counts rail power-ups, whoever raised it. Anything cached about a part on the rail is stale
 * once this moves. */
uint32_t od_rail_power_epoch(void);

#ifdef __cplusplus
}
#endif

#endif
