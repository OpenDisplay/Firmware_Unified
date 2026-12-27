/* od_carrier_nor.c -- see od_carrier_nor.h. */
#include "od_carrier_nor.h"

#include "od_board.h"
#include "od_carrier_pins.h"
#include "od_config.h"
#include "od_epd_nordic.h"
#include "od_gpio.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "od_rail.h"
#include "opendisplay_ble.h"

#include <string.h>

#define CMD_READ        0x03u
#define CMD_READ_STATUS 0x05u
#define CMD_JEDEC_ID    0x9Fu
#define CMD_RELEASE_PD  0xABu
#define CMD_RESET_EN    0x66u
#define CMD_RESET       0x99u
#define CMD_POWER_DOWN  0xB9u
#define CMD_UNIQUE_ID   0x4Bu

#define SR_WIP 0x01u
#define SR_WEL 0x02u

/* tRES1 (release to standby) and tRST (reset to ready) with margin. */
#define T_RELEASE_US 50u
#define T_RESET_US   100u
#define WAIT_STEP_US 200u

static od_carrier_nor_state_t s_state;
static const struct od_board_carrier_nor *s_nor;
static uint32_t s_last_io_ms;
/* SESSION_LIVE while a session holds the part; ABORT_REQ is or-ed in by any thread. The loop
 * stores the word whole on open and on release, which drops a request made for no session or for
 * one already gone, so a request can only ever cancel the session it was raised in. */
#define SESSION_LIVE 0x1u
#define ABORT_REQ    0x2u
static uint32_t s_session;

/* The JEDEC bytes this session's restore read: what a confirming read must match. */
static uint8_t s_probe[3];
static bool s_probe_valid;

static uint8_t s_identity[3];
static bool s_identity_valid;
static uint32_t s_identity_epoch;

static bool s_recovery_reset;
static uint32_t s_recovery_start_ms;

static void bus_drive(const struct od_board_carrier_nor *nor)
{
	od_gpio_configure_output(nor->cs, true);
	od_gpio_configure_output(nor->sck, false);
	od_gpio_configure_output(nor->mosi, false);
	od_gpio_configure_input(nor->miso, false, false);
}

static void bus_park(void)
{
	od_carrier_pins_park(s_nor);
}

static uint8_t shift(const struct od_board_carrier_nor *nor, uint8_t out)
{
	uint8_t in = 0u;

	for (int bit = 7; bit >= 0; bit--) {
		od_gpio_write(nor->mosi, ((out >> bit) & 1u) != 0u);
		od_hal_delay_us(1u);
		od_gpio_write(nor->sck, true);
		in = (uint8_t)((in << 1) | (od_gpio_read(nor->miso) != 0 ? 1u : 0u));
		od_hal_delay_us(1u);
		od_gpio_write(nor->sck, false);
	}
	return in;
}

/* One CS-framed transaction. Refused, with the pins parked, whenever storage I/O is not
 * admitted: no pin of the part is driven unless storage holds a settled rail. The pins are set
 * up afresh for every transaction, so a park from outside the session (a config reload) can
 * never leave it shifting into disconnected pads. */
static bool xfer(const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
	const struct od_board_carrier_nor *nor = s_nor;

	if (nor == NULL || !od_rail_storage_io_allowed()) {
		bus_park();
		return false;
	}
	bus_drive(nor);
	od_gpio_write(nor->cs, false);
	for (uint32_t i = 0u; i < tx_len; i++) {
		(void)shift(nor, tx[i]);
	}
	for (uint32_t i = 0u; i < rx_len; i++) {
		rx[i] = shift(nor, 0x00u);
	}
	od_gpio_write(nor->cs, true);
	s_last_io_ms = od_hal_uptime_ms();
	return true;
}

static bool command(uint8_t cmd)
{
	return xfer(&cmd, 1u, NULL, 0u);
}

static bool read_status(uint8_t *sr)
{
	const uint8_t cmd = CMD_READ_STATUS;

	return xfer(&cmd, 1u, sr, 1u);
}

static bool read_jedec(uint8_t id[3])
{
	const uint8_t cmd = CMD_JEDEC_ID;

	return xfer(&cmd, 1u, id, 3u);
}

