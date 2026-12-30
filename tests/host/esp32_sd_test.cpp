#include "config_parser.h"
#include "device_control.h"
#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "diskio_impl.h"
#include "display_it8951.h"
#include "display_service.h"
#include "esp_err.h"
#include "od_action.h"
#include "od_cardstore.h"
#include "od_cfg_index.h"
#include "od_cfg_policy.h"
#include "od_config.h"
#include "od_config_store.h"
#include "od_controller_esp.h"
#include "od_display.h"
#include "od_display_esp.h"
#include "od_drive_app.h"
#include "od_epd_esp.h"
#include "od_epd_cfg.h"
#include "od_hal_gpio.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "od_sd_esp.h"
#include "od_sec2.h"
#include "od_sleep_hold.h"
#include "od_spi_raw_app.h"
#include "od_store.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "sdkconfig.h"
#include "sd_protocol_defs.h"
#include "touch_input.h"
#if OD_SD_TRANSACTION_GUARD
#include "od_sd_removal_latch.h"
#endif

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <utility>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); \
} } while (0)

#if OD_SLIDE_DEBUG
static char timing[576];
extern "C" void __wrap__od_log(int, const char *fmt, ...)
{
    if (std::strncmp(fmt, "slide:", 6)) return;
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(timing, sizeof timing, fmt, args);
    va_end(args);
}
#endif

struct od_config globalConfig;
volatile uint8_t pwrmgmState;
uint32_t pwrmgmOffDeadlineMs;
uint32_t displayed_etag;
uint8_t activeLedInstance;
char wifiSsid[33], wifiPassword[62], wifiServerUrl[65];
uint8_t wifiEncryptionType;
uint16_t wifiServerPort;
bool wifiConfigured;

namespace {
constexpr int kOff = 0;
constexpr int kWarm = 1;
constexpr int kActive = 2;
uint32_t now_ms;
od_controller_desc controller;
bool xfer_active, display_active, glass_known;
unsigned rail_offs, panel_sessions, native_sleeps;
uint8_t rail_off_pin;
bool config_clear_fails;
enum od_sec2_state claim_state = OD_SEC2_UNCLAIMED;
unsigned config_clear_calls;
unsigned config_save_calls;
uint8_t saved_config[OD_CONFIG_MAX_SIZE];
uint32_t saved_len;
uint8_t config_save_error;
uint64_t reserved_gpio;
spi_device_handle_t sd_device;
FATFS *filesystem;
bool disk_registered;
const ff_diskio_impl_t *disk_ops;
uint32_t volume_start, volume_sectors;
bool probe_outside_card, status_failed;
unsigned status_checks, csd_reads, before_unmounts, config_reads;
bool config_read_active;
unsigned discarded_mounts;
unsigned sector_reads, sector_faults;
size_t last_read_lba, last_read_count;
esp_err_t sector_error;
bool pull_on_read;
unsigned card_inits, cmd0s, root_reads, clocks, detect_reads_before_clock, cmd0s_at_panel_open;
int card_cs, panel_cs_level, panel_cs2_level, power_at_clock;
int observed_power_pin;
int expected_idle_r1;
enum class PanelProbe { Off, Immediate, LateIdle, NonIdleThenSilent, Silent };
PanelProbe panel_probe;
constexpr uint32_t probe_start_ms = UINT32_MAX - 15u;
unsigned first_attempt_end;
bool fail_attach, fail_init, fail_sector_read, fail_mount, gpt, write_protected;
bool silent_socket, timeout_after_answer, fail_init_probe, fail_mount_io;
bool fail_sector_write;
bool fail_unmount, fail_detach, fail_bus_release, fail_file_close, dirty_file;
bool probe_partition, fail_partition_read, fail_fsinfo_read;
FRESULT partition_probe_failure;
BYTE fat_type;
int sector_size;

enum class ShutdownStep { Flush, Close, Discard, Unmount, Unregister, Detach, ReleaseBus, PowerOff };
enum class CsdReply { Valid, Timeout, Zero, Erased };
CsdReply csd_reply;
ShutdownStep shutdown_trace[16];
size_t shutdown_trace_len;
bool trace_shutdown;

void trace(ShutdownStep step)
{
    if (!trace_shutdown) return;
    CHECK(shutdown_trace_len < sizeof shutdown_trace / sizeof shutdown_trace[0]);
    shutdown_trace[shutdown_trace_len++] = step;
}

void start_shutdown_trace()
{
    shutdown_trace_len = 0;
    trace_shutdown = true;
}

void expect_shutdown(std::initializer_list<ShutdownStep> steps)
{
    trace_shutdown = false;
    CHECK(shutdown_trace_len == steps.size());
    size_t index = 0;
    for (const auto step : steps) CHECK(shutdown_trace[index++] == step);
}

#if OD_SD_TRANSACTION_GUARD
sdmmc_host_t disk_host;
bool command_error;
bool guard_expected, guard_pin_available, latch_armed, latch_arm_fails;
uint8_t latch_pin;
bool latch_disarm_fails, latch_disarm_attempted, power_cut_discard;
bool equal_cid, cid_read_fails, remove_after_cid, swap_after_write;
bool swap_during_retry, remove_during_retry, dirty_cleanup;
unsigned card_index, cid_reads, latch_arms, latch_disarms;
unsigned writes_by_card[2];
size_t last_write_sector;
uint32_t latch_generation;

void remove_and_return()
{
    CHECK(latch_armed);
    const int present = fake_esp32_input_level;
    fake_esp32_input_level = !present;
    ++latch_generation;
    card_index ^= 1u;
    fake_esp32_input_level = present;
}
#endif

const uint8_t nor_record[32] = {0, 0, 0xff, 1, 15, 14, 12, 0xff, 0, 0, 0, 0, 13, 0xff, 0xff};
const uint8_t nor_record_on_other_bus[32] = {0, 0, 0, 1, 33, 34, 35, 0xff, 1, 0, 0, 0, 32, 0xff, 0xff};
const uint8_t sticky_sd[32] = {0, 1, 0, 0, 14, 13, 8, 10, 1, 0, 0, 0, 12, 0, 0, 11};
const uint8_t reterminal_sd[32] = {0, 1, 0, 8, 9, 7, 14, 16, 1, 0, 0, 0, 8, 0, 0, 15};
const uint8_t unswitched_sd[32] = {0, 1, 0, 0, 9, 7, 14, 0xff, 0, 0, 0, 0, 8};

void record(unsigned slot, const uint8_t (&wire)[32])
{
    std::memcpy(&globalConfig.flash_configs[slot], wire, sizeof wire);
    globalConfig.flash_config_count = slot + 1;
}

void setup(const uint8_t (&wire)[32] = reterminal_sd)
{
    od_sd_esp_yield();
    fake_esp32_reset();
    globalConfig = {};
    globalConfig.loaded = true;
    globalConfig.display_count = 1;
    const bool sticky = &wire[0] == &sticky_sd[0];
    auto &d = globalConfig.displays[0];
    d.clk_pin = wire[5];
    d.data_pin = wire[4];
    d.cs_pin = sticky ? 15 : 10;
    d.cs_pin_2 = OD_PIN_UNUSED;
    d.dc_pin = sticky ? 6 : 11;
    d.busy_pin = sticky ? 7 : 13;
    d.reset_pin = sticky ? 5 : 38;
    globalConfig.system_config.pwr_pin = sticky ? 47 : OD_PIN_UNUSED;
    record(0, wire);
    controller = {};
    controller.en_pin = controller.ite_en_pin = controller.miso_pin = OD_PIN_UNUSED;
    pwrmgmState = kOff;
    now_ms = 0;
    rail_offs = panel_sessions = native_sleeps = 0;
    epdRefreshInProgress = xfer_active = display_active = glass_known = false;
    reserved_gpio = 0;
    sd_device = nullptr;
    filesystem = nullptr;
    disk_registered = false;
    disk_ops = nullptr;
    volume_start = 0;
    volume_sectors = 0x10000;
    probe_outside_card = status_failed = false;
    status_checks = csd_reads = before_unmounts = config_reads = 0;
    csd_reply = CsdReply::Valid;
    discarded_mounts = 0;
    sector_reads = sector_faults = 0;
    sector_error = ESP_OK;
    pull_on_read = false;
    card_inits = cmd0s = root_reads = clocks = cmd0s_at_panel_open = 0;
    observed_power_pin = -1;
    fail_attach = fail_init = fail_sector_read = fail_mount = gpt = write_protected = false;
    silent_socket = timeout_after_answer = fail_init_probe = fail_mount_io = false;
    fail_sector_write = false;
    fail_unmount = fail_detach = fail_bus_release = fail_file_close = dirty_file = false;
    trace_shutdown = false;
    probe_partition = fail_partition_read = fail_fsinfo_read = false;
    partition_probe_failure = FR_NO_FILESYSTEM;
    fat_type = FS_FAT32;
    sector_size = 512;
    panel_probe = PanelProbe::Off;
    expected_idle_r1 = SD_SPI_R1_IDLE_STATE;
    fake_esp32_input_level = 0;
    config_save_calls = 0u;
    saved_len = 0u;
    config_save_error = OD_ERR_CONFIG_WRITE_FAILED;
#if OD_SD_TRANSACTION_GUARD
    CHECK(!latch_armed);
    guard_expected = latch_arm_fails = false;
    latch_disarm_fails = latch_disarm_attempted = power_cut_discard = false;
    guard_pin_available = true;
    equal_cid = cid_read_fails = remove_after_cid = swap_after_write = false;
    swap_during_retry = remove_during_retry = dirty_cleanup = false;
    card_index = cid_reads = latch_arms = latch_disarms = 0u;
    writes_by_card[0] = writes_by_card[1] = 0u;
    last_write_sector = 0u;
#endif
}

void clock_card(unsigned cycles, bool selected)
{
    CHECK(sd_device != nullptr);
    if (clocks == 0) {
        const auto &d = globalConfig.displays[0];
        panel_cs_level = fake_esp32_pin_level(d.cs_pin);
        panel_cs2_level = fake_esp32_pin_level(d.cs_pin_2);
        power_at_clock = fake_esp32_pin_level(observed_power_pin);
        detect_reads_before_clock = fake_esp32_gpio_reads;
        CHECK(!selected);
    }
    gpio_set_level(card_cs, !selected);
    spi_transaction_t t = {};
    t.length = cycles;
    CHECK(spi_device_polling_transmit(sd_device, &t) == ESP_OK);
    clocks += cycles;
}

void expect_ignored()
{
    od_sd_esp_reload();
    CHECK(fake_esp32_gpio_calls == 0);
    od_sd_esp_poll(1000);
    od_sd_esp_prepare_panel();
    od_sd_esp_hold_for_sleep();
    CHECK(od_sd_esp_mount(false) == nullptr);
    CHECK(fake_esp32_gpio_calls == 0 && clocks == 0);
}

unsigned first_gpio_write(unsigned start, uint8_t pin, bool high)
{
    for (unsigned i = start; i < fake_esp32_gpio_write_count; ++i) {
        const auto &write = fake_esp32_gpio_writes[i];
        if (write.pin == pin && write.high == high) return i;
    }
    return fake_esp32_gpio_write_count;
}

void pin_conflicts()
{
    for (auto socket_pin : {&FlashConfig::sck_pin, &FlashConfig::mosi_pin, &FlashConfig::miso_pin,
                            &FlashConfig::cs_pin, &FlashConfig::power_pin, &FlashConfig::card_detect_pin}) {
        setup();
        const uint8_t pin = globalConfig.flash_configs[0].*socket_pin;
        globalConfig.led_count = 2;
        globalConfig.leds[1].led_4 = pin;
        expect_ignored();

        setup();
        globalConfig.binary_input_count = 1;
        auto &buttons = globalConfig.binary_inputs[0];
        buttons.input_type = OD_INPUT_TYPE_BUTTON;
        buttons.input_pin_8 = pin;
        buttons.pins_used = 1u << 7;
        expect_ignored();

        buttons.pins_used = 0u;
        expect_ignored();

        buttons.pins_used = 1u;
        od_sd_esp_reload();
        CHECK(od_sd_esp_owns_idle_pin(globalConfig.flash_configs[0].cs_pin));

        setup();
        globalConfig.binary_input_count = 1;
        buttons.input_type = BINARY_INPUT_TYPE_ADC_LADDER;
        buttons.input_pin_1 = pin;
        buttons.reserved[0] = 2;
        expect_ignored();

        setup();
        globalConfig.passive_buzzer_count = 1;
        globalConfig.passive_buzzers[0].enable_pin = pin;
        expect_ignored();

        setup();
        globalConfig.touch_controller_count = 1;
        auto &touch = globalConfig.touch_controllers[0];
        touch.touch_ic_type = OD_TOUCH_IC_NONE;
        touch.int_pin = pin;
        touch.rst_pin = pin;
        expect_ignored();

        touch.rst_pin = OD_PIN_UNUSED;
        touch.enable_pin = pin;
        expect_ignored();

        touch.enable_pin = OD_PIN_UNUSED;
        od_sd_esp_reload();
        CHECK(od_sd_esp_owns_idle_pin(globalConfig.flash_configs[0].cs_pin));

        fake_esp32_reset();
        touch.touch_ic_type = OD_TOUCH_IC_GT911;
        expect_ignored();

        setup();
        globalConfig.data_bus_count = 1;
        auto &bus = globalConfig.data_buses[0];
        bus.bus_type = OD_BUS_TYPE_I2C;
        bus.pin_1 = pin;
        bus.pin_2 = 19;
        expect_ignored();

        bus.pin_2 = OD_PIN_UNUSED;
        od_sd_esp_reload();
        CHECK(od_sd_esp_owns_idle_pin(globalConfig.flash_configs[0].cs_pin));

        bus.bus_type = OD_BUS_TYPE_SPI;
        bus.pin_2 = 19;
        od_sd_esp_reload();
        CHECK(od_sd_esp_owns_idle_pin(globalConfig.flash_configs[0].cs_pin));

        setup();
        globalConfig.data_bus_count = 2;
        bus.bus_type = OD_BUS_TYPE_I2C;
        bus.pin_1 = 19;
        bus.pin_2 = 20;
        auto &sensor_bus = globalConfig.data_buses[1];
        sensor_bus.instance_number = 1;
        sensor_bus.bus_type = OD_BUS_TYPE_I2C;
        sensor_bus.pin_1 = 21;
        sensor_bus.pin_2 = pin;
        globalConfig.sensor_count = 1;
        globalConfig.sensors[0].sensor_type = OD_SENSOR_TYPE_SHT40;
        globalConfig.sensors[0].bus_id = sensor_bus.instance_number;
        expect_ignored();

        for (auto power_pin : {&PowerOption::battery_sense_pin, &PowerOption::battery_sense_enable_pin,
                              &PowerOption::charge_enable_pin, &PowerOption::charge_state_pin}) {
            setup();
            globalConfig.power_option.*power_pin = pin;
            expect_ignored();
        }
    }

    for (auto socket_pin : {&FlashConfig::sck_pin, &FlashConfig::mosi_pin}) {
        for (auto display_pin : {&DisplayConfig::reset_pin, &DisplayConfig::busy_pin,
                                &DisplayConfig::cs_pin, &DisplayConfig::cs_pin_2,
                                &DisplayConfig::dc_pin, &DisplayConfig::aux_pin_1}) {
            setup();
            globalConfig.displays[0].*display_pin = globalConfig.flash_configs[0].*socket_pin;
            expect_ignored();
        }
    }

    setup();
    globalConfig.displays[0].aux_pin_1 = globalConfig.flash_configs[0].miso_pin;
    expect_ignored();

    setup();
    controller.cls = OD_CTRL_CLASS_IT8951;
    controller.miso_pin = globalConfig.flash_configs[0].power_pin;
    expect_ignored();

    setup();
    globalConfig.display_count = 2;
    globalConfig.displays[1] = globalConfig.displays[0];
    globalConfig.displays[1].cs_pin = 18;
    od_sd_esp_reload();
    CHECK(od_sd_esp_owns_idle_pin(globalConfig.flash_configs[0].cs_pin));

    globalConfig.displays[1].data_pin = 17;
    fake_esp32_reset();
    expect_ignored();

    for (uint8_t pin : {21, 47, 48}) {
        setup();
        globalConfig.flash_configs[0].cs_pin = pin;
        globalConfig.sensor_count = 1;
        globalConfig.sensors[0].sensor_type = OD_SENSOR_TYPE_SHT40;
        od_sd_esp_reload();
        CHECK(od_sd_esp_owns_idle_pin(pin));

        fake_esp32_reset();
        globalConfig.sensor_count = 2;
        globalConfig.sensors[1].sensor_type = OD_SENSOR_TYPE_AXP2101;
        globalConfig.sensors[1].bus_id = 0xFF;
        expect_ignored();
    }
}

void records()
{
    setup();
    globalConfig.flash_config_count = 0;
    globalConfig.manufacturer_data.manufacturer_id = OD_MANUFACTURER_SEEED;
    globalConfig.manufacturer_data.board_type = 9;
    expect_ignored();
    CHECK(od_drive_app_panel_up(&globalConfig.displays[0]));
    CHECK(fake_esp32_gpio_calls == 0);

    for (const auto *wire : {&nor_record, &nor_record_on_other_bus}) {
        setup();
        record(0, *wire);
        expect_ignored();
    }

    // Reject invalid record fields, unwired bus pins, and unusable or duplicate GPIOs.
    for (auto change : {std::pair{3, 9}, {11, 1}, {12, 0}, {12, 0xff},
                         {1, 2}, {5, 0}, {8, 2}, {6, 22}, {6, 99}, {7, 14},
                         {15, 23}}) {
        setup();
        if (change.first == 1) record(0, nor_record);
        reinterpret_cast<uint8_t *>(&globalConfig.flash_configs[0])[change.first] = change.second;
        expect_ignored();
    }
    setup();
    reserved_gpio = UINT64_C(1) << 14;
    expect_ignored();

    // Each octal PSRAM pin is usable for the socket only when octal PSRAM is disabled.
    for (auto field : {&FlashConfig::power_pin, &FlashConfig::cs_pin,
                       &FlashConfig::card_detect_pin, &FlashConfig::miso_pin}) {
        for (uint8_t pin = 33; pin <= 37; ++pin) {
            setup();
            auto &sd = globalConfig.flash_configs[0];
            sd.*field = pin;
#ifdef CONFIG_SPIRAM_MODE_OCT
            expect_ignored();
#else
            od_sd_esp_reload();
            CHECK(od_sd_esp_owns_idle_pin(sd.cs_pin));
#endif
        }
    }

    // Check instance selection and conflicting ties in both wire orders.
    for (unsigned sd_index = 0; sd_index < 2; ++sd_index) {
        setup();
        record(0, sd_index == 0 ? reterminal_sd : nor_record);
        record(1, sd_index == 0 ? nor_record : reterminal_sd);
        globalConfig.flash_configs[1].instance_number = 1;
        globalConfig.flash_configs[sd_index].flags |= 2u;
        od_sd_esp_reload();
        CHECK(od_sd_esp_owns_idle_pin(14));
        CHECK(!od_sd_esp_owns_idle_pin(12));

        setup();
        record(0, sd_index == 0 ? reterminal_sd : sticky_sd);
        record(1, sd_index == 0 ? sticky_sd : reterminal_sd);
        globalConfig.flash_configs[1 - sd_index].instance_number = 1;
        od_sd_esp_reload();
        CHECK(od_sd_esp_owns_idle_pin(14));
        CHECK(!od_sd_esp_owns_idle_pin(10));

        setup();
        record(0, sd_index == 0 ? reterminal_sd : sticky_sd);
        record(1, sd_index == 0 ? sticky_sd : reterminal_sd);
        expect_ignored();
    }
    setup();
    record(1, reterminal_sd);
    od_sd_esp_reload();
    CHECK(od_sd_esp_owns_idle_pin(14));

    // A malformed lower instance cannot block the qualifying higher instance.
    setup();
    record(1, reterminal_sd);
    globalConfig.flash_configs[0].flags |= OD_FLASH_FLAG_ENABLED;
    globalConfig.flash_configs[1].instance_number = 2;
    globalConfig.flash_configs[1].bus_instance = 9;
    globalConfig.flash_configs[1].power_on_delay_ms = 0xff;
    globalConfig.flash_configs[1].power_off_delay_ms = 0xff;
    globalConfig.flash_configs[1].wp_pin = 47;
    globalConfig.flash_configs[1].hold_pin = 48;
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(false) != nullptr);
    od_sd_esp_yield();
    CHECK(fake_esp32_pin_level(47) == -1 && fake_esp32_pin_level(48) == -1);

