#include "od_sd_esp.h"

#include <cstring>
#include <new>

#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "esp_private/esp_gpio_reserve.h"
#include "ff.h"
#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "sdmmc_cmd.h"
#include "sd_protocol_defs.h"

#include "display_native.h"
#include "display_service.h"
#include "od_config.h"
#include "od_controller_esp.h"
#include "od_display.h"
#include "od_display_esp.h"
#include "od_hal_gpio.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "od_sd_record.h"
#include "od_spi_raw_app.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"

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
};

enum class Detect : uint8_t { Unknown, Absent, Present };

const FlashConfig *s_socket;
CardMount *s_mount;
uint32_t s_last_poll;
uint32_t s_card_changes;
Detect s_sample;
Detect s_stable;
bool s_spi_ready;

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

    const auto &sys = globalConfig.system_config;
    const auto &ctrl = *od_controller_esp();
    const uint8_t rails[] = {sys.pwr_pin, sys.pwr_pin_2, sys.pwr_pin_3, ctrl.en_pin, ctrl.ite_en_pin};
    for (uint8_t pin : rails) {
        if (wired(pin) && pin < GPIO_NUM_MAX && (seen & (UINT64_C(1) << pin)) != 0u) return false;
    }
    for (uint8_t i = 0; i < globalConfig.display_count; ++i) {
        const auto &d = globalConfig.displays[i];
        if (panel_pin(d, sd.cs_pin) || (wired(sd.power_pin) && panel_pin(d, sd.power_pin)) ||
            (wired(sd.card_detect_pin) && panel_pin(d, sd.card_detect_pin)) ||
            sd.miso_pin == d.cs_pin || sd.miso_pin == d.cs_pin_2 ||
            sd.miso_pin == d.reset_pin || sd.miso_pin == d.busy_pin) {
            return false;
        }
        if (shares_panel(sd, d) &&
            ((d.cs_pin != OD_PIN_UNUSED && !gpio_usable(d.cs_pin, true)) ||
             (d.cs_pin_2 != OD_PIN_UNUSED && !gpio_usable(d.cs_pin_2, true)))) {
            return false;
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

void close_bus(const CardBus &bus)
{
    if (bus.device >= 0) (void)sdspi_host_remove_device(bus.device);
    // sdspi sends deselected clocks at the end of each command to release MISO.
    idle_pins();
    if (bus.up && spi_bus_free(kHost) == ESP_OK) {
        od_hal_gpio_config_output(s_socket->sck_pin, false);
        od_hal_gpio_config_output(s_socket->mosi_pin, false);
        od_hal_gpio_config_output(s_socket->miso_pin, false);
    }
}

void close_mount(CardMount *mount)
{
    if (mount->disk != FF_DRV_NOT_USED) {
        (void)f_mount(nullptr, mount->drive, 0);
        ff_diskio_unregister(mount->disk);
    }
    close_bus(mount->bus);
    delete mount;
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
    s_socket = selected;
    idle_pins();
    gpio_hold_dis(static_cast<gpio_num_t>(s_socket->cs_pin));
    if (switched()) gpio_hold_dis(static_cast<gpio_num_t>(s_socket->power_pin));
    if (wired(s_socket->card_detect_pin)) s_last_poll = od_hal_uptime_ms();
}

void od_sd_esp_poll(uint32_t now_ms)
{
    if (s_socket == nullptr || !wired(s_socket->card_detect_pin) || now_ms - s_last_poll < kPollMs) return;
    s_last_poll = now_ms;
    const Detect reading = sample_present() ? Detect::Present : Detect::Absent;
    if (reading == s_sample && reading != s_stable) {
        if (s_stable != Detect::Unknown) {
            if (reading == Detect::Absent) ++s_card_changes;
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

const char *od_sd_esp_mount(bool store_transaction)
{
    if (s_socket == nullptr || s_mount != nullptr || opendisplay_display_spi_raw_is_open() ||
        epdRefreshInProgress || (!store_transaction && (od_xfer_active() || od_display_active())) ||
        !present_before_init()) {
        return nullptr;
    }

    auto *mount = new (std::nothrow) CardMount;
    if (mount == nullptr) return nullptr;
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    BYTE disk;

    // Without detect, a replacement card may see panel clocks during shutdown.
    if (!wired(s_socket->card_detect_pin)) s_spi_ready = false;
    epdSessionForceOff();
    s_spi_ready = false;
    od_watchdog_app_service();
    if (!open_bus(mount->bus)) goto cleanup;
    host.slot = mount->bus.device;
    if (sdmmc_card_init(&host, &mount->card) != ESP_OK) goto cleanup;
    note_spi_ready();

    // Reject GPT, including a hybrid MBR exposing a FAT partition to FatFs.
    if (mount->card.csd.sector_size != 512 ||
        sdmmc_read_sectors(&mount->card, mount->fs.win, 1, 1) != ESP_OK ||
        std::memcmp(mount->fs.win, "EFI PART", 8u) == 0 ||
        ff_diskio_get_drive(&disk) != ESP_OK) goto cleanup;

    mount->disk = disk;
    mount->drive[0] = '0' + disk;
    mount->drive[1] = ':';
    mount->drive[2] = '\0';
    ff_diskio_register_sdmmc(disk, &mount->card);
    if (f_mount(&mount->fs, mount->drive, 1) != FR_OK ||
        (mount->fs.fs_type != FS_FAT16 && mount->fs.fs_type != FS_FAT32)) goto cleanup;

    s_mount = mount;
    return mount->drive;

cleanup:
    close_mount(mount);
    return nullptr;
}

void od_sd_esp_yield()
{
    if (s_mount == nullptr) return;
    close_mount(s_mount);
    s_mount = nullptr;
}

void od_sd_esp_prepare_panel()
{
    if (s_socket == nullptr) return;
    od_sd_esp_yield();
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