static bool jedec_plausible(const uint8_t id[3])
{
	return id[0] != 0x00u && id[0] != 0xFFu;
}

/* WIP clear, and the part still answers its JEDEC: a status of 00 alone is also what a MISO
 * stuck low reads. A session whose restore read no JEDEC adopts the first plausible one. */
static bool confirmed_idle(void)
{
	uint8_t sr = 0xFFu;
	uint8_t id[3];

	if (!s_probe_valid && read_jedec(id) && jedec_plausible(id)) {
		memcpy(s_probe, id, sizeof s_probe);
		s_probe_valid = true;
	}
	return s_probe_valid && read_status(&sr) && (sr & SR_WIP) == 0u && read_jedec(id)
	       && memcmp(id, s_probe, sizeof s_probe) == 0;
}

static bool wait_confirmed(uint32_t timeout_ms)
{
	uint64_t steps = (uint64_t)timeout_ms * (1000u / WAIT_STEP_US);

	while (!confirmed_idle()) {
		if (steps == 0u) {
			return false;
		}
		--steps;
		od_hal_delay_us(WAIT_STEP_US);
	}
	return true;
}

static od_carrier_nor_status_t restore(void)
{
	uint8_t id[3] = { 0u, 0u, 0u };
	uint8_t sr = 0xFFu;

	s_identity_valid = false;
	s_probe_valid = false;
	if (!command(CMD_RELEASE_PD)) {
		return OD_CARRIER_NOR_RAIL;
	}
	od_hal_delay_us(T_RELEASE_US);
	if (!command(CMD_RESET_EN) || !command(CMD_RESET)) {
		return OD_CARRIER_NOR_RAIL;
	}
	od_hal_delay_us(T_RESET_US);
	if (!read_jedec(id)) {
		return OD_CARRIER_NOR_RAIL;
	}
	if (!jedec_plausible(id)) {
		od_log_warn("carrier nor: no answer (id %02X %02X %02X)", (unsigned)id[0],
			    (unsigned)id[1], (unsigned)id[2]);
		return OD_CARRIER_NOR_NO_ANSWER;
	}
	memcpy(s_probe, id, sizeof s_probe);
	s_probe_valid = true;
	if (!wait_confirmed(OD_CARRIER_NOR_BUSY_TIMEOUT_MS) || !read_status(&sr)
	    || (sr & SR_WIP) != 0u) {
		od_log_warn("carrier nor: busy after reset");
		return OD_CARRIER_NOR_RECOVERY;
	}
	if ((sr & SR_WEL) != 0u) {
		od_log_warn("carrier nor: WEL set after reset (sr %02X)", (unsigned)sr);
		return OD_CARRIER_NOR_STATE;
	}
	memcpy(s_identity, id, sizeof s_identity);
	s_identity_valid = true;
	s_identity_epoch = od_rail_power_epoch();
	return OD_CARRIER_NOR_OK;
}

/* Park first, then release: the rail never sees a driven pin of the part go down with it. */
static void release(void)
{
	bus_park();
	od_rail_release(OD_RAIL_STORAGE, s_nor->rail);
	s_probe_valid = false;
	s_state = OD_CARRIER_NOR_CLOSED;
	__atomic_store_n(&s_session, 0u, __ATOMIC_RELEASE);
}

static void enter_recovery(void)
{
	s_recovery_reset = false;
	s_recovery_start_ms = od_hal_uptime_ms();
	s_state = OD_CARRIER_NOR_IN_RECOVERY;
	od_log_warn("carrier nor: idle not confirmed; holding the rail");
}

/* Called with idle just confirmed, so dropping the rail is safe whatever happens to B9h. Deep
 * power-down only for a part whose restore succeeded, and best effort: the bit-bang path cannot
 * tell whether the part took it, so nothing records it, and every restore starts with ABh. */
static void finish_close(void)
{
	if (s_identity_valid) {
		(void)command(CMD_POWER_DOWN);
	}
	release();
}

/* ABh before every recovery probe: a part that missed the restore's ABh is still in deep
 * power-down, where it ignores everything else. */
