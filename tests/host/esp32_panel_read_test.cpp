#include "buzzer_control.h"
#include "buzzer_hw.h"
#include "od_cmd_reply.h"
#include "od_drive_app.h"
#include "od_epd.h"
#include "od_epd_esp.h"
#include "od_hal_gpio.h"
#include "od_hal_log.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "structs.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); \
} } while (0)

static constexpr uint8_t DATA = 4u, CLK = 5u, DC = 6u, CS0 = 7u, CS1 = 8u, RESET = 9u;
static constexpr uint8_t BUSY = 10u, BUZZER = 11u;
struct od_config globalConfig;
static uint8_t s_cs;
static uint8_t s_read_len;
static bool s_expect_read;
static bool s_gpio_output[64];
static bool s_probing;
static bool s_busy_pulldown;
static uint32_t s_delay_ms;
static std::string s_notes;
static uint32_t s_quiet_ms;
static std::string s_events;
static std::string s_log;
static const od_epd_cfg_bus_t *const bus = od_epd_esp_bus();

uint8_t od_epd_cfg_busy_idle_level(void) { return 0u; }
bool od_epd_cfg_probing(void) { return s_probing; }
int8_t od_drive_app_temp_c(void) { return OD_DRIVE_TEMP_UNKNOWN; }
void od_hal_delay_ms(uint32_t ms) { s_delay_ms += ms; }
uint32_t od_hal_uptime_ms(void) { return s_delay_ms; }
bool od_hal_log_is_open(void) { return true; }
void od_hal_log_flush(void) {}
uint32_t od_hal_log_cycle_count(void) { return 0u; }
void od_hal_log_write(char *record, size_t len) { s_log.assign(record, len); }

bool buzzer_hw_tone_start(uint8_t, uint32_t centihz, uint8_t)
{
    s_notes += std::to_string(centihz / 100u) + "@" + std::to_string(s_delay_ms) + " ";
    return true;
}
void buzzer_hw_tone_stop(uint8_t) { s_quiet_ms = s_delay_ms; }
od_txq_status_t od_cmd_reply(const od_cmd_ctx_t *, const uint8_t *, uint16_t) { return OD_TXQ_OK; }
od_txq_status_t od_cmd_reply_refusal(const od_cmd_ctx_t *, const uint8_t *, uint16_t) { std::abort(); }

bool od_hal_gpio_pin_valid(uint8_t pin) { return pin < GPIO_NUM_MAX && GPIO_IS_VALID_GPIO(pin); }
int od_hal_gpio_read(uint8_t pin) { return gpio_get_level(pin); }
void od_hal_gpio_config_input(uint8_t pin, bool, bool pull_down)
{
    CHECK(od_hal_gpio_pin_valid(pin));
    s_gpio_output[pin] = false;
    if (pin == BUSY) {
        s_busy_pulldown = pull_down;
    }
    gpio_set_direction(pin, GPIO_MODE_INPUT);
}
void od_hal_gpio_config_output(uint8_t pin, bool high)
{
    if (!od_hal_gpio_pin_valid(pin)) return;
    s_gpio_output[pin] = true;
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, high);
}
void od_hal_gpio_write(uint8_t pin, bool high)
{
    if (!od_hal_gpio_pin_valid(pin)) return;
    gpio_set_level(pin, high);
    if (pin == DC) {
        s_events += high ? 'D' : 'c';
    }
    if (pin == CS0 || pin == CS1) {
        CHECK(pin == s_cs);
        if (!high && s_expect_read) {
            CHECK(fake_esp32_spi_active != nullptr);
            CHECK((fake_esp32_spi_active->flags & SPI_DEVICE_3WIRE) != 0u);
            CHECK(fake_esp32_floating_pin == DATA);
        }
        s_events += high ? ']' : '[';
    }
}

