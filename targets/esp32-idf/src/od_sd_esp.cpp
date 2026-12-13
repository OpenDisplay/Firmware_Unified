#include "od_sd_esp.h"

#include <cstring>
#include <new>

#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_private/esp_gpio_reserve.h"
#include "ff.h"
#include "diskio_impl.h"
#include "sdmmc_cmd.h"
#include "sd_protocol_defs.h"

#include "device_control.h"
#include "display_native.h"
#include "display_service.h"
#include "od_cardstore.h"
#include "od_config.h"
#include "od_controller_esp.h"
#include "od_data_bus_esp.h"
#include "od_display.h"
#include "od_display_esp.h"
#include "od_hal_gpio.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "od_flash_record.h"
#include "od_spi_raw_app.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"

#if OD_SD_TRANSACTION_GUARD
#include "od_sd_removal_latch.h"

void od_cardstore_discard_unmount();
#endif

extern struct od_config globalConfig;

namespace {
constexpr auto kHost = SPI2_HOST;
constexpr uint32_t kPollMs = 1000u;

struct CardBus {
    sdspi_dev_handle_t device = -1;
    bool up = false;
};

struct CardMount {
    CardBus bus;
    sdmmc_card_t card;
    FATFS fs;
    char drive[3];
    BYTE disk = FF_DRV_NOT_USED;
    uint64_t capacity = 0u;
    uint32_t serial;
    bool lost = false;
    bool io_failed = false;
    bool transaction;
#if OD_SD_TRANSACTION_GUARD
    alignas(4) uint8_t cid[16] = {};
    uint32_t removal_generation = 0u;
    bool qualified_socket = false;
    bool guarded = false;
    bool identified = false;
    bool closing = false;
#endif
};

enum class Detect : uint8_t { Unknown, Absent, Present };

const FlashConfig *s_socket;
CardMount *s_mount;
bool s_init_silent;
uint32_t s_last_poll;
uint32_t s_card_changes;
Detect s_sample;
Detect s_stable;
bool s_spi_ready;

#if OD_SD_TRANSACTION_GUARD
bool s_guard_latch_held;

bool disarm_guard_latch()
{
    if (s_guard_latch_held && !od_sd_guard_latch_disarm()) return false;
    s_guard_latch_held = false;
    return true;
}

void poison(CardMount &mount)
{
    if (!mount.lost) ++s_card_changes;
    mount.lost = true;
    mount.io_failed = true;
    s_spi_ready = false;
}

bool guard_latch_live(CardMount &mount)
{
    if (mount.lost) return false;
    if (mount.io_failed || !od_sd_guard_latch_current(mount.removal_generation)) {
        poison(mount);
        return false;
    }
    return true;
}

bool guard_same_card(CardMount &mount);
#endif

bool wired(uint8_t pin)
{
    return pin != 0u && pin != OD_PIN_UNUSED;
}

bool gpio_usable(uint8_t pin, bool output)
{
    return pin < GPIO_NUM_MAX &&
           (output ? GPIO_IS_VALID_OUTPUT_GPIO(pin) : GPIO_IS_VALID_GPIO(pin)) &&
           !esp_gpio_is_reserved(UINT64_C(1) << pin);
}

bool panel_pin(const DisplayConfig &d, uint8_t pin)
{
    return pin != OD_PIN_UNUSED &&
           (pin == d.cs_pin || pin == d.cs_pin_2 || pin == d.clk_pin || pin == d.data_pin ||
            pin == d.dc_pin || pin == d.busy_pin || pin == d.reset_pin ||
            (wired(pin) && (pin == d.aux_pin_1 || pin == d.aux_pin_2 || pin == d.aux_pin_3 ||
                            pin == d.aux_pin_4 || pin == d.aux_pin_5 || pin == d.aux_pin_6)));
}

bool shares_panel(const FlashConfig &sd, const DisplayConfig &d)
{
    return sd.sck_pin == d.clk_pin && sd.mosi_pin == d.data_pin;
}

bool socket_usable(const FlashConfig &sd)
{
    if (globalConfig.display_count == 0u || !shares_panel(sd, globalConfig.displays[0]) ||
        od_controller_esp()->cls == OD_CTRL_CLASS_PARALLEL) {
        return false;
    }
    const uint8_t pins[] = {sd.sck_pin, sd.mosi_pin, sd.miso_pin, sd.cs_pin,
                            sd.power_pin, sd.card_detect_pin};
    uint64_t seen = 0u;
    for (uint8_t pin : pins) {
        if (!wired(pin)) continue;
#ifdef CONFIG_SPIRAM_MODE_OCT
        // Octal PSRAM uses GPIO33–37 even when the flash is quad SPI.
        if (pin >= 33u && pin <= 37u) return false;
#endif
        const bool input_only_ok = pin == sd.card_detect_pin && (sd.flags & OD_FLASH_FLAG_CD_EXT_PULL);
        if (!gpio_usable(pin, !input_only_ok)) return false;
        const uint64_t bit = UINT64_C(1) << pin;
        if ((seen & bit) != 0u) return false;
        seen |= bit;
    }
    const auto socket_uses = [seen](uint8_t pin) {
        return pin < GPIO_NUM_MAX && (seen & (UINT64_C(1) << pin)) != 0u;
    };

    const auto &sys = globalConfig.system_config;
    const auto &ctrl = *od_controller_esp();
    const uint8_t rails[] = {sys.pwr_pin, sys.pwr_pin_2, sys.pwr_pin_3, ctrl.en_pin, ctrl.ite_en_pin};
    for (uint8_t pin : rails) {
        if (socket_uses(pin)) return false;
    }
    if (ctrl.cls == OD_CTRL_CLASS_IT8951 && ctrl.miso_pin != sd.miso_pin && socket_uses(ctrl.miso_pin)) {
        return false;
    }

    for (uint8_t i = 0; i < globalConfig.display_count; ++i) {
        const auto &d = globalConfig.displays[i];
        const uint8_t controls[] = {d.cs_pin, d.cs_pin_2, d.reset_pin, d.busy_pin, d.aux_pin_1,
                                    d.aux_pin_2, d.aux_pin_3, d.aux_pin_4, d.aux_pin_5, d.aux_pin_6};
        for (uint8_t pin : controls) {
            if (socket_uses(pin)) return false;
        }
        // The reTerminal E1003 uses the SD MISO line as the panel D/C pin.
        if (d.dc_pin != sd.miso_pin && socket_uses(d.dc_pin)) return false;
        const bool shared_bus = shares_panel(sd, d);
        if (!shared_bus && (socket_uses(d.clk_pin) || socket_uses(d.data_pin))) {
            return false;
        }
        if (shared_bus &&
            ((d.cs_pin != OD_PIN_UNUSED && !gpio_usable(d.cs_pin, true)) ||
             (d.cs_pin_2 != OD_PIN_UNUSED && !gpio_usable(d.cs_pin_2, true)))) {
            return false;
        }
    }

    for (uint8_t i = 0; i < globalConfig.led_count; ++i) {
        const auto &led = globalConfig.leds[i];
        if (socket_uses(led.led_1_r) || socket_uses(led.led_2_g) ||
            socket_uses(led.led_3_b) || socket_uses(led.led_4)) return false;
    }
    for (uint8_t i = 0; i < globalConfig.binary_input_count; ++i) {
        const auto &input = globalConfig.binary_inputs[i];
        if (input.button_data_byte_index > 10u) continue;
        if (input.input_type == BINARY_INPUT_TYPE_ADC_LADDER) {
            if (socket_uses(input.input_pin_1)) return false;
            continue;
        }
        if (input.input_type != OD_INPUT_TYPE_BUTTON) continue;
        const uint8_t buttons[] = {input.input_pin_1, input.input_pin_2, input.input_pin_3, input.input_pin_4,
                                   input.input_pin_5, input.input_pin_6, input.input_pin_7, input.input_pin_8};
        for (uint8_t j = 0; j < sizeof buttons; ++j) {
            if (input.pins_used != 0u && (input.pins_used & (1u << j)) == 0u) continue;
            if (socket_uses(buttons[j])) return false;
        }
    }
    for (uint8_t i = 0; i < globalConfig.passive_buzzer_count; ++i) {
        const auto &buzzer = globalConfig.passive_buzzers[i];
        if (socket_uses(buzzer.drive_pin) || socket_uses(buzzer.enable_pin)) return false;
    }
    for (uint8_t i = 0; i < globalConfig.touch_controller_count; ++i) {
        const auto &touch = globalConfig.touch_controllers[i];
        // Deep sleep drives reset and power-enable even for disabled controllers.
        if (socket_uses(touch.rst_pin) || socket_uses(touch.enable_pin) ||
            (touch.touch_ic_type == OD_TOUCH_IC_GT911 && socket_uses(touch.int_pin))) return false;
    }
    for (uint8_t i = 0; i < globalConfig.data_bus_count; ++i) {
        const auto &bus = globalConfig.data_buses[i];
        if (dataBusUsable(bus) && (socket_uses(bus.pin_1) || socket_uses(bus.pin_2))) return false;
    }

    const auto &power = globalConfig.power_option;
    if (socket_uses(power.battery_sense_pin) || socket_uses(power.battery_sense_enable_pin) ||
        socket_uses(power.charge_enable_pin) || socket_uses(power.charge_state_pin)) return false;

    if (socket_uses(kAxp2101EnablePin) || socket_uses(kAxp2101SdaPin) || socket_uses(kAxp2101SclPin)) {
        // Panel power drives these pins whenever an AXP2101 is configured, even if probing fails.
        for (uint8_t i = 0; i < globalConfig.sensor_count; ++i) {
            if (globalConfig.sensors[i].sensor_type == OD_SENSOR_TYPE_AXP2101) return false;
        }
    }
    return true;
}

bool switched()
{
    return wired(s_socket->power_pin);
}

void idle_pins()
{
    if (switched()) od_hal_gpio_config_output(s_socket->power_pin, s_socket->power_active == 0u);
    od_hal_gpio_config_output(s_socket->cs_pin, !switched());
}

bool sample_present()
{
    const auto &sd = *s_socket;
    const bool high = (sd.flags & OD_FLASH_FLAG_CD_ACTIVE_HIGH) != 0;
    const bool external = (sd.flags & OD_FLASH_FLAG_CD_EXT_PULL) != 0;
    const auto pin = static_cast<gpio_num_t>(sd.card_detect_pin);
    od_hal_gpio_config_input(sd.card_detect_pin, false, false);
    if (!external) {
        gpio_set_pull_mode(pin, high ? GPIO_PULLDOWN_ONLY : GPIO_PULLUP_ONLY);
        od_hal_delay_us(50u);
    }
    const bool present = (od_hal_gpio_read(sd.card_detect_pin) != 0) == high;
    if (!external) gpio_set_pull_mode(pin, GPIO_FLOATING);
    return present;
}

bool present_before_init()
{
    if (!wired(s_socket->card_detect_pin) || sample_present()) return true;
    s_spi_ready = false;
    return false;
}

void note_spi_ready()
{
    s_spi_ready = true;
    if (wired(s_socket->card_detect_pin) && s_stable == Detect::Unknown) {
        s_stable = Detect::Present;
    }
}

bool card_detect_lost()
{
#if OD_SD_TRANSACTION_GUARD
    if (s_mount == nullptr) return true;
    if (s_mount->guarded) return !guard_latch_live(*s_mount);
#endif
    if (!s_mount->lost && wired(s_socket->card_detect_pin) && !sample_present()) {
        s_mount->lost = true;
        ++s_card_changes;
        s_sample = s_stable = Detect::Absent;
        s_spi_ready = false;
    }
    return s_mount->lost;
}

DSTATUS disk_status(BYTE)
{
    return card_detect_lost() ? STA_NOINIT : 0;
}

bool disk_range(DWORD sector, UINT count)
{
    const uint64_t end = static_cast<uint64_t>(sector) + count;
    if (end > s_mount->card.csd.capacity) return false;
    const auto &fs = s_mount->fs;
    return s_mount->capacity == 0u ||
           (sector >= fs.volbase && end <= fs.volbase + s_mount->capacity / 512u);
}

// FatFs may walk many FAT sectors in one allocation or unlink.
DRESULT card_read(BYTE, BYTE *buf, DWORD sector, UINT count)
{
#if OD_SD_TRANSACTION_GUARD
    if (s_mount == nullptr || (s_mount->guarded && !guard_latch_live(*s_mount))) return RES_ERROR;
#endif
    if (!disk_range(sector, count)) return RES_PARERR;
    constexpr UINT chunk = 8u;
    while (count != 0u) {
        od_watchdog_app_service();
        const UINT step = count < chunk ? count : chunk;
        esp_err_t err = card_detect_lost() ? ESP_FAIL :
                        sdmmc_read_sectors(&s_mount->card, buf, sector, step);
#if OD_SD_TRANSACTION_GUARD
        if (s_mount->guarded) {
            if (err != ESP_OK || !guard_latch_live(*s_mount)) {
                poison(*s_mount);
                return RES_ERROR;
            }
        } else
#endif
        if ((err == ESP_ERR_INVALID_CRC || err == ESP_ERR_INVALID_RESPONSE) &&
            !card_detect_lost()) {
            err = sdmmc_read_sectors(&s_mount->card, buf, sector, step);
        }
        if (err != ESP_OK) {
            s_mount->io_failed = true;
            return RES_ERROR;
        }
        buf += step * 512u;
        sector += step;
        count -= step;
    }
    return RES_OK;
}

DRESULT card_write(BYTE, const BYTE *buf, DWORD sector, UINT count)
{
#if OD_SD_TRANSACTION_GUARD
    if (s_mount == nullptr || (s_mount->qualified_socket && !s_mount->guarded) ||
        (s_mount->guarded && !guard_latch_live(*s_mount))) return RES_ERROR;
#endif
    if (!disk_range(sector, count)) return RES_PARERR;
    while (count != 0u) {
        od_watchdog_app_service();
#if OD_SD_TRANSACTION_GUARD
        if (s_mount->guarded) {
            if (!guard_same_card(*s_mount) ||
                sdmmc_write_sectors(&s_mount->card, buf, sector, 1u) != ESP_OK ||
                !guard_latch_live(*s_mount)) {
                poison(*s_mount);
                return RES_ERROR;
            }
        } else
#endif
        if (card_detect_lost() ||
            sdmmc_write_sectors(&s_mount->card, buf, sector, 1u) != ESP_OK) {
            s_mount->io_failed = true;
            return RES_ERROR;
        }
        buf += 512u;
        ++sector;
        --count;
    }
    return RES_OK;
}

DRESULT card_ioctl(BYTE, BYTE cmd, void *buf)
{
#if OD_SD_TRANSACTION_GUARD
    if (s_mount == nullptr) return RES_ERROR;
    if (s_mount->guarded &&
        !(cmd == CTRL_SYNC ? guard_same_card(*s_mount) : guard_latch_live(*s_mount))) {
        return RES_ERROR;
    }
#endif
    if (cmd == CTRL_SYNC) return RES_OK;
    if (cmd == GET_SECTOR_SIZE) {
        *static_cast<WORD *>(buf) = 512u;
        return RES_OK;
    }
    if (cmd == GET_SECTOR_COUNT) {
        *static_cast<DWORD *>(buf) = s_mount->card.csd.capacity;
        return RES_OK;
    }
    return RES_PARERR;
}

const ff_diskio_impl_t kCardDisk = {disk_status, disk_status, card_read, card_write, card_ioctl};

esp_err_t card_command(int device, sdmmc_command_t *cmd)
{
    od_watchdog_app_service();
#if OD_SD_TRANSACTION_GUARD
    CardMount *mount = s_mount;
    if (mount != nullptr && mount->guarded && mount->bus.device == device) {
        if (!guard_latch_live(*mount)) return ESP_FAIL;
        const esp_err_t result = sdspi_host_do_transaction(device, cmd);
        // Card initialization probes optional commands. After identity is bound,
        // transaction errors also block any follow-up commands inside the SDK.
        if (!guard_latch_live(*mount) || (mount->identified && result != ESP_OK)) {
            poison(*mount);
            return result == ESP_OK ? ESP_FAIL : result;
        }
        return result;
    }
#endif
    return sdspi_host_do_transaction(device, cmd);
}

#if OD_SD_TRANSACTION_GUARD
bool read_cid(CardMount &mount, uint8_t (&cid)[16])
{
    sdmmc_command_t cmd = {};
    cmd.opcode = MMC_SEND_CID;
    cmd.flags = SCF_CMD_READ | SCF_CMD_ADTC | SCF_RSP_R1;
    cmd.data = cid;
    cmd.datalen = sizeof cid;
    cmd.timeout_ms = 1000u;

    if (card_command(mount.bus.device, &cmd) != ESP_OK || cmd.response[0] != 0u) {
        return false;
    }
    bool all_zero = true;
    bool all_erased = true;
    for (uint8_t byte : cid) {
        all_zero = all_zero && byte == 0u;
        all_erased = all_erased && byte == 0xFFu;
    }
    return !all_zero && !all_erased;
}

bool guard_same_card(CardMount &mount)
{
    alignas(4) uint8_t observed[16] = {};

    if (!mount.identified || !guard_latch_live(mount) || !read_cid(mount, observed) ||
        std::memcmp(observed, mount.cid, sizeof observed) != 0) {
        poison(mount);
        return false;
    }
    return true;
}
#endif

esp_err_t init_card_command(int device, sdmmc_command_t *cmd)
{
    const esp_err_t result = card_command(device, cmd);
    // Initialization can skip a failed probe before its final timeout.
    if (result != ESP_ERR_TIMEOUT &&
        (result != ESP_OK || (cmd->flags & SCF_RSP_PRESENT) != 0u)) s_init_silent = false;
    return result;
}

uint32_t le32(const BYTE *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

bool writable_card(CardMount &mount)
{
    alignas(4) uint8_t csd[16];
    sdmmc_command_t cmd = {};
    cmd.opcode = MMC_SEND_CSD;
    cmd.flags = SCF_CMD_READ | SCF_CMD_ADTC | SCF_RSP_R1;
    cmd.data = csd;
    cmd.datalen = sizeof csd;
    cmd.timeout_ms = 1000u;
    // CSD bits 13 and 12 are permanent and temporary write protection.
    return card_command(mount.bus.device, &cmd) == ESP_OK &&
           (csd[14] & 0x30u) == 0u;
}

bool volume_info(CardMount &mount)
{
    auto &fs = mount.fs;
    // Reuse the sector window before any files are open. It no longer caches a FAT sector.
    fs.winsect = static_cast<LBA_t>(-1);
    if (card_read(mount.disk, fs.win, fs.volbase, 1u) != RES_OK) return false;
    const auto *bpb = fs.win;
    const uint32_t short_count = bpb[19] | (static_cast<uint32_t>(bpb[20]) << 8);
    const uint32_t sectors = short_count != 0u ? short_count : le32(bpb + 32);
    if (sectors == 0u || static_cast<uint64_t>(fs.volbase) + sectors > mount.card.csd.capacity) {
        return false;
    }
    mount.capacity = static_cast<uint64_t>(sectors) * 512u;
    mount.serial = le32(bpb + (fs.fs_type == FS_FAT16 ? 39 : 67));
    return true;
}

bool native_panel()
{
    return od_controller_esp()->cls == OD_CTRL_CLASS_IT8951;
}

void native_supplies_off()
{
    const auto &ctrl = *od_controller_esp();
    if (gpio_usable(ctrl.en_pin, true)) od_hal_gpio_config_output(ctrl.en_pin, false);
    if (gpio_usable(ctrl.ite_en_pin, true)) od_hal_gpio_config_output(ctrl.ite_en_pin, false);
}

void park_panel_cs()
{
    const auto &sys = globalConfig.system_config;
    bool power_switch = gpio_usable(sys.pwr_pin, true);
    for (uint8_t i = 0; i < globalConfig.display_count; ++i) {
        power_switch = power_switch && !panel_pin(globalConfig.displays[i], sys.pwr_pin);
    }
    if (power_switch) {
        od_hal_gpio_config_output(sys.pwr_pin, (sys.device_flags & OD_DEVICE_FLAG_PWR_PIN_ACTIVE_LOW) != 0);
    }
    const auto &ctrl = *od_controller_esp();
    const bool native_switched = native_panel() &&
        (gpio_usable(ctrl.en_pin, true) || gpio_usable(ctrl.ite_en_pin, true));
    if (native_switched) native_supplies_off();
    const bool high = !power_switch && !native_switched;
    for (uint8_t i = 0; i < globalConfig.display_count; ++i) {
        const auto &d = globalConfig.displays[i];
        if (!shares_panel(*s_socket, d)) continue;
        if (d.cs_pin != OD_PIN_UNUSED) od_hal_gpio_config_output(d.cs_pin, high);
        if (d.cs_pin_2 != OD_PIN_UNUSED) od_hal_gpio_config_output(d.cs_pin_2, high);
    }
}

bool open_bus(CardBus &bus)
{
    const auto &sd = *s_socket;
    park_panel_cs();
    if (switched()) {
        od_hal_gpio_config_output(sd.power_pin, sd.power_active != 0u);
        od_hal_delay_ms(10u);
    }
    od_hal_gpio_config_output(sd.cs_pin, true);

    spi_bus_config_t pins = {};
    pins.mosi_io_num = sd.mosi_pin;
    pins.miso_io_num = sd.miso_pin;
    pins.sclk_io_num = sd.sck_pin;
    pins.quadwp_io_num = -1;
    pins.quadhd_io_num = -1;
    if (spi_bus_initialize(kHost, &pins, SPI_DMA_CH_AUTO) != ESP_OK) return false;
    bus.up = true;

    sdspi_device_config_t device = SDSPI_DEVICE_CONFIG_DEFAULT();
    device.host_id = kHost;
    device.gpio_cs = static_cast<gpio_num_t>(sd.cs_pin);
    // Card detect is sampled here, so sdspi must not configure its own pull or polarity.
    return sdspi_host_init() == ESP_OK && sdspi_host_init_device(&device, &bus.device) == ESP_OK;
}

bool close_bus(const CardBus &bus)
{
    const bool detached = bus.device < 0 || sdspi_host_remove_device(bus.device) == ESP_OK;
    // sdspi sends deselected clocks at the end of each command to release MISO.
    idle_pins();
    const bool freed = !bus.up || spi_bus_free(kHost) == ESP_OK;
    if (bus.up && freed) {
        od_hal_gpio_config_output(s_socket->sck_pin, false);
        od_hal_gpio_config_output(s_socket->mosi_pin, false);
        od_hal_gpio_config_output(s_socket->miso_pin, false);
    }
    return detached && freed;
}

bool close_mount(CardMount *mount, bool drain_latch = true)
{
    bool ok = true;
    if (mount->disk != FF_DRV_NOT_USED) {
        const FRESULT unmounted = f_mount(nullptr, mount->drive, 0);
        ff_diskio_unregister(mount->disk);
        ok = unmounted == FR_OK;
    }
#if OD_SD_TRANSACTION_GUARD
    if (drain_latch && mount->guarded && !disarm_guard_latch()) ok = false;
#else
    (void)drain_latch;
#endif
    const bool bus_closed = close_bus(mount->bus);
    delete mount;
    return ok && bus_closed;
}

bool enter_spi(sdspi_dev_handle_t device)
{
    // sdspi emits 80 clocks with CS high before each CMD0. Some cards need CMD0 twice.
    sdmmc_command_t cmd = {};
    cmd.opcode = MMC_GO_IDLE_STATE;
    cmd.flags = SCF_CMD_BC | SCF_RSP_R0;
    cmd.timeout_ms = 100u;
    (void)sdspi_host_do_transaction(device, &cmd);
    od_hal_delay_ms(20u);
    cmd.flags = SCF_CMD_BC | SCF_RSP_R1;
    return sdspi_host_do_transaction(device, &cmd) == ESP_OK &&
           cmd.response[0] == SD_SPI_R1_IDLE_STATE;
}

void hold_pin(uint8_t pin, bool high)
{
    const auto gpio = static_cast<gpio_num_t>(pin);
    od_hal_gpio_config_output(pin, high);
    gpio_hold_dis(gpio);
    gpio_hold_en(gpio);
}
} // namespace

void od_sd_esp_reload()
{
#if OD_SD_TRANSACTION_GUARD
    if (s_guard_latch_held && s_mount != nullptr) return;
    if (!disarm_guard_latch()) {
        s_socket = nullptr;
        return;
    }
#endif
    s_socket = nullptr;
    s_spi_ready = false;
    s_sample = s_stable = Detect::Unknown;
    const FlashConfig *selected;
    if (!globalConfig.loaded ||
        od_sd_record_select(globalConfig.flash_configs, globalConfig.flash_config_count, &selected) !=
            OD_SD_RECORD_SELECTED ||
        !socket_usable(*selected)) {
        return;
    }
#if OD_SD_TRANSACTION_GUARD
    if (od_sd_guard_socket_qualified(*selected) &&
        (!wired(selected->card_detect_pin) || !od_sd_guard_latch_pin_available(*selected))) return;
#endif
    s_socket = selected;
    idle_pins();
    gpio_hold_dis(static_cast<gpio_num_t>(s_socket->cs_pin));
    if (switched()) gpio_hold_dis(static_cast<gpio_num_t>(s_socket->power_pin));
    if (wired(s_socket->card_detect_pin)) s_last_poll = od_hal_uptime_ms();
}

void od_sd_esp_poll(uint32_t now_ms)
{
#if OD_SD_TRANSACTION_GUARD
    if (s_guard_latch_held) {
        if (s_mount != nullptr && s_mount->guarded) (void)guard_latch_live(*s_mount);
        return;
    }
#endif
    if (s_socket == nullptr || !wired(s_socket->card_detect_pin) || now_ms - s_last_poll < kPollMs) return;
    s_last_poll = now_ms;
    const Detect reading = sample_present() ? Detect::Present : Detect::Absent;
    if (reading == s_sample && reading != s_stable) {
        if (s_stable != Detect::Unknown) {
            if (reading == Detect::Absent) {
                ++s_card_changes;
                if (s_mount != nullptr) s_mount->lost = true;
            }
            s_spi_ready = false;
        }
        s_stable = reading;
    }
    s_sample = reading;
}

uint32_t od_sd_esp_card_changes()
{
    return s_card_changes;
}

const char *od_sd_esp_mount(bool store_transaction, bool *no_store)
{
    return od_sd_esp_mount(store_transaction ? od_sd_mount_intent::Upload : od_sd_mount_intent::ReadOnly,
                           no_store);
}

bool od_sd_esp_guard_available()
{
#if OD_SD_TRANSACTION_GUARD
    return s_socket != nullptr && wired(s_socket->card_detect_pin) &&
           od_sd_guard_socket_qualified(*s_socket);
#else
    return false;
#endif
}

bool od_sd_esp_guarded()
{
#if OD_SD_TRANSACTION_GUARD
    return s_mount != nullptr && s_mount->guarded;
#else
    return false;
#endif
}

bool od_sd_esp_check_continuity()
{
    if (s_mount == nullptr || s_mount->io_failed || s_mount->lost) return false;
#if OD_SD_TRANSACTION_GUARD
    if (s_mount->guarded) return guard_same_card(*s_mount);
#endif
    return true;
}

bool od_sd_esp_guard_quiesce()
{
#if OD_SD_TRANSACTION_GUARD
    return !od_sd_esp_guarded() && disarm_guard_latch();
#else
    return true;
#endif
}

const char *od_sd_esp_mount(od_sd_mount_intent intent, bool *no_store)
{
    const bool store_transaction = intent == od_sd_mount_intent::Upload;
    if (no_store != nullptr) *no_store = false;
    if (s_socket == nullptr) {
        if (no_store != nullptr) {
            const FlashConfig *selected;
            *no_store = !globalConfig.loaded ||
                od_sd_record_select(globalConfig.flash_configs, globalConfig.flash_config_count,
                                    &selected) == OD_SD_RECORD_NONE;
        }
        return nullptr;
    }
    if (s_mount != nullptr || opendisplay_display_spi_raw_is_open() ||
        epdRefreshInProgress || (!store_transaction && (od_xfer_active() || od_display_active()))) {
        return nullptr;
    }
#if OD_SD_TRANSACTION_GUARD
    const bool qualified = od_sd_esp_guard_available();
    if (!disarm_guard_latch() || (qualified && !od_sd_guard_latch_pin_available(*s_socket))) return nullptr;
#endif
    if (!present_before_init()) {
        if (no_store != nullptr) *no_store = true;
        return nullptr;
    }

    auto *mount = new (std::nothrow) CardMount;
    if (mount == nullptr) return nullptr;
    mount->transaction = store_transaction;
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    BYTE disk;
    esp_err_t init;
    FRESULT fs_result;

#if OD_SD_TRANSACTION_GUARD
    mount->qualified_socket = qualified;
    if (qualified && intent != od_sd_mount_intent::ReadOnly) {
        s_guard_latch_held = true;
        if (!od_sd_guard_latch_arm(*s_socket, mount->removal_generation)) {
            (void)disarm_guard_latch();
            delete mount;
            return nullptr;
        }
        mount->guarded = true;
    }
#endif

    // Without detect, a replacement card may see panel clocks during shutdown.
    if (!wired(s_socket->card_detect_pin)) s_spi_ready = false;
    epdSessionForceOff();
    s_spi_ready = false;
    od_watchdog_app_service();
#if OD_SD_TRANSACTION_GUARD
    if (mount->guarded) {
        s_mount = mount;
        if (!guard_latch_live(*mount)) goto cleanup;
    }
#endif
    if (!open_bus(mount->bus)) goto cleanup;
    host.slot = mount->bus.device;
    s_init_silent = true;
    host.do_transaction = no_store != nullptr ? init_card_command : card_command;
    init = sdmmc_card_init(&host, &mount->card);
    if (init != ESP_OK) {
        if (no_store != nullptr && !wired(s_socket->card_detect_pin) &&
            init == ESP_ERR_TIMEOUT && s_init_silent) *no_store = true;
        goto cleanup;
    }
    note_spi_ready();
#if OD_SD_TRANSACTION_GUARD
    if (mount->guarded) {
        if (!read_cid(*mount, mount->cid)) {
            poison(*mount);
            goto cleanup;
        }
        mount->identified = true;
    }
#endif

    // Reject GPT, including a hybrid MBR exposing a FAT partition to FatFs.
    if (mount->card.csd.sector_size != 512) {
        if (no_store != nullptr) *no_store = true;
        goto cleanup;
    }
    if (no_store == nullptr && !writable_card(*mount)) goto cleanup;
    if (sdmmc_read_sectors(&mount->card, mount->fs.win, 1, 1) != ESP_OK) {
#if OD_SD_TRANSACTION_GUARD
        if (mount->guarded) poison(*mount);
#endif
        goto cleanup;
    }
    if (std::memcmp(mount->fs.win, "EFI PART", 8u) == 0) {
        if (no_store != nullptr) *no_store = true;
        goto cleanup;
    }
    if (ff_diskio_get_drive(&disk) != ESP_OK) goto cleanup;

    mount->disk = disk;
    mount->drive[0] = '0' + disk;
    mount->drive[1] = ':';
    mount->drive[2] = '\0';
    s_mount = mount;
    ff_diskio_register(disk, &kCardDisk);
    // FatFs can continue its partition search after a failed boot sector read.
    fs_result = f_mount(&mount->fs, mount->drive, 1);
    if (fs_result != FR_OK) {
        if (no_store != nullptr) {
            *no_store = !mount->io_failed &&
                (fs_result == FR_NO_FILESYSTEM || (fs_result == FR_DISK_ERR && !od_sd_esp_guarded()));
        }
        goto cleanup;
    }
    if (mount->fs.fs_type != FS_FAT16 && mount->fs.fs_type != FS_FAT32) {
        if (no_store != nullptr) *no_store = !mount->io_failed;
        goto cleanup;
    }
    if (!volume_info(*mount) || (no_store != nullptr && !writable_card(*mount))) goto cleanup;

#if OD_SD_TRANSACTION_GUARD
    if (mount->guarded && !guard_same_card(*mount)) goto cleanup;
#endif
    return mount->drive;

cleanup:
#if OD_SD_TRANSACTION_GUARD
    if (mount->guarded && no_store != nullptr && *no_store && !guard_same_card(*mount)) {
        *no_store = false;
    }
    if (!close_mount(mount) && no_store != nullptr) *no_store = false;
#else
    (void)close_mount(mount);
#endif
    s_mount = nullptr;
    return nullptr;
}

#if OD_SD_TRANSACTION_GUARD
static bool finish_guarded(bool discard, bool drain_latch = true)
{
    CardMount &mount = *s_mount;
    if (discard) poison(mount);
    if (mount.closing) return false;
    mount.closing = true;
    if (guard_same_card(mount)) od_cardstore_before_unmount();
    const bool continuous = guard_same_card(mount);
    if (!continuous) od_cardstore_discard_unmount();
    const bool closed = close_mount(&mount, drain_latch);
    s_mount = nullptr;
    if (!closed) s_spi_ready = false;
    return continuous && closed;
}
#endif

bool od_sd_esp_finish()
{
#if OD_SD_TRANSACTION_GUARD
    if (s_mount == nullptr) return disarm_guard_latch();
    if (s_mount->guarded) return finish_guarded(false);
#else
    if (s_mount == nullptr) return true;
#endif
    od_cardstore_before_unmount();
    (void)close_mount(s_mount);
    s_mount = nullptr;
    return true;
}

void od_sd_esp_yield()
{
    (void)od_sd_esp_finish();
}

#if OD_SD_TRANSACTION_GUARD
void od_sd_esp_discard_for_power_cut()
{
    if (od_sd_esp_guarded()) {
        (void)finish_guarded(true, false);
    }
}
#endif

void od_sd_esp_discard()
{
#if OD_SD_TRANSACTION_GUARD
    if (od_sd_esp_guarded()) {
        (void)finish_guarded(true);
        return;
    }
#endif
    od_sd_esp_yield();
}

void od_sd_esp_volume(uint64_t &capacity, uint32_t &serial)
{
    capacity = s_mount->capacity;
    serial = s_mount->serial;
}

bool od_sd_esp_io_failed()
{
    return s_mount != nullptr && s_mount->io_failed;
}

bool od_sd_esp_mounted_present()
{
    if (s_mount == nullptr || card_detect_lost()) return false;
#if OD_SD_TRANSACTION_GUARD
    if (s_mount->guarded) return guard_same_card(*s_mount);
#endif
    od_watchdog_app_service();
    if (sdmmc_get_status(&s_mount->card) != ESP_OK) {
        s_mount->lost = true;
        s_spi_ready = false;
        ++s_card_changes;
    }
    return !s_mount->lost;
}

bool od_sd_esp_transaction_active()
{
    return od_sd_esp_guarded() || (s_mount != nullptr && s_mount->transaction);
}

void od_sd_esp_prepare_panel()
{
    if (s_socket == nullptr) return;
    od_sd_esp_yield();
#if OD_SD_TRANSACTION_GUARD
    if (!od_sd_esp_guard_quiesce()) return;
#endif
    idle_pins();
    if (!switched() && !(wired(s_socket->card_detect_pin) && s_spi_ready) && present_before_init()) {
        s_spi_ready = false;
        epdSessionForceOff();
        CardBus bus;
        od_watchdog_app_service();
        if (open_bus(bus) && enter_spi(bus.device)) {
            note_spi_ready();
        } else {
            od_log_warn("SD: could not enter SPI mode before panel session");
        }
        close_bus(bus);
    }
    // The panel can drive MISO as soon as its CS is asserted.
    od_hal_gpio_config_input(s_socket->miso_pin, false, false);
}

bool od_sd_esp_cut_unprimed_native_panel()
{
    if (s_socket == nullptr || switched() || s_spi_ready || !native_panel()) return false;
    const auto &ctrl = *od_controller_esp();
    if (!gpio_usable(ctrl.en_pin, true) && !gpio_usable(ctrl.ite_en_pin, true)) return false;
    // A warm native controller can drop its supplies without clocking an unprimed card.
    native_supplies_off();
    return true;
}

bool od_sd_esp_owns_idle_pin(uint8_t pin)
{
    return s_socket != nullptr && (pin == s_socket->cs_pin ||
                                   (switched() && pin == s_socket->power_pin));
}

void od_sd_esp_hold_for_sleep()
{
#if OD_SD_TRANSACTION_GUARD
    if (!od_sd_esp_guard_quiesce()) return;
#endif
    if (s_socket == nullptr) return;
    if (switched()) hold_pin(s_socket->power_pin, s_socket->power_active == 0u);
    hold_pin(s_socket->cs_pin, !switched());
#if !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP
    gpio_deep_sleep_hold_en();
#endif
}

#if OD_SD_SELF_CHECK
void od_sd_esp_self_check()
{
    if (s_socket == nullptr) return;
    const char *drive = od_sd_esp_mount(false);
    if (drive == nullptr) {
        od_log_warn("SD self-check: mount failed");
        return;
    }
    char root[] = {drive[0], ':', '/', '\0'};
    FF_DIR dir;
    FILINFO entry;
    FRESULT result = f_opendir(&dir, root);
    if (result == FR_OK) {
        result = f_readdir(&dir, &entry);
        (void)f_closedir(&dir);
    }
    od_sd_esp_yield();
    od_log_info("SD self-check: root directory result %d", static_cast<int>(result));
}
#endif
