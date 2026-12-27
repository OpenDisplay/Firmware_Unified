/* nRF52840 flash. SPIM1 shares its block with the unused TWIM1. The panel owns SPIM2.
 * GPIO CS spans both DMA directions and every chunk of a page program. Release the pins
 * between transactions so the carrier session can issue its own GPIO commands.
 */
#include "od_hal_spi.h"

#include "od_board.h"
#ifdef CONFIG_OD_CARRIER_NOR
#include "od_carrier_nor.h"
#endif
#include "od_gpio.h"
#include "od_rail.h"

#include <string.h>
#ifdef OD_FLASH_SPI_HOST_TEST
#include "od_flash_spi_test.h"
#else
#include <hal/nrf_gpio.h>
#include <hal/nrf_spim.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>

BUILD_ASSERT(!DT_NODE_HAS_STATUS(DT_NODELABEL(spi1), okay) &&
             !DT_NODE_HAS_STATUS(DT_NODELABEL(i2c1), okay),
             "flash needs exclusive use of SPIM1");
#endif

/* Keep DMA off caller memory even if a timeout outlives the transaction. */
static uint8_t s_bounce[256];
static bool s_spim;
static bool s_faulted;
static od_hal_spi_pins_t s_pins;
static bool s_open;
static bool s_in_txn;

typedef struct {
    NRF_GPIO_Type *port;
    uint32_t mask;
} fast_pin_t;

static fast_pin_t s_mosi;
static fast_pin_t s_miso;
static fast_pin_t s_sck;

static bool fast_pin(uint8_t cfg, fast_pin_t *out)
{
    uint8_t port;
    uint8_t pin;

    if (!od_pin_decode(cfg, &port, &pin)) {
        return false;
    }
    out->port = port == 0u ? NRF_P0 : NRF_P1;
    out->mask = 1uL << pin;
    return true;
}

/* The GPIO fallback needs pacing even when status and JEDEC reads succeed. */
static inline void settle(void)
{
    for (volatile uint32_t i = 0u; i < 8u; i++) {
    }
}

/* Mode 0, MSB first. */
static uint8_t shift(uint8_t out)
{
    uint8_t in = 0u;

    for (int bit = 7; bit >= 0; bit--) {
        if (((out >> bit) & 1u) != 0u) {
            nrf_gpio_port_out_set(s_mosi.port, s_mosi.mask);
        } else {
            nrf_gpio_port_out_clear(s_mosi.port, s_mosi.mask);
        }
        settle();
        nrf_gpio_port_out_set(s_sck.port, s_sck.mask);
        settle();
        in = (uint8_t)((in << 1) | ((nrf_gpio_port_in_read(s_miso.port) & s_miso.mask) != 0u));
        nrf_gpio_port_out_clear(s_sck.port, s_sck.mask);
        settle();
    }
    return in;
}

/* Even the longest chunk takes only 256 us at 8 MHz. Leave room for BLE interrupts. */
static bool wait_event(nrf_spim_event_t event)
{
    const uint32_t start = k_uptime_get_32();

    while (!nrf_spim_event_check(NRF_SPIM1, event)) {
        if (k_uptime_get_32() - start >= 5u) {
            return nrf_spim_event_check(NRF_SPIM1, event);
        }
    }
    return true;
}

bool od_board_flash_bus_faulted(void)
{
    return s_faulted;
}

static void disconnect_pins(void)
{
    nrf_spim_pins_set(NRF_SPIM1, NRF_SPIM_PIN_NOT_CONNECTED, NRF_SPIM_PIN_NOT_CONNECTED,
                      NRF_SPIM_PIN_NOT_CONNECTED);
    __DMB();
}

/* STOPPED is required before writing ENABLE. If STOP itself stalls, reset the
 * exclusive SPIM1 block through POWER (nRF52840 anomaly 89 reset sequence). */
static void reset_spim(void)
{
#ifdef OD_FLASH_SPI_HOST_TEST
    od_test_spim_reset();
#else
    volatile uint32_t *power = (volatile uint32_t *)((uintptr_t)NRF_SPIM1 + 0xFFCu);

    *power = 0u;
    (void)*power;
    *power = 1u;
    __DSB();
#endif
    if (!nrf_spim_enable_check(NRF_SPIM1)) {
        disconnect_pins();
        return;
    }

    /* Never reuse DMA or drive GPIO against a peripheral that still owns the pads. */
    s_faulted = true;
    s_open = false;
    s_in_txn = false;
#ifdef CONFIG_OD_CARRIER_NOR
    if (s_pins.cs == 33u) {
        od_carrier_nor_bus_fault();
    }
#endif
}

static bool dma(const uint8_t *tx, uint8_t *rx, uint32_t len)
{
    while (len != 0u) {
        const uint32_t n = len < sizeof s_bounce ? len : sizeof s_bounce;

        if (tx != NULL) {
            memcpy(s_bounce, tx, n);
        }
        nrf_spim_tx_buffer_set(NRF_SPIM1, s_bounce, tx != NULL ? n : 0u);
        nrf_spim_rx_buffer_set(NRF_SPIM1, s_bounce, rx != NULL ? n : 0u);
        nrf_spim_event_clear(NRF_SPIM1, NRF_SPIM_EVENT_END);
        __DMB();
        nrf_spim_task_trigger(NRF_SPIM1, NRF_SPIM_TASK_START);
        if (!wait_event(NRF_SPIM_EVENT_END)) {
            nrf_spim_event_clear(NRF_SPIM1, NRF_SPIM_EVENT_STOPPED);
            nrf_spim_task_trigger(NRF_SPIM1, NRF_SPIM_TASK_STOP);
            if (!wait_event(NRF_SPIM_EVENT_STOPPED)) {
                od_gpio_write(s_pins.cs, true);
                reset_spim();
                s_spim = false;
            }
            return false;
        }
        __DMB();
        if (tx != NULL) {
            if (nrf_spim_tx_amount_get(NRF_SPIM1) != n) {
                return false;
            }
            tx += n;
        } else {
            if (nrf_spim_rx_amount_get(NRF_SPIM1) != n) {
                return false;
            }
            memcpy(rx, s_bounce, n);
            rx += n;
        }
        len -= n;
    }
    return true;
}