static void observe_transfer(const spi_transaction_t *t)
{
    CHECK(fake_esp32_pin_level(s_cs) == 0);
    CHECK(fake_esp32_pin_level(s_cs == CS0 ? CS1 : CS0) == 1);
    CHECK(fake_esp32_spi_active->spics_io_num == -1);
    CHECK(fake_esp32_spi_active->mode == 0);
    if (t->rxlength != 0u) {
        CHECK(fake_esp32_spi_active->clock_speed_hz == 1000000);
        CHECK(fake_esp32_pin_level(DC) == 1);
        CHECK(fake_esp32_floating_pin == DATA);
        CHECK(fake_esp32_spi_active->flags ==
              (SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_3WIRE | SPI_DEVICE_NO_DUMMY));
        CHECK(t->length == 0u && t->tx_buffer == nullptr && t->flags == 0u);
        CHECK(t->rxlength == s_read_len * 8u && t->rx_buffer != nullptr);
        s_events += 'r';
    } else {
        CHECK(fake_esp32_spi_active->flags == SPI_DEVICE_HALFDUPLEX);
        CHECK(fake_esp32_spi_active->clock_speed_hz == 8000000);
        CHECK(t->length == 8u && t->flags == SPI_TRANS_USE_TXDATA);
        CHECK(t->tx_data[0] == (fake_esp32_pin_level(DC) == 0 ? 0x70 : 0xA5));
        s_events += 'w';
    }
}

static DisplayConfig panel_config(uint8_t busy_pin)
{
    struct DisplayConfig d = {};
    d.data_pin = DATA;
    d.clk_pin = CLK;
    d.dc_pin = DC;
    d.cs_pin = CS0;
    d.cs_pin_2 = CS1;
    d.reset_pin = RESET;
    d.busy_pin = busy_pin;
    return d;
}

static void open_panel(uint8_t cs, bool reset_fakes = true, uint8_t busy_pin = 0xFFu)
{
    if (reset_fakes) {
        od_epd_esp_close();
        fake_esp32_reset();
        std::memset(s_gpio_output, 0, sizeof(s_gpio_output));
    }
    const auto d = panel_config(busy_pin);
    CHECK(od_epd_esp_open(&d));
    s_cs = CS0;
    CHECK(bus->cs_select(cs == CS0 ? 0u : 1u));
    s_cs = cs;
    fake_esp32_spi_observe = observe_transfer;
    fake_esp32_rx_word = 0x07u;
    s_events.clear();
    s_log.clear();
}

static void check_faulted_bus_no_ops()
{
    CHECK(bus->faulted() && od_epd_esp_faulted());
    CHECK(fake_esp32_pin_level(CS0) == 1 && fake_esp32_pin_level(CS1) == 1);
    const unsigned tx_attempts = fake_esp32_spi_tx_attempts;
    const unsigned gpio_calls = fake_esp32_gpio_calls;
    const uint32_t delay_ms = s_delay_ms;
    const std::string log = s_log;
    const uint8_t data = 0xA5u;
    uint8_t dst = 0xFFu;
    bus->data(&data, 1u);
    bus->cmd(0x20u);   // refresh
    bus->cmd(0x10u);   // sleep
    CHECK(!bus->read_bytes(DATA, &dst, 1u) && dst == 0xFFu);
    CHECK(!bus->cs_select(0u));
    CHECK(!bus->pin_write(RESET, 0u));
    CHECK(bus->busy_read() == -1);
    bus->reset(1u);
    bus->delay_ms(1u);
    CHECK(fake_esp32_spi_tx_attempts == tx_attempts && fake_esp32_gpio_calls == gpio_calls);
    CHECK(s_delay_ms == delay_ms && s_log == log);
}

