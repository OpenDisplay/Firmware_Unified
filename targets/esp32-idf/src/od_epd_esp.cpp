/* See od_epd_esp.h. */
#include "buzzer_control.h"
#include "od_claim_mode.h"
#include "od_epd.h"
#include "od_epd_esp.h"

#if OD_EPD_WITH_CANDIDATE_ESC
#include "od_drive_app.h"
#endif

#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#include "od_hal_gpio.h"
#include "od_esp_gpio_range.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "opendisplay_structs.h"

#define PIN_UNUSED 0xFFu
/* The rate every SPI panel on this target has been driven at. */
#define PANEL_SPI_HZ 8000000
#define PANEL_READ_HZ 1000000
/* One constant for the bus's max_transfer_sz and the chunk size below. */
#define PANEL_MAX_XFER 4096

/* SPI2 is the general-purpose host on every variant this target builds (SPI1 is flash). */
#define PANEL_SPI_HOST SPI2_HOST

static spi_device_handle_t s_dev;
static spi_device_handle_t s_read_dev;
static bool s_bus_up;
static bool s_fault;
enum class RawRequest { inactive, active, faulted };
static RawRequest s_raw_request;

static uint8_t s_dc = PIN_UNUSED;
static uint8_t s_data = PIN_UNUSED;
static uint8_t s_clk = PIN_UNUSED;
static uint8_t s_cs = PIN_UNUSED;   /* the CS the next cmd/data frames */
static uint8_t s_cs_pins[2] = { PIN_UNUSED, PIN_UNUSED };
static uint8_t s_rst = PIN_UNUSED;
static uint8_t s_busy = PIN_UNUSED;

static void pin_level(uint8_t pin, bool high)
{
    if (pin != PIN_UNUSED) {
        od_hal_gpio_write(pin, high);
    }
}

/* One CS-low window per command: the command byte and every parameter byte after it, up to the
 * next command, CS switch, delay, BUSY poll, reset or pin write -- the 2.x firmware's framing
 * (panels/README.md D2). The dual-controller Spectra 6 (GDEB0709E01) drops parameters that
 * arrive in a new CS window: its DRF then never starts a refresh. */
static uint8_t s_cs_held = PIN_UNUSED;

static void cs_release(void)
{
    if (s_cs_held != PIN_UNUSED) {
        pin_level(s_cs_held, true);
        s_cs_held = PIN_UNUSED;
    }
}

static bool bus_faulted(void)
{
    return s_fault || s_raw_request == RawRequest::faulted;
}

static void latch_xfer_fault(void)
{
    if (s_raw_request == RawRequest::active) {
        s_raw_request = RawRequest::faulted;
    } else {
        s_fault = true;
    }
    cs_release();
}

static void xfer(const uint8_t *d, size_t n)
{
    if (bus_faulted()) {
        return;
    }
    if (!s_bus_up || d == nullptr) {
        latch_xfer_fault();
        return;
    }
    while (n > 0u) {
        const size_t l = n > (size_t)PANEL_MAX_XFER ? (size_t)PANEL_MAX_XFER : n;
        spi_transaction_t t = {};

        t.length = l * 8u;
        if (l <= 4u) {
            t.flags = SPI_TRANS_USE_TXDATA;
            memcpy(t.tx_data, d, l);
        } else {
            t.tx_buffer = d;
        }
        const esp_err_t rc = spi_device_polling_transmit(s_dev, &t);
        if (rc != ESP_OK) {
            latch_xfer_fault();
            od_log_error("panel: SPI transmit failed (%s)", esp_err_to_name(rc));
            return;
        }
        d += l;
        n -= l;
    }
}

static void cs_assert(void)
{
    if (s_cs_held != s_cs) {
        cs_release();
        pin_level(s_cs, false);
        s_cs_held = s_cs;
    }
}