    setup();
    globalConfig.displays[0].data_pin = 4;
    expect_ignored();

    pin_conflicts();
}

void check_parked(const FlashConfig &sd)
{
    CHECK(sd_device == nullptr && filesystem == nullptr && !disk_registered);
    CHECK(fake_esp32_pin_level(sd.sck_pin) == 0);
    CHECK(fake_esp32_pin_level(sd.mosi_pin) == 0);
    CHECK(fake_esp32_pin_level(sd.miso_pin) == 0);
    CHECK(fake_esp32_pin_mode(sd.miso_pin) == GPIO_MODE_OUTPUT);
    if (sd.power_pin != 0 && sd.power_pin != OD_PIN_UNUSED) {
        CHECK(fake_esp32_pin_level(sd.power_pin) == !sd.power_active);
        CHECK(fake_esp32_pin_level(sd.cs_pin) == 0);
    } else {
        CHECK(fake_esp32_pin_level(sd.cs_pin) == 1);
    }
}

void check_raw_busy();

void mount()
{
    setup();
    od_sd_esp_reload();
    xfer_active = true;
    CHECK(od_sd_esp_mount(false) == nullptr);
    xfer_active = false;
    display_active = true;
    CHECK(od_sd_esp_mount(false) == nullptr);
    epdRefreshInProgress = true;
    CHECK(od_sd_esp_mount(true) == nullptr);
    epdRefreshInProgress = false;
    check_raw_busy();
    xfer_active = true;
    display_active = true;
    pwrmgmState = kWarm;
    const unsigned off_before = rail_offs;
    CHECK(od_sd_esp_mount(true) != nullptr);
    CHECK(!display_active && pwrmgmState == kOff && rail_offs == off_before + 1);
    CHECK(clocks > 0 && od_sd_esp_mount(true) == nullptr);
    CHECK(od_sd_esp_transaction_active());
    od_sd_esp_yield();
    CHECK(!od_sd_esp_transaction_active() && before_unmounts == 1u);
    check_parked(globalConfig.flash_configs[0]);
    xfer_active = false;

    const auto changes = od_sd_esp_card_changes();
    fat_type = FS_FAT16;
    od_sd_esp_self_check();
    CHECK(root_reads == 1u && od_sd_esp_card_changes() == changes);
    check_parked(globalConfig.flash_configs[0]);

    fat_type = FS_FAT12;
    CHECK(od_sd_esp_mount(false) == nullptr);
    check_parked(globalConfig.flash_configs[0]);
    fat_type = FS_FAT32;
    for (bool *failure : {&fail_attach, &fail_init, &fail_sector_read, &fail_mount, &gpt, &write_protected}) {
        *failure = true;
        CHECK(od_sd_esp_mount(false) == nullptr);
        check_parked(globalConfig.flash_configs[0]);
        *failure = false;
    }
    CHECK(od_drive_app_panel_up(&globalConfig.displays[0]));
}

void reset_mount()
{
    bool no_store = false;
    setup();
    fake_esp32_input_level = 1;
    od_sd_esp_reload();
    OD_SLIDE(host());
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && no_store && card_inits == 0);
    fake_esp32_input_level = 0;
    silent_socket = true;
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && !no_store && card_inits == 1);
#if OD_SLIDE_DEBUG
    od_slide_queue(false);
    od_slide_flush();
    CHECK(std::strstr(timing, "mounts=1 ") && std::strstr(timing, "inserted=yes "));
#endif
    check_parked(globalConfig.flash_configs[0]);

    setup(unswitched_sd);
    od_sd_esp_reload();
    silent_socket = true;
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && no_store);
    fail_init_probe = true;
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && !no_store);
    fail_init_probe = false;
    silent_socket = false;
    for (bool *failure : {&timeout_after_answer, &fail_init, &fail_attach, &fail_sector_read,
                          &fail_mount_io, &write_protected}) {
        *failure = true;
        CHECK(od_sd_esp_mount(false, &no_store) == nullptr && !no_store);
        check_parked(globalConfig.flash_configs[0]);
        *failure = false;
    }
    for (bool *unsupported : {&fail_mount, &gpt}) {
        *unsupported = true;
        CHECK(od_sd_esp_mount(false, &no_store) == nullptr && no_store);
        check_parked(globalConfig.flash_configs[0]);
        *unsupported = false;
    }
    // A protected card without FAT has no readable slots to erase.
    fail_mount = write_protected = true;
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && no_store);
    fail_mount = write_protected = false;

    probe_partition = true;
    volume_start = 0x10000;
    for (const auto mount_result : {FR_NO_FILESYSTEM, FR_DISK_ERR}) {
        partition_probe_failure = mount_result;
        CHECK(od_sd_esp_mount(false, &no_store) == nullptr && no_store);
        check_parked(globalConfig.flash_configs[0]);
    }
    partition_probe_failure = FR_NO_FILESYSTEM;
    volume_start = 8;
    volume_sectors -= volume_start;
    fail_partition_read = true;
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && !no_store);
    check_parked(globalConfig.flash_configs[0]);
    fail_partition_read = false;
    fail_fsinfo_read = true;
    CHECK(od_sd_esp_mount(false, &no_store) != nullptr && !no_store && od_sd_esp_io_failed());
    od_sd_esp_yield();
    fail_fsinfo_read = false;
    fat_type = FS_FAT12;
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && no_store);
    fat_type = FS_FAT32;
    sector_size = 1024;
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && no_store);
    sector_size = 512;
    xfer_active = true;
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && !no_store);
    xfer_active = false;
    CHECK(od_sd_esp_mount(false, &no_store) != nullptr && !no_store && !od_sd_esp_io_failed());
    BYTE buf[512] = {};
    fail_sector_write = true;
    CHECK(disk_ops->write(0, buf, volume_start + 1, 1) == RES_ERROR && od_sd_esp_io_failed());
    od_sd_esp_yield();
    fail_sector_write = false;
    CHECK(od_sd_esp_mount(false, &no_store) != nullptr && !no_store && !od_sd_esp_io_failed());
    od_sd_esp_yield();
    reserved_gpio = UINT64_C(1) << globalConfig.flash_configs[0].cs_pin;
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && !no_store);
    globalConfig.flash_config_count = 0;
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && no_store);
    record(0, unswitched_sd);
    record(1, reterminal_sd);
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && !no_store);
    globalConfig.loaded = false;
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(false, &no_store) == nullptr && no_store);
}

