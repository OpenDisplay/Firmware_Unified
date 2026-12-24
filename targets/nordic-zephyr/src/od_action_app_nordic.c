/* od_action_app on nRF52840, in the qualified store build (CONFIG_OD_NORDIC_STORE_QUALIFIED),
 * and the loop's calls into the action runner.
 *
 * Each effect hands off to the subsystem that already owns the hardware. The LED goes through
 * opendisplay_led; a slot goes through the same deferred queue as FLASH_DISPLAY, and a slideshow
 * step through od_store_display's, so no step starts a refresh. od_action_app_display_busy() and
 * od_action_app_invalidate() are in opendisplay_display.c, which owns the queue.
 *
 * Triggers: BOOT (after the boot screen, which an nPM1300 hibernate exit also reaches: the SoC
 * powers on), BUTTON_PRESS (the polled press edge the advertisement reports), HOST, TIMER and the
 * die-temperature windows, sampled at each poll. No NFC_FIELD, BUTTON_LONG or WAKE: they load inactive. */
#include "od_action_app.h"

#include <limits.h>

#include <zephyr/irq.h>

#include "od_action.h"
#include "od_action_nordic.h"
#include "od_cfg_index.h"
#include "od_claim_mode.h"
#include "od_flash_app.h"
#include "od_hal_time.h"
#include "od_led.h"
#include "od_store_nordic.h"
#include "od_xfer.h"
#include "opendisplay_ble.h"
#include "opendisplay_led.h"

void od_action_app_led(uint8_t colour, uint8_t brightness)
{
	/* One flash as a LedFlashPattern: mode 1 with brightness-1 in the high nibble, one stage of
	 * one loop at the shortest on-time, one group repeat. */
	uint8_t pat[OD_LED_PATTERN_LEN] = { 0 };
	const uint8_t b = brightness == 0u ? 1u : (brightness > 16u ? 16u : brightness);

	pat[0] = (uint8_t)(0x01u | ((uint8_t)(b - 1u) << 4));
	pat[1] = colour;
	pat[2] = 0x11u;
	pat[3] = 0x02u;
	pat[10] = 1u;
	(void)opendisplay_led_activate(0u, pat, sizeof pat);
}

void od_action_app_led_stop(void)
{
	(void)opendisplay_led_stop(0u, true);
}

bool od_action_app_display_slot(uint8_t slot)
{
	return od_display_from_slot_arm(slot);
}

uint32_t od_action_app_lock(void)
{
	return irq_lock();
}

void od_action_app_unlock(uint32_t key)
{
	irq_unlock(key);
}

void od_action_app_buzzer(uint8_t melody)
{
	(void)melody; /* unreachable: has_buzzer() is false */
}

bool od_action_app_has_buzzer(void)
{
	return false;
}

bool od_action_app_has_nfc_field(void)
{
	return false;
}

int8_t od_action_app_temperature_c(void)
{
	/* The die, sampled at each poll: the advertisement's copy refreshes only with the MSD, which
	 * may never happen without a sleep timeout. -999 when the sensor gives nothing. */
	const float c = opendisplay_ble_read_chip_temperature();

	if (c < -128.0f || c > 127.0f) {
		return INT8_MIN;
	}
	return (int8_t)c;
}

/* BOOT can draw a slot, so like the boot screen it waits until this start can no longer be a step of
 * the power-cycle pattern. */
static bool s_boot_trigger;

/* The table is read through od_cfg_index, which the display path builds on demand: build it for
 * the config in use before the reload validates the table against it. */
void od_action_nordic_reload(bool boot)
{
	if (!od_cfg_index_current()) {
		(void)od_cfg_index_build();
	}
	od_action_reload(od_hal_uptime_ms());
	/* Claim mode runs none of the device's own content (SECURITY_V2 7.4). */
	s_boot_trigger = boot && !od_claim_mode_active();
}

void od_action_nordic_picture_drawn(void)
{
	s_boot_trigger = false;
}

void od_action_nordic_service(void)
{
	/* A config written but not yet reloaded: the index offsets describe the old config. */
	if (!od_cfg_index_current()) {
		return;
	}
	/* Not while a picture is on its way or a button waits: BOOT would draw over the one and
	 * take the place of the other. */
	if (s_boot_trigger && !od_claim_mode_defer_boot_screen() && !od_xfer_active() &&
	    !od_action_busy()) {
		s_boot_trigger = false;
		od_action_trigger(OD_TRIG_BOOT, 0u);
	}
	od_store_nordic_step_window(true);
	(void)od_action_service(od_hal_uptime_ms());
	od_store_nordic_step_window(false);
}

uint32_t od_action_nordic_idle_ms(uint32_t step_ms)
{
	uint32_t due;

	if (!od_cfg_index_current()) {
		return step_ms;
	}
	due = od_action_next_delay(od_hal_uptime_ms());
	if (due >= step_ms) {
		return step_ms;
	}
	/* Due now: one tick, so the wait still yields. */
	return due == 0u ? 1u : due;
}
