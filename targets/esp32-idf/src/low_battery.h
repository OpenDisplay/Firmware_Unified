/* Low-battery mode: on battery power, a battery the shared decision (od_batt_low.h) calls low stops
 * the device. It draws the LOW_BATTERY screen once, keeps the radio off and wakes every
 * kLowBatteryWakeS only to sample again. A recovered battery restarts it into a normal boot.
 *
 * Compiled out unless OD_ESP32_LOW_BATTERY is 1.
 * Currently only enabled for Seeed reTerminal E1003 (manufacturer_id 1, board_type 8).
 */
#ifndef LOW_BATTERY_H
#define LOW_BATTERY_H

#include <esp_system.h>

#ifndef OD_ESP32_LOW_BATTERY
#define OD_ESP32_LOW_BATTERY 0
#endif

#if OD_ESP32_LOW_BATTERY

/* From setup(), after securityBoot() and before the panel or the radio. One sample on a deep-sleep
 * wake (the state is in RTC memory), OD_BATT_LOW_STRIKES on any other boot. Does not return when
 * the battery is low, unless sleep is refused (claim mode, an unconfirmed image); the loop tick
 * then retries. */
void lowBatteryBoot(esp_reset_reason_t reason, bool deepSleepWake);

/* From loop(): one sample a minute, none while a refresh runs (the rail sags under it). */
void lowBatteryTick(bool refreshInProgress);

/* For enterDeepSleep(): true while this mode is the caller, which lifts the
 * deep_sleep_time_seconds == 0 refusal. */
bool lowBatterySleepPending(void);

/* For enterDeepSleep(), after the session abort: draws the screen once per low episode. */
void lowBatteryDrawBeforeSleep(void);

#else

static inline void lowBatteryBoot(esp_reset_reason_t, bool) {}
static inline void lowBatteryTick(bool) {}
static inline bool lowBatterySleepPending(void) { return false; }
static inline void lowBatteryDrawBeforeSleep(void) {}

#endif

#endif /* LOW_BATTERY_H */