static void wake(void)
{
	if (command(CMD_RELEASE_PD)) {
		od_hal_delay_us(T_RELEASE_US);
	}
}

static void recovery_step(void)
{
	wake();
	if (confirmed_idle()) {
		od_log_info("carrier nor: idle confirmed; releasing the rail");
		finish_close();
		return;
	}
	if (od_hal_uptime_ms() - s_recovery_start_ms < OD_CARRIER_NOR_RECOVERY_MS) {
		return;
	}
	if (!s_recovery_reset) {
		s_recovery_reset = true;
		wake();
		if (command(CMD_RESET_EN) && command(CMD_RESET)) {
			od_hal_delay_us(T_RESET_US);
			if (wait_confirmed(OD_CARRIER_NOR_BUSY_TIMEOUT_MS)) {
				od_log_warn("carrier nor: idle after reset; releasing the rail");
				finish_close();
				return;
			}
		}
	}
	/* Completion is still uncertain: the pins go, the rail stays until reboot. */
	od_log_error("carrier nor: idle never confirmed; fault latched, rail held");
	od_carrier_nor_bus_fault();
}

void od_carrier_nor_bus_fault(void)
{
	s_identity_valid = false;
	bus_park();
	s_state = OD_CARRIER_NOR_FAULTED;
}

od_carrier_nor_status_t od_carrier_nor_open(void)
{
	const struct od_config *cfg = opendisplay_get_global_config();
	const struct od_board_carrier_nor *nor = od_carrier_pins_declared(cfg);
	od_carrier_nor_status_t rc;

	if (nor == NULL) {
		return OD_CARRIER_NOR_ABSENT;
	}
	switch (s_state) {
	case OD_CARRIER_NOR_OPEN:
		return OD_CARRIER_NOR_OK;
	case OD_CARRIER_NOR_IN_RECOVERY:
		return OD_CARRIER_NOR_RECOVERY;
	case OD_CARRIER_NOR_FAULTED:
		return OD_CARRIER_NOR_FAULT;
	case OD_CARRIER_NOR_CLOSED:
	default:
		break;
	}
	if (!cfg->loaded || cfg->system_config.pwr_pin != nor->rail
	    || !od_rail_acquire(OD_RAIL_STORAGE, nor->rail)) {
		return OD_CARRIER_NOR_RAIL;
	}
	s_nor = nor;
	__atomic_store_n(&s_session, SESSION_LIVE, __ATOMIC_RELEASE);
	od_epd_nordic_delay_ms(od_rail_storage_admit_remaining_ms());
	s_state = OD_CARRIER_NOR_OPEN;
	s_last_io_ms = od_hal_uptime_ms();
	rc = restore();
	switch (rc) {
	case OD_CARRIER_NOR_OK:
		return rc;
	case OD_CARRIER_NOR_RECOVERY:
	case OD_CARRIER_NOR_NO_ANSWER:
		/* No answer is not proof of absence: a part busy or a MISO stuck low reads the same.
		 * Recovery holds the rail until idle is confirmed or the fault latches. */
		bus_park();
		enter_recovery();
		return rc;
	default:
		/* Idle confirmed (STATE: WEL set, WIP clear), or the rail refused I/O before anything
		 * was asked of the part: this session issued only AB, 66h, 99h and 9Fh, none of which
		 * starts an operation, and no earlier session left one, since an unconfirmed close
		 * keeps the rail and blocks open. */
		release();
		return rc;
	}
}

bool od_carrier_nor_close(void)
{
	switch (s_state) {
	case OD_CARRIER_NOR_OPEN:
		if (!wait_confirmed(OD_CARRIER_NOR_BUSY_TIMEOUT_MS)) {
			enter_recovery();
			return false;
		}
		finish_close();
		return true;
	case OD_CARRIER_NOR_IN_RECOVERY:
		recovery_step();
		return s_state == OD_CARRIER_NOR_CLOSED;
	case OD_CARRIER_NOR_FAULTED:
		return false;
	case OD_CARRIER_NOR_CLOSED:
	default:
		return true;
	}
}