void bounds()
{
    setup();
    volume_start = 8;
    volume_sectors = 64;
    probe_outside_card = true;
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(false) != nullptr);
    CHECK(!od_sd_esp_transaction_active());
    uint64_t capacity;
    uint32_t serial;
    od_sd_esp_volume(capacity, serial);
    CHECK(capacity == 64 * 512 && serial == 123u);
    BYTE sector[512];
    CHECK(disk_ops->read(0, sector, volume_start, 1) == RES_OK);
    CHECK(disk_ops->write(0, sector, volume_start + volume_sectors - 1, 1) == RES_OK);
    CHECK(disk_ops->read(0, sector, volume_start - 1, 1) == RES_PARERR);
    CHECK(disk_ops->read(0, sector, volume_start + volume_sectors, 1) == RES_PARERR);
    CHECK(disk_ops->write(0, sector, volume_start + volume_sectors - 1, 2) == RES_PARERR);
    od_sd_esp_yield();
    check_parked(globalConfig.flash_configs[0]);

    // The VBR alone fits, but its volume extends past the end of the card.
    volume_sectors = 0x10000;
    CHECK(od_sd_esp_mount(false) == nullptr);
    check_parked(globalConfig.flash_configs[0]);
}

void loss()
{
    setup();
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(true) != nullptr && od_sd_esp_mounted_present());
    const auto before_detect = od_sd_esp_card_changes();
    fake_esp32_input_level = 1;
    CHECK(!od_sd_esp_mounted_present() && status_checks == 1u);
    CHECK(disk_ops->status(0) == STA_NOINIT);
    fake_esp32_input_level = 0;
    CHECK(!od_sd_esp_mounted_present() && od_sd_esp_card_changes() == before_detect + 1u);
    od_sd_esp_yield();

    setup(unswitched_sd);
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(true) != nullptr && od_sd_esp_mounted_present());
    const auto before_status = od_sd_esp_card_changes();
    status_failed = true;
    CHECK(!od_sd_esp_mounted_present() && status_checks == 2u);
    status_failed = false;
    CHECK(!od_sd_esp_mounted_present() && status_checks == 2u);
    CHECK(od_sd_esp_card_changes() == before_status + 1u);
    od_sd_esp_yield();
}

void read_retry()
{
    const struct {
        esp_err_t error;
        unsigned faults, reads;
        bool succeeds;
    } cases[] = {
        {ESP_ERR_INVALID_CRC, 1, 2, true},
        {ESP_ERR_INVALID_RESPONSE, 1, 2, true},
        {ESP_ERR_INVALID_CRC, 2, 2, false},
        {ESP_ERR_TIMEOUT, 1, 1, false},
    };
    BYTE sector[512];
    for (const auto &test : cases) {
        setup();
        od_sd_esp_reload();
        CHECK(od_sd_esp_mount(false) != nullptr);
        const unsigned before = sector_reads;
        sector_error = test.error;
        sector_faults = test.faults;
        CHECK(disk_ops->read(0, sector, 2, 1) == (test.succeeds ? RES_OK : RES_ERROR));
        CHECK(sector_reads == before + test.reads);
        CHECK(od_sd_esp_io_failed() == !test.succeeds);
        od_sd_esp_yield();
    }

    setup(unswitched_sd);
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(false) != nullptr);
    const unsigned before_retry = sector_reads;
    const auto changes = od_sd_esp_card_changes();
    sector_error = ESP_ERR_INVALID_RESPONSE;
    sector_faults = 1;
    status_failed = true;
    BYTE data[2 * 512] = {};
    CHECK(disk_ops->read(0, data, 2, 2) == RES_OK);
    CHECK(sector_reads == before_retry + 2);
    CHECK(last_read_lba == 2);
    CHECK(last_read_count == 2);
    for (size_t i = 0; i < sizeof data; ++i) {
        CHECK(data[i] == 2 + i / 512);
    }
    CHECK(status_checks == 0 && od_sd_esp_card_changes() == changes);
    CHECK(!od_sd_esp_io_failed() && disk_ops->status(0) == 0);
    od_sd_esp_yield();

    setup();
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(false) != nullptr);
    const unsigned before_removal = sector_reads;
    sector_error = ESP_ERR_INVALID_RESPONSE;
    sector_faults = 1;
    pull_on_read = true;
    CHECK(disk_ops->read(0, sector, 2, 1) == RES_ERROR);
    CHECK(sector_reads == before_removal + 1 && status_checks == 0);
    CHECK(od_sd_esp_io_failed() && disk_ops->status(0) == STA_NOINIT);
    od_sd_esp_yield();
}

#if OD_SD_TRANSACTION_GUARD
void mount_guarded(od_sd_mount_intent intent = od_sd_mount_intent::Upload)
{
    setup();
    guard_expected = true;
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(intent) != nullptr);
    CHECK(od_sd_esp_guarded() && latch_armed && latch_arms == 1u && cid_reads == 2u);
    uint8_t cid[16] = {};
    CHECK(od_sd_esp_card_identity(cid));
    for (unsigned i = 0; i < sizeof cid; ++i) CHECK(cid[i] == 0x41u + i);
}

void check_poisoned_disk(bool write_pending = false)
{
    BYTE sector[512] = {};
    const auto reads = sector_reads;
    const auto writes = writes_by_card[0] + writes_by_card[1];
    uint8_t cid[16] = {};
    CHECK(!od_sd_esp_card_identity(cid));

    const auto cids = cid_reads;
    const auto inits = card_inits;
    const auto checks = status_checks;
    const auto csds = csd_reads;
    CHECK(od_sd_esp_io_failed() && !od_sd_esp_mounted_present());
    CHECK((disk_ops->status(0) & STA_NOINIT) != 0u);
    CHECK((disk_ops->init(0) & STA_NOINIT) != 0u);
    CHECK(!od_sd_esp_check_continuity());
    CHECK(disk_ops->read(0, sector, 2u, 1u) != RES_OK);
    CHECK(disk_ops->write(0, sector, 2u, 1u) != RES_OK);
    CHECK(disk_ops->ioctl(0, CTRL_SYNC, nullptr) != RES_OK);
    CHECK(sector_reads == reads && writes_by_card[0] + writes_by_card[1] == writes);
    CHECK(cid_reads == cids && card_inits == inits && status_checks == checks);
    CHECK(csd_reads == csds);

    CHECK(!od_sd_esp_finish());
    CHECK(discarded_mounts == 1u && before_unmounts == 0u);
    CHECK(!latch_armed && latch_disarms == 1u && !disk_registered && filesystem == nullptr);
    CHECK(sd_device == nullptr && !od_sd_esp_guarded());
    CHECK(sector_reads == reads && writes_by_card[0] + writes_by_card[1] == writes);
    CHECK(cid_reads == cids && card_inits == inits && status_checks == checks);
    CHECK(csd_reads == csds + (write_pending ? 1u : 0u));
}

void guard_replacement()
{
    BYTE sectors[2 * 512] = {};
    mount_guarded();
    uint64_t capacity;
    uint32_t serial;
    od_sd_esp_volume(capacity, serial);
    CHECK(serial == 123u && !write_protected);
    card_index = 1u;
    CHECK(disk_ops->write(0, sectors, 2u, 1u) != RES_OK);
    CHECK(writes_by_card[0] == 0u && writes_by_card[1] == 0u);
    check_poisoned_disk();

    // A fresh operation may choose the replacement after binding to its own CID.
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Upload) != nullptr);
    od_sd_esp_volume(capacity, serial);
    CHECK(serial == 123u && od_sd_esp_check_continuity() && card_inits == 2u);
    const auto cids = cid_reads;
    CHECK(disk_ops->write(0, sectors, 2u, 2u) == RES_OK);
    CHECK(writes_by_card[1] == 2u && last_write_sector == 3u && cid_reads == cids + 2u);
    od_sd_esp_yield();

    // The swap is between sectors of a single FatFs write.
    mount_guarded(od_sd_mount_intent::Modify);
    swap_after_write = true;
    CHECK(disk_ops->write(0, sectors, 2u, 2u) != RES_OK);
    CHECK(writes_by_card[0] == 1u && writes_by_card[1] == 0u && last_write_sector == 2u);
    check_poisoned_disk();

    mount_guarded();
    card_index = 1u;
    CHECK(!od_sd_esp_check_continuity());
    check_poisoned_disk();
}

void guard_edge()
{
    BYTE sector[512] = {};
    mount_guarded();
    equal_cid = true;
    const int present = fake_esp32_input_level;
    remove_and_return();
    CHECK(fake_esp32_input_level == present);
    CHECK(disk_ops->write(0, sector, 2u, 1u) != RES_OK);
    CHECK(writes_by_card[0] == 0u && writes_by_card[1] == 0u);
    check_poisoned_disk();

    // A removal during CMD10 revokes the transaction even if that read succeeds.
    mount_guarded();
    equal_cid = remove_after_cid = true;
    CHECK(disk_ops->write(0, sector, 2u, 1u) != RES_OK);
    CHECK(card_index == 1u && writes_by_card[0] == 0u && writes_by_card[1] == 0u);
    check_poisoned_disk();

    // An equal-CID removal after the last sector still revokes success.
    mount_guarded();
    equal_cid = swap_after_write = true;
    CHECK(disk_ops->write(0, sector, 2u, 1u) != RES_OK);
    CHECK(card_index == 1u && writes_by_card[0] == 1u && writes_by_card[1] == 0u);
    check_poisoned_disk();
}

void guard_mark_errors()
{
    BYTE sector[512] = {};
    for (auto intent : {od_sd_mount_intent::Modify, od_sd_mount_intent::Upload,
                        od_sd_mount_intent::ReadOnly}) {
        for (bool command : {false, true}) {
            if (intent == od_sd_mount_intent::ReadOnly) {
                setup();
                od_sd_esp_reload();
                CHECK(od_sd_esp_mount(intent) != nullptr);
            } else {
                mount_guarded(intent);
            }
            CHECK(od_sd_esp_begin_legacy_mark());
            command_error = command;
            sector_faults = 1u;
            sector_error = ESP_FAIL;
            CHECK(disk_ops->read(0, sector, 2u, 1u) == RES_ERROR && od_sd_esp_io_failed());
            command_error = false;
            const auto cids = cid_reads;
            CHECK(od_sd_esp_end_legacy_mark(true) && !od_sd_esp_io_failed() && cid_reads > cids);
            if (intent != od_sd_mount_intent::ReadOnly) {
                CHECK(disk_ops->write(0, sector, 2u, 1u) == RES_OK);
            }
            CHECK(od_sd_esp_finish());
        }
    }
    setup();
    volume_start = 8u;
    volume_sectors = 64u;
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Modify) != nullptr);
    CHECK(od_sd_esp_begin_legacy_mark());
    sector_faults = 1u;
    sector_error = ESP_FAIL;
    CHECK(disk_ops->read(0, sector, volume_start, 1u) == RES_ERROR);
    CHECK(od_sd_esp_end_legacy_mark(false));
    CHECK(disk_ops->write(0, sector, 0u, 1u) == RES_PARERR);
    CHECK(od_sd_esp_finish());

    for (unsigned fault = 0u; fault < 6u; ++fault) {
        mount_guarded();
        CHECK(od_sd_esp_begin_legacy_mark());
        sector_faults = 1u;
        sector_error = ESP_FAIL;
        CHECK(disk_ops->read(0, sector, 2u, 1u) == RES_ERROR);
        if (fault == 0u) ++latch_generation;
        if (fault == 1u) card_index = 1u;
        if (fault == 2u) cid_read_fails = true;
        if (fault == 3u) fail_mount = true;
        if (fault == 4u) --volume_sectors;
        if (fault == 5u) ++volume_start;
        CHECK(!od_sd_esp_end_legacy_mark(true));
        check_poisoned_disk();
    }
}

