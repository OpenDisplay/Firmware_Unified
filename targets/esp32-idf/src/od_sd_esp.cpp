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
#include "light_sleep.h"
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
#endif

extern struct od_config globalConfig;

namespace {
constexpr auto kHost = SPI2_HOST;
constexpr uint32_t kPollMs = 1000u;
constexpr unsigned kAutoWriteProbes = 3u;
constexpr uint32_t kExplicitWriteRetryMs = 5000u;

struct CardBus {
    sdspi_dev_handle_t device = -1;
    bool up = false;
    bool claimed = false;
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
    bool removed = false;
    bool io_failed = false;
    bool write_pending = false;
    uint8_t write_probes = 0u;
    uint32_t last_write_probe_ms = 0u;
    bool transaction;
    bool closing = false;
    bool files_closed = false;
    bool clean = true;
    bool emergency = false;
#if OD_SD_TRANSACTION_GUARD
    alignas(4) uint8_t cid[16] = {};
    uint32_t removal_generation = 0u;
    bool qualified_socket = false;
    bool guarded = false;
    // The removal latch is armed; without one, detect samples and the card ID guard the mount.
    bool latched = false;
    bool identified = false;
    bool legacy_mark = false;
    bool reading_sector = false;
#endif
};

enum class Detect : uint8_t { Unknown, Absent, Present };
enum class CloseMode : uint8_t { Normal, Retry, Discard, Emergency };

const FlashConfig *s_socket;
CardMount *s_mount;
CardBus s_panel_bus;
bool s_panel_card_powered;
uint32_t s_release_retry_ms;
bool s_init_silent;
uint32_t s_last_poll;
uint32_t s_card_changes;
#if OD_ESP32_STORE_COEXISTENCE
uint32_t s_card_insertions;
#endif
Detect s_sample;
Detect s_stable;
bool s_spi_ready;

void poison(CardMount &mount)
{
    if (!mount.lost) ++s_card_changes;
    mount.lost = true;
    mount.io_failed = true;
    s_spi_ready = false;
}

#if OD_SD_TRANSACTION_GUARD
bool s_guard_latch_held;
// A display lease. Its removal latch, where the detect pin has one, stays armed across the lease's
// read mounts and the panel's use of the bus, and stands in for every detect sample meanwhile:
// sampling would reconfigure the claimed pin.
bool s_lease_open;
bool s_lease_latch;
uint32_t s_lease_generation;

bool disarm_guard_latch()
{
    if (s_guard_latch_held && !od_sd_guard_latch_disarm()) return false;
    s_guard_latch_held = false;
    return true;
}

bool wired(uint8_t pin);
bool detect_present();

bool guard_latch_live(CardMount &mount)
{
    const bool present = mount.latched ? od_sd_guard_latch_current(mount.removal_generation)
                                       : !wired(s_socket->card_detect_pin) || detect_present();
    if (!present) {
        mount.removed = true;
        poison(mount);
    }
    return !mount.lost && !mount.io_failed;
}

bool guard_same_card(CardMount &mount);
#endif

bool wired(uint8_t pin)
{
    return pin != 0u && pin != OD_PIN_UNUSED;
}

bool gpio_usable(uint8_t pin, bool output, const char *role = nullptr)
{
    const bool valid = pin < GPIO_NUM_MAX &&
                       (output ? GPIO_IS_VALID_OUTPUT_GPIO(pin) : GPIO_IS_VALID_GPIO(pin));
    if (valid && !esp_gpio_is_reserved(UINT64_C(1) << pin)) return true;
    if (role) od_log_warn("SD reload: %s GPIO %u %s", role, pin, valid ? "reserved" : "invalid");
    return false;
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
    if (globalConfig.display_count == 0u) {
        od_log_warn("SD reload: no display");
        return false;
    }
    if (!shares_panel(sd, globalConfig.displays[0])) {
        od_log_warn("SD reload: SCK/MOSI GPIO %u/%u differ from panel CLK/DATA %u/%u",
                    sd.sck_pin, sd.mosi_pin, globalConfig.displays[0].clk_pin, globalConfig.displays[0].data_pin);
        return false;
    }
    if (od_controller_esp()->cls == OD_CTRL_CLASS_PARALLEL) {
        od_log_warn("SD reload: parallel panel");
        return false;
    }
    const uint8_t pins[] = {sd.sck_pin, sd.mosi_pin, sd.miso_pin, sd.cs_pin,
                            sd.power_pin, sd.card_detect_pin};
    uint64_t seen = 0u;
    for (uint8_t pin : pins) {
        if (!wired(pin)) continue;
#ifdef CONFIG_SPIRAM_MODE_OCT
        // Octal PSRAM uses GPIO33–37 even when the flash is quad SPI.
        if (pin >= 33u && pin <= 37u) {
            od_log_warn("SD reload: GPIO %u used by octal PSRAM", pin);
            return false;
        }
#endif
        const bool input_only_ok = pin == sd.card_detect_pin && (sd.flags & OD_FLASH_FLAG_CD_EXT_PULL);
        if (!gpio_usable(pin, !input_only_ok, "socket")) return false;
        const uint64_t bit = UINT64_C(1) << pin;
        if ((seen & bit) != 0u) {
            od_log_warn("SD reload: duplicate socket GPIO %u", pin);
            return false;
        }
        seen |= bit;
    }
    const auto conflicts = [seen](uint8_t pin, const char *role) {
        if (pin >= GPIO_NUM_MAX || (seen & (UINT64_C(1) << pin)) == 0u) return false;
        od_log_warn("SD reload: GPIO %u conflicts with %s", pin, role);
        return true;
    };

    const auto &sys = globalConfig.system_config;
    const auto &ctrl = *od_controller_esp();
    const uint8_t rails[] = {sys.pwr_pin, sys.pwr_pin_2, sys.pwr_pin_3, ctrl.en_pin, ctrl.ite_en_pin};
    for (uint8_t pin : rails) {
        if (conflicts(pin, "rail")) return false;
    }
    if (ctrl.cls == OD_CTRL_CLASS_IT8951 && ctrl.miso_pin != sd.miso_pin && conflicts(ctrl.miso_pin, "IT8951 MISO")) {
        return false;
    }

    for (uint8_t i = 0; i < globalConfig.display_count; ++i) {
        const auto &d = globalConfig.displays[i];
        const uint8_t controls[] = {d.cs_pin, d.cs_pin_2, d.reset_pin, d.busy_pin, d.aux_pin_1,
                                    d.aux_pin_2, d.aux_pin_3, d.aux_pin_4, d.aux_pin_5, d.aux_pin_6};
        for (uint8_t pin : controls) {
            if (conflicts(pin, "panel control")) return false;
        }
        // The reTerminal E1003 uses the SD MISO line as the panel D/C pin.
        if (d.dc_pin != sd.miso_pin && conflicts(d.dc_pin, "panel DC")) return false;
        const bool shared_bus = shares_panel(sd, d);
        if (!shared_bus && (conflicts(d.clk_pin, "panel bus") || conflicts(d.data_pin, "panel bus"))) {
            return false;
        }
        if (shared_bus &&
            ((d.cs_pin != OD_PIN_UNUSED && !gpio_usable(d.cs_pin, true, "panel CS")) ||
             (d.cs_pin_2 != OD_PIN_UNUSED && !gpio_usable(d.cs_pin_2, true, "panel CS")))) {
            return false;
        }
    }

    for (uint8_t i = 0; i < globalConfig.led_count; ++i) {
        const auto &led = globalConfig.leds[i];
        if (conflicts(led.led_1_r, "LED") || conflicts(led.led_2_g, "LED") ||
            conflicts(led.led_3_b, "LED") || conflicts(led.led_4, "LED")) return false;
    }
    for (uint8_t i = 0; i < globalConfig.binary_input_count; ++i) {
        const auto &input = globalConfig.binary_inputs[i];
        if (input.button_data_byte_index > 10u) continue;
        if (input.input_type == BINARY_INPUT_TYPE_ADC_LADDER) {
            if (conflicts(input.input_pin_1, "ADC ladder")) return false;
            continue;
        }
        if (input.input_type != OD_INPUT_TYPE_BUTTON) continue;
        const uint8_t buttons[] = {input.input_pin_1, input.input_pin_2, input.input_pin_3, input.input_pin_4,
                                   input.input_pin_5, input.input_pin_6, input.input_pin_7, input.input_pin_8};
        for (uint8_t j = 0; j < sizeof buttons; ++j) {
            if (input.pins_used != 0u && (input.pins_used & (1u << j)) == 0u) continue;
            if (conflicts(buttons[j], "button")) return false;
        }
    }
    for (uint8_t i = 0; i < globalConfig.passive_buzzer_count; ++i) {
        const auto &buzzer = globalConfig.passive_buzzers[i];
        if (conflicts(buzzer.drive_pin, "buzzer") || conflicts(buzzer.enable_pin, "buzzer")) return false;
    }
    for (uint8_t i = 0; i < globalConfig.touch_controller_count; ++i) {
        const auto &touch = globalConfig.touch_controllers[i];
        // Deep sleep drives reset and power-enable even for disabled controllers.
        if (conflicts(touch.rst_pin, "touch") || conflicts(touch.enable_pin, "touch") ||
            (touch.touch_ic_type == OD_TOUCH_IC_GT911 && conflicts(touch.int_pin, "touch"))) return false;
    }
    for (uint8_t i = 0; i < globalConfig.data_bus_count; ++i) {
        const auto &bus = globalConfig.data_buses[i];
        if (dataBusUsable(bus) && (conflicts(bus.pin_1, "I2C") || conflicts(bus.pin_2, "I2C"))) return false;
    }

    const auto &power = globalConfig.power_option;
    if (conflicts(power.battery_sense_pin, "power") || conflicts(power.battery_sense_enable_pin, "power") ||
        conflicts(power.charge_enable_pin, "power") || conflicts(power.charge_state_pin, "power")) return false;

    // Panel power drives these pins whenever an AXP2101 is configured, even if probing fails.
    for (uint8_t i = 0; i < globalConfig.sensor_count; ++i) {
        if (globalConfig.sensors[i].sensor_type != OD_SENSOR_TYPE_AXP2101) continue;
        if (conflicts(kAxp2101EnablePin, "AXP2101") || conflicts(kAxp2101SdaPin, "AXP2101") ||
            conflicts(kAxp2101SclPin, "AXP2101")) return false;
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

bool detect_present()
{
#if OD_SD_TRANSACTION_GUARD
    if (s_lease_latch) return od_sd_guard_latch_current(s_lease_generation);
#endif
    return sample_present();
}

bool present_before_init()
{
    if (!wired(s_socket->card_detect_pin)) return true;
    if (detect_present()) {
        OD_SLIDE(inserted(true));
        return true;
    }
    OD_SLIDE(inserted(false));
    s_spi_ready = false;
    // The next card counts as a new one, also when no poll falls into the time between the two.
    if (s_stable == Detect::Present) ++s_card_changes;
    s_sample = s_stable = Detect::Absent;
    return false;
}

void note_spi_ready()
{
    OD_SLIDE(inserted(true));
    s_spi_ready = true;
    if (wired(s_socket->card_detect_pin) && s_stable == Detect::Unknown) {
        s_stable = Detect::Present;
    }
}

bool card_removed(CardMount &mount)
{
    if (mount.removed) return true;
#if OD_SD_TRANSACTION_GUARD
    if (mount.guarded) {
        (void)guard_latch_live(mount);
        return mount.removed;
    }
#endif
    if (wired(s_socket->card_detect_pin) && !detect_present()) {
        mount.removed = true;
        poison(mount);
        s_sample = s_stable = Detect::Absent;
    }
    return mount.removed;
}

bool card_detect_lost()
{
    if (s_mount == nullptr || s_mount->files_closed) return true;
    return card_removed(*s_mount) || s_mount->lost;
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
    if (s_mount == nullptr || s_mount->files_closed) return RES_ERROR;
    if (!disk_range(sector, count)) {
#if OD_SD_TRANSACTION_GUARD
        if (s_mount->legacy_mark) poison(*s_mount);
#endif
        return RES_PARERR;
    }
    constexpr UINT chunk = 8u;
    while (count != 0u) {
        od_watchdog_app_service();
        const UINT step = count < chunk ? count : chunk;
#if OD_SD_TRANSACTION_GUARD
        s_mount->reading_sector = true;
#endif
        esp_err_t err = card_detect_lost() ? ESP_FAIL :
                        sdmmc_read_sectors(&s_mount->card, buf, sector, step);
#if OD_SD_TRANSACTION_GUARD
        s_mount->reading_sector = false;
        if (s_mount->guarded) {
            if (err != ESP_OK || !guard_latch_live(*s_mount)) {
                if (s_mount->legacy_mark) s_mount->io_failed = true;
                else poison(*s_mount);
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
    if (card_detect_lost() || s_mount->io_failed) return RES_ERROR;
#if OD_SD_TRANSACTION_GUARD
    if (s_mount->qualified_socket &&
        (!s_mount->guarded || s_mount->legacy_mark || s_mount->capacity == 0u)) return RES_ERROR;
#endif
    if (!disk_range(sector, count)) return RES_PARERR;
    while (count != 0u) {
        od_watchdog_app_service();
        if (card_detect_lost()) return RES_ERROR;
#if OD_SD_TRANSACTION_GUARD
        if (s_mount->guarded && !guard_same_card(*s_mount)) return RES_ERROR;
#endif
        s_mount->write_pending = true;
        if (sdmmc_write_sectors(&s_mount->card, buf, sector, 1u) != ESP_OK) {
            poison(*s_mount);
            return RES_ERROR;
        }
        s_mount->write_pending = false;
#if OD_SD_TRANSACTION_GUARD
        if (s_mount->guarded && !guard_latch_live(*s_mount)) return RES_ERROR;
#endif
        buf += 512u;
        ++sector;
        --count;
    }
    return RES_OK;
}

DRESULT card_ioctl(BYTE, BYTE cmd, void *buf)
{
    if (card_detect_lost()) return RES_ERROR;
#if OD_SD_TRANSACTION_GUARD
    if (s_mount->guarded &&
        !(cmd == CTRL_SYNC ? guard_same_card(*s_mount) : guard_latch_live(*s_mount))) {
        return RES_ERROR;
    }
#endif
    if (cmd == CTRL_SYNC) return s_mount->io_failed ? RES_ERROR : RES_OK;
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
            // Only a mark sector read can be followed by a new continuity proof.
            // A latch failure or failed CID command still revokes the mount permanently.
            if (mount->legacy_mark && mount->reading_sector) mount->io_failed = true;
            else poison(*mount);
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

    if (!mount.identified || !guard_latch_live(mount) || !read_cid(mount, observed)) {
        poison(mount);
        return false;
    }
    if (std::memcmp(observed, mount.cid, sizeof observed) == 0) return true;
    mount.removed = true;
    poison(mount);
    return false;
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

bool native_switched()
{
    const auto &ctrl = *od_controller_esp();
    return native_panel() && (gpio_usable(ctrl.en_pin, true) || gpio_usable(ctrl.ite_en_pin, true));
}

void native_supplies_off()
{
    const auto &ctrl = *od_controller_esp();
    if (gpio_usable(ctrl.en_pin, true)) od_hal_gpio_config_output(ctrl.en_pin, false);
    if (gpio_usable(ctrl.ite_en_pin, true)) od_hal_gpio_config_output(ctrl.ite_en_pin, false);
}

bool panel_switched()
{
    const uint8_t pin = globalConfig.system_config.pwr_pin;
    bool power_switch = gpio_usable(pin, true);
    for (uint8_t i = 0; i < globalConfig.display_count; ++i) {
        power_switch = power_switch && !panel_pin(globalConfig.displays[i], pin);
    }
    return power_switch;
}

void set_panel_cs(bool high)
{
    for (uint8_t i = 0; i < globalConfig.display_count; ++i) {
        const auto &d = globalConfig.displays[i];
        if (!shares_panel(*s_socket, d)) continue;
        if (d.cs_pin != OD_PIN_UNUSED) od_hal_gpio_config_output(d.cs_pin, high);
        if (d.cs_pin_2 != OD_PIN_UNUSED) od_hal_gpio_config_output(d.cs_pin_2, high);
    }
}

void park_panel_cs()
{
    const auto &sys = globalConfig.system_config;
    if (panel_switched()) {
        od_hal_gpio_config_output(sys.pwr_pin, (sys.device_flags & OD_DEVICE_FLAG_PWR_PIN_ACTIVE_LOW) != 0);
    }
    if (native_switched()) native_supplies_off();
    // With all its lines low, a panel without supply loads the clock and data after a few
    // milliseconds without traffic, and the card misreads the next command. A high CS prevents that.
    set_panel_cs(true);
}

bool open_bus(CardBus &bus, uint32_t *panel_power_ms = nullptr)
{
    bus.claimed = true;
    const auto &sd = *s_socket;
    lightSleepEnd();
    park_panel_cs();
    if (panel_power_ms) od_hal_gpio_config_output(sd.cs_pin, true);
    if (switched()) {
        od_hal_gpio_config_output(sd.power_pin, sd.power_active != 0u);
        if (panel_power_ms) *panel_power_ms = od_hal_uptime_ms();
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
    // With CS high, MISO can float low and cost 40 ms per command. Post-write busy polling stays enabled.
    device.wait_for_miso = -1;
    // Card detect is sampled here, so sdspi must not configure its own pull or polarity.
    return sdspi_host_init() == ESP_OK && sdspi_host_init_device(&device, &bus.device) == ESP_OK;
}

bool close_bus(CardBus &bus, bool keep_power = false)
{
    if (!bus.claimed) return true;
    if (bus.device >= 0) {
        if (sdspi_host_remove_device(bus.device) != ESP_OK) return false;
        bus.device = -1;
    }
    const bool park_bus_pins = bus.up;
    if (bus.up && spi_bus_free(kHost) != ESP_OK) return false;
    // Keep CS deselected through bus release, then park clock/data before
    // removing the supply. MISO is an input while the card is still powered.
    if (park_bus_pins) {
        od_hal_gpio_config_output(s_socket->sck_pin, false);
        od_hal_gpio_config_output(s_socket->mosi_pin, false);
        od_hal_gpio_config_input(s_socket->miso_pin, false, false);
    }
    // A panel without supply is only fed through its CS while the card needs the bus.
    if (panel_switched() || native_switched()) set_panel_cs(false);
    if (keep_power) {
        od_hal_gpio_config_output(s_socket->cs_pin, true);
        bus = {};
        return true;
    }
    if (switched()) s_spi_ready = false;
    idle_pins();
    if (park_bus_pins) od_hal_gpio_config_output(s_socket->miso_pin, false);
    bus = {};
    return true;
}

bool write_idle(CardMount &mount, bool retry_blocked)
{
    if (!mount.write_pending) return true;
    if (mount.emergency || card_removed(mount)) {
        mount.write_pending = false;
        return true;
    }
    const bool exhausted = mount.write_probes >= kAutoWriteProbes;
    if (exhausted && !retry_blocked) return false;
    const uint32_t now = od_hal_uptime_ms();
    const uint32_t retry_ms = exhausted ? kExplicitWriteRetryMs : kPollMs;
    if (mount.write_probes != 0u && now - mount.last_write_probe_ms < retry_ms) return false;
    mount.last_write_probe_ms = now;
    s_release_retry_ms = now;
    if (!exhausted) ++mount.write_probes;
    od_watchdog_app_service();
    // A timed-out write may still be busy. Require an SD data response: a
    // status-only response could misread the card's busy-low MISO as success.
    alignas(4) uint8_t csd[16] = {};
    sdmmc_command_t cmd = {};
    cmd.opcode = MMC_SEND_CSD;
    cmd.flags = SCF_CMD_READ | SCF_CMD_ADTC | SCF_RSP_R1;
    cmd.data = csd;
    cmd.datalen = sizeof csd;
    cmd.timeout_ms = 100u;
    const bool reply = sdspi_host_do_transaction(mount.bus.device, &cmd) == ESP_OK &&
                       cmd.response[0] == 0u;
    bool nonzero = false;
    bool nonerased = false;
    for (uint8_t byte : csd) {
        nonzero |= byte != 0u;
        nonerased |= byte != 0xffu;
    }
    if (!card_removed(mount) && !(reply && nonzero && nonerased)) {
        if (!exhausted && mount.write_probes == kAutoWriteProbes) {
            od_log_warn("SD: write readiness unconfirmed; keeping socket power and SPI ownership");
        }
        return false;
    }
    mount.write_pending = false;
    return true;
}

bool close_mount(CardMount &mount, CloseMode mode)
{
    if (!write_idle(mount, mode == CloseMode::Retry)) return false;
    if (mount.disk != FF_DRV_NOT_USED) {
        if (f_mount(nullptr, mount.drive, 0) != FR_OK) return false;
        ff_diskio_unregister(mount.disk);
        mount.disk = FF_DRV_NOT_USED;
    }
    return close_bus(mount.bus);
}

bool finish_mount(CloseMode mode = CloseMode::Normal)
{
    CardMount &mount = *s_mount;
    if (mount.closing) return false;
    mount.emergency |= mode == CloseMode::Emergency;
    if (!mount.files_closed) {
        mount.closing = true;
        mount.clean = mode != CloseMode::Discard && !mount.emergency &&
                      !card_removed(mount) && !mount.lost && !mount.io_failed;
#if OD_SD_TRANSACTION_GUARD
        if (mount.clean && mount.guarded) mount.clean = guard_same_card(mount);
#endif
        if (mount.clean) {
            mount.clean = od_cardstore_before_unmount() && !mount.io_failed && !mount.lost;
        }
#if OD_SD_TRANSACTION_GUARD
        if (mount.clean && mount.guarded) mount.clean = guard_same_card(mount);
#endif
        if (!mount.clean) {
            poison(mount);
            od_cardstore_discard_unmount();
        }
        mount.files_closed = true;
        mount.closing = false;
    }

    if (!close_mount(mount, mode)) {
        mount.clean = false;
        poison(mount);
        if (!mount.write_pending) s_release_retry_ms = od_hal_uptime_ms();
        return false;
    }
    const bool clean = mount.clean && !card_removed(mount);
    s_mount = nullptr;
    delete &mount;
#if OD_SD_TRANSACTION_GUARD
    if (mode != CloseMode::Emergency && !disarm_guard_latch()) {
        s_release_retry_ms = od_hal_uptime_ms();
        return false;
    }
#endif
    return clean;
}

bool enter_spi(sdspi_dev_handle_t device, bool &silent)
{
    // sdspi emits 80 clocks with CS high before each CMD0. Some cards need CMD0 twice.
    sdmmc_command_t cmd = {};
    cmd.opcode = MMC_GO_IDLE_STATE;
    cmd.flags = SCF_CMD_BC | SCF_RSP_R0;
    cmd.timeout_ms = 100u;
    (void)sdspi_host_do_transaction(device, &cmd);
    od_hal_delay_ms(20u);
    cmd.flags = SCF_CMD_BC | SCF_RSP_R1;
    const esp_err_t result = sdspi_host_do_transaction(device, &cmd);
    silent = result == ESP_ERR_TIMEOUT;
    return result == ESP_OK && cmd.response[0] == SD_SPI_R1_IDLE_STATE;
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
    if (s_mount != nullptr || s_panel_bus.claimed) {
        od_log_warn("SD reload: %s busy", s_mount != nullptr ? "mount" : "panel bus");
        return;
    }
    od_sd_esp_finish_panel();
#if OD_SD_TRANSACTION_GUARD
    if (!disarm_guard_latch() || !od_sd_esp_lease_latch_release()) {
        od_log_warn("SD reload: %s latch release failed", s_guard_latch_held ? "guard" : "lease");
        s_socket = nullptr;
        return;
    }
#endif
    s_socket = nullptr;
    s_spi_ready = false;
    s_sample = s_stable = Detect::Unknown;
    const FlashConfig *selected;
    const auto result = od_sd_record_select(globalConfig.flash_configs, globalConfig.flash_config_count,
                                            &selected);
    if (result == OD_SD_RECORD_NONE) {
        for (uint8_t i = 0; i < globalConfig.flash_config_count; ++i) {
            const auto &sd = globalConfig.flash_configs[i];
            if (sd.flash_ic_type != OD_FLASH_IC_SD_CARD) continue;
            od_log_warn("SD reload: no qualifying record, flags %u mode %u SCK/MOSI/MISO/CS %u/%u/%u/%u power %u active %u",
                        sd.flags, sd.mode, sd.sck_pin, sd.mosi_pin, sd.miso_pin, sd.cs_pin, sd.power_pin, sd.power_active);
        }
        return;
    }
    if (!globalConfig.loaded) {
        od_log_warn("SD reload: config not loaded");
        return;
    }
    if (result == OD_SD_RECORD_CONFLICT) {
        od_log_warn("SD reload: conflicting SD records");
        return;
    }
    if (!socket_usable(*selected)) return;
    s_socket = selected;
    idle_pins();
    gpio_hold_dis(static_cast<gpio_num_t>(s_socket->cs_pin));
    if (switched()) gpio_hold_dis(static_cast<gpio_num_t>(s_socket->power_pin));
    if (wired(s_socket->card_detect_pin)) s_last_poll = od_hal_uptime_ms();
}

void od_sd_esp_poll(uint32_t now_ms)
{
    bool release_pending = s_panel_bus.claimed || (s_mount != nullptr && s_mount->files_closed);
#if OD_SD_TRANSACTION_GUARD
    release_pending = release_pending || (s_guard_latch_held && s_mount == nullptr);
#endif
    if (release_pending && now_ms - s_release_retry_ms >= kPollMs) {
        s_release_retry_ms = now_ms;
        (void)od_sd_esp_quiesce();
    }
#if OD_SD_TRANSACTION_GUARD
    if (s_guard_latch_held) {
        if (s_mount != nullptr && s_mount->guarded) (void)guard_latch_live(*s_mount);
        return;
    }
    if (s_lease_latch) return;
#endif
    if (s_socket == nullptr || !wired(s_socket->card_detect_pin) || now_ms - s_last_poll < kPollMs) return;
    s_last_poll = now_ms;
    const Detect reading = sample_present() ? Detect::Present : Detect::Absent;
    // At the first look already: another card may be in before the second.
    if (reading == Detect::Absent) s_spi_ready = false;
    if (reading == s_sample && reading != s_stable) {
        if (s_stable != Detect::Unknown) {
            if (reading == Detect::Absent) {
                if (s_mount == nullptr) ++s_card_changes;
                else {
                    s_mount->removed = true;
                    poison(*s_mount);
                }
            }
        }
#if OD_ESP32_STORE_COEXISTENCE
        if (reading == Detect::Present) ++s_card_insertions;
#endif
        s_stable = reading;
    }
    s_sample = reading;
}

uint32_t od_sd_esp_card_changes()
{
    return s_card_changes;
}

#if OD_ESP32_STORE_COEXISTENCE
uint32_t od_sd_esp_card_insertions()
{
    return s_card_insertions;
}
#endif

const char *od_sd_esp_mount(bool store_transaction, bool *no_store)
{
    return od_sd_esp_mount(store_transaction ? od_sd_mount_intent::Upload : od_sd_mount_intent::ReadOnly,
                           no_store);
}

bool od_sd_esp_guard_available()
{
#if OD_SD_TRANSACTION_GUARD
    return s_socket != nullptr;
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

#if OD_SD_TRANSACTION_GUARD
bool od_sd_esp_remount_volume()
{
    if (s_mount == nullptr) return false;
    CardMount &mount = *s_mount;
    if (!mount.guarded || mount.closing || mount.lost || mount.io_failed || card_removed(mount) ||
        !write_idle(mount, false)) {
        return false;
    }
    const uint64_t capacity = mount.capacity;
    const uint32_t serial = mount.serial;
    const auto base = mount.fs.volbase;
    // FatFs rereads the partition table at sector zero before locating the volume.
    mount.capacity = 0u;
    if (f_mount(nullptr, mount.drive, 0) != FR_OK || f_mount(&mount.fs, mount.drive, 1) != FR_OK ||
        mount.fs.volbase != base || !volume_info(mount) || mount.capacity != capacity ||
        mount.serial != serial ||
        !guard_same_card(mount)) {
        poison(mount);
        return false;
    }
    return true;
}
#endif

bool od_sd_esp_check_continuity()
{
    if (card_detect_lost() || s_mount->io_failed) return false;
#if OD_SD_TRANSACTION_GUARD
    if (s_mount->guarded) return guard_same_card(*s_mount);
#endif
    return true;
}

bool od_sd_esp_guard_quiesce()
{
#if OD_SD_TRANSACTION_GUARD
    if (s_mount != nullptr && s_mount->files_closed) return od_sd_esp_quiesce();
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
    if (s_panel_bus.claimed || opendisplay_display_spi_raw_is_open() || epdRefreshInProgress ||
        (!store_transaction && (od_xfer_active() || od_display_active()))) {
        return nullptr;
    }
    if (s_mount != nullptr) {
        // A fresh mount request may revalidate an exhausted write. It cannot
        // mount or modify media until a later request after confirmed release.
        if (s_mount->files_closed) {
            (void)finish_mount(CloseMode::Retry);
        }
        return nullptr;
    }
#if OD_SD_TRANSACTION_GUARD
    const bool qualified = od_sd_esp_guard_available();
    // A lease's latch holds the detect pin; a mount that would arm its own waits for the lease.
    if (!disarm_guard_latch() || (s_lease_open && intent != od_sd_mount_intent::ReadOnly)) return nullptr;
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
        if (od_sd_guard_latch_pin_available(*s_socket)) {
            s_guard_latch_held = true;
            if (!od_sd_guard_latch_arm(*s_socket, mount->removal_generation)) {
                (void)disarm_guard_latch();
                delete mount;
                return nullptr;
            }
            mount->latched = true;
        }
        mount->guarded = true;
    }
#endif

#if OD_SLIDE_DEBUG
    struct MountTimer {
        MountTimer() { od_slide_mount(SLIDE_BUS); }
        ~MountTimer() { od_slide_mount(SLIDE_IDLE); }
    } timer;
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
    OD_SLIDE(mount(SLIDE_CARD_INIT));
    init = sdmmc_card_init(&host, &mount->card);
    if (init != ESP_OK) {
        if (no_store != nullptr && !wired(s_socket->card_detect_pin) &&
            init == ESP_ERR_TIMEOUT && s_init_silent) *no_store = true;
        goto cleanup;
    }
    note_spi_ready();
#if OD_SD_TRANSACTION_GUARD
    if (qualified) {
        OD_SLIDE(mount(SLIDE_IDENTITY));
        mount->identified = read_cid(*mount, mount->cid);
        if (mount->guarded && !mount->identified) {
            poison(*mount);
            goto cleanup;
        }
    }
#endif

    OD_SLIDE(mount(SLIDE_FS));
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
#endif
    s_mount = mount;
    mount->files_closed = true;
    if (!finish_mount() && no_store != nullptr) *no_store = false;
    return nullptr;
}

bool od_sd_esp_finish()
{
    if (s_mount != nullptr) return finish_mount();
#if OD_SD_TRANSACTION_GUARD
    if (!disarm_guard_latch()) {
        s_release_retry_ms = od_hal_uptime_ms();
        return false;
    }
#endif
    return true;
}

void od_sd_esp_yield()
{
    (void)od_sd_esp_finish();
}

bool od_sd_esp_quiesce()
{
    (void)od_sd_esp_finish();
    if (s_mount != nullptr) return false;
#if OD_SD_TRANSACTION_GUARD
    if (s_guard_latch_held) return false;
#endif
    if (close_bus(s_panel_bus)) return true;
    s_release_retry_ms = od_hal_uptime_ms();
    return false;
}

#if OD_SD_TRANSACTION_GUARD
void od_sd_esp_discard_for_power_cut()
{
    if (od_sd_esp_guarded()) {
        (void)finish_mount(CloseMode::Emergency);
    }
}
#endif

void od_sd_esp_discard()
{
    if (s_mount != nullptr) (void)finish_mount(CloseMode::Discard);
}

void od_sd_esp_volume(uint64_t &capacity, uint32_t &serial)
{
    capacity = s_mount->capacity;
    serial = s_mount->serial;
}

#if OD_SD_TRANSACTION_GUARD
bool od_sd_esp_panel_owns_bus()
{
    return s_panel_bus.claimed || opendisplay_display_spi_raw_is_open() || epdRefreshInProgress ||
           od_xfer_active() || od_display_active();
}

bool od_sd_esp_panel_held()
{
    return od_sd_esp_panel_owns_bus() || epdSessionIsWarm();
}

bool od_sd_esp_card_present_now()
{
    return s_socket != nullptr && (!wired(s_socket->card_detect_pin) || detect_present());
}

bool od_sd_esp_lease_latch_arm()
{
    if (s_lease_open) return od_sd_esp_lease_latch_current();
    if (s_guard_latch_held || s_mount != nullptr || !od_sd_esp_guard_available()) return false;
    if (od_sd_guard_latch_pin_available(*s_socket)) {
        if (!od_sd_guard_latch_arm(*s_socket, s_lease_generation)) return false;
        s_lease_latch = true;
    }
    s_lease_open = true;
    return true;
}

bool od_sd_esp_lease_latched()
{
    return s_lease_latch && od_sd_esp_lease_latch_current();
}

bool od_sd_esp_lease_latch_current()
{
    return s_lease_open && (!s_lease_latch || od_sd_guard_latch_current(s_lease_generation));
}

bool od_sd_esp_lease_latch_release()
{
    if (s_lease_latch && !od_sd_guard_latch_disarm()) return false;
    s_lease_open = s_lease_latch = false;
    s_lease_generation = 0u;
    return true;
}

bool od_sd_esp_card_identity(uint8_t (&id)[16])
{
    if (s_mount == nullptr || !s_mount->identified || s_mount->lost || s_mount->io_failed) {
        return false;
    }
    std::memcpy(id, s_mount->cid, sizeof id);
    return true;
}

bool od_sd_esp_begin_legacy_mark()
{
    if (s_mount == nullptr || !s_mount->identified || s_mount->io_failed || card_detect_lost()) {
        return false;
    }
    s_mount->legacy_mark = true;
    return true;
}

bool od_sd_esp_end_legacy_mark(bool close_failed)
{
    if (s_mount == nullptr || !s_mount->legacy_mark) return false;
    s_mount->legacy_mark = false;
    if (card_detect_lost()) return false;
    if (!s_mount->guarded) return od_sd_esp_recheck_mark_read();
    if (!s_mount->io_failed && !close_failed) return guard_same_card(*s_mount);

    // No writes have started. Drop the failed read handle and FatFs sector window before
    // allowing any modification, retaining the original removal latch, CID and volume bounds.
    s_mount->io_failed = false;
    return guard_same_card(*s_mount) && od_sd_esp_remount_volume();
}

bool od_sd_esp_recheck_mark_read()
{
    if (s_mount == nullptr || s_mount->guarded || s_mount->transaction || !s_mount->identified ||
        s_mount->lost || !od_sd_esp_mounted_present()) {
        return false;
    }
    alignas(4) uint8_t observed[16] = {};
    if (!read_cid(*s_mount, observed) || std::memcmp(observed, s_mount->cid, sizeof observed) != 0 ||
        card_detect_lost()) {
        return false;
    }
    s_mount->io_failed = false;
    return true;
}
#endif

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
    return s_mount != nullptr && !s_mount->files_closed &&
           (s_mount->transaction || od_sd_esp_guarded());
}

bool od_sd_esp_detects()
{
    return s_socket != nullptr && wired(s_socket->card_detect_pin);
}

bool od_sd_esp_idle()
{
    bool held = s_mount != nullptr || s_panel_bus.claimed;
#if OD_SD_TRANSACTION_GUARD
    held = held || s_guard_latch_held || s_lease_open;
#endif
    return !held;
}

void od_sd_esp_finish_panel()
{
    if (!s_panel_card_powered) return;
    s_panel_card_powered = false;
    s_spi_ready = false;
    od_hal_gpio_config_output(s_socket->sck_pin, false);
    od_hal_gpio_config_output(s_socket->mosi_pin, false);
    idle_pins();
}

bool od_sd_esp_prepare_panel()
{
    if (!od_sd_esp_quiesce()) return false;
    if (s_socket == nullptr) return true;
    const bool present = present_before_init();
    // With the card gone, only its supply and CS change: a warm panel still uses the other lines.
    if (!present) s_panel_card_powered = false;
    if (!s_panel_card_powered) idle_pins();
    // The socket shares the panel clock and data. Keep an inserted card powered in SPI idle
    // with CS high while the panel drives those lines, and until the panel rail goes off.
    if (present && !(wired(s_socket->card_detect_pin) && s_spi_ready)) {
        s_spi_ready = false;
        epdSessionForceOff();
        od_watchdog_app_service();
        bool silent = false;
        uint32_t power_ms = 0;
        const bool opened = open_bus(s_panel_bus, switched() ? &power_ms : nullptr);
        bool ready = opened && enter_spi(s_panel_bus.device, silent);
        // Most cards need only the mount delay. Give slow cards 300 ms from power-on.
        if (opened && switched() && !ready) {
            od_watchdog_app_service();
            const uint32_t elapsed = od_hal_uptime_ms() - power_ms;
            if (elapsed < 300u) od_hal_delay_ms(300u - elapsed);
            od_watchdog_app_service();
            bool retry_silent;
            ready = enter_spi(s_panel_bus.device, retry_silent);
            silent = silent && retry_silent;
        }
        OD_SLIDE_IF(opened && silent && !wired(s_socket->card_detect_pin), inserted(false));
        if (ready) note_spi_ready();
        if (!ready) od_log_warn("SD: could not enter SPI mode before panel session");
        // A card that does not answer must not keep the panel from drawing. It stays powered as well:
        // without supply it loads the panel's clock and data. No answer and no detect pin: no card.
        const bool keep_power = switched() && opened && (!silent || wired(s_socket->card_detect_pin));
        if (!close_bus(s_panel_bus, keep_power)) {
            s_release_retry_ms = od_hal_uptime_ms();
            return false;
        }
        s_panel_card_powered = keep_power;
        if (!opened) return false;
    }
    // The panel can drive MISO as soon as its CS is asserted.
    od_hal_gpio_config_input(s_socket->miso_pin, false, false);
    return true;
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
    if (s_socket == nullptr || !od_sd_esp_quiesce()) return;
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
