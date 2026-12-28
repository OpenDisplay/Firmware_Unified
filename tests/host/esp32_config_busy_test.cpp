#include "communication.h"
#include "config_parser.h"
#include "device_control.h"
#include "display_native.h"
#include "display_service.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_private/esp_gpio_reserve.h"
#include "link_owner.h"
#include "od_action.h"
#include "od_cmd_reply.h"
#include "od_cmd_test_ctx.h"
#include "od_config.h"
#include "od_config_store.h"
#include "od_claim_mode.h"
#include "od_controller_esp.h"
#include "od_watchdog_app.h"
#include "od_display.h"
#include "od_display_esp.h"
#include "od_epd_esp.h"
#include "od_flash_app.h"
#include "od_imgstore.h"
#include "od_hal_gpio.h"
#include "od_hal_adc.h"
#include "od_hal_i2c_esp.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_led.h"
#include "od_reply.h"
#include "od_sd_esp.h"
#include "od_sensor_bq27220.h"
#include "sensor_axp2101.h"
#include "od_slideshow.h"
#include "od_spi_raw_app.h"
#include "od_store.h"
#include "od_store_esp.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "sdmmc_cmd.h"
#include "touch_input.h"

#include <cassert>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>

od_cmd_result_t handleClearConfig(const od_cmd_ctx_t *ctx);

struct od_config globalConfig;
uint32_t displayed_etag;
uint8_t decompressionChunk[OPENDISPLAY_DECOMPRESSION_CHUNK_SIZE];
volatile uint8_t pwrmgmState;
static bool transfer;
static bool storing;
static bool display;
static bool queued_boot;
static bool raw;
static bool reply_fails;
static bool clear_fails;
static bool wifi_left;
static bool write_flushed;
static bool reload_fails;
static const struct od_config *reload_config;
static uint8_t reloaded_power_pin = OD_PIN_UNUSED;
static unsigned force_off_calls;
static uint8_t powered_off_pin = OD_PIN_UNUSED;
static unsigned rtc_cycle_clears;
static unsigned saved;
static unsigned cleared;
static unsigned invalidated;
static unsigned remounted;
static unsigned slot_done;
static unsigned refreshed;
static bool slot_read_fails;
static bool refresh_fails;
static uint8_t panel_slot = OD_SLIDESHOW_NONE;
static uint8_t completed_slot = OD_SLIDESHOW_NONE;
static constexpr uint32_t slot_digest = 0xE4A82715u;
static uint8_t response[4];
static bool i2c_up;
static unsigned i2c_begins, adc_reads;

bool od_hal_i2c_esp_begin(uint8_t sda, uint8_t scl, uint32_t)
{
    assert(sda < GPIO_NUM_MAX && scl < GPIO_NUM_MAX);
    ++i2c_begins;
    return i2c_up = true;
}
bool od_hal_i2c_esp_is_up() { return i2c_up; }
void od_hal_i2c_esp_deinit() { i2c_up = false; }
void od_hal_i2c_esp_set_clock(uint32_t) {}
bool od_sensor_bq27220_is_configured(const struct od_config *) { return false; }
float od_sensor_bq27220_voltage_volts() { return -1; }
float axp2101BatteryVoltageVolts(const SensorData *, uint8_t) { return -1; }
void od_hal_gpio_config_input(uint8_t pin, bool, bool) { gpio_set_direction(pin, GPIO_MODE_INPUT); }
void od_hal_gpio_write(uint8_t pin, bool high)
{
    if (pin < GPIO_NUM_MAX && GPIO_IS_VALID_GPIO(pin)) gpio_set_level(pin, high);
}
static bool sense_enable_high = true;
int od_hal_adc_read_mv(uint8_t pin)
{
    assert(pin < GPIO_NUM_MAX);
    ++adc_reads;
    if (fake_esp32_gpio_write_count != 0u) {
        assert(fake_esp32_gpio_writes[fake_esp32_gpio_write_count - 1u].high == sense_enable_high);
    }
    return 1200;
}
int od_hal_adc_read(uint8_t pin) { return od_hal_adc_read_mv(pin); }

