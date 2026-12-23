#ifndef OD_ESP_GPIO_RANGE_H
#define OD_ESP_GPIO_RANGE_H

#include "driver/gpio.h"
#include "sdkconfig.h"
#include "soc/spi_pins.h"

/* The lines to the flash and the PSRAM. Program and data come in over them: a GPIO setup on one of
 * them stops the chip, and does so again at every boot, before BLE is up.
 *
 * HD and WP are idle with the flash in DIO mode, as in all builds. ESP32 and ESP32-C3 boards can
 * use them as GPIOs (the Xteink X4 has its power latch on WP), so there they count only if the
 * PSRAM needs them. */
static inline bool od_esp_gpio_is_memory(int pin)
{
    switch (pin) {
        case MSPI_IOMUX_PIN_NUM_CLK:
        case MSPI_IOMUX_PIN_NUM_CS0:
        case MSPI_IOMUX_PIN_NUM_MISO:
        case MSPI_IOMUX_PIN_NUM_MOSI:
#if CONFIG_SPIRAM || !(CONFIG_IDF_TARGET_ESP32 || CONFIG_IDF_TARGET_ESP32C3)
        case MSPI_IOMUX_PIN_NUM_HD:
        case MSPI_IOMUX_PIN_NUM_WP:
#endif
#if CONFIG_SPIRAM && CONFIG_IDF_TARGET_ESP32
        case CONFIG_D0WD_PSRAM_CS_IO:
        case CONFIG_D0WD_PSRAM_CLK_IO:
#elif CONFIG_SPIRAM
        case MSPI_IOMUX_PIN_NUM_CS1:
#endif
#if CONFIG_SPIRAM_MODE_OCT
        case MSPI_IOMUX_PIN_NUM_D4:
        case MSPI_IOMUX_PIN_NUM_D5:
        case MSPI_IOMUX_PIN_NUM_D6:
        case MSPI_IOMUX_PIN_NUM_D7:
        case MSPI_IOMUX_PIN_NUM_DQS:
#endif
            return true;
        default:
            return false;
    }
}

/* Bound the number before IDF GPIO masks, register shifts or table lookups, and keep the drivers
 * off the memory lines. */
static inline bool od_esp_gpio_in_range(int pin)
{
    return pin >= 0 && pin < GPIO_NUM_MAX && !od_esp_gpio_is_memory(pin);
}

#endif
