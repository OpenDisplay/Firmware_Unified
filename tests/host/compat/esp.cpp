#include "records.h"
#include "od_flash_app.h"
#include "od_slideshow.h"
#include "od_store_qualified_esp.h"
#include "od_hal_nvs.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "fake_fatfs.h"
#include <string>

static esp_flash_t chip = {0x204018};
esp_flash_t *esp_flash_default_chip = &chip;
static uint8_t flash[0x35e000];
static esp_partition_t raw = {&chip, ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS,
                              0xc90000, sizeof flash, 4096, "spiffs", false, false};
static unsigned programs, erases, sd_mutations;
extern "C" uint32_t od_hal_uptime_ms() { return 0; }
// A compatible installed table with odstore before RAW. The 71-slot region is unchanged.
static esp_partition_t settings = {&chip, ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS,
                                   0xc80000, 65536, 4096, "odstore", false, false};
struct esp_partition_iterator { const esp_partition_t *part; };
static esp_partition_iterator it;
esp_partition_iterator_t esp_partition_find(int, int, const char *)
{
    it.part = &raw;
    return &it;
}
const esp_partition_t *esp_partition_get(esp_partition_iterator_t i) { return i->part; }
esp_partition_iterator_t esp_partition_next(esp_partition_iterator_t i)
{
    if (HISTORICAL || i->part == &settings) return nullptr;
    i->part = &settings;
    return i;
}
void esp_partition_iterator_release(esp_partition_iterator_t) {}
const esp_partition_t *esp_partition_find_first(int, int, const char *) { return &raw; }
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
    ++programs;
    for (size_t i = 0; i < n; ++i) flash[off + i] &= static_cast<const uint8_t *>(src)[i];
    return ESP_OK;
}
esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n)
{
    assert(p == &raw && off + n <= p->size);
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
            assert(fprintf(f, "%s %d %zu\n", entry.first.c_str(), file.directory, file.data.size()) > 0);
            if (!file.data.empty()) assert(fwrite(file.data.data(), 1, file.data.size(), f) == file.data.size());
        }
    } else {
        char name[256];
        int directory;
        size_t size;
        while (fscanf(f, "%255s %d %zu", name, &directory, &size) == 3) {
            assert(fgetc(f) == '\n');
            auto &file = sd.files[name];
            file.directory = directory;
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
int od_hal_nvs_store_cursor_read(void *, uint32_t) { return OD_HAL_NVS_ENOENT; }
#endif

static void reload(bool socket, bool present)
{
    od_config config{};
    load_config(&config);
    assert(config.flash_config_count == socket);
    if (socket) {
        const auto &pins = config.flash_configs[0];
        assert(pins.mosi_pin == 4 && pins.sck_pin == 5 && pins.cs_pin == 6 && pins.miso_pin == 7);
    }
    fake_fatfs::inserted = present ? &sd : nullptr;
    od_store_esp_reload(config, 48000);
    assert(od_store_esp_card_selected() == socket);
    od_flash_store_wake();
    assert((od_store_status()->backend == OD_FLASH_BACKEND_SD_CARD) == socket);
    assert(od_store_status()->mounted == (!socket || present));
    if (!socket) assert(od_store_status()->slot_count == 71);
    od_flash_store_sleep();
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    const bool socket = !strcmp(argv[1], "sd");
    const std::string phase = argv[2];
    const bool seed = phase == "seed", changed = phase == "changed";
    fake_fatfs::reset();
    fake_fatfs::guard_enabled = true;
    fake_fatfs::on_call = [](const char *call) {
        if (!strcmp(call, "write") || !strcmp(call, "unlink") || !strcmp(call, "mkdir") ||
            !strcmp(call, "chmod") || !strcmp(call, "sync")) ++sd_mutations;
    };
    owner(seed || (HISTORICAL && changed), changed);
    if (seed) {
        memset(flash, 0xff, sizeof flash);
        for (bool card_mode : {false, true}) {
            save_config(0, card_mode);
            reload(card_mode, true);
            od_flash_store_wake();
            image_slot(0, card_mode ? 0x72 : 0x51, 48000, true);
            if (!card_mode) {
                const bool occupied = !strcmp(argv[1], "occupied");
                if (occupied) image_slot(70, 0x36, 48000, true);
                od_store_slot_t tail;
                assert(od_store_slot(70, &tail) && tail.state == (occupied ? OD_SLOT_VALID : OD_SLOT_FREE));
            }
            od_flash_store_sleep();
        }
        save_config(0, socket);
    } else {
        read_bytes("raw", flash, sizeof flash);
        card(false);
        if (phase == "shrink") {
            raw.size = 0x34e000;
            od_config config{};
            load_config(&config);
            od_store_esp_reload(config, 48000);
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
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && od_slideshow_cursor() == 0);
#endif
        assert(!programs && !erases && !sd_mutations);
#if !HISTORICAL
        if (phase != "shrink") {
            assert(od_store_inventory_app_has_settings());
            bool upgrade = phase == "upgrade";
            preference(false, !upgrade && !changed);
            if (!socket) {
                save_config(0, true);
                reload(true, true);
            }
            inspect(1, 0x51, upgrade);
            inspect(2, 0x72, upgrade);
            if (upgrade) {
                preference(true, true);
                assert(programs == 1 && !erases && sd_mutations);
                programs = sd_mutations = 0;
                host_rewrite(false);
                reload(false, true);
                inspect(1, 0x51, false);
                host_rewrite(true);
                reload(true, true);
                inspect(2, 0x72, false);
            }
            if (upgrade || !socket) {
                save_config(0, socket);
                reload(socket, true);
            }
            assert(!programs && !erases && !sd_mutations);
            if (!upgrade && !changed) {
                erase_visible();
                od_flash_store_wake();
                od_store_slot_t slot;
                assert(od_store_slot(0, &slot) && slot.state == OD_SLOT_FREE);
                od_flash_store_sleep();
                if (!socket) {
                    // Selecting RAW removes the socket. Restore it to play the preserved peer.
                    save_config(0, true);
                    reload(true, true);
                }
                od_slideshow_reset();
                od_store_qualified_esp_wake(false, false, 0);
                assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
                assert(od_store_display_service() && drew);
                for (auto b : staged) assert(b == (socket ? 0x51 : 0x72));
                if (!socket) save_config(0, false);
                assert(!programs && erases == (socket ? 0u : 71u));
                assert(sd_mutations == (socket ? 1u : 0u));
            }
        }
#endif
    }
    assert(!fake_fatfs::owns_bus());
    save_bytes("raw", flash, sizeof flash);
    card(true);
}