void od_action_slot_done(uint32_t)
{
    completed_slot = panel_slot;
    ++slot_done;
}

void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest)
{
    if (from_slot) {
        assert(slot == 0u && digest == slot_digest);
    }
    panel_slot = from_slot ? slot : OD_SLIDESHOW_NONE;
}

bool od_xfer_owns_hardware(void) { return transfer; }
bool od_store_storing(void) { return storing; }
bool od_cardstore_before_unmount() { std::abort(); }
void od_cardstore_discard_unmount() { std::abort(); }
bool od_store_esp_frame_fits(uint32_t) { return true; }
bool od_store_esp_card_selected() { return true; }
bool od_imgstore_read(uint8_t, uint32_t, uint8_t *, uint32_t) { std::abort(); }
uint32_t od_imgstore_crc32(uint32_t, const uint8_t *, uint32_t) { std::abort(); }
void od_hal_delay_us(uint32_t) { std::abort(); }
int od_hal_gpio_read(uint8_t) { std::abort(); }
esp_err_t sdmmc_read_sectors(sdmmc_card_t *, void *, size_t, size_t) { std::abort(); }
esp_err_t sdmmc_write_sectors(sdmmc_card_t *, const void *, size_t, size_t) { std::abort(); }
esp_err_t sdmmc_get_status(sdmmc_card_t *) { std::abort(); }
void od_flash_store_wake() {}
void od_flash_store_sleep() {}
bool od_display_active(void) { return display; }
bool opendisplay_display_spi_raw_is_open(void) { return raw; }
bool epdSessionIsWarm(void) { return pwrmgmState == PWR_WARM; }
void epdSessionForceOff(void)
{
    ++force_off_calls;
    if (pwrmgmState != PWR_OFF && globalConfig.display_count != 0) {
        powered_off_pin = globalConfig.system_config.pwr_pin;
        pwrmgmState = PWR_OFF;
    }
}
const struct od_controller_desc *od_controller_esp(void)
{
    static const struct od_controller_desc controller = {};
    return &controller;
}
void od_controller_esp_describe(const struct DisplayConfig *, struct od_controller_desc *out)
{
    *out = *od_controller_esp();
}
bool od_watchdog_app_safe_mode(void) { return false; }
bool od_display_needs_migration(void) { return false; }
bool od_display_partial_available(void) { return true; }
bool od_display_partial_available_for_drive(void) { return false; }
bool native_partial_supported(void) { assert(false); return false; }
const od_store_info_t *od_store_status(void)
{
    static const od_store_info_t info = {true, 2, 0, 4096, 12288};
    return &info;
}
bool od_store_slot(uint8_t, od_store_slot_t *slot)
{
    *slot = {OD_SLOT_VALID, 8, 2, OD_COLOR_SCHEME_MONO, 1, 2, slot_digest};
    return true;
}
static const uint8_t slot_frame[] = {0x81, 0x42};

