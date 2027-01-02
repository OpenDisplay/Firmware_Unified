/* Low-battery mode. See low_battery.h. */

#include "low_battery.h"

#if OD_ESP32_LOW_BATTERY

#include "display_service.h"
#include "od_action.h"
#include "od_batt_low.h"
#include "od_claim_app.h"
#include "od_config.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "od_sensor_bq27220.h"
#include "usb_power.h"
#include "opendisplay_structs.h"

#include "esp_attr.h"

extern struct od_config globalConfig;
void enterDeepSleep(bool force, uint32_t overrideSleepSeconds);

static constexpr uint32_t kLowBatteryWakeS = 1800u;
static constexpr uint32_t kTickMs = 60000u;
/*
 * board_type the simple-config presets use for Seeed boards.
 *
 * The protocol header keeps board_type a raw u8. The values live in the
 * presets simple_config boards directory. The build carries every
 * reTerminal-class S3 image through the same code path, so the stored config
 * is the only place the device says which board it is.
 */
enum SeeedBoardType { kSeeedBoardE1003 = 8u };

/* RTC memory: kept across a deep-sleep wake, zeroed by every other reset. */
RTC_DATA_ATTR static struct od_batt_low_state s_state;
/* Set once the screen is up, or when a brownout says the refresh would not survive. */
RTC_DATA_ATTR static uint8_t s_screenDone;

static bool s_sleeping;

static bool isPrimary(void)
{
    return globalConfig.power_option.capacity_estimator == OD_CAPACITY_EST_LITHIUM_PRIMARY;
}

static bool isE1003(void)
{
    return globalConfig.manufacturer_data.manufacturer_id == OD_MANUFACTURER_SEEED &&
           globalConfig.manufacturer_data.board_type == kSeeedBoardE1003;
}

static bool sample(void)
{
    struct od_batt_low_input in;
    const float v = readBatteryVoltageNow();

    od_sensor_bq27220_poll(&globalConfig, od_hal_uptime_ms());
    in.power_mode = globalConfig.power_option.power_mode;
    in.capacity_estimator = globalConfig.power_option.capacity_estimator;
    in.voltage_mv = v < 0.0f ? -1 : (int32_t)(v * 1000.0f + 0.5f);
    in.soc = od_sensor_bq27220_soc();
    in.charging = od_sensor_bq27220_charging(&globalConfig);
    return od_batt_low_update(&s_state, &in);
}

static void sleepLow(bool force)
{
    od_log_warn("Battery low: refreshes stopped, sampling again in %u s",
                (unsigned)kLowBatteryWakeS);
    s_sleeping = true;
    enterDeepSleep(force, kLowBatteryWakeS);
    s_sleeping = false;   // reached only when sleep was refused
}

void lowBatteryBoot(esp_reset_reason_t reason, bool deepSleepWake)
{
    const bool wasLow = s_state.low != 0u;
    const unsigned n = deepSleepWake ? 1u : OD_BATT_LOW_STRIKES;
    bool low = false;

    if (!isE1003()) {
        return;
    }
    if (globalConfig.power_option.power_mode != OD_POWER_MODE_BATTERY) {
        return;
    }
    if (reason == ESP_RST_BROWNOUT) {
        s_screenDone = 1u;
    }
    usbPowerPoll();
    // USB power runs the display: never go to the low-battery sleep on it.
    // Sampling still runs, so a pack charging on USB clears the low state and
    // the wake below restarts into a normal boot.
    const bool external = usbPowerPresent();
    for (unsigned i = 0; i < n; i++) {
        if (i != 0u) {
            od_hal_delay_ms(50);
        }
        low = sample();
    }
    if (low && !external) {
        sleepLow(true);
        return;
    }
    if (reason != ESP_RST_BROWNOUT) {
        s_screenDone = 0u;
    }
    if (wasLow && deepSleepWake && !low) {
        // A normal boot redraws the boot screen over the LOW_BATTERY one and starts the radio.
        // Skipped while on USB: this boot runs on external power, so there is nothing to recover into.
        od_log_info("Battery recovered: restarting");
        od_log_flush();
        esp_restart();
    }
}

void lowBatteryTick(bool refreshInProgress)
{
    static uint32_t last;
    const uint32_t now = od_hal_uptime_ms();

    if (!isE1003()) {
        return;
    }
    if (refreshInProgress || (uint32_t)(now - last) < kTickMs ||
        (od_action_busy() && !od_action_waiting_for_slide(now))) {
        return;
    }
    last = now;
    if (globalConfig.power_option.power_mode != OD_POWER_MODE_BATTERY) {
        return;
    }
    // Sampling still runs on USB so the pack is judged and a recovering
    // battery clears the trip; the sleep itself is deferred: the cable runs
    // the display and a host must not be cut off.
    if (sample() && !usbPowerPresent()) {
        // Not forced: a connected host finishes first, and the next tick tries again.
        sleepLow(false);
    }
}

bool lowBatterySleepPending(void)
{
    return s_sleeping;
}

void lowBatteryDrawBeforeSleep(void)
{
    if (!s_sleeping || s_screenDone != 0u) {
        return;
    }
    // Once per episode, drawn or not: a failed draw is not retried on every wake.
    s_screenDone = 1u;
    if (!od_claim_app_draw(OD_SETUP_SCREEN_LOW_BATTERY, isPrimary() ? 1u : 0u)) {
        od_log_warn("Battery low: screen not drawn");
    }
}

#endif /* OD_ESP32_LOW_BATTERY */