void guard_disk_errors()
{
    BYTE sectors[2 * 512] = {};
    mount_guarded();
    CHECK(disk_ops->ioctl(0, CTRL_SYNC, nullptr) == RES_OK);
    cid_read_fails = true;
    CHECK(disk_ops->ioctl(0, CTRL_SYNC, nullptr) != RES_OK);
    CHECK(writes_by_card[0] == 0u);
    check_poisoned_disk();

    mount_guarded();
    fail_sector_write = true;
    CHECK(disk_ops->write(0, sectors, 2u, 2u) != RES_OK && writes_by_card[0] == 1u);
    fail_sector_write = false;
    check_poisoned_disk(true);

    for (bool equal : {false, true}) {
        mount_guarded();
        equal_cid = equal;
        swap_during_retry = !equal;
        remove_during_retry = equal;
        sector_error = ESP_ERR_INVALID_CRC;
        sector_faults = 1u;
        const auto before = sector_reads;
        CHECK(disk_ops->read(0, sectors, 2u, 1u) != RES_OK);
        CHECK(card_index == 1u && sector_reads == before + 1u);
        check_poisoned_disk();
    }
}

void guard_config_reassignment()
{
    mount_guarded();
    uint8_t config[] = {0u};
    CHECK(!saveConfig(config, sizeof config));
    CHECK(config_save_calls == 0u && config_save_error == OD_ERR_CONFIG_WRITE_BUSY);
    CHECK(od_sd_esp_guarded() && latch_armed && !latch_disarm_attempted);

    latch_disarm_fails = true;
    CHECK(!clearStoredConfig());
    CHECK(config_clear_calls == 0u && globalConfig.loaded && latch_armed);
    CHECK(!saveConfig(config, sizeof config));
    CHECK(config_save_calls == 0u && config_save_error == OD_ERR_CONFIG_WRITE_FAILED);
    CHECK(!od_sd_esp_guarded() && latch_armed);
    CHECK(!loadGlobalConfig());
    CHECK(config_reads == 0u && globalConfig.loaded && latch_armed);

    configChangedBySecurityPolicy();
    serviceSecurityPolicyReload();
    CHECK(config_reads == 0u && globalConfig.loaded && latch_armed);
    latch_disarm_fails = false;
    CHECK(saveConfig(config, sizeof config));
    CHECK(config_save_calls == 1u && !latch_armed);
    serviceSecurityPolicyReload();
    CHECK(config_reads == 1u && !globalConfig.loaded && !latch_armed);
    serviceSecurityPolicyReload();
    CHECK(config_reads == 1u);
}

// A display lease holds the removal latch across its read mounts, keeps mounts that would arm their
// own out, and opens without a latch where the detect pin has none.
void guard_lease()
{
    setup();
    od_sd_esp_reload();
    CHECK(od_sd_esp_idle());
    CHECK(od_sd_esp_lease_latch_arm() && latch_armed && latch_arms == 1u);
    CHECK(!od_sd_esp_idle());
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Upload) == nullptr && latch_arms == 1u && latch_armed);
    CHECK(od_sd_esp_mount(od_sd_mount_intent::ReadOnly) != nullptr && !od_sd_esp_guarded());
    od_sd_esp_yield();
    CHECK(latch_armed && od_sd_esp_lease_latched() && od_sd_esp_card_present_now());
    ++latch_generation;
    CHECK(!od_sd_esp_lease_latch_current() && !od_sd_esp_card_present_now());
    CHECK(od_sd_esp_lease_latch_release() && !latch_armed && latch_disarms == 1u && od_sd_esp_idle());

    setup();
    guard_pin_available = false;
    od_sd_esp_reload();
    CHECK(od_sd_esp_lease_latch_arm() && !latch_armed && latch_arms == 0u);
    CHECK(!od_sd_esp_lease_latched() && od_sd_esp_lease_latch_current() && od_sd_esp_lease_latch_release());
}

void guard_reload()
{
    setup();
    globalConfig.displays[0].reset_pin = 12;
    od_sd_esp_reload();
    reserved_gpio = UINT64_C(1) << 19;
    CHECK(od_sd_esp_lease_latch_arm());
    CHECK(od_sd_esp_mount(false) != nullptr);
    CHECK(od_sd_esp_finish());

    const uint8_t timer[] = {0, 0xB2, 10, 0, 10, OD_TRIG_TIMER, 1, 0, 1, 1,
                             OD_ACTION_EFF_DISPLAY_SHUFFLE, 0, 0, 0};
    uint8_t config[5 + sizeof(DisplayConfig) + 2 + sizeof reterminal_sd + sizeof timer + 2] =
        {0, 0, 1, 0, 0x20};
    std::memcpy(config + 5, &globalConfig.displays[0], sizeof(DisplayConfig));
    constexpr size_t flash = 5 + sizeof(DisplayConfig);
    config[flash + 1] = 0x2B;
    std::memcpy(config + flash + 2, reterminal_sd, sizeof reterminal_sd);
    std::memcpy(config + flash + 2 + sizeof reterminal_sd, timer, sizeof timer);
    const auto crc = od_config_tlv_crc16(od_span_make(config, sizeof config - 2));
    config[sizeof config - 2] = static_cast<uint8_t>(crc);
    config[sizeof config - 1] = static_cast<uint8_t>(crc >> 8);
    CHECK(saveConfig(config, sizeof config) && loadGlobalConfig());
    CHECK(!latch_armed && reserved_gpio == (UINT64_C(1) << 19));
    bool absent = true;
    CHECK(od_sd_esp_mount(false, &absent) != nullptr && !absent && card_inits == 2u);
    CHECK(od_sd_esp_finish());
    const auto before_panel = cmd0s;
    CHECK(od_drive_app_panel_up(&globalConfig.displays[0]));
    CHECK(cmd0s_at_panel_open == before_panel + 2u && fake_esp32_pin_level(16) == 1);
    epdSessionForceOff();

    reserved_gpio |= UINT64_C(1) << 15;
    CHECK(loadGlobalConfig());
    CHECK(od_sd_esp_mount(false, &absent) == nullptr && !absent);
    CHECK(!od_sd_esp_guard_available());
}

void guard_lifecycle()
{
    mount_guarded();
    dirty_cleanup = true;
    const auto cids = cid_reads;
    CHECK(od_sd_esp_finish());
    CHECK(before_unmounts == 1u && discarded_mounts == 0u && writes_by_card[0] == 1u);
    CHECK(cid_reads > cids && !latch_armed && latch_disarms == 1u && !disk_registered);
    od_sd_esp_hold_for_sleep();
    CHECK(!latch_armed);
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Modify) != nullptr && latch_arms == 2u);
    od_sd_esp_discard();
    CHECK(before_unmounts == 1u && discarded_mounts == 1u && writes_by_card[0] == 1u);
    CHECK(!latch_armed && latch_disarms == 2u && !disk_registered && sd_device == nullptr);

    mount_guarded();
    dirty_cleanup = true;
    power_cut_discard = true;
    od_sd_esp_discard_for_power_cut();
    power_cut_discard = false;
    CHECK(!od_sd_esp_guarded() && !disk_registered && filesystem == nullptr && sd_device == nullptr);
    CHECK(before_unmounts == 0u && discarded_mounts == 1u && writes_by_card[0] == 0u);
    CHECK(latch_armed && !latch_disarm_attempted && latch_disarms == 0u);
    latch_disarm_fails = true;
    CHECK(!od_sd_esp_guard_quiesce() && latch_armed);
    latch_disarm_fails = false;
    CHECK(od_sd_esp_guard_quiesce() && !latch_armed && latch_disarms == 1u);

    mount_guarded();
    latch_disarm_fails = true;
    CHECK(!od_sd_esp_finish());
    CHECK(latch_armed && latch_disarm_attempted && latch_disarms == 0u);
    CHECK(!disk_registered && filesystem == nullptr && sd_device == nullptr);
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Modify) == nullptr);
    CHECK(latch_arms == 1u && card_inits == 1u && !od_sd_esp_guard_quiesce());
    latch_disarm_fails = false;
    CHECK(od_sd_esp_guard_quiesce());
    CHECK(!latch_armed && latch_disarms == 1u);
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Modify) != nullptr && latch_arms == 2u);
    od_sd_esp_yield();

    // Without a latch-capable detect pin the mount is guarded by the card ID and detect samples.
    setup();
    guard_pin_available = false;
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Modify) != nullptr && od_sd_esp_guarded());
    CHECK(latch_arms == 0u && !latch_armed && cid_reads == 2u);
    {
        BYTE pulled[512] = {};
        fake_esp32_input_level = !fake_esp32_input_level;
        CHECK(disk_ops->write(0, pulled, 2u, 1u) != RES_OK && writes_by_card[0] == 0u);
        fake_esp32_input_level = !fake_esp32_input_level;
    }
    od_sd_esp_yield();

    setup();
    guard_expected = latch_arm_fails = true;
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Modify) == nullptr);
    CHECK(latch_arms == 1u && !latch_armed && card_inits == 0u && cid_reads == 0u);

    setup();
    guard_expected = cid_read_fails = true;
    od_sd_esp_reload();
    bool no_store = true;
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Modify, &no_store) == nullptr && !no_store);
    CHECK(latch_disarms == 1u && !latch_armed && !disk_registered);
    CHECK(cid_reads == 1u && sector_reads == 0u && writes_by_card[0] == 0u);

    setup();
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(od_sd_mount_intent::ReadOnly) != nullptr && !od_sd_esp_guarded());
    BYTE sector[512] = {};
    CHECK(disk_ops->write(0, sector, 2u, 1u) != RES_OK);
    CHECK(latch_arms == 0u && cid_reads == 1u && writes_by_card[0] == 0u);
    uint8_t cid[16] = {};
    CHECK(od_sd_esp_card_identity(cid));
    for (unsigned i = 0; i < sizeof cid; ++i) CHECK(cid[i] == 0x41u + i);
    od_sd_esp_yield();

    guard_config_reassignment();
}
#endif

void policy_reload()
{
    setup();
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(true) != nullptr);
    configChangedBySecurityPolicy();
    serviceSecurityPolicyReload();
    CHECK(config_reads == 0u && globalConfig.loaded && od_sd_esp_transaction_active());
    uint8_t config[] = {0u};
    CHECK(!saveConfig(config, sizeof config));
    CHECK(config_save_calls == 0u && config_save_error == OD_ERR_CONFIG_WRITE_BUSY);
    CHECK(od_sd_esp_transaction_active());
    od_sd_esp_yield();

    CHECK(od_sd_esp_mount(false) != nullptr);
    fail_bus_release = true;
    wifiConfigured = true;
    serviceSecurityPolicyReload();
    CHECK(!loadGlobalConfig());
    CHECK(!clearStoredConfig());
    CHECK(!saveConfig(config, sizeof config));
    CHECK(config_reads == 0u && config_save_calls == 0u && config_clear_calls == 0u);
    CHECK(config_save_error == OD_ERR_CONFIG_WRITE_FAILED);
    CHECK(globalConfig.loaded && wifiConfigured && !od_sd_esp_transaction_active());

    // A config read sends from the buffer that the reload fills.
    fail_bus_release = false;
    config_read_active = true;
    serviceSecurityPolicyReload();
    CHECK(config_reads == 0u && globalConfig.loaded);
    config_read_active = false;

    // The settings can be gone: a warm panel goes off while its pins are known.
    const auto old_pin = globalConfig.system_config.pwr_pin;
    pwrmgmState = kWarm;
    serviceSecurityPolicyReload();
    CHECK(config_reads == 1u && !globalConfig.loaded);
    CHECK(rail_offs == 1u && pwrmgmState == kOff && rail_off_pin == old_pin);
    serviceSecurityPolicyReload();
    CHECK(config_reads == 1u);
}

void config_clear()
{
    setup(sticky_sd);
    const auto old_pin = globalConfig.system_config.pwr_pin;
    pwrmgmState = kWarm;
    globalConfig.security_loaded = true;
    globalConfig.security.flags = OD_SECURITY_FLAG_RESET_PIN_ENABLED | OD_SECURITY_FLAG_RESET_PIN_PULLUP;
    globalConfig.security.reset_pin = 14;
    const auto security = globalConfig.security;
    config_clear_fails = true;
    CHECK(!clearStoredConfig());
    CHECK(config_clear_calls == 1u && rail_offs == 0u && pwrmgmState == kWarm);
    CHECK(globalConfig.security_loaded && globalConfig.security.flags == security.flags);
    CHECK(globalConfig.loaded && globalConfig.display_count == 1u);
    CHECK(globalConfig.system_config.pwr_pin == old_pin);

    config_clear_fails = false;
    CHECK(clearStoredConfig());
    CHECK(config_clear_calls == 2u && rail_offs == 1u && pwrmgmState == kOff);
    CHECK(rail_off_pin == old_pin);
    CHECK(!globalConfig.loaded && globalConfig.display_count == 0u);
    CHECK(!globalConfig.security_loaded && !globalConfig.security.flags);

    // A claimed owner can send two clears in one RX drain, before the policy reload.
    setup(sticky_sd);
    claim_state = OD_SEC2_CLAIMED;
    globalConfig.security = security;
    globalConfig.security_loaded = true;
    for (int i = 0; i < 2; ++i) {
        CHECK(clearStoredConfig());
        CHECK(!globalConfig.loaded && globalConfig.display_count == 0u);
        CHECK(globalConfig.security_loaded && globalConfig.security.flags == security.flags);
        CHECK(globalConfig.security.reset_pin == security.reset_pin);
    }
    CHECK(config_reads == 0u);
}