uint8_t *od_store_esp_alloc_frame(uint32_t size)
{
    return static_cast<uint8_t *>(heap_caps_malloc(size, MALLOC_CAP_8BIT));
}
bool od_store_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len)
{
    assert(index == 0 && offset == 0 && len == sizeof slot_frame);
    if (slot_read_fails) {
        return false;
    }
    std::memcpy(dst, slot_frame, len);
    return true;
}
od_display_rc_t od_display_begin_full(const od_color_geometry_t *geometry)
{
    assert(geometry->total_bytes == sizeof slot_frame);
    display = true;
    return OD_DISPLAY_OK;
}
bool od_display_write(uint32_t offset, const uint8_t *data, size_t len)
{
    assert(display && offset == 0 && len == sizeof slot_frame);
    assert(std::memcmp(data, slot_frame, len) == 0);
    return true;
}
bool od_display_refresh(uint8_t mode)
{
    assert(display && mode == 0);
    display = false;
    ++refreshed;
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
    return !refresh_fails;
}
void od_display_abort(void) { display = false; }
bool od_epd_esp_faulted(void) { return false; }
void touchSuspendForEpdRefresh(void) {}
void touchResumeAfterEpdRefresh(void) {}
void linkStampRefreshEnd(void) {}
void requestAdvertisingRestart(void) {}
void od_watchdog_app_phase(uint8_t) {}
void od_xfer_app_note_start_error(uint8_t) { assert(false); }
void od_xfer_note_refresh_stored(void) { assert(false); }
bool od_store_write(const uint8_t *, uint32_t) { assert(false); return false; }
bool od_store_finish(uint32_t *) { assert(false); return false; }
void od_store_abort(void) { assert(false); }
bool native_init_failed(void) { assert(false); return true; }
void native_prepare_hardware(void) { assert(false); }
void native_direct_write_reset(void) { assert(false); }
bool native_direct_write_chunk(const uint8_t *, uint32_t) { assert(false); return false; }
bool native_partial_write_chunk(const uint8_t *, uint32_t) { assert(false); return false; }
bool native_partial_refresh(int) { assert(false); return false; }
bool native_drive_refresh(uint8_t, uint8_t) { assert(false); return false; }
bool native_wait_refresh(int) { assert(false); return false; }
void native_direct_refresh(int) { assert(false); }
bool displayRailAcquire(void) { std::abort(); }
void displayRailRelease(bool) { assert(false); }
void displayRailReleaseHold(void) { assert(false); }

void displayRequestBootAfterConfigWrite(void) { queued_boot = true; }
void notifyConfigChangedOverBle(void) {}
void deepSleepClearRtcCycle(void) { ++rtc_cycle_clears; }
void initWiFi(bool) { wifi_left = response[0] == RESP_ACK && response[1] == RESP_CONFIG_CLEAR; }
bool lanTlsSessionEstablished(void) { return false; }
bool od_claim_mode_active(void) { return false; }
bool esp_gpio_is_reserved(uint64_t) { return false; }
void od_hal_gpio_config_output(uint8_t pin, bool high)
{
    if (pin >= GPIO_NUM_MAX || !GPIO_IS_VALID_GPIO(pin)) return;
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, high);
}
bool saveConfig(uint8_t *, uint32_t)
{
    assert(invalidated == remounted);
    ++saved;
    write_flushed = false;
    return true;
}
bool loadGlobalConfig(bool reset_slideshow)
{
    (void)reset_slideshow;
    assert(invalidated == remounted + 1);
    assert(reply_fails || write_flushed);
    if (reload_fails) {
        globalConfig = reload_config != nullptr ? *reload_config : od_config{};
        globalConfig.loaded = false;
        od_sd_esp_reload();
        return false;
    }
    if (reload_config != nullptr) globalConfig = *reload_config;
    if (reloaded_power_pin != OD_PIN_UNUSED) {
        globalConfig.system_config.pwr_pin = reloaded_power_pin;
    }
    od_sd_esp_reload();
    return true;
}
bool clearStoredConfig(void)
{
    if (clear_fails) return false;
    ++cleared;
    return true;
}
void od_cmd_flash_invalidate_arms(void) { ++invalidated; }
void od_store_esp_reload(const struct od_config &, uint32_t, bool) { ++remounted; }
uint8_t od_config_store_save_error(void) { return OD_ERR_CONFIG_WRITE_FAILED; }

bool od_hal_radio_tag_is_live(od_origin_t, uint32_t) { return !reply_fails; }