int od_hal_spi_open(const od_hal_spi_pins_t *pins)
{
    fast_pin_t mosi, miso, sck, cs;

    if (pins == NULL || !fast_pin(pins->mosi, &mosi) || !fast_pin(pins->miso, &miso) ||
        !fast_pin(pins->sck, &sck) || !fast_pin(pins->cs, &cs)) {
        return OD_HAL_SPI_ENODEV;
    }
    /* The nRF52840 codec uses absolute GPIO numbers, as does SPIM PSEL. */
    const bool module = pins->cs == 25u && pins->sck == 21u && pins->mosi == 20u && pins->miso == 24u;
    const bool carrier = pins->cs == 33u && pins->sck == 35u && pins->mosi == 39u && pins->miso == 37u;
    if (s_faulted || (carrier && !od_rail_storage_io_allowed())) {
        return OD_HAL_SPI_EIO;
    }
    od_hal_spi_close();
    /* Anomaly 58 can clock an extra byte on a one-byte status read. Check silicon
     * directly because nrfx disables its driver workaround in this build. */
    s_spim = !nrf52_errata_58() &&
             ((module && !IS_ENABLED(CONFIG_OD_MODULE_NOR_GPIO)) ||
              (carrier && !IS_ENABLED(CONFIG_OD_CARRIER_NOR_GPIO)));
    s_mosi = mosi;
    s_miso = miso;
    s_sck = sck;
    s_pins = *pins;
    od_gpio_configure_output(s_pins.cs, true);
    od_gpio_configure_output(s_pins.sck, false);
    od_gpio_configure_output(s_pins.mosi, false);
    od_gpio_configure_input(s_pins.miso, false, false);
    s_open = true;
    return OD_HAL_SPI_OK;
}

void od_hal_spi_close(void)
{
    if (!s_open) {
        return;
    }
    if (s_in_txn) {
        (void)od_hal_spi_end();
    }
    od_gpio_write(s_pins.cs, true);
    od_gpio_write(s_pins.sck, false);
    od_gpio_write(s_pins.mosi, false);
    od_gpio_configure_output(s_pins.miso, false);
    s_open = false;
}

int od_hal_spi_begin(void)
{
    if (!s_open || s_in_txn) {
        return OD_HAL_SPI_EIO;
    }
    if (s_spim) {
        nrf_spim_pins_set(NRF_SPIM1, s_pins.sck, s_pins.mosi, s_pins.miso);
        nrf_spim_configure(NRF_SPIM1, NRF_SPIM_MODE_0, NRF_SPIM_BIT_ORDER_MSB_FIRST);
        nrf_spim_frequency_set(NRF_SPIM1, NRF_SPIM_FREQ_8M);
        nrf_spim_orc_set(NRF_SPIM1, 0u);
        nrf_spim_enable(NRF_SPIM1);
    }
    od_gpio_write(s_pins.cs, false);
    s_in_txn = true;
    return OD_HAL_SPI_OK;
}

int od_hal_spi_end(void)
{
    if (!s_in_txn) {
        return OD_HAL_SPI_EIO;
    }
    od_gpio_write(s_pins.cs, true);
    if (s_spim) {
        nrf_spim_disable(NRF_SPIM1);
        disconnect_pins();
    }
    s_in_txn = false;
    return OD_HAL_SPI_OK;
}

/* Status polling retries a failed read. Keep subsequent transactions on paced GPIO
 * until reopen so a stalled controller cannot cost a DMA timeout per poll. */
static int dma_failed(void)
{
    (void)od_hal_spi_end();
    s_spim = false;
    return OD_HAL_SPI_EIO;
}

int od_hal_spi_cont(const uint8_t *tx, uint32_t len)
{
    if (!s_in_txn) {
        return OD_HAL_SPI_EIO;
    }
    if (len != 0u && tx == NULL) {
        (void)od_hal_spi_end();
        return OD_HAL_SPI_EIO;
    }
    if (s_spim) {
        return dma(tx, NULL, len) ? OD_HAL_SPI_OK : dma_failed();
    }
    for (uint32_t i = 0u; i < len; i++) {
        (void)shift(tx[i]);
    }
    return OD_HAL_SPI_OK;
}

int od_hal_spi_xfer(const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
    if ((rx_len != 0u && (rx == NULL || (s_spim && !nrf_dma_accessible_check(NRF_SPIM1, rx)))) ||
        (tx_len != 0u && tx == NULL) || od_hal_spi_begin() != OD_HAL_SPI_OK) {
        return OD_HAL_SPI_EIO;
    }
    if (od_hal_spi_cont(tx, tx_len) != OD_HAL_SPI_OK) {
        return OD_HAL_SPI_EIO;
    }
    if (s_spim) {
        if (!dma(NULL, rx, rx_len)) {
            return dma_failed();
        }
    } else {
        for (uint32_t i = 0u; i < rx_len; i++) {
            rx[i] = shift(0u);
        }
    }
    return od_hal_spi_end();
}