void wifi_password()
{
    setup();
    WifiConfig wifi = {};
    const auto loaded = [&wifi]() -> const char * {
        saved_config[0] = saved_config[1] = saved_config[3] = 0u;
        saved_config[2] = 1u;
        saved_config[4] = 0x26u;
        std::memcpy(saved_config + 5, &wifi, sizeof wifi);
        saved_len = 5u + sizeof wifi + OD_CFG_TLV_CRC_LEN;
        CHECK(loadGlobalConfig());
        return wifiPassword;
    };
    wifi.ssid[0] = 'N';
    std::memset(wifi.password, 'p', 31u);
    CHECK(std::strlen(loaded()) == 31u);
    wifi.password_ext[0] = 'q';                       // no part of a password with an end before it
    CHECK(std::strlen(loaded()) == 31u);
    wifi.password[31] = 'p';
    CHECK(std::strlen(loaded()) == 33u && wifiPassword[32] == 'q');
    std::memset(wifi.password_ext, 'q', sizeof wifi.password_ext);
    CHECK(std::strlen(loaded()) == 61u && wifiPassword[31] == 'p' && wifiPassword[60] == 'q');
    std::memset(wifi.password_ext, 0, sizeof wifi.password_ext);
    CHECK(std::strlen(loaded()) == 32u);
}

void detect()
{
    // Test either asserted level with either pull source.
    for (bool active_high : {false, true}) {
        for (bool external : {false, true}) {
            setup(external ? reterminal_sd : sticky_sd);
            auto &sd = globalConfig.flash_configs[0];
            if (active_high) sd.flags |= OD_FLASH_FLAG_CD_ACTIVE_HIGH;
            od_sd_esp_reload();
            fake_esp32_input_level = !active_high;
            CHECK(od_sd_esp_mount(false) == nullptr);
            CHECK(card_inits == 0 && clocks == 0 && fake_esp32_gpio_reads == 1);
            CHECK(fake_esp32_pull_at_read == (external ? GPIO_FLOATING :
                                            active_high ? GPIO_PULLDOWN_ONLY : GPIO_PULLUP_ONLY));
            if (!external) CHECK(fake_esp32_floating_pin == sd.card_detect_pin);
            fake_esp32_input_level = active_high;
            CHECK(od_sd_esp_mount(false) != nullptr);
            CHECK(detect_reads_before_clock == 2 && card_inits == 1);
            od_sd_esp_yield();
        }
    }

    setup(sticky_sd);
    od_sd_esp_reload();
    const auto changes = od_sd_esp_card_changes();
#if OD_ESP32_STORE_COEXISTENCE
    // Insertions count the pin settling on a card, the first settled sample included.
    const auto insertions = od_sd_esp_card_insertions();
#endif
    od_sd_esp_poll(999);
    CHECK(fake_esp32_gpio_reads == 0);
    od_sd_esp_poll(1000);
    od_sd_esp_poll(1001);
    od_sd_esp_poll(2000);
    CHECK(fake_esp32_gpio_reads == 2 && fake_esp32_floating_pin == 11);
#if OD_ESP32_STORE_COEXISTENCE
    CHECK(od_sd_esp_card_insertions() == insertions + 1u);
#endif
    fake_esp32_input_level = 1;
    od_sd_esp_poll(3000);
    fake_esp32_input_level = 0;
    od_sd_esp_poll(4000);
    fake_esp32_input_level = 1;
    od_sd_esp_poll(5000);
    CHECK(od_sd_esp_card_changes() == changes);
    od_sd_esp_poll(6000);
    od_sd_esp_poll(7000);
    CHECK(od_sd_esp_card_changes() == changes + 1);
#if OD_ESP32_STORE_COEXISTENCE
    CHECK(od_sd_esp_card_insertions() == insertions + 1u);
#endif
    fake_esp32_input_level = 0;
    od_sd_esp_poll(8000);
#if OD_ESP32_STORE_COEXISTENCE
    CHECK(od_sd_esp_card_insertions() == insertions + 1u);
#endif
    od_sd_esp_poll(9000);
    CHECK(od_sd_esp_card_changes() == changes + 1);
#if OD_ESP32_STORE_COEXISTENCE
    CHECK(od_sd_esp_card_insertions() == insertions + 2u);
#endif
    // The slot is empty only between two polls, but an access finds it so.
    fake_esp32_input_level = 1;
    CHECK(od_sd_esp_mount(false) == nullptr);
    CHECK(od_sd_esp_card_changes() == changes + 2);
    fake_esp32_input_level = 0;
    od_sd_esp_poll(10000);
    od_sd_esp_poll(11000);
    CHECK(od_sd_esp_card_changes() == changes + 2);
#if OD_ESP32_STORE_COEXISTENCE
    CHECK(od_sd_esp_card_insertions() == insertions + 3u);
#endif
}

void panel()
{
    setup();
    panel_probe = PanelProbe::Immediate;
    od_sd_esp_reload();
    const auto &socket = globalConfig.flash_configs[0];
    observed_power_pin = socket.power_pin;
    for (unsigned session = 1; session <= 2; ++session) {
        const unsigned start = fake_esp32_gpio_write_count;
        const auto before = now_ms;
        CHECK(displayRailAcquire());
        CHECK(now_ms - before == 30u);
        CHECK(cmd0s == 2 * session && card_inits == 0 && power_at_clock == 1);
        const unsigned power = first_gpio_write(start, socket.power_pin, true);
        CHECK(first_gpio_write(start, socket.cs_pin, true) < power);
        CHECK(power + 1 < fake_esp32_gpio_write_count && fake_esp32_gpio_writes[power + 1].delay_ms == 10);
        CHECK(fake_esp32_pin_level(socket.power_pin) == 1 && fake_esp32_pin_level(socket.cs_pin) == 1);
        if (session == 1) displayRailRelease(true);
        else epdSessionForceOff();
        CHECK(fake_esp32_pin_level(socket.power_pin) == 0 && fake_esp32_pin_level(socket.cs_pin) == 0);
    }
    silent_socket = true;
    CHECK(displayRailAcquire());
    CHECK(fake_esp32_pin_level(socket.power_pin) == 1 && fake_esp32_pin_level(socket.cs_pin) == 1);
    displayRailRelease(true);
    fake_esp32_input_level = 1;
    CHECK(displayRailAcquire());
    CHECK(cmd0s == 8 && fake_esp32_pin_level(socket.power_pin) == 0);
    epdSessionForceOff();

    for (unsigned i = 0; i < 6; ++i) {
        setup(i == 0 ? sticky_sd : reterminal_sd);
        auto &d = globalConfig.displays[0];
        auto &sd = globalConfig.flash_configs[0];
        if (i == 1) globalConfig.system_config.pwr_pin = d.dc_pin;
        if (i == 2) sd.power_active = 0;
        if (i == 4) {
            controller.cls = OD_CTRL_CLASS_IT8951;
            controller.miso_pin = sd.miso_pin;
            controller.en_pin = 11;
            controller.ite_en_pin = 21;
            d.dc_pin = sd.miso_pin;
            sd.power_pin = 39;
        }
        if (i == 5) {
            d.cs_pin_2 = 2;
            globalConfig.system_config.pwr_pin = 12;
        }
        observed_power_pin = sd.power_pin;
        od_sd_esp_reload();
        if (i == 0) {
            CHECK(fake_esp32_pin_level(10) == 0 && fake_esp32_pin_level(8) == 0);
        }
        displayRailAcquire();
        pwrmgmState = kWarm;
        const unsigned mount_start = fake_esp32_gpio_write_count;
        CHECK(od_sd_esp_mount(false) != nullptr);
        CHECK(pwrmgmState == kOff && rail_offs == 1);
        CHECK(power_at_clock == sd.power_active);
        const unsigned power_on = first_gpio_write(mount_start, sd.power_pin, sd.power_active);
        const unsigned cs_high = first_gpio_write(mount_start, sd.cs_pin, true);
        CHECK(power_on < cs_high && cs_high < fake_esp32_gpio_write_count);
        unsigned delay = power_on + 1;
        while (delay < cs_high && fake_esp32_gpio_writes[delay].delay_ms < 10) ++delay;
        CHECK(delay < cs_high);
        // Only the native panel keeps CS low. A panel without supply must not load the card's lines.
        CHECK(panel_cs_level == (i != 4));
        CHECK(fake_esp32_pin_level(d.cs_pin) == (i != 4));
        if (i == 4) {
            CHECK(fake_esp32_pin_level(11) == 0 && fake_esp32_pin_level(21) == 0);
        }
        if (i == 5) CHECK(panel_cs2_level == 1);
        od_sd_esp_yield();
        CHECK(fake_esp32_pin_level(d.cs_pin) == (i >= 1 && i <= 3));
        if (i == 5) CHECK(fake_esp32_pin_level(d.cs_pin_2) == 0);
        check_parked(sd);
        displayRailAcquire();
        CHECK(fake_esp32_pin_mode(sd.miso_pin) == GPIO_MODE_INPUT);
        CHECK(pwrmgmState == kActive);
    }

    // Neither unwired sentinel drives a supply pin or enables detect.
    for (uint8_t unwired : {0, 0xff}) {
        setup(unswitched_sd);
        auto &sd = globalConfig.flash_configs[0];
        sd.power_pin = sd.card_detect_pin = unwired;
        sd.power_active = 255;
        sd.flags = OD_FLASH_FLAG_CD_ACTIVE_HIGH | OD_FLASH_FLAG_CD_EXT_PULL;
        od_sd_esp_reload();
        od_sd_esp_poll(10000);
        CHECK(fake_esp32_gpio_reads == 0);
        CHECK(od_drive_app_panel_up(&globalConfig.displays[0]));
        CHECK(cmd0s == 2 && cmd0s_at_panel_open == 2 && clocks >= 160 && panel_sessions == 1);
        CHECK(fake_esp32_pin_level(sd.cs_pin) == 1 && fake_esp32_pin_level(0) == -1);
        CHECK(od_drive_app_panel_up(&globalConfig.displays[0]));
        CHECK(cmd0s == 4 && cmd0s_at_panel_open == 4 && panel_sessions == 2);
        CHECK(od_sd_esp_mount(false) != nullptr);
        od_sd_esp_yield();
        check_parked(sd);
    }

    setup();
    auto &sd = globalConfig.flash_configs[0];
    sd.power_pin = OD_PIN_UNUSED;
    od_sd_esp_reload();
    CHECK(od_drive_app_panel_up(&globalConfig.displays[0]));
    CHECK(cmd0s == 2);
    CHECK(od_drive_app_panel_up(&globalConfig.displays[0]));
    CHECK(cmd0s == 2);
    fake_esp32_input_level = 1;
    od_sd_esp_poll(1000);
    od_sd_esp_poll(2000);
    fake_esp32_input_level = 0;
    od_sd_esp_poll(3000);
    od_sd_esp_poll(4000);
    // A card that answers wrongly is asked again before every picture.
    expected_idle_r1 = 0;
    CHECK(od_drive_app_panel_up(&globalConfig.displays[0]));
    CHECK(cmd0s == 4 && panel_sessions == 3);
    CHECK(fake_esp32_pin_level(sd.cs_pin) == 1);
    expected_idle_r1 = SD_SPI_R1_IDLE_STATE;
    CHECK(od_drive_app_panel_up(&globalConfig.displays[0]));
    CHECK(cmd0s == 6 && panel_sessions == 4);

    setup(unswitched_sd);
    silent_socket = true;
    od_sd_esp_reload();
    CHECK(od_drive_app_panel_up(&globalConfig.displays[0]));
    CHECK(cmd0s == 2 && panel_sessions == 1);

    setup(unswitched_sd);
    controller.cls = OD_CTRL_CLASS_IT8951;
    controller.en_pin = 11;
    controller.ite_en_pin = 21;
    globalConfig.displays[0].dc_pin = 8;
    od_sd_esp_reload();
    pwrmgmState = kWarm;
    displayRailAcquire();
    CHECK(native_sleeps == 0 && rail_offs == 1 && cmd0s == 2);
    CHECK(fake_esp32_pin_level(11) == 0 && fake_esp32_pin_level(21) == 0);
    epdSessionForceOff();
    CHECK(native_sleeps == 1);

    displayRailAcquire();
    pwrmgmState = kWarm;
    CHECK(od_sd_esp_mount(false) != nullptr);
    CHECK(native_sleeps == 1 && pwrmgmState == kOff);
    od_sd_esp_yield();
}

