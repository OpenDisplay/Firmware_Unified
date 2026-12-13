#include <assert.h>
#include <errno.h>

#include <hal/nrf_gpio.h>
#include <hal/nrf_qspi.h>
#include <zephyr/kernel.h>

#include "od_cmd_flash.h"
#include "od_flash_nor.h"
#include "od_gpio.h"
#include "od_hal_spi.h"
#include "od_hal_time.h"
#include "od_imgstore.h"
#include "od_raw_nor_nrf52840.h"

NRF_GPIO_Type fake_nrf_p0, fake_nrf_p1;
NRF_QSPI_Type fake_nrf_qspi;
static const uint8_t loop_thread, other_thread;
static k_tid_t current_thread = &loop_thread;
static bool in_isr;
static od_imgstore_info_t image_store;

int k_mutex_lock(struct k_mutex *mutex, int timeout)
{
    assert(!in_isr && timeout == K_NO_WAIT);
    if (mutex->owner != NULL && mutex->owner != current_thread) {
        return -EBUSY;
    }
    mutex->owner = current_thread;
    ++mutex->count;
    return 0;
}

int k_mutex_unlock(struct k_mutex *mutex)
{
    assert(!in_isr && mutex->owner == current_thread && mutex->count != 0u);
    if (--mutex->count == 0u) {
        mutex->owner = NULL;
    }
    return 0;
}

k_tid_t k_current_get(void)
{
    return current_thread;
}

bool k_is_in_isr(void)
{
    return in_isr;
}

bool od_pin_decode(uint8_t cfg, uint8_t *port, uint8_t *pin)
{
    *port = cfg >> 5;
    *pin = cfg & 31u;
    return *port < 2u;
}

void od_gpio_configure_output(uint8_t cfg, bool high)
{
    od_gpio_write(cfg, high);
}

void od_gpio_configure_input(uint8_t cfg, bool pull_up, bool pull_down)
{
    (void)cfg;
    (void)pull_up;
    (void)pull_down;
}

void od_gpio_write(uint8_t cfg, bool high)
{
    assert(cfg < 32u);
    if (high) {
        fake_nrf_p0.pins |= 1u << cfg;
    } else {
        fake_nrf_p0.pins &= ~(1u << cfg);
    }
}

void od_hal_delay_us(uint32_t us)
{
    (void)us;
}

const od_imgstore_info_t *od_imgstore_status(void)
{
    return &image_store;
}

int main(void)
{
    const od_hal_spi_pins_t pins = { .mosi = 20, .miso = 24, .sck = 21, .cs = 25 };
    const uint8_t read_cmd = 0x9F;
    od_flash_nor_device_t dev = {0};

    assert(od_nrf52840_nor_claim() == NULL);
    od_nrf52840_nor_bind_loop_thread();
    current_thread = &other_thread;
    assert(od_nrf52840_nor_claim() == NULL);
    current_thread = &loop_thread;
    in_isr = true;
    assert(od_nrf52840_nor_claim() == NULL);
    in_isr = false;

    fake_nrf_qspi.ENABLE = 1u;
    assert(od_nrf52840_nor_claim() == NULL);
    fake_nrf_qspi.ENABLE = 0u;
    image_store.mounted = true;
    assert(od_nrf52840_nor_claim() == NULL);
    image_store.mounted = false;

    assert(od_hal_spi_open(&pins) == OD_HAL_SPI_OK);
    assert(od_nrf52840_nor_claim() == NULL);
    od_hal_spi_close();
    od_flash_store_wake();
    od_hal_spi_close();
    assert(od_nrf52840_nor_claim() == NULL);
    od_flash_store_sleep();

    const od_hal_spi_pins_t *module_pins = od_nrf52840_nor_claim();
    assert(module_pins != NULL);
    assert(module_pins->mosi == pins.mosi && module_pins->miso == pins.miso &&
           module_pins->sck == pins.sck && module_pins->cs == pins.cs);
    assert(od_nrf52840_nor_claim() == NULL && od_nrf52840_nor_bus_owned());
    assert(od_hal_spi_open(module_pins) == OD_HAL_SPI_OK);
    assert(od_hal_spi_begin() == OD_HAL_SPI_OK);

    current_thread = &other_thread;
    od_nrf52840_nor_bus_release();
    assert(!od_nrf52840_nor_bus_owned());
    assert(od_hal_spi_open(&pins) == OD_HAL_SPI_EIO);
    assert(od_hal_spi_xfer(&read_cmd, 1u, NULL, 0u) == OD_HAL_SPI_EIO);
    assert(od_hal_spi_begin() == OD_HAL_SPI_EIO);
    assert(od_hal_spi_cont(&read_cmd, 1u) == OD_HAL_SPI_EIO);
    assert(od_hal_spi_end() == OD_HAL_SPI_EIO);
    od_hal_spi_close();
    assert(!od_flash_nor_device_init(&dev, &pins) && !dev.info.present);
    assert((fake_nrf_p0.pins & (1u << pins.cs)) == 0u);

    current_thread = &loop_thread;
    assert(od_hal_spi_cont(&read_cmd, 1u) == OD_HAL_SPI_OK);
    assert(od_hal_spi_end() == OD_HAL_SPI_OK);
    assert(od_hal_spi_xfer(&read_cmd, 1u, NULL, 0u) == OD_HAL_SPI_OK);
    od_hal_spi_close();
    assert(od_nrf52840_nor_bus_owned());
    od_nrf52840_nor_bus_release();
    assert(!od_nrf52840_nor_bus_owned());
    current_thread = &other_thread;
    assert(od_hal_spi_open(&pins) == OD_HAL_SPI_OK);
    od_hal_spi_close();
}
