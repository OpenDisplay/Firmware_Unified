#ifndef FAKE_DRIVER_GPIO_H
#define FAKE_DRIVER_GPIO_H
#include <stdlib.h>
#include "esp_attr.h"
#include "fake_esp32.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef int gpio_num_t;
#define GPIO_NUM_MAX 49
#define GPIO_IS_VALID_GPIO(pin) ((pin) >= 0 && (pin) < GPIO_NUM_MAX && ((pin) < 22 || (pin) > 25))
extern int fake_esp32_input_only_pin;
static inline bool GPIO_IS_VALID_OUTPUT_GPIO(gpio_num_t pin)
{
    /* ESP-IDF shifts by the pin number. Require callers to bound it first. */
    if (pin >= GPIO_NUM_MAX) abort();
    return GPIO_IS_VALID_GPIO(pin) && pin != fake_esp32_input_only_pin;
}
typedef enum { GPIO_MODE_INPUT = 1, GPIO_MODE_OUTPUT = 2 } gpio_mode_t;
gpio_mode_t fake_esp32_pin_mode(int pin);
typedef enum {
    GPIO_PULLUP_ONLY, GPIO_PULLDOWN_ONLY, GPIO_PULLUP_PULLDOWN, GPIO_FLOATING
} gpio_pull_mode_t;
extern int fake_esp32_floating_pin;
esp_err_t gpio_reset_pin(gpio_num_t pin);
esp_err_t gpio_set_direction(gpio_num_t pin, gpio_mode_t mode);
esp_err_t gpio_set_pull_mode(gpio_num_t pin, gpio_pull_mode_t mode);
esp_err_t gpio_set_level(gpio_num_t pin, uint32_t level);
int gpio_get_level(gpio_num_t pin);
esp_err_t gpio_hold_dis(gpio_num_t pin);
esp_err_t gpio_hold_en(gpio_num_t pin);
void gpio_deep_sleep_hold_en(void);
#ifdef __cplusplus
}
#endif
#endif
