#include "od_config.h"
#include "od_esp_gpio_range.h"
#include "od_hal_gpio.h"
#include "od_log.h"
#include "od_sd_esp.h"
#include "od_sleep_hold.h"

#include "driver/gpio.h"

extern struct od_config globalConfig;

// SystemConfig sleep_hold_pins: enable lines no other packet owns (SD card, microphone, panel
// rails), which float once the chip sleeps unless the pad is latched. Boot programs the GPIO
// registers while the pad is still latched, so releasing the hold switches straight from the
// held level to the driven one. Boot drives the hold level while awake too, and the driver that
// owns a listed pin (for example, the IT8951 rail enables) still switches it later.
static bool sleepHoldPinUsable(uint8_t pin) {
    return od_esp_gpio_in_range(pin) && GPIO_IS_VALID_OUTPUT_GPIO((gpio_num_t)pin);
}

void sleepHoldBoot() {
    if (!globalConfig.loaded) return;
    for (uint8_t i = 0; i < OD_SLEEP_HOLD_MAX; i++) {
        uint8_t pin;
        bool high;
        if (!od_sleep_hold_entry(&globalConfig.system_config, i, &pin, &high)) continue;
        if (od_sd_esp_owns_idle_pin(pin)) continue;
        if (!sleepHoldPinUsable(pin)) {
            od_log_warn("sleep_hold_pins[%u]: GPIO%u is not an output pin", i, pin);
            continue;
        }
        od_hal_gpio_config_output(pin, high);
        gpio_hold_dis((gpio_num_t)pin);
    }
}

void sleepHoldForSleep() {
    bool any = false;
    for (uint8_t i = 0; globalConfig.loaded && i < OD_SLEEP_HOLD_MAX; i++) {
        uint8_t pin;
        bool high;
        if (!od_sleep_hold_entry(&globalConfig.system_config, i, &pin, &high)) continue;
        if (od_sd_esp_owns_idle_pin(pin)) continue;
        if (!sleepHoldPinUsable(pin)) continue;
        gpio_hold_dis((gpio_num_t)pin);
        od_hal_gpio_config_output(pin, high);
        gpio_hold_en((gpio_num_t)pin);
        any = true;
    }
#if !defined(CONFIG_IDF_TARGET_ESP32C6)
    if (any) gpio_deep_sleep_hold_en();
#else
    (void)any;
#endif
    od_sd_esp_hold_for_sleep();
}

struct SleepHoldPins {
    uint64_t listed;
    uint64_t high;
    uint64_t sd_owned;
};

static SleepHoldPins sleepHoldPins(const SystemConfig &system, uint8_t sd_entries = 0) {
    SleepHoldPins pins = {};
    for (uint8_t i = 0; i < OD_SLEEP_HOLD_MAX; ++i) {
        uint8_t pin;
        bool high;
        if (!od_sleep_hold_entry(&system, i, &pin, &high) ||
            !sleepHoldPinUsable(pin)) continue;
        const uint64_t bit = UINT64_C(1) << pin;
        pins.listed |= bit;
        // As at boot, the last entry sets the level.
        pins.high = high ? pins.high | bit : pins.high & ~bit;
        if (sd_entries & (1u << i)) pins.sd_owned |= bit;
    }
    return pins;
}

// Leave removed pins alone so a driver reusing the pin keeps its output direction.
void sleepHoldReload(const SystemConfig &previous, uint8_t previous_sd_entries) {
    const auto before = sleepHoldPins(previous, previous_sd_entries);
    const auto after = sleepHoldPins(globalConfig.system_config);
    // An SD pin handed back to the hold list needs driving even if its entry is unchanged.
    const uint64_t changed = after.listed & (~before.listed | (before.high ^ after.high) | before.sd_owned);
    for (uint8_t pin = 0; pin < GPIO_NUM_MAX; ++pin) {
        const uint64_t bit = UINT64_C(1) << pin;
        if (!(changed & bit) || od_sd_esp_owns_idle_pin(pin)) continue;
        od_hal_gpio_config_output(pin, (after.high & bit) != 0);
    }
}
