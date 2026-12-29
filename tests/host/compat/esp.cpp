#include "records.h"
#include "od_flash_app.h"
#include "od_slideshow.h"
#include "od_store_qualified_esp.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "fake_fatfs.h"
#include <string>
#include "config_parser.h"
#include "display_service.h"
#include "od_controller_esp.h"
#include "od_action.h"
#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "diskio_impl.h"
#include "od_hal_gpio.h"
#include "od_claim_mode.h"
#if !HISTORICAL
extern "C" {
#include "od_hal_nvs_esp.h"
extern bool nvs_init_fails;
}
#endif

char wifiSsid[33], wifiPassword[62], wifiServerUrl[65];
bool wifiConfigured;
uint8_t wifiEncryptionType, activeLedInstance;
uint16_t wifiServerPort;
void initWiFi(bool) {}
void notifyConfigChangedOverBle() {}
bool lanTlsSessionEstablished() { return false; }
void deepSleepClearRtcCycle() {}
bool epdSessionIsWarm() { return false; }
void epdSessionForceOff() { assert(false); }
bool od_claim_mode_active() { return false; }
void displayRequestBootAfterConfigWrite() {}
void sleepHoldReload(const SystemConfig &, uint8_t) {}
bool powerLatchConfigured() { return false; }
bool slideshowSaveCursor() { assert(false); }
bool esp_gpio_is_reserved(uint64_t) { return false; }
bool od_sd_guard_latch_disarm() { return true; }
bool od_sd_guard_latch_current(uint32_t) { assert(false); }
void od_hal_gpio_config_input(uint8_t pin, bool, bool) { gpio_set_direction(pin, GPIO_MODE_INPUT); }
void od_hal_gpio_config_output(uint8_t pin, bool high)
{
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, high);
}
int od_hal_gpio_read(uint8_t pin) { return gpio_get_level(pin); }
extern "C" void od_hal_delay_us(uint32_t) {}
esp_err_t sdmmc_read_sectors(sdmmc_card_t *, void *, size_t, size_t) { assert(false); }
esp_err_t sdmmc_write_sectors(sdmmc_card_t *, const void *, size_t, size_t) { assert(false); }
esp_err_t sdspi_host_do_transaction(int, sdmmc_command_t *) { assert(false); }
esp_err_t sdspi_host_remove_device(int) { assert(false); }
void ff_diskio_register(BYTE, const ff_diskio_impl_t *) { assert(false); }
FRESULT f_mount(FATFS *, const char *, BYTE) { assert(false); }


struct od_config globalConfig;
extern "C" const od_config *od_ident_app_config() { return &globalConfig; }
const SecurityConfig *od_sec2_app_security() { return &globalConfig.security; }
void od_controller_esp_reload() {}
const od_controller_desc *od_controller_esp() { static od_controller_desc c{}; return &c; }
void od_controller_esp_describe(const DisplayConfig *, od_controller_desc *out) { *out = *od_controller_esp(); }
void od_action_reload(uint32_t) {}
void od_action_reload_retained(uint32_t) {}
extern "C" bool od_xfer_owns_hardware() { return false; }
extern "C" bool od_display_active() { return false; }
extern "C" bool od_config_read_active() { return false; }
extern "C" bool opendisplay_display_spi_raw_is_open() { return false; }
uint32_t displayed_etag;

static void selected(bool socket)
{
    assert(globalConfig.loaded && globalConfig.flash_config_count == socket);
    assert(od_store_esp_card_selected() == socket);
    for (int pin = 0; pin < GPIO_NUM_MAX; ++pin)
        assert(od_sd_esp_owns_idle_pin(pin) == (socket && pin == 6));
}