void setup_e1003()
{
    setup(reterminal_sd);
    auto &sd = globalConfig.flash_configs[0];
    controller.cls = OD_CTRL_CLASS_IT8951;
    controller.miso_pin = globalConfig.displays[0].dc_pin = sd.miso_pin;
    controller.en_pin = 11;
    controller.ite_en_pin = 21;
    sd.power_pin = 39;
}

// A card in the socket hears the panel's clock and data: it is powered, in SPI idle and deselected
// from before the panel gets its supply until it loses it.
void panel_with_card()
{
    enum Board { Sticky, E1003, E1001 };
    for (const auto board : {Sticky, E1003, E1001}) {
        if (board == E1003) setup_e1003();
        else setup(board == Sticky ? sticky_sd : reterminal_sd);
        const auto &sd = globalConfig.flash_configs[0];
        globalConfig.power_option.screen_timeout_seconds = 30;
        const auto socket_is = [&sd](bool ready) {
            return fake_esp32_pin_level(sd.power_pin) == ready && fake_esp32_pin_level(sd.cs_pin) == ready;
        };
        const auto look = [](bool card, unsigned times) {
            fake_esp32_input_level = !card;
            while (times--) od_sd_esp_poll(now_ms += 1000);
        };
        const auto bus_kept_since = [&sd](unsigned start) {
            return first_gpio_write(start, sd.sck_pin, false) == fake_esp32_gpio_write_count &&
                   first_gpio_write(start, sd.mosi_pin, false) == fake_esp32_gpio_write_count;
        };
        od_sd_esp_reload();
        CHECK(displayRailAcquire());
        CHECK(cmd0s == 2 && socket_is(true));

        // A panel that is kept on for the next picture keeps the card ready, too.
        unsigned start = fake_esp32_gpio_write_count;
        displayRailRelease(true);
        CHECK(pwrmgmState == kWarm && socket_is(true));
        CHECK(displayRailAcquire());
        CHECK(pwrmgmState == kActive && cmd0s == 2 && socket_is(true) && bus_kept_since(start));

        // The card is taken out: the socket loses its supply, the panel does not.
        displayRailRelease(true);
        fake_esp32_input_level = 1;
        CHECK(displayRailAcquire());
        CHECK(cmd0s == 2 && socket_is(false) && bus_kept_since(start));
        CHECK(rail_offs == 0 && native_sleeps == 0);

        // A new card is made ready while the panel is off.
        displayRailRelease(true);
        fake_esp32_input_level = 0;
        CHECK(displayRailAcquire());
        CHECK(rail_offs == 1 && cmd0s == 4 && socket_is(true));

        // So is one that took the place of another between two pictures.
        displayRailRelease(true);
        look(false, 1);
        look(true, 1);
        CHECK(displayRailAcquire());
        CHECK(rail_offs == 2 && cmd0s == 6 && socket_is(true));

        // Once is enough for a card that comes just before a picture.
        displayRailRelease(true);
        look(false, 2);
        fake_esp32_input_level = 0;
        CHECK(displayRailAcquire());
        displayRailRelease(true);
        look(true, 2);
        CHECK(displayRailAcquire());
        CHECK(rail_offs == 3 && cmd0s == 8 && socket_is(true));

        displayRailRelease(true);
        now_ms = pwrmgmOffDeadlineMs;
        epdSessionTick();
        CHECK(pwrmgmState == kOff && socket_is(false));

        // A card that does not answer keeps its supply as well and does not stop the picture. It is
        // asked again before the next one.
        silent_socket = true;
        CHECK(displayRailAcquire());
        CHECK(cmd0s == 12 && socket_is(true));
        displayRailRelease(true);
        silent_socket = false;
        CHECK(displayRailAcquire());
        CHECK(cmd0s == 14 && socket_is(true));
        displayRailRelease(true);
        CHECK(displayRailAcquire());
        CHECK(cmd0s == 14 && socket_is(true));
    }

    const struct { PanelProbe probe; bool detect; } cases[] = {
        {PanelProbe::LateIdle, true}, {PanelProbe::LateIdle, false},
        {PanelProbe::NonIdleThenSilent, false}, {PanelProbe::Silent, false},
    };
    for (auto [probe, detect] : cases) {
        setup();
        auto &sd = globalConfig.flash_configs[0];
        if (!detect) sd.card_detect_pin = OD_PIN_UNUSED;
        globalConfig.power_option.screen_timeout_seconds = 30;
        now_ms = probe_start_ms;
        panel_probe = probe;
        silent_socket = probe != PanelProbe::LateIdle;
        od_sd_esp_reload();
        CHECK(displayRailAcquire());
        CHECK(cmd0s == 4 && now_ms - probe_start_ms == 320u);
        const bool answered = probe != PanelProbe::Silent;
        CHECK(fake_esp32_pin_level(sd.power_pin) == answered);
        CHECK(fake_esp32_pin_level(sd.cs_pin) == answered);
        if (detect) {
            displayRailRelease(true);
            CHECK(pwrmgmState == kWarm);
            CHECK(displayRailAcquire());
            CHECK(cmd0s == 4);
        }
    }
}

// The controller of an E1003 draws a fast picture over the one it remembers. A new card restarts
// the panel, and it forgets: a rectangle is refused then, a whole picture gets a full refresh.
void fast_picture_with_new_card()
{
    enum Answer { Refused, Full, Fast };
    for (const bool rectangle : {true, false}) {
        setup_e1003();
        globalConfig.power_option.screen_timeout_seconds = 30;
        fake_esp32_input_level = 1;
        od_sd_esp_reload();
        const Answer forgotten = rectangle ? Refused : Full;
        const auto ask = [rectangle] {
            uint8_t waveform = OD_IT8951_WAVE_DU;
            if (!od_drive_app_native_ready(&waveform, true, false, !rectangle)) return Refused;
            return waveform == OD_IT8951_WAVE_DU ? Fast : Full;
        };
        const auto draw = [] {
            CHECK(displayRailAcquire());
            glass_known = true;
            displayRailRelease(true);
        };

        // The question does not switch a panel on.
        CHECK(ask() == forgotten && pwrmgmState == kOff);
        draw();
        fake_esp32_input_level = 0;
        CHECK(ask() == forgotten);
        if (rectangle) CHECK(pwrmgmState == kWarm);

        // The card stays: the panel is not restarted, and the next picture is a fast one.
        draw();
        CHECK(ask() == Fast && rail_offs == 1);
    }
}

void sleep()
{
    for (bool active_high : {false, true}) {
        for (bool listed : {false, true}) {
            setup();
            auto &sd = globalConfig.flash_configs[0];
            sd.power_active = active_high;
            od_sd_esp_reload();
            auto &sys = globalConfig.system_config;
            if (listed) {
                sys.sleep_hold_pins[0] = sd.power_pin;
                sys.sleep_hold_pins[1] = sd.cs_pin;
                sys.sleep_hold_high = active_high ? 3 : 2;
            }
            for (uint8_t i = 0; i < OD_SLEEP_HOLD_MAX; ++i) {
                uint8_t pin;
                bool high;
                if (!od_sleep_hold_entry(&sys, i, &pin, &high)) continue;
                od_hal_gpio_config_output(pin, high);
                gpio_hold_en(pin);
            }
            od_sd_esp_hold_for_sleep();
            CHECK(fake_esp32_pin_held(sd.power_pin) && fake_esp32_pin_level(sd.power_pin) == !active_high);
            CHECK(fake_esp32_pin_held(sd.cs_pin) && fake_esp32_pin_level(sd.cs_pin) == 0);
            fake_esp32_wake();
            od_sd_esp_reload();
            CHECK(!fake_esp32_pin_held(sd.power_pin) && !fake_esp32_pin_held(sd.cs_pin));
            CHECK(fake_esp32_output_level_at_release(sd.power_pin) == !active_high);
            CHECK(fake_esp32_output_level_at_release(sd.cs_pin) == 0);
        }
    }

    setup(unswitched_sd);
    od_sd_esp_reload();
    const auto &sd = globalConfig.flash_configs[0];
    od_hal_gpio_config_output(sd.cs_pin, false);
    gpio_hold_en(sd.cs_pin);
    od_sd_esp_hold_for_sleep();
    CHECK(fake_esp32_pin_held(sd.cs_pin) && fake_esp32_pin_level(sd.cs_pin) == 1);
    fake_esp32_wake();
    od_sd_esp_reload();
    CHECK(!fake_esp32_pin_held(sd.cs_pin) && fake_esp32_output_level_at_release(sd.cs_pin) == 1);
}

void shutdown_retry(bool &fault, std::initializer_list<ShutdownStep> attempted,
                    std::initializer_list<ShutdownStep> resumed)
{
    setup();
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(true) != nullptr);
    const auto &sd = globalConfig.flash_configs[0];
    CHECK(!od_sd_esp_idle());
    dirty_file = true;
    fault = true;
    start_shutdown_trace();
    CHECK(!od_sd_esp_finish());
    expect_shutdown(attempted);
    CHECK(!od_sd_esp_idle());
    CHECK(fake_esp32_pin_level(sd.power_pin) == sd.power_active);
    CHECK(!od_sd_esp_prepare_panel());
    CHECK(od_sd_esp_mount(false) == nullptr && card_inits == 1u);
    od_sd_esp_hold_for_sleep();
    CHECK(!fake_esp32_pin_held(sd.power_pin) && !fake_esp32_pin_held(sd.cs_pin));
    CHECK(fake_esp32_pin_level(sd.power_pin) == sd.power_active);

    fault = false;
    start_shutdown_trace();
    CHECK(od_sd_esp_quiesce());
    expect_shutdown(resumed);
    CHECK(before_unmounts == 1u && !od_sd_esp_transaction_active() && od_sd_esp_idle());
    check_parked(sd);
}

void shutdown_silent_socket()
{
    using Step = ShutdownStep;
    setup();
    auto &sd = globalConfig.flash_configs[0];
    sd.card_detect_pin = OD_PIN_UNUSED;
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(true) != nullptr);
    BYTE sector[512] = {};
    fail_sector_write = true;
    csd_reply = CsdReply::Timeout;
    CHECK(disk_ops->write(0u, sector, volume_start + 2u, 1u) == RES_ERROR);
    const auto probes = csd_reads;
    const auto detect_reads = fake_esp32_gpio_reads;
    start_shutdown_trace();

    for (uint32_t interval = 0u; interval < 4u; ++interval) {
        const uint32_t start = interval * 1000u;
        const auto expected = probes + (interval < 3u ? interval + 1u : 3u);
        now_ms = start;
        if (interval % 2u == 0u) CHECK(!od_sd_esp_finish());
        else od_sd_esp_poll(now_ms);
        CHECK(csd_reads == expected);
        for (const auto offset : {0u, 1u, 999u}) {
            now_ms = start + offset;
            CHECK(!od_sd_esp_finish() && !od_sd_esp_quiesce());
            CHECK(!od_sd_esp_prepare_panel());
            CHECK(od_sd_esp_mount(false) == nullptr);
            od_sd_esp_hold_for_sleep();
            od_sd_esp_poll(now_ms);
        }
        CHECK(csd_reads == expected);
        CHECK(sd_device != nullptr && disk_registered && filesystem != nullptr);
        CHECK(card_inits == 1u && fake_esp32_gpio_reads == detect_reads);
        CHECK(fake_esp32_pin_level(sd.power_pin) == sd.power_active);
        CHECK(!fake_esp32_pin_held(sd.power_pin) && !fake_esp32_pin_held(sd.cs_pin));
    }
    now_ms = 10000u;
    od_sd_esp_poll(now_ms);
    CHECK(!od_sd_esp_quiesce() && csd_reads == probes + 3u);
    CHECK(od_sd_esp_mount(false) == nullptr && csd_reads == probes + 4u);
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Upload) == nullptr && csd_reads == probes + 4u);
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Modify) == nullptr && csd_reads == probes + 4u);
    expect_shutdown({Step::Discard});
    CHECK(before_unmounts == 0u && discarded_mounts == 1u);

    fail_sector_write = false;
    csd_reply = CsdReply::Valid;
    now_ms = 14999u;
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Upload) == nullptr && csd_reads == probes + 4u);
    now_ms = 15000u;
    od_sd_esp_poll(now_ms);
    CHECK(!od_sd_esp_quiesce() && csd_reads == probes + 4u);
    start_shutdown_trace();
    CHECK(od_sd_esp_mount(false) == nullptr && csd_reads == probes + 5u);
    expect_shutdown({Step::Unmount, Step::Unregister, Step::Detach, Step::ReleaseBus, Step::PowerOff});
    check_parked(sd);
    CHECK(od_sd_esp_mount(false) != nullptr && card_inits == 2u);
    CHECK(od_sd_esp_finish());
}