static void check_read(uint8_t cs, uint8_t len, esp_err_t result, bool release_data = false)
{
    open_panel(cs);
    fake_esp32_spi_rx_result = result;
    s_read_len = len;
    uint8_t dst[OD_EPD_SCRATCH_LEN + 1u];
    std::memset(dst, 0xFF, sizeof(dst));

    bus->cmd(0x70);
    const auto *write_device = fake_esp32_spi_active;
    if (release_data) {
        CHECK(bus->pin_write(DATA, 2u));
        CHECK(s_events == "c[wD]");
    }
    s_expect_read = true;
    CHECK(bus->read_bytes(DATA, dst, len) == (result == ESP_OK));
    s_expect_read = false;
    const char *read_events = result == ESP_OK ? "c[wD]D[r]" : "c[wD]D";
    CHECK(s_events == read_events);
    CHECK(fake_esp32_spi_acquires == 1u && fake_esp32_spi_active == write_device);
    CHECK(fake_esp32_pin_level(cs) == 1);
    CHECK(bus->faulted() == (result != ESP_OK));
    for (size_t i = 0; i < sizeof(dst); ++i) {
        CHECK(dst[i] == (result == ESP_OK && i < len ? 0x07 : 0xFF));
    }
    if (result == ESP_OK) {
        CHECK(s_log.find("panel: SPI read 07") != std::string::npos);
    } else {
        CHECK(s_log.find("panel: SPI read failed") != std::string::npos);
    }

    const uint8_t data = 0xA5u;
    if (result == ESP_OK) {
        bus->data(&data, 1u);
        CHECK(s_events == std::string(read_events) + "[w");
    } else {
        fake_esp32_spi_rx_result = ESP_OK;
        check_faulted_bus_no_ops();
    }
    CHECK(spi_bus_free(SPI2_HOST) == ESP_ERR_INVALID_STATE);
    od_epd_esp_close();
    od_epd_esp_close();
}

static void check_transmit_faults()
{
    open_panel(CS1, true, BUSY);
    fake_esp32_spi_fail_tx_at = 1u;
    bus->cmd(0x70u);
    CHECK(s_events == "c[]" && fake_esp32_spi_tx_attempts == 1u);
    CHECK(s_log.find("panel: SPI transmit failed") != std::string::npos);
    check_faulted_bus_no_ops();
    od_epd_esp_close();
    CHECK(!od_epd_esp_is_open() && od_epd_esp_faulted());
    CHECK(fake_esp32_pin_level(CLK) == 0 && fake_esp32_pin_level(DATA) == 0);

    // A failed open must leave the fault latched.
    const spi_bus_config_t reserved = {-1, -1, -1, -1, -1, 0};
    CHECK(spi_bus_initialize(SPI2_HOST, &reserved, SPI_DMA_CH_AUTO) == ESP_OK);
    const auto d = panel_config(BUSY);
    CHECK(!od_epd_esp_open(&d));
    CHECK(!od_epd_esp_is_open() && od_epd_esp_faulted());
    CHECK(spi_bus_free(SPI2_HOST) == ESP_OK);

    open_panel(CS0, false, BUSY);
    CHECK(!bus->faulted());
    bus->cmd(0x70u);
    CHECK(s_events == "c[wD");
    fake_esp32_spi_observe = nullptr;
    const uint8_t image[2u * 4096u + 1u] = {};
    fake_esp32_spi_fail_tx_at = fake_esp32_spi_tx_attempts + 2u;
    bus->data(image, sizeof(image));
    CHECK(fake_esp32_spi_tx_attempts == fake_esp32_spi_fail_tx_at);
    CHECK(fake_esp32_bulk_bytes == 4096u);
    CHECK(s_events == "c[wD]");
    check_faulted_bus_no_ops();
    od_epd_esp_close();
}

static void check_close_and_reopen()
{
    open_panel(CS0);
    bus->cmd(0x70);
    CHECK(gpio_set_level(CLK, 1u) == ESP_OK);
    CHECK(gpio_set_level(DATA, 1u) == ESP_OK);
    od_epd_esp_close();
    CHECK(!od_epd_esp_is_open());
    CHECK(s_gpio_output[CLK] && fake_esp32_pin_level(CLK) == 0);
    CHECK(s_gpio_output[DATA] && fake_esp32_pin_level(DATA) == 0);
    CHECK(fake_esp32_pin_level(CS0) == 1);

    open_panel(CS0, false);
    const uint8_t data = 0xA5u;
    bus->cmd(0x70);
    bus->data(&data, 1u);
    CHECK(s_events == "c[wDw" && !bus->faulted());
    od_epd_esp_close();
}