static esp_flash_t chip = {0x204018};
esp_flash_t *esp_flash_default_chip = &chip;
static uint8_t flash[0x35e000];
// default_16MB_stores.csv at #317. The negative fixtures start on default_16MB.csv, and
// "sd-no-odstore" stays on it.
static esp_partition_t table[] = {
    {&chip, 1, 2, 0x9000, 0x5000, 4096, "nvs", false, false},
    {&chip, 1, 0, 0xe000, 0x2000, 4096, "otadata", false, false},
    {&chip, 0, 16, 0x10000, 0x640000, 4096, "app0", false, false},
    {&chip, 0, 17, 0x650000, 0x640000, 4096, "app1", false, false},
    {&chip, 1, 0x82, 0xc90000, 0x34e000, 4096, "spiffs", false, false},
    {&chip, 1, 0x40, 0xfee000, 0x2000, 4096, "odfactory", false, false},
    {&chip, 1, 3, 0xff0000, 0x10000, 4096, "coredump", false, false},
    {&chip, 1, 2, 0xfde000, 0x10000, 4096, "odstore", false, false},
};
static auto &raw = table[4];
static unsigned count = 8;
static unsigned programs, erases;
static bool seeding;
static std::vector<std::string> sd_ops;
void compat_sd_mutation(const char *op, const char *path)
{
    if (!seeding) sd_ops.push_back(std::string(op) + path);
}
extern "C" uint32_t od_hal_uptime_ms() { return 0; }
extern "C" void check_partition(const char *label)
{
    assert(!strcmp(label, "nvs") || (!strcmp(label, "odstore") && count == 8));
}
struct esp_partition_iterator { unsigned index, end; };
static esp_partition_iterator it;
esp_partition_iterator_t esp_partition_find(int type, int subtype, const char *label)
{
    assert(subtype == ESP_PARTITION_SUBTYPE_ANY);
    if (label) {
        assert(type == ESP_PARTITION_TYPE_DATA && !strcmp(label, "spiffs"));
        it = {4, 5};
    } else {
        assert(type == ESP_PARTITION_TYPE_ANY);
        it = {0, count};
    }
    return &it;
}
const esp_partition_t *esp_partition_get(esp_partition_iterator_t i) { return table + i->index; }
esp_partition_iterator_t esp_partition_next(esp_partition_iterator_t i)
{
    return ++i->index < i->end ? i : nullptr;
}
void esp_partition_iterator_release(esp_partition_iterator_t) {}
const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    assert(type == 1 && subtype == 255 && !strcmp(label, "spiffs"));
    return &raw;
}
esp_err_t esp_flash_read_id(esp_flash_t *, uint32_t *id) { *id = chip.chip_id; return ESP_OK; }
esp_err_t esp_flash_get_size(esp_flash_t *, uint32_t *size) { *size = 1u << 24; return ESP_OK; }
esp_err_t esp_flash_get_physical_size(esp_flash_t *c, uint32_t *s) { return esp_flash_get_size(c, s); }
esp_err_t esp_flash_read_unique_chip_id(esp_flash_t *, uint64_t *id) { *id = 19; return ESP_OK; }
esp_err_t esp_efuse_mac_get_default(uint8_t *) { return ESP_FAIL; }
size_t esp_mac_addr_len_get(esp_mac_type_t) { return 0; }
size_t heap_caps_get_largest_free_block(uint32_t) { return 1u << 20; }
void od_sec2_app_uid(uint8_t uid[8]) { memset(uid, 0x55, 8); }

esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n)
{
    assert(p == &raw && off + n <= p->size);
    memcpy(dst, flash + off, n);
    return ESP_OK;
}
esp_err_t esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t n)
{
    assert(p == &raw && off + n <= p->size);
    if (!seeding) assert(off == 256 && n == 64);
    ++programs;
    for (size_t i = 0; i < n; ++i) flash[off + i] &= static_cast<const uint8_t *>(src)[i];
    return ESP_OK;
}
esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n)
{
    assert(p == &raw && off + n <= p->size);
    if (!seeding) assert(off == 4096 + erases * 49152 && n == 4096);
    ++erases;
    memset(flash + off, 0xff, n);
    return ESP_OK;
}

static fake_fatfs::Volume sd;

static void card(bool save)
{
    FILE *f = fopen("sd", save ? "wb" : "rb");
    assert(f);
    if (save) {
        for (auto &entry : sd.files) {
            auto &file = entry.second;
            assert(fprintf(f, "%s %d %d %zu\n", entry.first.c_str(), file.directory, file.read_only, file.data.size()) > 0);
            if (!file.data.empty()) assert(fwrite(file.data.data(), 1, file.data.size(), f) == file.data.size());
        }
    } else {
        char name[256];
        int directory, read_only;
        size_t size;
        while (fscanf(f, "%255s %d %d %zu", name, &directory, &read_only, &size) == 4) {
            assert(fgetc(f) == '\n');
            auto &file = sd.files[name];
            file.directory = directory;
            file.read_only = read_only;
            file.data.resize(size);
            if (size) assert(fread(file.data.data(), 1, size, f) == size);
        }
        assert(feof(f));
    }
    assert(fclose(f) == 0);
}

