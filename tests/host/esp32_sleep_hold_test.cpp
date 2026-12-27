#include "driver/gpio.h"
#include "od_config.h"
#include "od_hal_gpio.h"

#include <cstdio>

struct od_config globalConfig;
void sleepHoldBoot();
void sleepHoldForSleep();

static int sd_owned_pin = -1;
static unsigned sd_hold_calls;
static unsigned gpio_calls_at_sd_hold;
static bool generic_pins_held_at_sd_hold;

bool od_sd_esp_owns_idle_pin(uint8_t pin)
{
    return pin == sd_owned_pin;
}

void od_sd_esp_hold_for_sleep()
{
    ++sd_hold_calls;
    gpio_calls_at_sd_hold = fake_esp32_gpio_calls;
    generic_pins_held_at_sd_hold = fake_esp32_pin_held(16) && fake_esp32_pin_held(39);
}

void od_hal_gpio_config_output(uint8_t pin, bool high)
{
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, high);
}

static bool pin_untouched(int pin)
{
    return fake_esp32_pin_mode(pin) == 0 && fake_esp32_pin_level(pin) == -1 &&
           !fake_esp32_hold_released(pin) && !fake_esp32_pin_held(pin);
}

int main()
{
    fake_esp32_reset();
    globalConfig.loaded = true;
    globalConfig.system_config.sleep_hold_pins[0] = 16;
    globalConfig.system_config.sleep_hold_pins[2] = 39;
    globalConfig.system_config.sleep_hold_pins[3] = 22;
    globalConfig.system_config.sleep_hold_high = 1u << 2;

    sleepHoldBoot();

    const int low = fake_esp32_output_level_at_release(16);
    const int high = fake_esp32_output_level_at_release(39);
    if (low != 0 || high != 1) {
        std::fprintf(stderr, "at hold release: GPIO16=%d (expected 0), GPIO39=%d (expected 1)\n",
                     low, high);
        return 1;
    }
    if (!pin_untouched(22)) {
        std::fprintf(stderr, "invalid output GPIO22 was configured or released\n");
        return 1;
    }

    fake_esp32_reset();
    sd_owned_pin = 39;
    sleepHoldBoot();
    if (!pin_untouched(sd_owned_pin)) {
        std::fprintf(stderr, "SD-owned GPIO%d was configured or released\n", sd_owned_pin);
        return 1;
    }
    sd_owned_pin = -1;

    fake_esp32_reset();
    globalConfig.loaded = false;
    sleepHoldBoot();

    const int listed_pins[] = {16, 39, 22};
    for (int pin : listed_pins) {
        if (!pin_untouched(pin)) {
            std::fprintf(stderr, "unloaded config: GPIO%d was configured or released\n", pin);
            return 1;
        }
    }

    sleepHoldForSleep();
    if (sd_hold_calls != 1 || fake_esp32_gpio_calls != 0) {
        std::fprintf(stderr, "unloaded config: expected one SD hold step and no generic holds\n");
        return 1;
    }

    globalConfig.loaded = true;
    sleepHoldForSleep();
    if (sd_hold_calls != 2 || !generic_pins_held_at_sd_hold ||
        gpio_calls_at_sd_hold != fake_esp32_gpio_calls) {
        std::fprintf(stderr, "expected one SD hold step after all generic holds\n");
        return 1;
    }

    fake_esp32_reset();
    sd_owned_pin = 39;
    sleepHoldForSleep();
    if (!pin_untouched(sd_owned_pin)) {
        std::fprintf(stderr, "SD-owned GPIO%d was touched by the generic sleep holds\n", sd_owned_pin);
        return 1;
    }
    if (sd_hold_calls != 3) {
        std::fprintf(stderr, "SD-owned hold list entry: expected one SD hold step\n");
        return 1;
    }

    fake_esp32_reset();
    globalConfig.system_config = {};
    sleepHoldForSleep();
    if (sd_hold_calls != 4 || fake_esp32_gpio_calls != 0) {
        std::fprintf(stderr, "empty hold list: expected one SD hold step and no generic holds\n");
        return 1;
    }

    globalConfig.system_config.sleep_hold_pins[0] = GPIO_NUM_MAX;
    globalConfig.system_config.sleep_hold_pins[1] = 64;
    globalConfig.system_config.sleep_hold_pins[2] = 254;
    globalConfig.system_config.sleep_hold_pins[3] = 30;  // flash clock
    sleepHoldBoot();
    sleepHoldForSleep();
    if (sd_hold_calls != 5 || fake_esp32_gpio_calls != 0) {
        std::fprintf(stderr, "unusable hold list: expected one SD hold step and no generic holds\n");
        return 1;
    }
    return 0;
}
