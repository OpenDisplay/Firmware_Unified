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
static inline bool GPIO_IS_VALID_GPIO(gpio_num_t pin)
{
    if (pin >= GPIO_NUM_MAX) abort();
    return pin >= 0 && (pin < 22 || pin > 25);
}
extern int fake_esp32_input_only_pin;
static inline bool GPIO_IS_VALID_OUTPUT_GPIO(gpio_num_t pin)
{
    /* ESP-IDF shifts by the pin number. Require callers to bound it first. */
    if (pin >= GPIO_NUM_MAX) abort();
    return GPIO_IS_VALID_GPIO(pin) && pin != fake_esp32_input_only_pin;
}
typedef enum { GPIO_MODE_INPUT = 1, GPIO_MODE_OUTPUT = 2 } gpio_mode_t;
enum { GPIO_PULLUP_DISABLE, GPIO_PULLUP_ENABLE };
enum { GPIO_PULLDOWN_DISABLE, GPIO_PULLDOWN_ENABLE };
typedef enum {
    GPIO_INTR_DISABLE, GPIO_INTR_POSEDGE, GPIO_INTR_NEGEDGE, GPIO_INTR_ANYEDGE,
    GPIO_INTR_LOW_LEVEL, GPIO_INTR_HIGH_LEVEL
} gpio_int_type_t;
typedef struct {
    uint64_t pin_bit_mask;
    gpio_mode_t mode;
    int pull_up_en;
    int pull_down_en;
    gpio_int_type_t intr_type;
} gpio_config_t;
typedef void (*gpio_isr_t)(void *);
esp_err_t gpio_config(const gpio_config_t *);
esp_err_t gpio_install_isr_service(int flags);
esp_err_t gpio_set_intr_type(gpio_num_t pin, gpio_int_type_t type);
esp_err_t gpio_isr_handler_remove(gpio_num_t pin);
esp_err_t gpio_isr_handler_add(gpio_num_t pin, gpio_isr_t handler, void *arg);
esp_err_t gpio_intr_enable(gpio_num_t pin);
esp_err_t gpio_intr_disable(gpio_num_t pin);
esp_err_t gpio_wakeup_enable(gpio_num_t pin, gpio_int_type_t type);
esp_err_t gpio_wakeup_disable(gpio_num_t pin);
esp_err_t gpio_sleep_sel_dis(gpio_num_t pin);
gpio_mode_t fake_esp32_pin_mode(int pin);
typedef enum {
    GPIO_PULLUP_ONLY, GPIO_PULLDOWN_ONLY, GPIO_PULLUP_PULLDOWN, GPIO_FLOATING
} gpio_pull_mode_t;
gpio_pull_mode_t fake_esp32_pin_pull(int pin);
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