static void bus_cmd(uint8_t c)
{
    if (bus_faulted()) {
        return;
    }
    cs_release();
    pin_level(s_dc, false);
    cs_assert();
    xfer(&c, 1u);
    /* Raw hosts can follow a failed CMD with a separate DATA request. */
    if (!s_fault) {
        pin_level(s_dc, true);
    }
}

static void bus_data(const uint8_t *d, size_t n)
{
    if (bus_faulted() || n == 0u) {
        return;
    }
    cs_assert();
    xfer(d, n);
}

void od_epd_esp_delay_ms(uint32_t ms)
{
    do {
        const uint32_t step = ms > 10u ? 10u : ms;
        od_hal_delay_ms(step);
        ms -= step;
        od_claim_mode_tick_wait();
        buzzerService();
    } while (ms != 0u);
}

static void bus_delay_ms(uint32_t ms)
{
    cs_release();
    if (!s_fault) {
        od_epd_esp_delay_ms(ms);
    }
}

static void bus_reset(uint32_t hold_ms)
{
    cs_release();
    if (s_fault || s_rst == PIN_UNUSED) {
        return;
    }
    od_hal_gpio_write(s_rst, true);
    bus_delay_ms(hold_ms);
    od_hal_gpio_write(s_rst, false);
    bus_delay_ms(hold_ms);
    od_hal_gpio_write(s_rst, true);
    bus_delay_ms(hold_ms);
}

static int bus_busy_read(void)
{
    cs_release();
    return s_fault || s_busy == PIN_UNUSED ? -1 : (od_hal_gpio_read(s_busy) != 0 ? 1 : 0);
}

#if OD_EPD_WITH_PIN_CHECK
static bool output_pin_valid(uint8_t pin)
{
    return od_hal_gpio_pin_valid(pin) && GPIO_IS_VALID_OUTPUT_GPIO(pin);
}

static bool bus_pin_supported(od_epd_cfg_spi_pins_t pins, uint8_t escape, uint8_t pin,
                              uint8_t arg)
{
    if (!od_hal_gpio_pin_valid(pin)) {
        return false;
    }
    if (escape == OD_EPD_ESC_READ_SCRATCH) {
        return pin == pins.data_pin && GPIO_IS_VALID_OUTPUT_GPIO(pin) &&
               output_pin_valid(pins.clk_pin) && output_pin_valid(pins.cs_pin) &&
               output_pin_valid(pins.dc_pin);
    }
    if (pin == pins.data_pin || pin == pins.clk_pin) {
        // The SPI peripheral owns both pads. Its RX-only phase releases DATA.
        return pin == pins.data_pin && arg == 2u;
    }
    return arg == 2u || GPIO_IS_VALID_OUTPUT_GPIO(pin);
}
#endif

/* SET_PIN: the pin arrives resolved from the DisplayConfig. */
static bool bus_pin_write(uint8_t pin, uint8_t level)
{
    if (s_fault || pin == PIN_UNUSED || level > 2u || !od_hal_gpio_pin_valid(pin)) {
        return false;
    }
    cs_release();
    if (s_bus_up && (pin == s_data || pin == s_clk)) {
        // Keep the SPI routing intact. The RX-only phase releases DATA for the read.
        return pin == s_data && level == 2u;
    }
    if (level == 2u) {
        od_hal_gpio_config_input(pin, false, false);
    } else {
        od_hal_gpio_config_output(pin, level != 0u);
    }
    return true;
}

/* Dual-controller panels: od_epd_cfg offers CS_SELECT only when cs_pin_2 is a distinct pin. */
static bool bus_cs_select(uint8_t which)
{
    if (s_fault || which > 1u || s_cs_pins[which] == PIN_UNUSED) {
        return false;
    }
    cs_release();
    s_cs = s_cs_pins[which];
    return true;
}

