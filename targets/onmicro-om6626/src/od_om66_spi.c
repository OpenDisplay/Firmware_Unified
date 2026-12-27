/* od_hal_spi on the OM6626: a bit-banged SPI mode 0 master for the image-store flash.
 *
 * Pin bytes are GPIO numbers, as everywhere on this target. The SlideTag's flash sits on GPIO0..3,
 * two of which are the SWD pads, so the bus takes od_om66_flash_pin_usable() rather than the
 * panel's od_om66_pin_usable(): SWD may be borrowed, the BOOT strap and the ISP UART never.
 * Closing parks the bus as the flash's deep power-down wants it: CS high, clock and data low,
 * MISO released with a pull-down. */
#include "od_om66_sdk.h"

#include "od_om66_pins.h"

#include "od_hal_spi.h"

#include <stddef.h>

static od_hal_spi_pins_t s_pins;
static bool s_open;

static volatile uint32_t *pin_reg(uint8_t p)
{
    volatile uint32_t *bank = &OM_GPIO0->MASK_0_7[0] + (uint32_t)(p >> 3) * 0x100u;

    return &bank[1u << (p & 7u)];
}

static inline void pin_set(uint8_t p, bool high)
{
    *pin_reg(p) = high ? 0xFFFFFFFFu : 0u;
}

static inline bool pin_get(uint8_t p)
{
    return (OM_GPIO0->DATA & (1u << p)) != 0u;
}

static void pin_mode(uint8_t p, pmu_pin_mode_t mode)
{
    const pin_config_t cfg[] = {
        { p, { PINMUX_GPIO_MODE_CFG }, mode, PMU_PIN_DRIVER_CURRENT_NORMAL },
    };

    drv_pin_init(cfg, 1u);
}

static void pin_out(uint8_t p, bool high)
{
    pin_mode(p, PMU_PIN_MODE_PP);
    pin_set(p, high);
    OM_GPIO0->OUTENSET = 1u << p;
}

static void pin_in(uint8_t p, pmu_pin_mode_t pull)
{
    OM_GPIO0->OUTENCLR = 1u << p;
    pin_mode(p, pull);
}

static void shift_out(const uint8_t *tx, uint32_t n)
{
    while (n-- > 0u) {
        uint8_t b = *tx++;

        for (unsigned i = 0u; i < 8u; ++i, b = (uint8_t)(b << 1)) {
            pin_set(s_pins.mosi, (b & 0x80u) != 0u);
            pin_set(s_pins.sck, true);
            pin_set(s_pins.sck, false);
        }
    }
    pin_set(s_pins.mosi, false);
}

static void shift_in(uint8_t *rx, uint32_t n)
{
    while (n-- > 0u) {
        uint8_t b = 0u;

        for (unsigned i = 0u; i < 8u; ++i) {
            pin_set(s_pins.sck, true);
            b = (uint8_t)((b << 1) | (pin_get(s_pins.miso) ? 1u : 0u));
            pin_set(s_pins.sck, false);
        }
        *rx++ = b;
    }
}

int od_hal_spi_open(const od_hal_spi_pins_t *pins)
{
    if (pins == NULL || !od_om66_flash_pin_usable(pins->mosi) ||
        !od_om66_flash_pin_usable(pins->miso) || !od_om66_flash_pin_usable(pins->sck) ||
        !od_om66_flash_pin_usable(pins->cs) || pins->mosi == pins->miso ||
        pins->sck == pins->cs) {
        return OD_HAL_SPI_ENODEV;
    }
    s_pins = *pins;
    pin_out(s_pins.cs, true);
    pin_out(s_pins.sck, false);
    pin_out(s_pins.mosi, false);
    pin_in(s_pins.miso, PMU_PIN_MODE_FLOAT);
    s_open = true;
    return OD_HAL_SPI_OK;
}

void od_hal_spi_close(void)
{
    if (!s_open) {
        return;
    }
    pin_set(s_pins.cs, true);
    pin_set(s_pins.sck, false);
    pin_set(s_pins.mosi, false);
    pin_in(s_pins.miso, PMU_PIN_MODE_PD);
    s_open = false;
}

int od_hal_spi_begin(void)
{
    if (!s_open) {
        return OD_HAL_SPI_EIO;
    }
    pin_set(s_pins.cs, false);
    return OD_HAL_SPI_OK;
}

int od_hal_spi_cont(const uint8_t *tx, uint32_t len)
{
    if (!s_open || (tx == NULL && len != 0u)) {
        return OD_HAL_SPI_EIO;
    }
    shift_out(tx, len);
    return OD_HAL_SPI_OK;
}

int od_hal_spi_end(void)
{
    if (!s_open) {
        return OD_HAL_SPI_EIO;
    }
    pin_set(s_pins.cs, true);
    return OD_HAL_SPI_OK;
}

int od_hal_spi_xfer(const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
    if (!s_open || (tx == NULL && tx_len != 0u) || (rx == NULL && rx_len != 0u)) {
        return OD_HAL_SPI_EIO;
    }
    pin_set(s_pins.cs, false);
    shift_out(tx, tx_len);
    shift_in(rx, rx_len);
    pin_set(s_pins.cs, true);
    return OD_HAL_SPI_OK;
}
