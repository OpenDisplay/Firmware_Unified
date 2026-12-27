/* od_carrier_nor -- session control for the SPI NOR a board declares on its carrier
 * (od_carrier_pins_declared()), which shares the switched panel rail.
 *
 * Built only with CONFIG_OD_CARRIER_NOR. It owns power, pins and the part's state across rail
 * restores; it issues no program or erase, and reads only through od_carrier_nor_read(). Outside
 * an open session (see od_carrier_nor_lend()) it never drives the part through od_hal_spi or
 * the legacy FlashConfig power-down: both leave CS driven high, which would push an unpowered part
 * above its supply. Its own close disconnects all four pins. (A config that also names the part
 * in a legacy FlashConfig is trusted as written.)
 *
 * Open: storage acquires the rail, waits for admission (od_rail_storage_io_allowed()), then
 * restores the part: AB (release deep power-down), 66h/99h (reset), 9Fh (JEDEC), and requires
 * WIP and WEL clear before anything else.
 *
 * Idle is CONFIRMED only by a status read with WIP clear followed by a JEDEC read that matches
 * the restore's: a MISO stuck low reads as status 00 and must not pass for idle.
 *
 * Close: waits, bounded, for confirmed idle. Confirmed: B9h (best effort, only after a
 * successful restore; nothing records whether the part took it), park, release the rail. Not
 * confirmed: the rail and pins stay up and the session enters recovery, which
 * od_carrier_nor_service() polls without blocking, sending ABh before each probe. Recovery that
 * has not confirmed idle within OD_CARRIER_NOR_RECOVERY_MS resets the part once; still not
 * confirmed, it latches a fault, parks the pins and KEEPS the rail held until reboot: the rail
 * never drops while completion is uncertain.
 *
 * A restore that reads no JEDEC cannot tell an absent part from a busy one or a MISO stuck low,
 * so it too holds the rail and enters recovery.
 *
 * The identity is tied to the rail power epoch: any rail power-up, whoever raised it, makes it
 * stale.
 *
 * Loop thread only, except od_carrier_nor_request_abort(). */
#ifndef OD_CARRIER_NOR_H
#define OD_CARRIER_NOR_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The longest operation the image store waits for (od_imgstore.c ERASE_TIMEOUT_MS). */
#define OD_CARRIER_NOR_BUSY_TIMEOUT_MS 400u
#define OD_CARRIER_NOR_RECOVERY_MS     5000u
/* An open session with no transaction for this long is closed by od_carrier_nor_service(). */
#define OD_CARRIER_NOR_IDLE_CLOSE_MS   5000u

typedef enum {
	OD_CARRIER_NOR_OK = 0,
	OD_CARRIER_NOR_ABSENT,    /* the config names no board with a carrier flash */
	OD_CARRIER_NOR_RAIL,      /* config pwr_pin is not the part's rail, or the rail refused */
	OD_CARRIER_NOR_NO_ANSWER, /* JEDEC read as 00 or FF; the rail is held in recovery */
	OD_CARRIER_NOR_STATE,     /* WEL still set after reset; the part is idle and released */
	OD_CARRIER_NOR_RECOVERY,  /* busy not confirmed clear; the rail is held */
	OD_CARRIER_NOR_FAULT,     /* recovery gave up; rail held, refused until reboot */
} od_carrier_nor_status_t;

typedef enum {
	OD_CARRIER_NOR_CLOSED = 0,
	OD_CARRIER_NOR_OPEN,
	OD_CARRIER_NOR_IN_RECOVERY,
	OD_CARRIER_NOR_FAULTED,
} od_carrier_nor_state_t;

od_carrier_nor_status_t od_carrier_nor_open(void);

/* True when the part is closed (confirmed idle, parked, rail released). False: in recovery or
 * faulted, with the rail held. */
bool od_carrier_nor_close(void);

/* SPIM cannot release the open session's pins. Hold power and forbid GPIO recovery. */
void od_carrier_nor_bus_fault(void);

/* Loop pass: a requested abort, the idle close, then one non-blocking recovery step. */
void od_carrier_nor_service(void);

/* Config reload and any loop-thread abort: close an open session, or advance recovery. */
void od_carrier_nor_abort(void);

/* Any thread, lock-free: have the next od_carrier_nor_service() abort the session open now. A
 * request made with no session open, or for a session that has since closed, cancels nothing.
 * Disconnect, a failed transfer and a failed display use this. */
void od_carrier_nor_request_abort(void);

od_carrier_nor_state_t od_carrier_nor_state(void);

/* The JEDEC bytes of the last successful restore, while the rail has not been powered up since. */
bool od_carrier_nor_identity(uint8_t id[3]);

/* Read `len` bytes at `addr` (03h) in an open session whose restore succeeded, with WIP clear.
 * False, reading nothing, otherwise, beyond the part's JEDEC capacity, or once an abort has
 * been requested. Issues nothing that writes. */
bool od_carrier_nor_read(uint32_t addr, uint8_t *dst, uint32_t len);

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
/* The part's 128-bit factory unique ID (4Bh, four dummy bytes), read twice and required equal,
 * in an open session whose restore succeeded, with WIP clear and the JEDEC bytes read again
 * equal to the restore's. False for all-00 or all-FF. */
bool od_carrier_nor_unique_id(uint8_t uid[16]);

/* Lend the open session's pins to another transport (od_store_nordic.c drives program and
 * erase through od_flash_nor on them) for its next transaction. True only while the session is
 * open, its restore identity holds at the current rail power epoch, no abort is pending and
 * storage I/O is admitted; it also counts as session activity for the idle close. Close parks
 * the pins whatever the borrower left driven. */
bool od_carrier_nor_lend(void);
#endif

#ifdef __cplusplus
}
#endif

#endif
