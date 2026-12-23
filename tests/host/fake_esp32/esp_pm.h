#pragma once

#include <stdbool.h>

#include "esp_err.h"

typedef struct {
    int max_freq_mhz;
    int min_freq_mhz;
    bool light_sleep_enable;
} esp_pm_config_t;
typedef enum { ESP_PM_NO_LIGHT_SLEEP } esp_pm_lock_type_t;
typedef struct esp_pm_lock *esp_pm_lock_handle_t;

static inline esp_err_t esp_pm_configure(const void *config) { (void)config; return ESP_OK; }
static inline esp_err_t esp_pm_lock_create(esp_pm_lock_type_t type, int arg, const char *name,
                                           esp_pm_lock_handle_t *out)
{
    (void)type; (void)arg; (void)name;
    *out = (esp_pm_lock_handle_t)out;
    return ESP_OK;
}
static inline esp_err_t esp_pm_lock_acquire(esp_pm_lock_handle_t lock) { (void)lock; return ESP_OK; }
static inline esp_err_t esp_pm_lock_release(esp_pm_lock_handle_t lock) { (void)lock; return ESP_OK; }
