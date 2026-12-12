#include "driver/gpio.h"
#include "od_config.h"
#include "od_hal_gpio.h"

#include <cstdio>

struct od_config globalConfig;
void sleepHoldBoot();

void od_hal_gpio_config_output(uint8_t pin, bool high)
{
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, high);
}

static bool pin_untouched(int pin)
{
    return fake_esp32_pin_level(pin) == -1 && !fake_esp32_hold_released(pin);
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
    globalConfig.loaded = false;
    sleepHoldBoot();

    const int listed_pins[] = {16, 39, 22};
    for (int pin : listed_pins) {
        if (!pin_untouched(pin)) {
            std::fprintf(stderr, "unloaded config: GPIO%d was configured or released\n", pin);
            return 1;
        }
    }
    return 0;
}