void shutdown()
{
    using Step = ShutdownStep;
    for (unsigned socket = 0u; socket < 3u; ++socket) {
        const bool switched = socket != 2u;
        setup(switched ? reterminal_sd : unswitched_sd);
        auto &sd = globalConfig.flash_configs[0];
        if (switched) sd.power_active = socket == 0u;
        od_sd_esp_reload();
        CHECK(od_sd_esp_mount(true) != nullptr);
        dirty_file = true;
        start_shutdown_trace();
        CHECK(od_sd_esp_finish());
        if (switched) {
            expect_shutdown({Step::Flush, Step::Close, Step::Unmount, Step::Unregister,
                             Step::Detach, Step::ReleaseBus, Step::PowerOff});
        } else {
            expect_shutdown({Step::Flush, Step::Close, Step::Unmount, Step::Unregister,
                             Step::Detach, Step::ReleaseBus});
        }
        CHECK(before_unmounts == 1u && !od_sd_esp_transaction_active());
        check_parked(sd);
    }

    shutdown_retry(fail_unmount,
                   {Step::Flush, Step::Close, Step::Unmount},
                   {Step::Unmount, Step::Unregister, Step::Detach, Step::ReleaseBus, Step::PowerOff});
    shutdown_retry(fail_detach,
                   {Step::Flush, Step::Close, Step::Unmount, Step::Unregister, Step::Detach},
                   {Step::Detach, Step::ReleaseBus, Step::PowerOff});
    shutdown_retry(fail_bus_release,
                   {Step::Flush, Step::Close, Step::Unmount, Step::Unregister,
                    Step::Detach, Step::ReleaseBus},
                   {Step::ReleaseBus, Step::PowerOff});

    setup(unswitched_sd);
    od_sd_esp_reload();
    fail_bus_release = true;
    start_shutdown_trace();
    CHECK(!od_drive_app_panel_up(&globalConfig.displays[0]));
    expect_shutdown({Step::Detach, Step::ReleaseBus});
    CHECK(panel_sessions == 0u && cmd0s == 2u);
    CHECK(od_sd_esp_mount(false) == nullptr && card_inits == 0u);
    fail_bus_release = false;
    start_shutdown_trace();
    CHECK(od_sd_esp_quiesce());
    expect_shutdown({Step::ReleaseBus});
    check_parked(globalConfig.flash_configs[0]);
    CHECK(od_drive_app_panel_up(&globalConfig.displays[0]) && panel_sessions == 1u);

    setup();
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(true) != nullptr);
    dirty_file = fail_file_close = true;
    CHECK(!od_sd_esp_finish());
    fail_file_close = false;
    CHECK(od_sd_esp_quiesce());
    CHECK(before_unmounts == 1u);
    check_parked(globalConfig.flash_configs[0]);

    setup();
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(true) != nullptr);
    BYTE sector[512] = {};
    fail_sector_write = true;
    csd_reply = CsdReply::Timeout;
    CHECK(disk_ops->write(0u, sector, volume_start + 2u, 1u) == RES_ERROR);
    const auto &sd = globalConfig.flash_configs[0];
    const auto probes = csd_reads;
    CHECK(!od_sd_esp_finish() && csd_reads == probes + 1u);
    CHECK(!od_sd_esp_prepare_panel());
    CHECK(csd_reads == probes + 1u);
    csd_reply = CsdReply::Zero;
    now_ms = 1000u;
    CHECK(!od_sd_esp_quiesce() && csd_reads == probes + 2u);
    csd_reply = CsdReply::Erased;
    now_ms = 2000u;
    od_sd_esp_hold_for_sleep();
    CHECK(csd_reads == probes + 3u);
    CHECK(!fake_esp32_pin_held(sd.power_pin) && !fake_esp32_pin_held(sd.cs_pin));
    CHECK(sd_device != nullptr && fake_esp32_pin_level(sd.power_pin) == sd.power_active);
    fail_sector_write = false;
    csd_reply = CsdReply::Valid;
    const auto before_retry = csd_reads;
    now_ms = 2999u;
    od_sd_esp_poll(now_ms);
    CHECK(csd_reads == before_retry && sd_device != nullptr);
    now_ms = 3000u;
    od_sd_esp_poll(now_ms);
    CHECK(csd_reads == before_retry && sd_device != nullptr);
    now_ms = 10000u;
    CHECK(od_sd_esp_mount(od_sd_mount_intent::Modify) == nullptr && csd_reads == before_retry + 1u);
    check_parked(sd);
    od_sd_esp_hold_for_sleep();
    CHECK(fake_esp32_pin_held(sd.power_pin) && fake_esp32_pin_held(sd.cs_pin));

    setup();
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(true) != nullptr);
    dirty_file = true;
    fail_sector_write = true;
    CHECK(disk_ops->write(0u, sector, volume_start + 2u, 1u) == RES_ERROR);
    fake_esp32_input_level = 1;
    CHECK(!od_sd_esp_mounted_present());
    fake_esp32_input_level = 0;
    const auto removal_checks = status_checks;
    const auto removal_csds = csd_reads;
    start_shutdown_trace();
    CHECK(!od_sd_esp_finish());
    expect_shutdown({Step::Discard, Step::Unmount, Step::Unregister, Step::Detach,
                     Step::ReleaseBus, Step::PowerOff});
    CHECK(before_unmounts == 0u && discarded_mounts == 1u && status_checks == removal_checks);
    CHECK(csd_reads == removal_csds && !dirty_file);
    CHECK(od_sd_esp_quiesce());
    check_parked(globalConfig.flash_configs[0]);

    setup();
    od_sd_esp_reload();
    CHECK(od_sd_esp_mount(true) != nullptr);
    dirty_file = fail_sector_write = true;
    csd_reply = CsdReply::Timeout;
    CHECK(disk_ops->write(0u, sector, volume_start + 2u, 1u) == RES_ERROR);
    const auto blocked_probes = csd_reads;
    start_shutdown_trace();
    CHECK(!od_sd_esp_finish());
    for (const auto deadline : {1000u, 2000u}) {
        now_ms = deadline;
        od_sd_esp_poll(now_ms);
    }
    expect_shutdown({Step::Discard});
    CHECK(csd_reads == blocked_probes + 3u && sd_device != nullptr);
    fake_esp32_input_level = 1;
    now_ms = 3000u;
    start_shutdown_trace();
    od_sd_esp_poll(now_ms);
    expect_shutdown({Step::Unmount, Step::Unregister, Step::Detach, Step::ReleaseBus, Step::PowerOff});
    CHECK(csd_reads == blocked_probes + 3u && before_unmounts == 0u && discarded_mounts == 1u);
    check_parked(globalConfig.flash_configs[0]);
    shutdown_silent_socket();
}
} // namespace

bool esp_gpio_is_reserved(uint64_t mask) { return (mask & reserved_gpio) != 0; }
const struct od_controller_desc *od_controller_esp() { return &controller; }
void od_controller_esp_describe(const struct DisplayConfig *, struct od_controller_desc *) {}
bool od_epd_esp_open(const struct DisplayConfig *)
{
    cmd0s_at_panel_open = cmd0s;
    ++panel_sessions;
    return true;
}
void od_epd_esp_close() {}
bool od_epd_esp_faulted() { return false; }
bool od_epd_cfg_load(const struct DisplayConfig *, const od_epd_cfg_bus_t *) { return true; }
const od_epd_cfg_bus_t *od_epd_esp_bus() { return nullptr; }
bool od_epd_cfg_select(uint8_t, od_epd_cfg_mode_t *) { return true; }
bool od_epd_cfg_begin_pass(uint8_t) { return true; }
int od_epd_cfg_last_rc() { return 0; }
void od_epd_cfg_raw_detach() {}
void od_epd_cfg_sleep() {}
void od_it8951_sleep() { ++native_sleeps; }
void od_it8951_mark_hw_deinitialized() { glass_known = false; }
bool od_it8951_state_known() { return true; }
bool od_it8951_state_valid() { return glass_known; }
bool od_store_storing() { return false; }
void od_store_abort() {}
void touchResumeAfterEpdRefresh() {}
bool od_xfer_active() { return xfer_active; }
bool od_display_active() { return display_active; }
void od_display_abort() { display_active = false; }
bool od_watchdog_app_safe_mode() { return false; }
void od_watchdog_app_phase(uint8_t) {}
void od_watchdog_app_service() {}
uint32_t od_hal_uptime_ms() { return now_ms; }
void od_hal_delay_us(uint32_t) {}
void od_hal_delay_ms(uint32_t ms)
{
    if (panel_probe != PanelProbe::Off) now_ms += ms;
    if (panel_probe != PanelProbe::Off && ms > 20u) {
        const auto &sd = globalConfig.flash_configs[0];
        CHECK(fake_esp32_pin_level(sd.power_pin) == 1 && fake_esp32_pin_level(sd.cs_pin) == 1);
    }
    if (fake_esp32_gpio_write_count < FAKE_ESP32_GPIO_WRITES_MAX) {
        fake_esp32_gpio_writes[fake_esp32_gpio_write_count++] = {-1, false, ms};
    }
}
void pwrmgm(bool on)
{
    if (!on) {
        CHECK(globalConfig.display_count != 0u);
        rail_off_pin = globalConfig.system_config.pwr_pin;
        ++rail_offs;
    }
    pwrmgmState = on ? kActive : kOff;
}
void od_hal_gpio_config_output(uint8_t pin, bool high)
{
    const auto &sd = globalConfig.flash_configs[0];
    if (pin != 0 && pin != OD_PIN_UNUSED && pin == sd.power_pin && high == !sd.power_active) {
        trace(ShutdownStep::PowerOff);
    }
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_pull_mode(pin, GPIO_FLOATING);
    gpio_set_level(pin, high);
}
void od_hal_gpio_config_input(uint8_t pin, bool, bool)
{
#if OD_SD_TRANSACTION_GUARD
    CHECK(!latch_armed || pin != globalConfig.flash_configs[0].card_detect_pin);
#endif
    gpio_set_direction(pin, GPIO_MODE_INPUT);
    gpio_set_pull_mode(pin, GPIO_FLOATING);
}
int od_hal_gpio_read(uint8_t pin) { return gpio_get_level(pin); }

#if OD_SD_TRANSACTION_GUARD
bool od_sd_guard_latch_pin_available(const FlashConfig &)
{
    return guard_pin_available;
}

bool od_sd_guard_latch_arm(const FlashConfig &socket, uint32_t &generation)
{
    CHECK(!latch_armed && !disk_registered);
    CHECK(socket.card_detect_pin == globalConfig.flash_configs[0].card_detect_pin);
    ++latch_arms;
    if (latch_arm_fails || socket.card_detect_pin == OD_PIN_UNUSED || socket.card_detect_pin == 0u) {
        return false;
    }
    latch_pin = socket.card_detect_pin;
    reserved_gpio |= UINT64_C(1) << latch_pin;
    generation = ++latch_generation;
    latch_disarm_attempted = false;
    latch_armed = true;
    return true;
}

bool od_sd_guard_latch_current(uint32_t generation)
{
    return latch_armed && generation == latch_generation;
}

bool od_sd_guard_latch_disarm()
{
    if (latch_armed) {
        latch_disarm_attempted = true;
        if (latch_disarm_fails) return false;
        reserved_gpio &= ~(UINT64_C(1) << latch_pin);
        latch_armed = false;
        ++latch_disarms;
    }
    return true;
}
#endif

esp_err_t sdspi_host_init() { return ESP_OK; }
esp_err_t sdspi_host_init_device(const sdspi_device_config_t *cfg, sdspi_dev_handle_t *handle)
{
    CHECK(pwrmgmState == kOff);
    CHECK(cfg->gpio_cd == -1 && cfg->gpio_wp == -1);
    if (fail_attach) return ESP_FAIL;
    CHECK(sd_device == nullptr);
    card_cs = cfg->gpio_cs;
    CHECK(fake_esp32_pin_level(card_cs) == 1);
    spi_device_interface_config_t dev = {};
    dev.spics_io_num = -1;
    CHECK(spi_bus_add_device(cfg->host_id, &dev, &sd_device) == ESP_OK);
    *handle = 11;
    return ESP_OK;
}
esp_err_t sdspi_host_remove_device(sdspi_dev_handle_t handle)
{
    CHECK(handle == 11 && !disk_registered);
    trace(ShutdownStep::Detach);
    if (fail_detach) return ESP_ERR_INVALID_STATE;
#if OD_SD_TRANSACTION_GUARD
    CHECK(!guard_expected || latch_armed);
    CHECK(!power_cut_discard || !latch_disarm_attempted);
#endif
    const auto result = spi_bus_remove_device(sd_device);
    sd_device = nullptr;
    return result;
}