od_radio_result_t od_hal_radio_send(od_origin_t, uint32_t, const uint8_t *frame, uint16_t len)
{
    assert(len == sizeof response);
    std::memcpy(response, frame, len);
    if (frame[0] == RESP_ACK && invalidated != remounted) {
        assert(invalidated == remounted + 1);
        write_flushed = true;
    }
    return OD_RADIO_SENT;
}

void od_txq_app_dropped(const od_reply_t *, uint16_t, od_radio_result_t) { assert(false); }
uint32_t od_hal_uptime_ms(void) { return 0; }
void od_hal_delay_ms(uint32_t ms) { assert(ms == 2u || ms == 10u || ms == 60u); }
void od_watchdog_app_service(void) { assert(false); }

od_txq_status_t od_reply(od_tx_reservation_t *r, const od_reply_t *rp, const uint8_t *frame,
                         uint16_t len)
{
    return od_txq_commit(r, rp, frame, len);
}

od_txq_status_t od_reply_refusal(od_tx_reservation_t *r, const od_reply_t *rp,
                                 const uint8_t *frame, uint16_t len)
{
    return od_reply(r, rp, frame, len);
}

od_txq_status_t od_reply_plain(od_tx_reservation_t *r, const od_reply_t *rp, const uint8_t *frame,
                               uint16_t len)
{
    return od_reply(r, rp, frame, len);
}

static void expect_busy(uint8_t op)
{
    const uint8_t expected[] = {RESP_NACK, op, OD_ERR_CONFIG_WRITE_BUSY, 0};
    assert(std::memcmp(response, expected, sizeof expected) == 0);
}

static void expect_output(uint8_t pin, int level)
{
    assert(fake_esp32_pin_mode(pin) == GPIO_MODE_OUTPUT);
    assert(fake_esp32_pin_level(pin) == level);
}

template <typename Run>
static void test_sleep_hold_reload(const Run &run)
{
    struct od_config next = {};
    next.loaded = true;
    auto &system = next.system_config;
    system.pwr_pin = OD_PIN_UNUSED;
    reload_config = &next;
    uint8_t payload[] = {0x20};
    const auto write = [&] { assert(run(handleWriteConfig, payload, sizeof payload) == OD_CMD_OK); };
    fake_esp32_reset();

    write();
    assert(fake_esp32_gpio_calls == 0);

    globalConfig.loaded = false;
    globalConfig.system_config.sleep_hold_pins[0] = 39;
    globalConfig.system_config.sleep_hold_pins[1] = 17;
    globalConfig.system_config.sleep_hold_high = 1;
    system.sleep_hold_pins[0] = 39;
    system.sleep_hold_high = 1;
    write();
    expect_output(39, 1);
    assert(fake_esp32_pin_mode(17) == 0);

    system.sleep_hold_pins[1] = 46;
    write();
    expect_output(46, 0);

    fake_esp32_gpio_calls = 0;
    write();
    assert(fake_esp32_gpio_calls == 0);
    system.sleep_hold_pins[0] = 46;
    system.sleep_hold_pins[1] = 0xFF;
    system.sleep_hold_pins[2] = 39;
    system.sleep_hold_high = 6;
    write();
    assert(fake_esp32_gpio_calls == 0);

    fake_esp32_input_only_pin = 18;
    system.sleep_hold_pins[3] = 24;
    system.sleep_hold_pins[4] = 64;
    system.sleep_hold_pins[5] = 254;
    system.sleep_hold_pins[6] = 18;
    write();
    assert(fake_esp32_gpio_calls == 0);

    system.sleep_hold_pins[7] = 39;
    write();
    expect_output(39, 0); // Last duplicate overrides the earlier HIGH.
    assert(fake_esp32_gpio_write_count == 3 && fake_esp32_gpio_writes[2].pin == 39);

    system = {};
    system.pwr_pin = OD_PIN_UNUSED;
    system.sleep_hold_pins[0] = 46;
    fake_esp32_gpio_calls = 0;
    write();
    assert(fake_esp32_gpio_calls == 0);
    expect_output(39, 0);
    expect_output(46, 0);

    system.sleep_hold_pins[0] = 17;
    transfer = true;
    assert(run(handleWriteConfig, payload, sizeof payload) == OD_CMD_NACK);
    expect_busy(RESP_CONFIG_WRITE);
    transfer = false;
    assert(fake_esp32_gpio_calls == 0);

    reload_fails = true;
    write();
    reload_fails = false;
    assert(fake_esp32_gpio_calls == 0 && !globalConfig.loaded);
    assert(fake_esp32_pin_mode(17) == 0);

    system.sleep_hold_pins[0] = 12;
    system.sleep_hold_pins[1] = 16;
    system.sleep_hold_high = 1;
    write();
    expect_output(12, 1);
    expect_output(16, 0);

    next.display_count = 1;
    next.displays[0].clk_pin = 7;
    next.displays[0].data_pin = 9;
    next.flash_config_count = 1;
    auto &sd = next.flash_configs[0];
    sd.flash_ic_type = OD_FLASH_IC_SD_CARD;
    sd.sck_pin = 7;
    sd.mosi_pin = 9;
    sd.miso_pin = 14;
    sd.cs_pin = 12;
    sd.power_pin = 16;
    sd.power_active = 1;
    system.sleep_hold_pins[0] = 0;
    system.sleep_hold_high = 2;
    write();
    assert(od_sd_esp_owns_idle_pin(12) && od_sd_esp_owns_idle_pin(16));
    expect_output(12, 0); // Removal leaves the new SD CS under the driver's control.
    expect_output(16, 0); // SD power stays off despite the new HIGH entry.

    system.sleep_hold_pins[0] = 12;
    write();
    next.flash_config_count = 0;
    system.sleep_hold_pins[0] = 0;
    write();
    assert(!od_sd_esp_owns_idle_pin(12) && !od_sd_esp_owns_idle_pin(16));
    expect_output(16, 1); // Same entry, now driven by the hold list.
    expect_output(12, 0);
    reload_config = nullptr;
}

