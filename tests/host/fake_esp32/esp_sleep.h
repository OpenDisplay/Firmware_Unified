#pragma once

#include "driver/gpio.h"
#include "soc/soc_caps.h"

typedef enum {
    ESP_SLEEP_WAKEUP_UNDEFINED,
    ESP_SLEEP_WAKEUP_EXT0 = 2,
    ESP_SLEEP_WAKEUP_EXT1,
    ESP_SLEEP_WAKEUP_TIMER,
    ESP_SLEEP_WAKEUP_TOUCHPAD,
    ESP_SLEEP_WAKEUP_GPIO,
} esp_sleep_wakeup_cause_t;

enum { ESP_GPIO_WAKEUP_GPIO_LOW, ESP_GPIO_WAKEUP_GPIO_HIGH };
typedef enum { ESP_EXT1_WAKEUP_ANY_LOW, ESP_EXT1_WAKEUP_ANY_HIGH } esp_sleep_ext1_wakeup_mode_t;
bool esp_sleep_is_valid_wakeup_gpio(gpio_num_t pin);
esp_err_t esp_deep_sleep_enable_gpio_wakeup(uint64_t mask, int level);
esp_err_t esp_sleep_enable_ext0_wakeup(gpio_num_t pin, int level);
esp_err_t esp_sleep_enable_ext1_wakeup(uint64_t mask, esp_sleep_ext1_wakeup_mode_t mode);
uint64_t esp_sleep_get_ext1_wakeup_status(void);
void esp_sleep_config_gpio_isolate(void);
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t time_us);
void esp_deep_sleep_start(void) __attribute__((noreturn));
uint64_t esp_sleep_get_gpio_wakeup_status(void);
esp_sleep_wakeup_cause_t esp_sleep_get_wakeup_cause(void);

typedef enum { ESP_PD_DOMAIN_RTC_PERIPH } esp_sleep_pd_domain_t;
typedef enum { ESP_PD_OPTION_AUTO } esp_sleep_pd_option_t;
static inline esp_err_t esp_sleep_enable_gpio_wakeup(void) { return ESP_OK; }
static inline esp_err_t esp_sleep_disable_wakeup_source(esp_sleep_wakeup_cause_t source) { (void)source; return ESP_OK; }
static inline esp_err_t esp_sleep_pd_config(esp_sleep_pd_domain_t domain, esp_sleep_pd_option_t option)
{
    (void)domain; (void)option;
    return ESP_OK;
}
