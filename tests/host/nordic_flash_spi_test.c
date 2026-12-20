#include "od_flash_spi_test.h"
#include "od_check.h"
#include "od_board.h"
#include "od_carrier_nor.h"
#include "od_gpio.h"
#include "od_hal_spi.h"
#include "od_rail.h"
#include <string.h>

static const od_hal_spi_pins_t module = {20, 24, 21, 25}, carrier = {39, 37, 35, 33};
static const od_hal_spi_pins_t *pins;
static bool stuck_reset, carrier_fault;
static bool rail, anomaly, enabled, connected, selected, events[2], levels[48], outputs[48];
static unsigned selects, starts, stops, resets, clocks;
static uint32_t now;
static uint8_t rom[257], sent[520], *rx;
static const uint8_t *tx;
static size_t nt, nr, sent_n, received;
static enum { OK, NO_END, NO_STOP, SHORT_DMA } fault;

NRF_GPIO_Type ports[2];
bool od_rail_storage_io_allowed(void) { return rail; }
bool nrf52_errata_58(void) { return anomaly; }
void k_busy_wait(uint32_t us) { (void)us; CHECK(false); }
uint32_t k_uptime_get_32(void) { return now++; }

bool od_pin_decode(uint8_t cfg, uint8_t *port, uint8_t *pin)
{
    *port = cfg >> 5;
    *pin = cfg & 31u;
    return cfg < 48u;
}

void od_gpio_write(uint8_t cfg, bool high)
{
    CHECK(cfg < 32u || rail);
    if (cfg == pins->cs) {
        if (!high) {
            CHECK(!selected);
            ++selects;
            sent_n = received = 0;
        }
        selected = !high;
    }
    levels[cfg] = high;
}

void od_gpio_configure_output(uint8_t cfg, bool high)
{
    outputs[cfg] = true;
    od_gpio_write(cfg, high);
}

void od_gpio_configure_input(uint8_t cfg, bool up, bool down)
{
    CHECK(cfg == pins->miso && !up && !down);
    outputs[cfg] = false;
}

void nrf_gpio_port_out_set(NRF_GPIO_Type *port, uint32_t mask)
{
    CHECK(!enabled && selected && port == &ports[pins->sck >> 5]);
    clocks += mask == (1u << (pins->sck & 31u));
}
void nrf_gpio_port_out_clear(NRF_GPIO_Type *port, uint32_t mask) { (void)port; (void)mask; }
uint32_t nrf_gpio_port_in_read(NRF_GPIO_Type *port) { (void)port; return UINT32_MAX; }

bool nrf_dma_accessible_check(unsigned instance, const void *ptr)
{
    CHECK(instance == 1u);
    return (uintptr_t)ptr - (uintptr_t)rom >= sizeof rom;
}

void nrf_spim_pins_set(unsigned instance, uint32_t sck, uint32_t mosi, uint32_t miso)
{
    CHECK(instance == 1u && !enabled && !selected);
    connected = sck != UINT32_MAX;
    if (connected) {
        CHECK(sck == pins->sck && mosi == pins->mosi && miso == pins->miso);
        CHECK(!outputs[miso] && !levels[sck] && levels[pins->cs]);
    } else {
        CHECK(mosi == UINT32_MAX && miso == UINT32_MAX);
    }
}

void nrf_spim_configure(unsigned i, unsigned mode, unsigned order) { CHECK(i == 1 && !mode && !order); }
void nrf_spim_frequency_set(unsigned i, unsigned hz) { CHECK(i == 1 && hz == 8000000u); }
void nrf_spim_orc_set(unsigned i, uint8_t v) { CHECK(i == 1 && v == 0); }
void nrf_spim_enable(unsigned i) { CHECK(i == 1 && connected && !enabled); enabled = true; }
void nrf_spim_disable(unsigned i) { CHECK(i == 1 && !selected && enabled); enabled = false; }
void nrf_spim_tx_buffer_set(unsigned i, const uint8_t *p, size_t n) { CHECK(i == 1); tx = p; nt = n; }
void nrf_spim_rx_buffer_set(unsigned i, uint8_t *p, size_t n) { CHECK(i == 1); rx = p; nr = n; }
size_t nrf_spim_tx_amount_get(unsigned i) { CHECK(i == 1); return nt - (fault == SHORT_DMA); }
size_t nrf_spim_rx_amount_get(unsigned i) { CHECK(i == 1); return nr - (fault == SHORT_DMA); }
bool nrf_spim_event_check(unsigned i, nrf_spim_event_t e) { CHECK(i == 1); return events[e]; }
void nrf_spim_event_clear(unsigned i, nrf_spim_event_t e) { CHECK(i == 1); events[e] = false; }

bool nrf_spim_enable_check(unsigned i) { CHECK(i == 1); return enabled; }
void od_carrier_nor_bus_fault(void) { carrier_fault = true; }

void od_test_spim_reset(void)
{
    CHECK(fault == NO_STOP && enabled && !selected);
    if (!stuck_reset) {
        enabled = false;
    }
    ++resets;
}