static void test_bus_and_battery_pins()
{
    globalConfig.data_bus_count = 1;
    auto &bus = globalConfig.data_buses[0];
    bus.bus_type = 1u;
    for (auto field : {&DataBus::pin_1, &DataBus::pin_2}) {
        for (int pin : {GPIO_NUM_MAX, 63, 64, 254, GPIO_NUM_MAX - 1, 255}) {
            bus.pin_1 = 4;
            bus.pin_2 = 5;
            bus.*field = static_cast<uint8_t>(pin);
            const bool usable = pin < GPIO_NUM_MAX;
            i2c_begins = 0;
            assert(openDisplayI2cBusConfigured() == usable);
            assert(initOrRestoreWireForBus(0) == usable);
            assert(i2c_begins == (usable ? 1u : 0u));
            invalidateOpenDisplayWire();
        }
    }
    auto &power = globalConfig.power_option;
    power.voltage_scaling_factor = 2000;
    for (auto field : {&PowerOption::battery_sense_pin, &PowerOption::battery_sense_enable_pin}) {
        for (int pin : {GPIO_NUM_MAX, 63, 64, 254, GPIO_NUM_MAX - 1, 255}) {
            power.battery_sense_pin = 4;
            power.battery_sense_enable_pin = 5;
            power.*field = static_cast<uint8_t>(pin);
            const bool usable = power.battery_sense_pin < GPIO_NUM_MAX;
            fake_esp32_reset();
            adc_reads = 0;
            assert((readBatteryVoltageNow() > 0.0f) == usable);
            assert(adc_reads == (usable ? 10u : 0u));
            assert(fake_esp32_gpio_write_count ==
                   (usable && power.battery_sense_enable_pin < GPIO_NUM_MAX ? 2u : 0u));
            if (!usable) assert(fake_esp32_gpio_calls == 0u);
        }
    }
    // The enable that switches the divider on by LOW is high again after the measurement.
    power.battery_sense_enable_pin = 5;
    power.battery_sense_flags = OD_BATTERY_SENSE_FLAG_ENABLE_INVERTED;
    sense_enable_high = false;
    fake_esp32_reset();
    assert(readBatteryVoltageNow() > 0.0f);
    assert(fake_esp32_gpio_write_count == 2u && fake_esp32_gpio_writes[1].high);
}

