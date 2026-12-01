#pragma once

#include "driver/gpio.h"
#include "soc/soc_caps.h"

typedef enum {
    ESP_SLEEP_WAKEUP_UNDEFINED,
    ESP_SLEEP_WAKEUP_EXT0 = 2,
    ESP_SLEEP_WAKEUP_EXT1,
    ESP_SLEEP_WAKEUP_TIMER = 4,
    ESP_SLEEP_WAKEUP_TOUCHPAD,
    ESP_SLEEP_WAKEUP_GPIO,
} esp_sleep_wakeup_cause_t;

enum { ESP_GPIO_WAKEUP_GPIO_LOW, ESP_GPIO_WAKEUP_GPIO_HIGH };
bool esp_sleep_is_valid_wakeup_gpio(gpio_num_t pin);
esp_err_t esp_deep_sleep_enable_gpio_wakeup(uint64_t mask, int level);
void esp_sleep_config_gpio_isolate(void);
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t time_us);
void esp_deep_sleep_start(void) __attribute__((noreturn));
uint64_t esp_sleep_get_gpio_wakeup_status(void);
esp_sleep_wakeup_cause_t esp_sleep_get_wakeup_cause(void);
