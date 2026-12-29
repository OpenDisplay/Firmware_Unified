/* od_rail.c -- see od_rail.h. */
#include "od_rail.h"

#include "od_board.h"
#include "od_carrier_pins.h"
#include "od_epd_nordic.h"
#include "od_gpio.h"
#include "od_hal_time.h"
#include "opendisplay_ble.h"
#include "opendisplay_display.h"

#include <zephyr/kernel.h>

#define PIN_NONE 0xFFu
/* Uptime truncates to whole milliseconds: an elapsed count of N proves only N-1 ms elapsed. */
#define STORAGE_ADMIT_MS (OD_RAIL_SETTLE_MS + OD_RAIL_STORAGE_TVSL_MS + 1u)

K_MUTEX_DEFINE(s_rail_lock);

static uint8_t s_users;
static uint8_t s_pin = PIN_NONE;
static bool s_on;
static bool s_conditioned;
static uint32_t s_on_ms;
static uint32_t s_epoch;

static void lock(void)
{
	(void)k_mutex_lock(&s_rail_lock, K_FOREVER);
}

static void unlock(void)
{
	(void)k_mutex_unlock(&s_rail_lock);
}

static void park_carrier_pins(void)
{
	od_carrier_pins_park(od_carrier_pins_declared(opendisplay_get_global_config()));
}

void od_rail_park_carrier_pins(void)
{
	lock();
	park_carrier_pins();
	unlock();
}

static void switch_rail(uint8_t pin, bool on)
{
	const struct od_config *cfg = opendisplay_get_global_config();
	const bool active_low = cfg != NULL &&
		(cfg->system_config.device_flags & OD_DEVICE_FLAG_PWR_PIN_ACTIVE_LOW) != 0u;

	od_gpio_configure_output(pin, on != active_low);
}

static void power_up(uint8_t pin)
{
	park_carrier_pins();
	switch_rail(pin, true);
	/* The deployed nRF52840 board needs the donor firmware's one-time cold rail conditioning:
	 * BS low, on 50 ms, off 50 ms, BS low, on. nRF54 boards return false. */
	if (!s_conditioned && od_board_epd_requires_cold_cycle()) {
		od_epd_nordic_delay_ms(OD_RAIL_COLD_CYCLE_MS);
		switch_rail(pin, false);
		od_epd_nordic_delay_ms(OD_RAIL_COLD_CYCLE_MS);
		od_board_prepare_epd_rail();
		switch_rail(pin, true);
	}
	s_conditioned = true;
	s_on = true;
	s_on_ms = od_hal_uptime_ms();
	s_epoch++;
}

bool od_rail_acquire(od_rail_user_t user, uint8_t pin)
{
	bool ok = false;

	if (pin == PIN_NONE) {
		return false;
	}
	lock();
	if (s_users != 0u && pin != s_pin) {
		goto cleanup;
	}
	if (s_users == 0u) {
		s_pin = pin;
		power_up(pin);
	}
	s_users |= (uint8_t)user;
	ok = true;
cleanup:
	unlock();
	return ok;
}

void od_rail_release(od_rail_user_t user, uint8_t pin)
{
	lock();
	if ((s_users & (uint8_t)user) != 0u && user == OD_RAIL_STORAGE) {
		park_carrier_pins();
	}
	s_users &= (uint8_t)~(uint8_t)user;
	if (s_users == 0u) {
		if (s_on && s_pin != PIN_NONE) {
			pin = s_pin;
		}
		opendisplay_display_park_pins();
		park_carrier_pins();
		if (pin != PIN_NONE) {
			switch_rail(pin, false);
		}
		s_on = false;
		s_pin = PIN_NONE;
	}
	unlock();
}

bool od_rail_held_by_other(od_rail_user_t user)
{
	bool held;

	lock();
	held = (s_users & (uint8_t)~(uint8_t)user) != 0u;
	unlock();
	return held;
}

static uint32_t remaining_ms(uint32_t need_ms)
{
	uint32_t up;

	if (!s_on) {
		return 0u;
	}
	up = od_hal_uptime_ms() - s_on_ms;
	return up >= need_ms ? 0u : need_ms - up;
}

uint32_t od_rail_settle_remaining_ms(uint32_t settle_ms)
{
	uint32_t ms;

	lock();
	ms = remaining_ms(settle_ms);
	unlock();
	return ms;
}

uint32_t od_rail_storage_admit_remaining_ms(void)
{
	uint32_t ms;

	lock();
	ms = remaining_ms(STORAGE_ADMIT_MS);
	unlock();
	return ms;
}

bool od_rail_storage_io_allowed(void)
{
	bool ok;

	lock();
	ok = s_on && (s_users & (uint8_t)OD_RAIL_STORAGE) != 0u
	     && remaining_ms(STORAGE_ADMIT_MS) == 0u;
	unlock();
	return ok;
}

uint32_t od_rail_power_epoch(void)
{
	uint32_t epoch;

	lock();
	epoch = s_epoch;
	unlock();
	return epoch;
}