static void check_panel_pin_range()
{
    uint8_t DisplayConfig::* const fields[] = {
        &DisplayConfig::clk_pin, &DisplayConfig::data_pin, &DisplayConfig::cs_pin,
        &DisplayConfig::cs_pin_2, &DisplayConfig::dc_pin, &DisplayConfig::reset_pin,
        &DisplayConfig::busy_pin,
    };
    constexpr int flash_clk = 30;
    for (auto field : fields) {
        for (int pin : {GPIO_NUM_MAX, 63, 64, 254, GPIO_NUM_MAX - 1, flash_clk, 255}) {
            DisplayConfig d = {};
            d.clk_pin = CLK;
            d.data_pin = DATA;
            d.cs_pin = CS0;
            d.cs_pin_2 = CS1;
            d.dc_pin = DC;
            d.reset_pin = RESET;
            d.busy_pin = BUSY;
            d.*field = static_cast<uint8_t>(pin);
            fake_esp32_reset();
            const bool spi_pin = field == &DisplayConfig::clk_pin || field == &DisplayConfig::data_pin;
            const bool allowed = !spi_pin || (pin < GPIO_NUM_MAX && pin != flash_clk) ||
                                 pin == OD_PIN_UNUSED;
            CHECK(od_epd_esp_open(&d) == allowed);
            CHECK(od_epd_esp_is_open() == allowed);
            if (allowed) {
                s_cs = d.cs_pin;
                bus->cmd(0x70);
                CHECK(!bus->faulted());
            } else {
                CHECK(fake_esp32_gpio_calls == 0u);
            }
            od_epd_esp_close();
        }
    }
    s_events.clear();
    for (uint8_t pin : {uint8_t{GPIO_NUM_MAX}, uint8_t{63}, uint8_t{64}, uint8_t{254},
                        uint8_t{OD_PIN_UNUSED}}) {
        CHECK(!bus->pin_write(pin, 1u));
    }
    CHECK(bus->pin_write(GPIO_NUM_MAX - 1, 1u));
}

static void check_pin_support()
{
    constexpr uint8_t unused = 0xFFu, invalid = sizeof(s_gpio_output), input_only = 10u;
    constexpr od_epd_cfg_spi_pins_t pins = { DATA, CLK, CS0, DC };
    const struct {
        od_epd_cfg_spi_pins_t pins;
        uint8_t escape, pin, arg;
        bool allowed;
    } cases[] = {
        { pins, OD_EPD_ESC_READ_SCRATCH, DATA, 1u, true },
        { pins, OD_EPD_ESC_READ_SCRATCH, DC, 1u, false },
        { pins, OD_EPD_ESC_READ_SCRATCH, CS0, 1u, false },
        { pins, OD_EPD_ESC_READ_SCRATCH, RESET, 1u, false },
        { { DATA, unused, CS0, DC }, OD_EPD_ESC_READ_SCRATCH, DATA, 1u, false },
        { { DATA, CLK, unused, DC }, OD_EPD_ESC_READ_SCRATCH, DATA, 1u, false },
        { { DATA, CLK, CS0, unused }, OD_EPD_ESC_READ_SCRATCH, DATA, 1u, false },
        { { DATA, invalid, CS0, DC }, OD_EPD_ESC_READ_SCRATCH, DATA, 1u, false },
        { { DATA, CLK, invalid, DC }, OD_EPD_ESC_READ_SCRATCH, DATA, 1u, false },
        { { DATA, CLK, CS0, invalid }, OD_EPD_ESC_READ_SCRATCH, DATA, 1u, false },
        { pins, OD_EPD_ESC_SET_PIN, DATA, 0u, false },
        { pins, OD_EPD_ESC_SET_PIN, DATA, 1u, false },
        { pins, OD_EPD_ESC_SET_PIN, DATA, 2u, true },
        { pins, OD_EPD_ESC_SET_PIN, CLK, 0u, false },
        { pins, OD_EPD_ESC_SET_PIN, CLK, 1u, false },
        { pins, OD_EPD_ESC_SET_PIN, CLK, 2u, false },
        { pins, OD_EPD_ESC_SET_PIN, RESET, 0u, true },
        { pins, OD_EPD_ESC_SET_PIN, RESET, 1u, true },
        { pins, OD_EPD_ESC_SET_PIN, unused, 0u, false },
        { pins, OD_EPD_ESC_SET_PIN, unused, 1u, false },
        { pins, OD_EPD_ESC_SET_PIN, unused, 2u, false },
        { pins, OD_EPD_ESC_SET_PIN, invalid, 0u, false },
        { pins, OD_EPD_ESC_SET_PIN, invalid, 1u, false },
        { pins, OD_EPD_ESC_SET_PIN, invalid, 2u, false },
        { pins, OD_EPD_ESC_SET_PIN, input_only, 0u, false },
        { pins, OD_EPD_ESC_SET_PIN, input_only, 1u, false },
        { pins, OD_EPD_ESC_SET_PIN, input_only, 2u, true },
    };

    fake_esp32_reset();
    fake_esp32_input_only_pin = input_only;
    CHECK(od_hal_gpio_pin_valid(input_only));
    CHECK(bus->pin_supported != nullptr);
    for (const auto &c : cases) {
        CHECK(bus->pin_supported(c.pins, c.escape, c.pin, c.arg) == c.allowed);
    }
    CHECK(s_events.empty() && !od_epd_esp_is_open());
    fake_esp32_reset();
}