#if !HISTORICAL
static uint8_t staged[48000];
static bool drew;
bool od_store_display_app_busy() { return false; }
uint8_t od_store_display_app_check(const od_store_display_identity_t *) { return 0; }
bool od_store_display_app_prepare(const od_store_display_identity_t *image)
{
    return od_store_qualified_esp_stage(image->ref.slot, staged, sizeof staged, image->digest);
}
bool od_store_display_app_draw_pass(const od_store_display_identity_t *, uint8_t pass)
{
    assert(!pass && od_store_qualified_esp_draw_current());
    drew = true;
    return true;
}
void od_store_display_app_finish() {}

#endif

/* Read through the live legacy binding before another reload or a qualified open. */
static void live_slot(bool socket, bool empty = false)
{
    selected(socket);
    od_flash_store_wake();
    const auto *store = od_store_status();
    assert(store->mounted && store->backend == (socket ? OD_FLASH_BACKEND_SD_CARD : 0));
    if (empty) {
        od_store_slot_t slot;
        assert(od_store_slot(0, &slot) && slot.state == OD_SLOT_FREE);
    } else {
        image_slot(0, socket ? 0x72 : 0x51, 48000, false);
    }
    od_flash_store_sleep();
}

static void reload(bool socket, bool present)
{
    assert(loadGlobalConfig());
    const auto &config = globalConfig;
    assert(config.flash_config_count == socket);
    if (socket) {
        const auto &pins = config.flash_configs[0];
        assert(pins.mosi_pin == 4 && pins.sck_pin == 5 && pins.cs_pin == 6 && pins.miso_pin == 7);
    }
    fake_fatfs::inserted = present ? &sd : nullptr;
    displayReloadStore(false);
    selected(socket);
    od_flash_store_wake();
    assert((od_store_status()->backend == OD_FLASH_BACKEND_SD_CARD) == socket);
    assert(od_store_status()->mounted == (!socket || present));
    if (!socket) assert(od_store_status()->slot_count == (count == 8 ? 70 : 71));
    od_flash_store_sleep();
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    const bool no_odstore = !strcmp(argv[1], "sd-no-odstore");
    const bool socket = no_odstore || !strcmp(argv[1], "sd");
    const std::string phase = argv[2];
    const bool seed = phase == "seed", changed = phase == "changed";
    fake_fatfs::reset();
    fake_fatfs::guard_enabled = true;
    seeding = seed;
    if (!seed) {
        fake_fatfs::on_write = [](const uint8_t *, size_t len, size_t pos) {
            assert(pos == 0 && len == 64);
        };
    }
    if (no_odstore || (seed && (!strcmp(argv[1], "empty") || !strcmp(argv[1], "occupied")))) {
        raw.size = sizeof flash;
        count = 7;
    }
#if !HISTORICAL
    if (no_odstore) preference_path = "nvs.od_store.slideshow";
#endif
    owner(seed || (HISTORICAL && changed), changed);
    if (seed) {
        sd.files["/KEEP.TXT"].read_only = true;
        sd.files["/KEEP.TXT"].data = {3, 1, 4};
        memset(flash, 0xff, sizeof flash);
        for (bool card_mode : {false, true}) {
            save_config(0, card_mode);
            selected(card_mode);
            reload(card_mode, true);
            od_flash_store_wake();
            image_slot(0, card_mode ? 0x72 : 0x51, 48000, true);
            image_slot(1, card_mode ? 0x73 : 0x52, 48000, true);
            if (!card_mode && count == 7) {
                const bool occupied = !strcmp(argv[1], "occupied");
                if (occupied) image_slot(70, 0x36, 48000, true);
                od_store_slot_t tail;
                assert(od_store_slot(70, &tail) && tail.state == (occupied ? OD_SLOT_VALID : OD_SLOT_FREE));
            }
            od_flash_store_sleep();
        }
        save_config(0, socket);
        live_slot(socket);
    } else {
        read_bytes("raw", flash, sizeof flash);
        card(false);
        if (phase == "shrink") {
            assert(loadGlobalConfig());
            displayReloadStore(false);
            selected(false);
            assert(!od_store_status()->mounted);
#if !HISTORICAL
            od_store_inventory_snapshot_t s;
            const auto *b = od_store_registry_find(od_store_inventory_app_registry(), 1);
            assert(od_store_inventory_app_snapshot(b, &s) == 0 && s.state == OD_STORE_STATE_INCOMPATIBLE);
#endif
        } else {
            if (socket) {
                reload(true, false);
#if !HISTORICAL
                // Keep the running config through a failed purge reload unless a scrub supersedes it.
                for (bool scrub : {false, true}) {
                    od_hal_nvs_esp_invalidate();
                    nvs_init_fails = true;
                    if (scrub) configChangedBySecurityPolicy();
                    configReloadAfterPurgeFailure();
                    serviceSecurityPolicyReload();
                    assert(globalConfig.loaded == !scrub);
                    nvs_init_fails = false;
                    globalConfig.loaded = false;
                    serviceSecurityPolicyReload();
                    assert(globalConfig.loaded && globalConfig.flash_config_count == 1);
                }
                if (phase != "upgrade") inspect(1, 0x51, false);
#endif
            }
            for (unsigned pass = 0; pass < 2; ++pass) {
                reload(socket, true);
                od_flash_store_wake();
                const auto mark = od_store_adopt_app_legacy_mark(false);
                assert(mark == (phase == "upgrade" ? OD_LEGACY_MARK_UNADOPTED : OD_LEGACY_MARK_ADOPTED));
                image_slot(0, socket ? 0x72 : 0x51, 48000, false);
                od_flash_store_sleep();
            }
        }
#if HISTORICAL
        static_assert(!OD_STORE_ORDERED_NAV, "legacy ESP32 does not consume preferences");
        for (uint8_t slot : {0, 1}) {
            expect_legacy(slot, (socket ? 0x72 : 0x51) + slot);
            assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && od_slideshow_cursor() == slot);
            assert(legacy_queued());
        }
#endif
        assert(!programs && !erases && sd_ops.empty());
#if !HISTORICAL
        if (phase != "shrink") {
            assert(od_store_inventory_app_has_settings());
            if (!no_odstore) {
                // An unusable odstore is not a missing one.
                table[7].readonly = true;
                assert(!od_store_inventory_app_has_settings());
                table[7].readonly = false;
            }
            bool upgrade = phase == "upgrade";
            preference(false, !upgrade && !changed);
            if (!socket && !changed) {
                save_config(0, true);
                live_slot(true);
            }
            inspect(1, 0x51, upgrade);
            if (socket || !changed) inspect(2, 0x72, upgrade);
            if (upgrade) {
                preference(true, true);
                assert(programs == 1 && !erases);
                assert((sd_ops == std::vector<std::string>{"mkdir/OD", "open/OD/OWNER.ODM", "write/OD/OWNER.ODM",
                                                          "sync/OD/OWNER.ODM", "close/OD/OWNER.ODM"}));
                programs = 0;
                sd_ops.clear();
                selected(true);
                host_rewrite(false);
                live_slot(false);
                inspect(1, 0x51, false);
                selected(false);
                host_rewrite(true);
                live_slot(true);
                inspect(2, 0x72, false);
            }
            if (upgrade || (!socket && !changed)) {
                save_config(0, socket);
                live_slot(socket);
            }
            assert(!programs && !erases && sd_ops.empty());
            if (!upgrade && !changed) {
                erase_visible();
                live_slot(socket, true);
                if (!socket) {
                    // Selecting RAW removes the socket. Restore it to play the preserved peer.
                    save_config(0, true);
                    live_slot(true);
                }
                od_slideshow_reset();
                od_store_qualified_esp_wake(false, false, 0);
                assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
                assert(od_store_display_service() && drew);
                for (auto b : staged) assert(b == (socket ? 0x51 : 0x72));
                if (!socket) {
                    save_config(0, false);
                    live_slot(false, true);
                }
                assert(!programs && erases == (socket ? 0u : 70u));
                if (socket) assert((sd_ops == std::vector<std::string>{"unlink/OD/000.ODF", "unlink/OD/001.ODF"}));
                else assert(sd_ops.empty());
            }
        }
#endif
    }
    assert(!fake_fatfs::owns_bus());
    save_bytes("raw", flash, sizeof flash);
    card(true);
}