static bool bus_read_bytes(uint8_t pin, uint8_t *dst, uint8_t n)
{
    cs_release();
    if (!s_bus_up || s_fault || pin == PIN_UNUSED || pin != s_data || dst == nullptr ||
        n == 0u || n > OD_EPD_SCRATCH_LEN || s_clk == PIN_UNUSED ||
        !od_hal_gpio_pin_valid(s_cs) || !od_hal_gpio_pin_valid(s_dc)) {
        return false;
    }

    if (s_read_dev == nullptr) {
        spi_device_interface_config_t cfg = {};
        cfg.clock_speed_hz = PANEL_READ_HZ;
        cfg.spics_io_num = -1;
        cfg.queue_size = 1;
        cfg.flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_3WIRE | SPI_DEVICE_NO_DUMMY;
        // IDF configures the RX-only phase before pre_cb.
        cfg.pre_cb = [](spi_transaction_t *) { cs_assert(); };
        const esp_err_t rc = spi_bus_add_device(PANEL_SPI_HOST, &cfg, &s_read_dev);
        if (rc != ESP_OK) {
            s_fault = true;
            od_log_error("panel: SPI read device failed (%s)", esp_err_to_name(rc));
            return false;
        }
    }

    const esp_err_t pull_rc = gpio_set_pull_mode(static_cast<gpio_num_t>(pin), GPIO_FLOATING);
    if (pull_rc != ESP_OK) {
        s_fault = true;
        od_log_error("panel: SPI data pin pull setup failed (%s)", esp_err_to_name(pull_rc));
        return false;
    }

    // A word-aligned bounce buffer allows DMA to round up without writing past dst.
    alignas(uint32_t) uint8_t rx[OD_EPD_SCRATCH_LEN];
    spi_transaction_t t = {};
    t.rxlength = n * 8u;
    t.rx_buffer = rx;
    pin_level(s_dc, true);
    const esp_err_t read_rc = spi_device_polling_transmit(s_read_dev, &t);
    cs_release();

    // Reapply the write device's SPI configuration without sending any clocks.
    const esp_err_t restore_rc = spi_device_acquire_bus(s_dev, portMAX_DELAY);
    if (restore_rc == ESP_OK) {
        spi_device_release_bus(s_dev);
    }
    if (read_rc != ESP_OK || restore_rc != ESP_OK) {
        s_fault = true;
        od_log_error("panel: SPI read failed (%s), write restore (%s)",
                     esp_err_to_name(read_rc), esp_err_to_name(restore_rc));
        return false;
    }

    memcpy(dst, rx, n);
    if (OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_INFO) {
        char line[sizeof("panel: SPI read ") + 3u * OD_EPD_SCRATCH_LEN];
        od_log_hex_line(line, sizeof(line), "panel: SPI read ", dst, n);
        od_log_info("%s", line);
    }
    return true;
}

static const od_epd_cfg_bus_t s_bus = {
    .cmd = bus_cmd,
    .data = bus_data,
    .reset = bus_reset,
    .busy_read = bus_busy_read,
    .delay_ms = bus_delay_ms,
    .now_ms = od_hal_uptime_ms,
    .faulted = bus_faulted,
    .pin_write = bus_pin_write,
    .cs_select = bus_cs_select,
    .read_bytes = bus_read_bytes,
#if OD_EPD_WITH_PIN_CHECK
    .pin_supported = bus_pin_supported,
#endif
#if OD_EPD_WITH_CANDIDATE_ESC
    .temperature_c = od_drive_app_temp_c,
#endif
};

const od_epd_cfg_bus_t *od_epd_esp_bus(void)
{
    return &s_bus;
}

