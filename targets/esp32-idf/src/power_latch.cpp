// Soft power latch: a MOSFET or D-flip-flop that holds the device rail on, and the
// long-press power button that releases it.
//
// The latch is a BOARD feature (DEVICE_FLAG_BATTERY_LATCH / DEVICE_FLAG_PWR_LATCH_DFF
// plus pwr_pin_2/pwr_pin_3), not a SoC one: every predicate, the press state machine
// and the D-FF clock pulse are plain GPIO and a millisecond clock. Only two things
// here are genuinely ESP32-specific, and they are shimmed below rather than fencing
// the file: pad-hold across deep sleep, and the deep-sleep park after the rail is cut.
//
// No nRF board ships this hardware today, so the flags are simply never set there and
// every entry point returns early exactly as the old stubs did. The difference is that
// an nRF board that DOES get a latch now works without reviving a deleted arm.

#include "power_latch.h"
#include "rtc_pcf8563.h"
#include "od_action.h"
#include "od_slideshow.h"
#include "od_slideshow_esp.h"
#include "od_sd_esp.h"
#if OD_ESP32_STORE_COEXISTENCE && OD_STORE_ORDERED_NAV
#include "od_store_qualified_esp.h"
#endif
#if OD_SD_TRANSACTION_GUARD
#include "od_watchdog_app.h"
#endif

#include "od_hal_gpio.h"
#include "od_esp_gpio_range.h"
#include "od_hal_time.h"
#include "od_hal_sleep.h"
#include "od_log.h"
#include "structs.h"

#include "driver/gpio.h"
#include "esp_sleep.h"  // pulls in SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP

#ifndef DEVICE_FLAG_BATTERY_LATCH
#define DEVICE_FLAG_BATTERY_LATCH (1 << 3)
#endif
#ifndef DEVICE_FLAG_PWR_LATCH_DFF
#define DEVICE_FLAG_PWR_LATCH_DFF (1 << 4)
#endif

extern struct od_config globalConfig;
void sleepHoldForSleep();

namespace {

constexpr uint32_t POWER_OFF_HOLD_MS = 3000;

bool buttonReleasedSinceBoot = false;
bool pressing = false;
uint32_t pressStartMs = 0;

// --- platform shims ----------------------------------------------------------
// ESP32 pad-hold freezes a pin's level so it survives deep sleep and the reset that
// ends it -- which is what keeps the rail latched while the CPU is off. nRF has no
// deep-sleep path here and its pads hold their level for as long as the core runs,
// so there is nothing to freeze and these are no-ops.

inline void padHoldDisable(uint8_t pin) {
    gpio_hold_dis((gpio_num_t)pin);
}

inline void padHold(uint8_t pin) {
#if !defined(CONFIG_IDF_TARGET_ESP32C6)
    gpio_deep_sleep_hold_en();
#endif
    gpio_hold_en((gpio_num_t)pin);
}

// Same, preceded by the all-pad isolate the rail-cut paths do (but the
// hold-for-sleep path deliberately does not -- kept distinct rather than merged,
// so the ESP32 call sequences stay byte-for-byte what they were).
inline void padIsolateAndHold(uint8_t pin) {
#if OD_SD_TRANSACTION_GUARD
    if (!od_sd_esp_guard_quiesce()) {
        /* The rail has been cut. If USB keeps the CPU alive, park with the
         * latch held low until the detect IRQ can safely be handed back. */
        padHold(pin);
        od_log_warn("Power off: waiting for SD detect IRQ to drain");
        do {
            od_watchdog_app_service();
            od_hal_delay_ms(50u);
        } while (!od_sd_esp_guard_quiesce());
        esp_sleep_config_gpio_isolate();
        return;
    }
#endif
    esp_sleep_config_gpio_isolate();
    padHold(pin);
}

// Wait to die after the rail has been cut. On latch hardware the rail normally
// drops before this returns; it is the fallback for when it does not. ESP32 waits
// in deep sleep (lowest current, and the button can wake it); elsewhere there is no
// such state, so park loudly rather than returning into a loop() whose rail is
// supposed to be gone.
[[noreturn]] void parkAfterRailCut(int wakePin, bool haveWakePin) {
#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
    if (haveWakePin) {
        od_hal_gpio_config_input((uint8_t)wakePin, true, false);
        esp_deep_sleep_enable_gpio_wakeup(1ULL << wakePin, ESP_GPIO_WAKEUP_GPIO_LOW);
    }
#else
    (void)wakePin;
    (void)haveWakePin;
#endif
    sleepHoldForSleep();
    esp_deep_sleep_start();
}

// --- configuration -----------------------------------------------------------

bool validPin(uint8_t pin) { return pin != 0 && od_esp_gpio_in_range(pin); }

bool dffLatchEnabled() {
    return (globalConfig.system_config.device_flags & DEVICE_FLAG_PWR_LATCH_DFF) &&
           validPin(globalConfig.system_config.pwr_pin_2) &&
           validPin(globalConfig.system_config.pwr_pin_3);
}

bool latchEnabled() {
    return (globalConfig.system_config.device_flags & DEVICE_FLAG_BATTERY_LATCH) &&
           validPin(globalConfig.system_config.pwr_pin_2);
}

uint8_t latchPin() { return globalConfig.system_config.pwr_pin_2; }
int buttonPin() { return globalConfig.system_config.pwr_pin_3; }
bool hasButton() { return validPin(globalConfig.system_config.pwr_pin_3); }

// --- D flip-flop latch --------------------------------------------------------

void dffClockPulse(uint8_t cpPin) {
    od_hal_gpio_config_output(cpPin, false);
    od_hal_delay_us(50);
    od_hal_gpio_write(cpPin, true);
    od_hal_delay_us(50);
}

void dffLatchEngage() {
    const uint8_t dPin = globalConfig.system_config.pwr_pin_2;
    const uint8_t cpPin = globalConfig.system_config.pwr_pin_3;
    padHoldDisable(dPin);
    padHoldDisable(cpPin);
    od_hal_gpio_config_output(dPin, true);
    od_hal_delay_us(50);
    dffClockPulse(cpPin);
}

void dffLatchRelease() {
    // A rail cut can lose records before the loop drains them.
    OD_SLIDE(drop());
#if OD_SD_TRANSACTION_GUARD
    od_sd_esp_discard_for_power_cut();
#endif
#if OD_CAP_SLIDESHOW
    if (od_action_stats()->tables != 0u) (void)slideshowSaveCursor();
#endif
#if OD_ESP32_STORE_COEXISTENCE && OD_STORE_ORDERED_NAV
    // As deep sleep: the next boot, cold or a button wake, restores this navigation.
    (void)od_store_qualified_esp_sleep(od_action_stats()->tables != 0u);
#endif
    const uint8_t dPin = globalConfig.system_config.pwr_pin_2;
    const uint8_t cpPin = globalConfig.system_config.pwr_pin_3;
    padHoldDisable(dPin);
    padHoldDisable(cpPin);
    od_hal_gpio_config_output(dPin, false);
    od_hal_delay_us(50);
    dffClockPulse(cpPin);
    od_hal_gpio_config_output(dPin, false);
    padIsolateAndHold(dPin);
    od_hal_gpio_config_output(cpPin, false);
}

// --- MOSFET latch -------------------------------------------------------------

[[noreturn]] void powerOff() {
    OD_SLIDE(drop());
#if OD_SD_TRANSACTION_GUARD
    od_sd_esp_discard_for_power_cut();
#endif
    const uint8_t latch = latchPin();
    if (hasButton()) {
        od_hal_gpio_config_input((uint8_t)buttonPin(), true, false);
        while (od_hal_gpio_read((uint8_t)buttonPin()) == 0) {
            od_hal_delay_ms(20);
        }
    }
#if OD_CAP_SLIDESHOW
    if (od_action_stats()->tables != 0u) (void)slideshowSaveCursor();
#endif
#if OD_ESP32_STORE_COEXISTENCE && OD_STORE_ORDERED_NAV
    // As deep sleep: the next boot, cold or a button wake, restores this navigation.
    (void)od_store_qualified_esp_sleep(od_action_stats()->tables != 0u);
#endif
    // An armed RTC would switch the board back on. One that does not answer still powers off.
    for (uint8_t attempt = 0; attempt < RTC_CANCEL_ATTEMPTS && !rtcCancelWake(); attempt++) {
        od_hal_delay_ms(10);
    }
    padHoldDisable(latch);
    od_hal_gpio_config_output(latch, false);
    padIsolateAndHold(latch);
    parkAfterRailCut(buttonPin(), hasButton());
}

}  // namespace