/* A melody keeps its time while the panel is busy: BUSY polls and fixed waits both serve it. */
static void check_melody_during_refresh()
{
    globalConfig.passive_buzzer_count = 1u;
    globalConfig.passive_buzzers[0] = { 0u, BUZZER, 0xFFu, 0u, 50u, {} };
    uint8_t melody[] = { 0u, 1u, 1u, 3u, nA4, 20u, nA5, 20u, nA4, 20u };   // three notes of 100 ms
    const od_cmd_ctx_t ctx = {};
    open_panel(CS0, true, BUSY);
    s_delay_ms = 0u;
    CHECK(handleBuzzerActivate(&ctx, melody, sizeof(melody)) == OD_CMD_OK);
    while (s_delay_ms < 150u) bus->delay_ms(5u);
    CHECK(s_notes == "440@0 880@100 ");
    bus->delay_ms(15000u);
    CHECK(s_notes == "440@0 880@100 440@200 ");
    CHECK(s_quiet_ms == 300u && !buzzerActive());
    od_epd_esp_close();
}

int main(int argc, char **argv)
{
    od_log_init();
    if (argc == 2 && std::strcmp(argv[1], "melody") == 0) {
        check_melody_during_refresh();
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "close") == 0) {
        check_close_and_reopen();
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "fault") == 0) {
        check_transmit_faults();
        return 0;
    }
    check_panel_pin_range();
    check_pin_support();
    s_busy_pulldown = false;
    s_probing = true;
    open_panel(CS0, true, BUSY);
    CHECK(!s_busy_pulldown);
    s_probing = false;
    open_panel(CS0, true, BUSY);
    CHECK(s_busy_pulldown);
    check_read(CS0, 1u, ESP_OK);
    check_read(CS0, 3u, ESP_OK);
    check_read(CS1, OD_EPD_SCRATCH_LEN, ESP_OK);
    check_read(CS1, 3u, ESP_FAIL);
    check_read(CS0, 3u, ESP_OK, true);

    open_panel(CS0);
    CHECK(!bus->pin_write(DATA, 0u));
    CHECK(!bus->pin_write(DATA, 1u));
    for (uint8_t level = 0u; level <= 2u; ++level) {
        CHECK(!bus->pin_write(CLK, level));
    }
    CHECK(bus->pin_write(RESET, 0u));
    CHECK(fake_esp32_pin_level(RESET) == 0);
    CHECK(bus->pin_write(RESET, 1u));
    CHECK(fake_esp32_pin_level(RESET) == 1);
    const uint8_t data = 0xA5u;
    bus->cmd(0x70);
    bus->data(&data, 1u);
    CHECK(s_events == "c[wDw");
    CHECK(fake_esp32_floating_pin == -1);
    uint8_t answer = 0xFFu;
    CHECK(!bus->read_bytes(DC, &answer, 1u));
    CHECK(!bus->read_bytes(DATA, &answer, 0u));
    CHECK(!bus->read_bytes(DATA, &answer, OD_EPD_SCRATCH_LEN + 1u));
    CHECK(!bus->read_bytes(DATA, nullptr, 1u));
    CHECK(answer == 0xFFu && s_events == "c[wDw]");
    CHECK(fake_esp32_floating_pin == -1 && !bus->faulted());
    od_epd_esp_close();
    CHECK(!bus->read_bytes(DATA, &answer, 1u));
}
