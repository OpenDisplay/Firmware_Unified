#ifndef OD_ESP_GPIO_RANGE_H
#define OD_ESP_GPIO_RANGE_H

#include "driver/gpio.h"

/* Bound the number before IDF GPIO masks, register shifts or table lookups. */
static inline bool od_esp_gpio_in_range(int pin)
{
    return pin >= 0 && pin < GPIO_NUM_MAX;
}

#endif