void powerLatchBegin() {
    if (dffLatchEnabled()) {
        dffLatchEngage();
        return;
    }
    if (!latchEnabled()) {
        return;
    }
    padHoldDisable(latchPin());
    if (hasButton()) {
        od_hal_gpio_config_input((uint8_t)buttonPin(), true, false);
    }
}

void powerButtonPoll() {
    if (dffLatchEnabled() || !latchEnabled() || !hasButton()) {
        return;
    }
    const bool down = od_hal_gpio_read((uint8_t)buttonPin()) == 0;
    if (!down) {
        buttonReleasedSinceBoot = true;
        pressing = false;
        return;
    }
    if (!buttonReleasedSinceBoot) {
        return;
    }
    if (!pressing) {
        pressing = true;
        pressStartMs = od_hal_uptime_ms();
        return;
    }
    if (od_hal_uptime_ms() - pressStartMs >= POWER_OFF_HOLD_MS &&
        !powerLatchClaimReserved() && od_sd_esp_quiesce()) {
        powerOff();
    }
}

void powerLatchHoldForSleep() {
    if (dffLatchEnabled()) {
        const uint8_t dPin = globalConfig.system_config.pwr_pin_2;
        padHoldDisable(dPin);
        od_hal_gpio_config_output(dPin, true);
        padHold(dPin);
        return;
    }
    if (!latchEnabled()) {
        return;
    }
    od_hal_gpio_config_output(latchPin(), true);
    padHold(latchPin());
}

void powerLatchPowerOff() {
    if (!dffLatchEnabled()) {
        return;
    }
    dffLatchRelease();
}

void powerLatchReleaseForRtcSleep() {
    if (dffLatchEnabled() || !latchEnabled()) {
        return;
    }
    // padHold, not padIsolateAndHold: the wake pads armed before this keep
    // their pulls for the USB-powered deep-sleep fallback.
    padHoldDisable(latchPin());
    od_hal_gpio_config_output(latchPin(), false);
    padHold(latchPin());
}

bool powerLatchMosfetConfigured(void) {
    return latchEnabled();
}

bool powerLatchConfigured(void) {
    return latchEnabled() || dffLatchEnabled();
}

void powerLatchTriggerOff() {
    if (dffLatchEnabled()) {
        dffLatchRelease();
    } else if (latchEnabled()) {
        powerOff();
    }
}

bool powerLatchDffConfigured(void) {
    return dffLatchEnabled();
}