void od_epd_esp_close(void)
{
    cs_release();
    if (s_read_dev != nullptr) {
        spi_bus_remove_device(s_read_dev);
        s_read_dev = nullptr;
    }
    if (s_dev != nullptr) {
        spi_bus_remove_device(s_dev);
        s_dev = nullptr;
    }
    if (s_bus_up) {
        const esp_err_t rc = spi_bus_free(PANEL_SPI_HOST);

        if (rc != ESP_OK) {
            od_log_warn("panel: spi_bus_free failed (%s)", esp_err_to_name(rc));
        } else {
            // IDF releases the pads with pull-ups on. Hold them low for mode-0 idle until the next open.
            od_hal_gpio_config_output(s_clk, false);
            od_hal_gpio_config_output(s_data, false);
        }
    }
    s_bus_up = false;
}

bool od_epd_esp_is_open(void)
{
    return s_bus_up;
}

bool od_epd_esp_faulted(void)
{
    return s_fault;
}

void od_epd_esp_raw_request(bool active)
{
    s_raw_request = active ? RawRequest::active : RawRequest::inactive;
}

static void claim_output(uint8_t pin, bool high)
{
    if (pin != PIN_UNUSED && od_hal_gpio_pin_valid(pin)) {
        od_hal_gpio_config_output(pin, high);
    }
}

bool od_epd_esp_open(const struct DisplayConfig *d)
{
    if (d == nullptr) {
        return false;
    }
    od_epd_esp_close();
    const uint8_t pins[] = {d->clk_pin, d->data_pin};
    for (uint8_t pin : pins) {
        if (pin != PIN_UNUSED && !od_esp_gpio_in_range(pin)) {
            od_log_warn("panel: GPIO %u not usable", (unsigned)pin);
            return false;
        }
    }
    s_dc = d->dc_pin;
    s_data = d->data_pin;
    s_clk = d->clk_pin;
    s_cs_pins[0] = d->cs_pin;
    s_cs_pins[1] = (d->cs_pin_2 != d->cs_pin) ? d->cs_pin_2 : PIN_UNUSED;
    s_cs = s_cs_pins[0];
    s_rst = d->reset_pin;
    s_busy = d->busy_pin;

    claim_output(s_dc, true);
    claim_output(s_cs_pins[0], true);
    claim_output(s_cs_pins[1], true);
    claim_output(s_rst, true);
    if (
#if OD_CAP_PANEL_CANDIDATES
        !od_epd_cfg_probing() &&
#endif
        s_busy != PIN_UNUSED && od_hal_gpio_pin_valid(s_busy)) {
        const bool idle_high = od_epd_cfg_busy_idle_level() != 0u;

        od_hal_gpio_config_input(s_busy, idle_high, !idle_high);
    }

    spi_bus_config_t buscfg = {};
    buscfg.mosi_io_num = d->data_pin == PIN_UNUSED ? -1 : (int)d->data_pin;
    buscfg.miso_io_num = -1;
    buscfg.sclk_io_num = d->clk_pin == PIN_UNUSED ? -1 : (int)d->clk_pin;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.max_transfer_sz = PANEL_MAX_XFER;
    esp_err_t rc = spi_bus_initialize(PANEL_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (rc != ESP_OK) {
        od_log_error("panel: spi_bus_initialize failed (%s)", esp_err_to_name(rc));
        return false;
    }
    s_bus_up = true;

    spi_device_interface_config_t devcfg = {};
    devcfg.clock_speed_hz = PANEL_SPI_HZ;
    devcfg.mode = 0;
    devcfg.spics_io_num = -1;   /* CS is a GPIO, framed per command above */
    devcfg.queue_size = 1;
    devcfg.flags = SPI_DEVICE_HALFDUPLEX;
    rc = spi_bus_add_device(PANEL_SPI_HOST, &devcfg, &s_dev);
    if (rc != ESP_OK) {
        od_log_error("panel: spi_bus_add_device failed (%s)", esp_err_to_name(rc));
        s_dev = nullptr;
        od_epd_esp_close();
        return false;
    }
    s_fault = false;
    return true;
}

#if OD_EPD_WITH_ASYNC
bool od_epd_async_release_cs(void)
{
    cs_release();
    return !bus_faulted();
}
#endif