void od_carrier_nor_abort(void)
{
	(void)od_carrier_nor_close();
}

void od_carrier_nor_request_abort(void)
{
	(void)__atomic_fetch_or(&s_session, ABORT_REQ, __ATOMIC_ACQ_REL);
}

void od_carrier_nor_service(void)
{
	if (__atomic_load_n(&s_session, __ATOMIC_ACQUIRE) == (SESSION_LIVE | ABORT_REQ)) {
		(void)__atomic_fetch_and(&s_session, ~ABORT_REQ, __ATOMIC_ACQ_REL);
		od_carrier_nor_abort();
	}
	if (s_state == OD_CARRIER_NOR_OPEN
	    && od_hal_uptime_ms() - s_last_io_ms >= OD_CARRIER_NOR_IDLE_CLOSE_MS) {
		od_log_warn("carrier nor: session idle; closing");
		(void)od_carrier_nor_close();
	}
	if (s_state == OD_CARRIER_NOR_IN_RECOVERY) {
		recovery_step();
	}
}

od_carrier_nor_state_t od_carrier_nor_state(void)
{
	return s_state;
}

bool od_carrier_nor_identity(uint8_t id[3])
{
	if (!s_identity_valid || s_identity_epoch != od_rail_power_epoch()) {
		return false;
	}
	memcpy(id, s_identity, sizeof s_identity);
	return true;
}

bool od_carrier_nor_read(uint32_t addr, uint8_t *dst, uint32_t len)
{
	uint8_t hdr[4];
	uint8_t sr = 0xFFu;
	uint32_t size;

	if (s_state != OD_CARRIER_NOR_OPEN || !s_identity_valid || dst == NULL || len == 0u
	    || (__atomic_load_n(&s_session, __ATOMIC_ACQUIRE) & ABORT_REQ) != 0u) {
		return false;
	}
	/* Capacity codes as od_flash_nor: 3-byte addressing reaches 16 MiB at most. */
	if (s_identity[2] < 0x10u || s_identity[2] > 0x18u) {
		return false;
	}
	size = 1uL << s_identity[2];
	if (addr >= size || len > size - addr) {
		return false;
	}
	if (!read_status(&sr) || (sr & SR_WIP) != 0u) {
		return false;
	}
	hdr[0] = CMD_READ;
	hdr[1] = (uint8_t)(addr >> 16);
	hdr[2] = (uint8_t)(addr >> 8);
	hdr[3] = (uint8_t)addr;
	return xfer(hdr, sizeof hdr, dst, len);
}

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
static bool session_usable(void)
{
	return s_state == OD_CARRIER_NOR_OPEN && s_identity_valid
	       && s_identity_epoch == od_rail_power_epoch()
	       && (__atomic_load_n(&s_session, __ATOMIC_ACQUIRE) & ABORT_REQ) == 0u;
}

static bool filled(const uint8_t *p, uint32_t n, uint8_t v)
{
	for (uint32_t i = 0u; i < n; i++) {
		if (p[i] != v) {
			return false;
		}
	}
	return true;
}

bool od_carrier_nor_unique_id(uint8_t uid[16])
{
	static const uint8_t cmd[5] = { CMD_UNIQUE_ID, 0u, 0u, 0u, 0u };
	uint8_t again[16];
	uint8_t id[3];
	uint8_t sr = 0xFFu;

	if (!session_usable() || !read_status(&sr) || (sr & SR_WIP) != 0u || !read_jedec(id)
	    || memcmp(id, s_identity, sizeof id) != 0 || !xfer(cmd, sizeof cmd, uid, 16u)
	    || !xfer(cmd, sizeof cmd, again, sizeof again)) {
		return false;
	}
	return memcmp(uid, again, sizeof again) == 0 && !filled(uid, 16u, 0x00u)
	       && !filled(uid, 16u, 0xFFu);
}

bool od_carrier_nor_lend(void)
{
	if (s_nor == NULL || !session_usable() || !od_rail_storage_io_allowed()) {
		return false;
	}
	s_last_io_ms = od_hal_uptime_ms();
	return true;
}
#endif