extern "C" esp_err_t __real_spi_bus_free(spi_host_device_t host);
extern "C" esp_err_t __wrap_spi_bus_free(spi_host_device_t host)
{
    trace(ShutdownStep::ReleaseBus);
    return fail_bus_release ? ESP_ERR_INVALID_STATE : __real_spi_bus_free(host);
}

esp_err_t sdspi_host_do_transaction(int handle, sdmmc_command_t *cmd)
{
    CHECK(handle == 11);
#if OD_SD_TRANSACTION_GUARD
    if (cmd->opcode == MMC_SEND_CID) {
        CHECK((!guard_expected || latch_armed || !guard_pin_available) &&
              cmd->data != nullptr && cmd->datalen == 16u);
        CHECK((cmd->flags & (SCF_CMD_READ | SCF_RSP_R1)) == (SCF_CMD_READ | SCF_RSP_R1));
        ++cid_reads;
        if (cid_read_fails) return ESP_ERR_TIMEOUT;
        /* The cards share a FAT serial. Model a change near the end of the raw CID. */
        auto *cid = static_cast<uint8_t *>(cmd->data);
        for (unsigned i = 0; i < 16u; ++i) cid[i] = static_cast<uint8_t>(0x41u + i);
        if (!equal_cid) cid[14] ^= static_cast<uint8_t>(card_index);
        if (remove_after_cid) {
            remove_after_cid = false;
            remove_and_return();
        }
        return ESP_OK;
    }
#endif
    if (cmd->opcode == MMC_SEND_CSD) {
        CHECK(cmd->datalen == 16);
        ++csd_reads;
        if (csd_reply == CsdReply::Timeout) return ESP_ERR_TIMEOUT;
        std::memset(cmd->data, csd_reply == CsdReply::Erased ? 0xff : 0, 16);
        if (csd_reply == CsdReply::Valid) {
            auto *csd = static_cast<uint8_t *>(cmd->data);
            csd[0] = 0x40u;
            csd[14] = write_protected ? 0x10 : 0;
        }
        return ESP_OK;
    }
    CHECK(cmd->opcode == MMC_GO_IDLE_STATE);
    if (cmd0s == 2 && panel_probe == PanelProbe::LateIdle) {
        const auto &sd = globalConfig.flash_configs[0];
        CHECK(now_ms - probe_start_ms == 300u);
        CHECK(first_gpio_write(first_attempt_end, sd.power_pin, false) == fake_esp32_gpio_write_count);
        CHECK(first_gpio_write(first_attempt_end, sd.cs_pin, false) == fake_esp32_gpio_write_count);
    }
    ++cmd0s;
    clock_card(80, false);
    clock_card(48, true);
    clock_card(8, false);
    cmd->response[0] = expected_idle_r1;
    if ((cmd->flags & SCF_RSP_PRESENT) == 0u) return fail_init_probe ? ESP_FAIL : ESP_OK;
    if (cmd0s == 2 && panel_probe == PanelProbe::LateIdle) {
        first_attempt_end = fake_esp32_gpio_write_count;
        return ESP_ERR_TIMEOUT;
    }
    if (cmd0s == 2 && panel_probe == PanelProbe::NonIdleThenSilent) {
        cmd->response[0] = 0;
        return ESP_OK;
    }
    return silent_socket ? ESP_ERR_TIMEOUT : ESP_OK;
}
esp_err_t sdmmc_card_init(const sdmmc_host_t *host, sdmmc_card_t *card)
{
#if OD_SD_TRANSACTION_GUARD
    CHECK(!guard_expected || latch_armed);
    disk_host = *host;
#endif
    ++card_inits;
    if (fail_init) return ESP_FAIL;
    sdmmc_command_t cmd = {};
    cmd.flags = SCF_RSP_R0;
    (void)host->do_transaction(host->slot, &cmd);
    cmd.flags = SCF_RSP_R1;
    const esp_err_t result = host->do_transaction(host->slot, &cmd);
    if (result != ESP_OK) return result;
    if (timeout_after_answer) return ESP_ERR_TIMEOUT;
    card->csd.sector_size = sector_size;
    card->csd.capacity = 0x10000;
    return ESP_OK;
}
esp_err_t sdmmc_read_sectors(sdmmc_card_t *, void *buf, size_t lba, size_t count)
{
#if OD_SD_TRANSACTION_GUARD
    CHECK(!guard_expected || (latch_armed && cid_reads != 0u));
#endif
    ++sector_reads;
    last_read_lba = lba;
    last_read_count = count;
    if (sector_faults != 0u) {
        --sector_faults;
        if (pull_on_read) fake_esp32_input_level = 1;
#if OD_SD_TRANSACTION_GUARD
        if (command_error) {
            sdmmc_command_t cmd = {};
            fail_init_probe = true;
            const auto result = disk_host.do_transaction(disk_host.slot, &cmd);
            fail_init_probe = false;
            return result;
        }
        if (remove_during_retry) remove_and_return();
        else if (swap_during_retry) card_index ^= 1u;
#endif
        return sector_error;
    }
    if (fail_sector_read || (fail_mount_io && lba == 0) ||
        (fail_partition_read && lba == volume_start) ||
        (fail_fsinfo_read && lba == volume_start + 1)) return ESP_FAIL;
    for (size_t i = 0; i < count; ++i) {
        const auto sector = lba + i;
        std::memset(static_cast<BYTE *>(buf) + i * 512,
                    sector < 2 || sector == volume_start ? 0 : sector & 0xffu, 512);
    }
    if (lba == 1 && gpt) std::memcpy(buf, "EFI PART", 8);
    if (lba == volume_start) {
        auto *bpb = static_cast<uint8_t *>(buf);
        for (unsigned i = 0; i < 4; ++i) bpb[32 + i] = volume_sectors >> (8 * i);
        bpb[fat_type == FS_FAT16 ? 39 : 67] = 123;
    }
    return ESP_OK;
}
esp_err_t ff_diskio_get_drive(BYTE *disk)
{
    CHECK(!disk_registered);
    *disk = 0;
    return ESP_OK;
}
esp_err_t sdmmc_write_sectors(sdmmc_card_t *, const void *, size_t lba, size_t count)
{
#if OD_SD_TRANSACTION_GUARD
    CHECK(!guard_expected || (latch_armed && cid_reads != 0u && count == 1u));
    writes_by_card[card_index] += static_cast<unsigned>(count);
    last_write_sector = lba;
    if (swap_after_write) {
        swap_after_write = false;
        if (equal_cid) remove_and_return();
        else card_index ^= 1u;
    }
#else
    (void)lba;
    (void)count;
#endif
    return fail_sector_write ? ESP_ERR_TIMEOUT : ESP_OK;
}
esp_err_t sdmmc_get_status(sdmmc_card_t *)
{
    ++status_checks;
    return status_failed ? ESP_FAIL : ESP_OK;
}
bool od_cardstore_before_unmount()
{
    CHECK(filesystem != nullptr && disk_registered);
    ++before_unmounts;
#if OD_SD_TRANSACTION_GUARD
    CHECK(!guard_expected || latch_armed);
    if (dirty_cleanup) {
        BYTE sector[512] = {};
        CHECK(disk_ops->write(0, sector, volume_start + 2u, 1u) == RES_OK);
    }
#endif
    if (dirty_file) {
        trace(ShutdownStep::Flush);
        BYTE sector[512] = {};
        CHECK(disk_ops->write(0, sector, volume_start + 2u, 1u) == RES_OK);
        trace(ShutdownStep::Close);
        dirty_file = false;
    }
    return !fail_file_close;
}
void od_cardstore_discard_unmount()
{
    ++discarded_mounts;
    trace(ShutdownStep::Discard);
    dirty_file = false;
}
void ff_diskio_register(BYTE disk, const ff_diskio_impl_t *impl)
{
    CHECK(disk == 0 && (impl != nullptr) != disk_registered && filesystem == nullptr);
    if (impl == nullptr) trace(ShutdownStep::Unregister);
    disk_ops = impl;
    disk_registered = impl != nullptr;
}
FRESULT f_mount(FATFS *fs, const char *path, BYTE immediate)
{
    CHECK(disk_registered && std::strcmp(path, "0:") == 0 && (fs != nullptr) == (immediate != 0));
    if (fs == nullptr) {
        trace(ShutdownStep::Unmount);
        if (fail_unmount) return FR_DISK_ERR;
    }
    filesystem = fs;
    if (fs == nullptr) return FR_OK;
    fs->fs_type = fat_type;
    fs->volbase = volume_start;
    if (disk_ops->read(0, fs->win, 0, 1) != RES_OK) return FR_DISK_ERR;
    if (probe_outside_card) {
        CHECK(disk_ops->read(0, fs->win, 0x10000, 1) == RES_PARERR);
    }
    if (probe_partition && disk_ops->read(0, fs->win, volume_start, 1) != RES_OK) {
        return partition_probe_failure;
    }
    // A FAT32 volume can mount even if its FSInfo sector cannot be read.
    if (fail_fsinfo_read) CHECK(disk_ops->read(0, fs->win, volume_start + 1, 1) == RES_ERROR);
    return fail_mount ? FR_NO_FILESYSTEM : FR_OK;
}
FRESULT f_opendir(FF_DIR *dir, const char *path)
{
    CHECK(filesystem != nullptr && std::strcmp(path, "0:/") == 0);
    dir->open = true;
    return FR_OK;
}
FRESULT f_readdir(FF_DIR *dir, FILINFO *entry)
{
    CHECK(dir->open);
    std::strcpy(entry->fname, "OD");
    ++root_reads;
    return FR_OK;
}
FRESULT f_closedir(FF_DIR *dir) { CHECK(dir->open); dir->open = false; return FR_OK; }

namespace {
void check_raw_busy()
{
    CHECK(opendisplay_display_spi_raw_open(false) == 0);
    CHECK(od_sd_esp_mount(false) == nullptr && od_sd_esp_mount(true) == nullptr);
    opendisplay_display_spi_raw_close();
}
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    if (std::strcmp(argv[1], "records") == 0) records();
    else if (std::strcmp(argv[1], "mount") == 0) { mount(); reset_mount(); }
    else if (std::strcmp(argv[1], "detect") == 0) detect();
    else if (std::strcmp(argv[1], "panel") == 0) {
        panel();
        panel_with_card();
        fast_picture_with_new_card();
    }
    else if (std::strcmp(argv[1], "sleep") == 0) sleep();
    else if (std::strcmp(argv[1], "shutdown") == 0) shutdown();
    else if (std::strcmp(argv[1], "bounds") == 0) bounds();
    else if (std::strcmp(argv[1], "loss") == 0) loss();
    else if (std::strcmp(argv[1], "read_retry") == 0) read_retry();
    else if (std::strcmp(argv[1], "policy_reload") == 0) policy_reload();
    else if (std::strcmp(argv[1], "config_clear") == 0) config_clear();
    else if (std::strcmp(argv[1], "wifi_password") == 0) wifi_password();
#if OD_SD_TRANSACTION_GUARD
    else if (std::strcmp(argv[1], "guard_replacement") == 0) guard_replacement();
    else if (std::strcmp(argv[1], "guard_edge") == 0) guard_edge();
    else if (std::strcmp(argv[1], "guard_mark_errors") == 0) guard_mark_errors();
    else if (std::strcmp(argv[1], "guard_disk_errors") == 0) guard_disk_errors();
    else if (std::strcmp(argv[1], "guard_lifecycle") == 0) guard_lifecycle();
    else if (std::strcmp(argv[1], "guard_reload") == 0) guard_reload();
    else if (std::strcmp(argv[1], "guard_lease") == 0) guard_lease();
#endif
    else CHECK(false);
}

enum od_config_store_result od_cfg_policy_save(void *, uint32_t, const uint8_t *data, uint32_t len)
{
    CHECK(len <= sizeof saved_config);
    std::memcpy(saved_config, data, len);
    saved_len = len;
    ++config_save_calls;
    return OD_CONFIG_STORE_OK;
}

void od_config_store_set_save_error(uint8_t error)
{
    config_save_error = error;
}

enum od_sec2_state od_sec2_state(void) { return claim_state; }

enum od_config_store_result od_cfg_policy_clear_store(void)
{
    ++config_clear_calls;
    if (claim_state == OD_SEC2_CLAIMED) configChangedBySecurityPolicy();
    else CHECK(pwrmgmState == kWarm && rail_offs == 0u);
    return config_clear_fails ? OD_CONFIG_STORE_IO : OD_CONFIG_STORE_OK;
}
int od_cfg_index_build(void) { return 0; }
extern "C" bool od_config_read_active(void) { return config_read_active; }
enum od_config_store_result od_config_store_load(uint8_t *data, uint32_t *len)
{
    ++config_reads;
    if (!saved_len) return OD_CONFIG_STORE_EMPTY;
    CHECK(*len >= saved_len);
    std::memcpy(data, saved_config, saved_len);
    *len = saved_len;
    return OD_CONFIG_STORE_OK;
}
void od_controller_esp_reload() {}
void od_action_reload(uint32_t) {}
void od_action_reload_retained(uint32_t) {}