uint8_t activeLedInstance;
void initPassiveBuzzers() {}
void passiveBuzzerButtonPressAlert() {}
const od_action_stats_t *od_action_stats()
{
    static const od_action_stats_t no_table = {};
    return &no_table;
}
void od_action_trigger(uint8_t, uint16_t) { std::abort(); }
extern "C" void od_led_flash_once(const struct od_led_pins *, uint8_t, uint8_t) {}
static int flashed_led;
static uint8_t flashed_pin;
extern "C" int od_led_activate(uint8_t instance, const struct od_led_pins *pins, const uint8_t *, uint32_t)
{
    flashed_led = instance;
    flashed_pin = pins->r;
    return 0;
}
extern "C" uint32_t od_led_service(uint32_t) { return OD_LED_IDLE; }
extern "C" void od_log_flush(void) {}
extern "C" void od_sensor_bq27220_init(const struct od_config *) {}
extern "C" void od_sensor_sht40_init(const struct od_config *) {}

// Every level written to a pin since the last reset, in order.
static std::string levels(int pin)
{
    std::string out;
    for (unsigned i = 0; i < fake_esp32_gpio_write_count; ++i) {
        const auto &write = fake_esp32_gpio_writes[i];
        if (write.pin == pin) out += write.high ? '1' : '0';
    }
    return out;
}

// 0 in led_4 means no fourth LED, as in the presets of the XIAO boards. Four separate LEDs can use GPIO0.
static void test_led_4_on_gpio0()
{
    globalConfig = {};
    globalConfig.system_config.pwr_pin = OD_PIN_UNUSED;
    globalConfig.led_count = 2;
    auto &led = globalConfig.leds[0];
    auto &second = globalConfig.leds[1];
    led.led_2_g = led.led_3_b = OD_PIN_UNUSED;
    led.led_flags = OD_LED_FLAG_BUTTON_PRESS | OD_LED_FLAG_LED4_INVERT;
    second = led;
    second.led_type = OD_LED_TYPE_SINGLE;
    second.led_1_r = 5;
    second.led_4 = OD_PIN_UNUSED;
    for (uint8_t type : {OD_LED_TYPE_RGB, OD_LED_TYPE_SINGLE, OD_LED_TYPE_FOUR_SEPARATE}) {
        for (int red : {4, 0xFF}) {
            const bool four = type == OD_LED_TYPE_FOUR_SEPARATE;
            led.led_type = type;
            led.led_1_r = (uint8_t)red;
            fake_esp32_reset();
            initio();
            assert((fake_esp32_pin_mode(0) == GPIO_MODE_OUTPUT) == four);
            // A press flashes the first record with an LED: off, on, off.
            buttonPressFeedback(0);
            assert(levels(0) == (four ? "101" : ""));
            assert(levels(5) == (four || red == 4 ? "0" : "010"));
        }
    }
}

// An action's flash is on LED instance 0, whatever type it and the next one have.
static void test_action_led()
{
    globalConfig = {};
    flashed_led = -1;
    ledActionFlash(0xE0, 1);
    assert(flashed_led == -1);
    globalConfig.led_count = 2;
    globalConfig.leds[0].led_1_r = 4;
    globalConfig.leds[1].led_1_r = 5;
    for (uint8_t type : {OD_LED_TYPE_RGB, OD_LED_TYPE_SINGLE, OD_LED_TYPE_RY, OD_LED_TYPE_FOUR_SEPARATE}) {
        globalConfig.leds[0].led_type = type;
        globalConfig.leds[1].led_type = type == OD_LED_TYPE_SINGLE ? OD_LED_TYPE_RGB : OD_LED_TYPE_SINGLE;
        flashed_led = -1;
        ledActionFlash(0xE0, 1);
        assert(flashed_led == 0 && flashed_pin == 4);
    }
}