void nrf_spim_task_trigger(unsigned i, unsigned task)
{
    CHECK(i == 1 && selected && enabled && connected);
    if (task == NRF_SPIM_TASK_STOP) {
        ++stops;
        CHECK(!events[NRF_SPIM_EVENT_STOPPED]);
        events[NRF_SPIM_EVENT_STOPPED] = fault != NO_STOP;
        return;
    }
    ++starts;
    CHECK(!events[NRF_SPIM_EVENT_END] && (nt == 0) != (nr == 0) && nt + nr <= 256u);
    if (nt) {
        CHECK(!received && nrf_dma_accessible_check(i, tx));
        memcpy(sent + sent_n, tx, nt);
        sent_n += nt;
    } else {
        for (size_t j = 0; j < nr; ++j) {
            rx[j] = (uint8_t)received++;
        }
    }
    events[NRF_SPIM_EVENT_END] = fault != NO_END && fault != NO_STOP;
}

static void transactions(const od_hal_spi_pins_t *bus)
{
    static const unsigned lengths[] = {0, 1, 2, 3, 4, 255, 256, 257};
    uint8_t data[257];
    const uint8_t header[] = {2, 0, 1, 0};

    pins = bus;
    CHECK(od_hal_spi_open(pins) == 0);
    CASE("one CS across separate TX and RX phases, including empty wake pulse and flash TX");
    for (size_t j = 0; j < sizeof lengths / sizeof lengths[0]; ++j) {
        const unsigned n = lengths[j], before = selects;
        CHECK(od_hal_spi_xfer(rom, n, data, n) == 0);
        CHECK(selects == before + 1 && !selected && !connected && !enabled);
        CHECK(sent_n == n && !memcmp(sent, rom, n) && received == n);
        for (unsigned k = 0; k < n; ++k) {
            CHECK(data[k] == (uint8_t)k);
        }
    }
    CASE("held CS page program");
    const unsigned before = selects;
    CHECK(od_hal_spi_begin() == 0 && od_hal_spi_cont(header, sizeof header) == 0);
    CHECK(od_hal_spi_xfer(NULL, 0, NULL, 0) == OD_HAL_SPI_EIO && selected);
    CHECK(od_hal_spi_cont(rom, 256) == 0 && selected && od_hal_spi_end() == 0);
    CHECK(selects == before + 1 && sent_n == 260 && !memcmp(sent, header, 4));
    CHECK(!memcmp(sent + 4, rom, 256) && !enabled && !connected);

    CASE("stale events, wraparound, stuck END or STOP and short DMA do not poison retry");
    for (int f = NO_END; f <= SHORT_DMA; ++f) {
        fault = f;
        events[0] = events[1] = true;
        now = UINT32_MAX - 2;
        const unsigned prior = stops, resets_before = resets;
        CHECK(od_hal_spi_begin() == 0 && od_hal_spi_cont(header, 4) == OD_HAL_SPI_EIO);
        CHECK(!enabled && !connected && !selected && stops == prior + (fault != SHORT_DMA));
        CHECK(od_hal_spi_end() == OD_HAL_SPI_EIO);
        CHECK(resets == resets_before + (fault == NO_STOP));
        const unsigned attempts = starts;
        CHECK(od_hal_spi_xfer(header, 1, data, 1) == 0 && starts == attempts);
        CHECK(od_hal_spi_open(pins) == 0);
        data[0] = 0xAB;
        CHECK(od_hal_spi_xfer(NULL, 0, data, 1) == OD_HAL_SPI_EIO && data[0] == 0xAB);
        CHECK(!enabled && !connected && !selected);
        fault = OK;
        CHECK(od_hal_spi_open(pins) == 0);
        CHECK(od_hal_spi_xfer(header, 1, data, 1) == 0 && starts == attempts + 3);
    }
    CHECK(od_hal_spi_begin() == 0);
    od_hal_spi_close();
    CHECK(!enabled && !selected && !connected && levels[bus->cs] && !levels[bus->sck]);
    CHECK(!levels[bus->mosi] && outputs[bus->miso] && !levels[bus->miso]);
}

int main(void)
{
    for (size_t i = 0; i < sizeof rom; ++i) {
        rom[i] = (uint8_t)(i + 1);
    }
    transactions(&module);
    pins = &carrier;
    CHECK(od_hal_spi_open(pins) == OD_HAL_SPI_EIO);
    rail = true;
    transactions(&carrier);
    rail = false;
    od_hal_spi_close();
    transactions(&module);

    CASE("anomaly 58 uses paced GPIO for a one-byte status read");
    clocks = 0;
    anomaly = true;
    const unsigned before = starts;
    uint8_t status;
    CHECK(od_hal_spi_open(&module) == 0);
    CHECK(od_hal_spi_xfer(rom, 1, &status, 1) == 0 && status == 0xFF);
    CHECK(starts == before && clocks == 16);
    od_hal_spi_close();
    CASE("a failed peripheral reset forbids GPIO recovery on the affected bus");
    pins = &carrier;
    rail = stuck_reset = true;
    anomaly = false;
    fault = NO_STOP;
    CHECK(od_hal_spi_open(pins) == 0);
    CHECK(od_hal_spi_xfer(rom, 1, NULL, 0) == OD_HAL_SPI_EIO);
    CHECK(!selected && enabled && carrier_fault);
    od_hal_spi_close();
    CHECK(od_hal_spi_open(pins) == OD_HAL_SPI_EIO);
    CHECK(od_hal_spi_begin() == OD_HAL_SPI_EIO);
    od_hal_spi_pins_t overlap = carrier;
    overlap.cs = 34u;
    CHECK(od_hal_spi_open(&overlap) == OD_HAL_SPI_EIO);
    const unsigned prior = selects;
    od_board_flash_powerdown(pins->mosi, pins->sck, pins->cs, pins->miso, 0, 0);
    CHECK(selects == prior);
    return OD_CHECK_REPORT("nordic_flash_spi");
}
