#pragma once

#include "esp_err.h"

typedef int ledc_timer_t;
typedef int ledc_timer_bit_t;
typedef int ledc_channel_t;
enum { LEDC_TIMER_MAX = 4, LEDC_CHANNEL_MAX = 8, LEDC_LOW_SPEED_MODE = 0, LEDC_AUTO_CLK = 0 };

typedef struct {
    int speed_mode, duty_resolution, timer_num;
    uint32_t freq_hz;
    int clk_cfg;
} ledc_timer_config_t;

typedef struct {
    int gpio_num, speed_mode, channel, timer_sel;
    uint32_t duty;
    int hpoint;
} ledc_channel_config_t;

esp_err_t ledc_timer_config(const ledc_timer_config_t *);
esp_err_t ledc_channel_config(const ledc_channel_config_t *);
esp_err_t ledc_set_duty(int, ledc_channel_t, uint32_t);
esp_err_t ledc_update_duty(int, ledc_channel_t);
esp_err_t ledc_stop(int, ledc_channel_t, uint32_t);