int main(int argc, char **argv)
{
    const auto run = [](auto handler, auto... args) {
        od_tx_reservation_t reservation = {};
        assert(od_txq_reserve(1, &reservation) == OD_TXQ_OK);
        const auto ctx = od_test_cmd_ctx({OD_ORIGIN_BLE, 1}, &reservation, 3, false);
        const auto result = handler(&ctx, args...);
        od_txq_release(&reservation);
        (void)od_txq_process();
        return result;
    };
    if (argc > 1 && std::strcmp(argv[1], "pins") == 0) {
        test_bus_and_battery_pins();
        test_led_4_on_gpio0();
        test_action_led();
        return 0;
    }
    if (argc > 1) {
        test_sleep_hold_reload(run);
        return 0;
    }
    uint8_t single[] = {0x20};
    uint8_t start[CONFIG_CHUNK_SIZE_WITH_PREFIX] = {CONFIG_CHUNK_SIZE + 1, 0};
    uint8_t final[] = {0};

    globalConfig.display_count = 1u;
    pwrmgmState = PWR_WARM;
    for (bool *owner : {&transfer, &storing, &display, &raw}) {
        *owner = true;
        assert(run(handleWriteConfig, single, sizeof single) == OD_CMD_NACK);
        expect_busy(RESP_CONFIG_WRITE);
        assert(run(handleClearConfig) == OD_CMD_NACK);
        expect_busy(RESP_CONFIG_CLEAR);
        assert(pwrmgmState == PWR_WARM && force_off_calls == 0u);
        assert(run(handleWriteConfig, start, sizeof start) == OD_CMD_OK);
        assert(run(handleWriteConfigChunk, final, sizeof final) == OD_CMD_NACK);
        expect_busy(RESP_CONFIG_CHUNK);
        *owner = false;
        assert(run(handleWriteConfigChunk, final, sizeof final) == OD_CMD_NACK);
        assert(response[2] == OD_ERR_CONFIG_WRITE_FAILED);
    }
    epdRefreshInProgress = true;
    assert(run(handleWriteConfig, single, sizeof single) == OD_CMD_NACK);
    expect_busy(RESP_CONFIG_WRITE);
    epdRefreshInProgress = false;
    globalConfig.display_count = 0u;
    pwrmgmState = PWR_OFF;
    assert(saved == 0 && cleared == 0 && invalidated == 0 && remounted == 0);
    assert(rtc_cycle_clears == 0);

    reply_fails = true;
    assert(run(handleWriteConfig, single, sizeof single) == OD_CMD_NACK);
    assert(saved == 1 && invalidated == 1 && remounted == 1);
    reply_fails = false;
    assert(run(handleWriteConfig, start, sizeof start) == OD_CMD_OK);
    assert(run(handleWriteConfigChunk, final, sizeof final) == OD_CMD_OK);
    assert(queued_boot);
    assert(run(handleWriteConfig, single, sizeof single) == OD_CMD_OK);
    assert(rtc_cycle_clears == 3);
    clear_fails = true;
    assert(run(handleClearConfig) == OD_CMD_NACK);
    const uint8_t clear_failure[] = {RESP_NACK, RESP_CONFIG_CLEAR, OD_ERR_CONFIG_WRITE_FAILED, 0};
    assert(std::memcmp(response, clear_failure, sizeof clear_failure) == 0);
    assert(rtc_cycle_clears == 3);
    clear_fails = false;
    assert(run(handleClearConfig) == OD_CMD_OK && wifi_left);
    assert(rtc_cycle_clears == 4);
    assert(saved == 3 && cleared == 1 && invalidated == 4 && remounted == 4);

    globalConfig.loaded = true;
    globalConfig.display_count = 1;
    auto &panel = globalConfig.displays[0];
    panel.pixel_width = 8;
    panel.pixel_height = 2;
    panel.color_scheme = OD_COLOR_SCHEME_MONO;
    assert(queued_boot);
    assert(od_display_from_slot_arm(0));
    assert(od_display_from_slot_arm(1));
    assert(slot_done == 1u);
    assert(run(handleWriteConfig, single, sizeof single) == OD_CMD_NACK);
    expect_busy(RESP_CONFIG_WRITE);
    assert(saved == 3 && invalidated == 4 && remounted == 4);

    assert(displaySlotPending());
    displayDropPendingSlot();
    assert(!displaySlotPending());
    assert(run(handleWriteConfig, single, sizeof single) == OD_CMD_OK);

    transfer = true;
    assert(!od_display_from_slot_arm(0) && !displaySlotPending());
    transfer = false;

    assert(od_display_from_slot_arm(0));
    raw = true;
    assert(!od_display_from_slot_arm(1));
    displayServicePendingSlot();
    assert(displaySlotPending() && refreshed == 0u);
    raw = false;

    displayServicePendingSlot();
    assert(!displaySlotPending() && refreshed == 1u && slot_done == 2u);
    assert(panel_slot == 0u && completed_slot == 0u);

    slot_read_fails = true;
    assert(od_display_from_slot_arm(0));
    displayServicePendingSlot();
    assert(!displaySlotPending() && refreshed == 1u && slot_done == 3u);
    assert(panel_slot == 0u && completed_slot == 0u);

    slot_read_fails = false;
    refresh_fails = true;
    assert(od_display_from_slot_arm(0));
    displayServicePendingSlot();
    assert(!displaySlotPending() && refreshed == 2u && slot_done == 4u);
    assert(panel_slot == OD_SLIDESHOW_NONE && completed_slot == OD_SLIDESHOW_NONE);

    constexpr uint8_t old_pin = 4;
    constexpr uint8_t new_pin = 5;
    force_off_calls = 0;
    reloaded_power_pin = new_pin;
    globalConfig.system_config.pwr_pin = old_pin;
    assert(pwrmgmState == PWR_OFF);
    assert(run(handleWriteConfig, single, sizeof single) == OD_CMD_OK);
    assert(force_off_calls == 0u && pwrmgmState == PWR_OFF);
    assert(globalConfig.system_config.pwr_pin == new_pin);

    globalConfig.system_config.pwr_pin = old_pin;
    pwrmgmState = PWR_WARM;
    assert(run(handleWriteConfig, single, sizeof single) == OD_CMD_OK);
    assert(force_off_calls == 1u && pwrmgmState == PWR_OFF);
    assert(powered_off_pin == old_pin);
    assert(globalConfig.system_config.pwr_pin == new_pin);

    pwrmgmState = PWR_WARM;
    reload_fails = true;
    queued_boot = false;
    assert(run(handleWriteConfig, single, sizeof single) == OD_CMD_OK);
    assert(globalConfig.display_count == 0u && !queued_boot);
    assert(force_off_calls == 2u && pwrmgmState == PWR_OFF);
    assert(powered_off_pin == new_pin);

    globalConfig.display_count = 1u;
    auto &d = globalConfig.displays[0];
    d.pixel_width = 8u;
    d.pixel_height = 4u;
    d.color_scheme = OD_COLOR_SCHEME_MONO;
    od_xfer_panel_info_t info;
    assert(od_xfer_app_panel_info(&info) && info.partial_enabled);
    assert(od_xfer_app_panel_info_for_partial(&info) && !info.partial_enabled);
}
