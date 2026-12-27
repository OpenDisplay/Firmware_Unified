/* The ESP32 qualified store adapter over the internal partition and the SD card, through the
 * shared adoption, erase and reset flows. */
#include "esp_heap_caps.h"
#include "od_action_app.h"
#include "od_hal_adc.h"
#include "esp_partition.h"
#include "fake_fatfs.h"
#include "od_cardstore.h"
#include "od_cmd_app.h"
#include "od_config.h"
#include "od_flash_app.h"
#include "esp_mac.h"
#include "od_partition_esp.h"
#include "ble_transport.h"
#include "link_owner.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_flash_record.h"
#include "od_hal_crypto.h"
#include "od_hal_nvs.h"
#include "od_hal_time.h"
#include "od_imgstore.h"
#include "od_odf.h"
#include "od_shuffle.h"
#include "od_slideshow.h"
#include "od_store_adopt.h"
#include "od_store_display.h"
#include "od_store_erase.h"
#include "od_store_esp.h"
#include "od_sec2_app.h"
#include "od_store_inventory_app.h"
#include "od_store_mark.h"
#include "od_store_qualified_esp.h"
#include "od_store_reset.h"
#include "od_store_write.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"
#include "opendisplay_protocol.h"

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static constexpr size_t sector_size = 4096;
static constexpr size_t partition_size = 16 * sector_size;
static esp_flash_t chip = {0x204018};
esp_flash_t *esp_flash_default_chip = &chip;
static esp_partition_t spiffs = {&chip, ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS,
                                 0xc90000, partition_size, sector_size, "spiffs", false, false};
static esp_partition_t settings = {&chip, ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS,
                                   0, 65536, sector_size, "odstore", false, false};
static bool with_settings;
static bool transfer, disconnected, disconnect_on_read, disconnect_on_probe, mark_generated;
static uint32_t owner_tag = linkPackWord(OWNER_BLE, 7, 1);
BleTransport ble;
uint32_t linkOwnerWord() { return owner_tag; }
bool BleTransport::instanceLive(uint16_t handle, uint16_t epoch) const
{
    return !disconnected && handle == 7 && epoch == 1;
}
bool wifiLanClientConnected(void) { return !disconnected; }
static uint8_t flash[143 * sector_size];
static size_t dirty_erase = SIZE_MAX;
static bool unstable_sector;
static bool partition_missing;
static bool fail_erase;
static size_t fail_read_at = SIZE_MAX;
static size_t fail_once = SIZE_MAX;
// Called after each program of the partition, as a wait inside the flash driver would end.
static void (*on_partition_write)(const uint8_t *src, size_t size);
static bool probe_fails;
static bool reset_order;
static bool format_verified;

static bool write_bound;
static unsigned replacements;

/* Platform fakes. */
const esp_partition_t *esp_partition_find_first(esp_partition_type_t, esp_partition_subtype_t,
                                                const char *label)
{
    assert(std::strcmp(label, "spiffs") == 0);
    return partition_missing ? nullptr : &spiffs;
}

esp_err_t esp_partition_read(const esp_partition_t *partition, size_t offset, void *dst, size_t size)
{
    assert(partition == &spiffs && offset + size <= partition->size);
    if (disconnect_on_read && offset + size == sector_size) disconnected = true;
    if (fail_once >= offset && fail_once < offset + size) {
        fail_once = SIZE_MAX;
        return ESP_FAIL;
    }
    if (fail_read_at >= offset && fail_read_at < offset + size) return ESP_FAIL;
    std::memcpy(dst, flash + offset, size);
    if (unstable_sector && offset + size == sector_size) flash[offset] ^= 1u;
    if (reset_order && offset + size == sector_size) format_verified = true;
    return ESP_OK;
}

static size_t last_write_offset;

esp_err_t esp_partition_write(const esp_partition_t *partition, size_t offset, const void *src, size_t size)
{
    assert(partition == &spiffs && offset + size <= partition->size);
    last_write_offset = offset;
    const auto *bytes = static_cast<const uint8_t *>(src);
    for (size_t i = 0; i < size; ++i) flash[offset + i] &= bytes[i];
    if (on_partition_write != nullptr) on_partition_write(bytes, size);
    return ESP_OK;
}

static std::vector<size_t> erase_offsets;

esp_err_t esp_partition_erase_range(const esp_partition_t *partition, size_t offset, size_t size)
{
    assert(partition == &spiffs && offset % sector_size == 0 && size % sector_size == 0);
    assert(offset + size <= partition->size);
    erase_offsets.push_back(offset);
    if (reset_order) {
        if (offset == 0u) assert(size == sector_size);
        else assert(format_verified);
    }
    if (fail_erase) return ESP_FAIL;
    std::memset(flash + offset, 0xff, size);
    if (offset == dirty_erase) flash[offset + size - 1] = 0u;
    return ESP_OK;
}

struct esp_partition_iterator { const esp_partition_t *entry; };
static esp_partition_iterator it;
esp_partition_iterator_t esp_partition_find(int type, int subtype, const char *label)
{
    assert(type == ESP_PARTITION_TYPE_ANY && subtype == ESP_PARTITION_SUBTYPE_ANY && !label);
    it.entry = &spiffs;
    return partition_missing ? nullptr : &it;
}
const esp_partition_t *esp_partition_get(esp_partition_iterator_t i) { return i->entry; }
void esp_partition_iterator_release(esp_partition_iterator_t) {}
esp_partition_iterator_t esp_partition_next(esp_partition_iterator_t i)
{
    if (!with_settings || i->entry == &settings) return nullptr;
    i->entry = &settings;
    return i;
}
esp_err_t esp_flash_read_id(esp_flash_t *, uint32_t *id)
{
    if (disconnect_on_probe && mark_generated) disconnected = true;
    *id = chip.chip_id;
    return probe_fails ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_flash_get_size(esp_flash_t *, uint32_t *size) { *size = 1u << 24; return ESP_OK; }
esp_err_t esp_flash_get_physical_size(esp_flash_t *c, uint32_t *size) { return esp_flash_get_size(c, size); }
esp_err_t esp_flash_read_unique_chip_id(esp_flash_t *, uint64_t *uid)
{
    *uid = 0x0123456789abcdefull;
    return ESP_OK;
}
esp_err_t esp_efuse_mac_get_default(uint8_t *) { return ESP_FAIL; }
size_t esp_mac_addr_len_get(esp_mac_type_t) { return 0u; }

size_t heap_caps_get_largest_free_block(uint32_t) { return 1u << 20; }
void *heap_caps_malloc(size_t size, uint32_t) { return std::malloc(size); }
void heap_caps_free(void *p) { std::free(p); }

static const uint8_t device_uid[8] = {0x49, 0xa4, 0xc1, 0x38, 0x12, 0x34, 0x56, 0x00};

void od_sec2_app_uid(uint8_t uid[8])
{
    std::memcpy(uid, device_uid, sizeof device_uid);
}

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    mark_generated = true;
    static uint8_t next = 1u;
    for (uint16_t i = 0; i < len; ++i) buf[i] = next++;
    return OD_HAL_CRYPTO_OK;
}

uint32_t od_hal_uptime_ms() { return 0u; }
void od_watchdog_app_service(void) {}

/* Collaborators outside the adapter. */
bool od_xfer_active(void) { return transfer; }
void od_xfer_replace_active() { ++replacements; }
bool od_store_write_active(void) { return write_bound; }
bool od_store_write_bound_to(uint8_t) { return write_bound; }
void od_store_display_invalidate(uint8_t, uint64_t) {}
void od_store_display_invalidate_slot(uint8_t, uint64_t, uint8_t) {}
void od_store_display_forget_glass(void) {}
float od_hal_adc_die_temp_c(void) { return -999.0f; }
static unsigned display_arms;
bool od_display_from_slot_arm(uint8_t) { ++display_arms; return true; }
void displayDropPendingSlot() {}
void ledActionFlash(uint8_t, uint8_t) {}
void ledActionStop() {}
bool od_action_app_display_busy(void) { return false; }

/* Fixtures. */
static constexpr uint8_t frame[] = {0xa5, 0x5a};
static od_config config;

static FlashConfig sd_record()
{
    FlashConfig record = {};
    record.flash_ic_type = OD_FLASH_IC_SD_CARD;
    record.mosi_pin = 4;
    record.sck_pin = 5;
    record.cs_pin = 6;
    record.miso_pin = 7;
    return record;
}

static void reload(bool with_card)
{
    config = {};
    config.loaded = true;
    config.display_count = 1;
    config.displays[0].pixel_width = 8;
    config.displays[0].pixel_height = 2;
    config.displays[0].color_scheme = OD_COLOR_SCHEME_MONO;
    if (with_card) {
        config.flash_configs[0] = sd_record();
        config.flash_config_count = 1;
    }
    od_store_esp_reload(config, sizeof frame);
}

static const od_store_binding_t *binding(uint8_t id)
{
    return od_store_registry_find(od_store_esp_registry(), id);
}

static od_store_inventory_snapshot_t snapshot(uint8_t id)
{
    od_store_inventory_snapshot_t out = {};
    assert(od_store_inventory_app_snapshot(binding(id), &out) == 0u);
    return out;
}

static uint64_t adopt(uint8_t id)
{
    const auto before = snapshot(id);
    assert(before.state == OD_STORE_STATE_READ_ONLY && (before.flags & OD_STORE_FLAG_ADOPT) != 0u);
    uint64_t proof = 0u;
    bool uncertain = true;
    assert(od_store_adopt(binding(id), before.proof, true, true, &proof, &uncertain) == 0u);
    assert(!uncertain && proof != 0u && proof != before.proof);
    const auto after = snapshot(id);
    assert(after.proof == proof && after.state == OD_STORE_STATE_AVAILABLE);
    assert((after.flags & OD_STORE_FLAG_ADOPTED) != 0u);
    return proof;
}

static uint8_t write_slot(uint8_t id, uint8_t slot, const uint8_t *bytes = frame)
{
    const auto snap = snapshot(id);
    od_store_write_lease_t lease = {};
    uint8_t error = od_store_write_app_acquire(binding(id), snap.proof, &lease);
    if (error != 0u) return error;
    assert(lease.nonce != 0u && lease.mark == lease.nonce && od_store_write_app_current());
    error = od_store_write_app_open(slot, sizeof frame);
    if (error == 0u && !od_store_write_app_write(od_span_make(bytes, sizeof frame))) error = OD_ERR_STORE_IO;
    if (error == 0u && !od_store_write_app_commit()) error = OD_ERR_STORE_IO;
    const bool current = od_store_write_app_current();
    od_store_write_app_release(current, !current);
    return error;
}

static uint8_t slot_state(uint8_t id, uint8_t slot)
{
    const auto snap = snapshot(id);
    assert(od_store_inventory_app_open(binding(id), snap.proof) == 0u);
    od_store_slot_t out = {};
    assert(od_store_inventory_app_slot(slot, &out));
    assert(od_store_inventory_app_close() == 0u);
    return out.state;
}

static uint8_t erase(uint8_t id, uint8_t slot)
{
    const auto snap = snapshot(id);
    od_store_erase_guard_t guard = {};
    if (slot != OD_STORE_ERASE_EVERY) {
        assert(od_store_inventory_app_open(binding(id), snap.proof) == 0u);
        od_store_slot_t out = {};
        assert(od_store_inventory_app_slot(slot, &out));
        assert(od_store_inventory_app_close() == 0u);
        guard = {out.state == OD_SLOT_VALID ? out.digest : 0u, 0u, out.state};
    }
    return od_store_erase_qualified(binding(id), &snap, slot, &guard, true);
}

static fake_fatfs::Volume card_a, card_b;

static void fresh(bool with_card, bool guarded = true)
{
    assert(!fake_fatfs::owns_bus());
    fake_fatfs::reset();
    fake_fatfs::guard_enabled = guarded;
    card_a = {};
    card_a.cid = 0xa;
    card_b = {};
    card_b.cid = 0xb;
    fake_fatfs::inserted = with_card ? &card_a : nullptr;
    std::memset(flash, 0xff, sizeof flash);
    partition_missing = probe_fails = false;
    write_bound = false;
    replacements = 0u;
    on_partition_write = nullptr;
    fail_erase = false;
    fail_read_at = SIZE_MAX;
    // The coexistence build mounts only an existing layout; format one as the legacy path does.
    reload(with_card);
    uint8_t odf[OD_ODF_HEADER_SIZE];
    assert(od_odf_build(&config.displays[0], 0u, od_mut_span_make(odf, sizeof odf)));
    assert(od_imgstore_mount(nullptr, od_odf_identity_crc(od_span_make(odf, sizeof odf)), sizeof frame));
    reload(with_card);
}

using Files = std::map<std::string, fake_fatfs::File>;

static bool same_files(const Files &a, const Files &b)
{
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto &x, const auto &y) {
        return x.first == y.first && x.second.data == y.second.data && x.second.directory == y.second.directory;
    });
}

static size_t managed_files(const fake_fatfs::Volume &volume)
{
    return static_cast<size_t>(std::count_if(volume.files.begin(), volume.files.end(), [](const auto &entry) {
        return entry.first.size() == 11u && entry.first.rfind("/OD/", 0) == 0 &&
               entry.first.compare(7, 4, ".ODF") == 0 && !entry.second.directory;
    }));
}

/* Tests. */
static void test_inventory_and_adoption()
{
    fresh(true);
    auto raw = snapshot(OD_STORE_ESP_PARTITION_ID);
    assert(raw.state == OD_STORE_STATE_READ_ONLY && raw.proof != 0u);
    assert(raw.location == OD_STORE_LOCATION_INTERNAL && raw.slot_count == 15u);
    assert((raw.flags & OD_STORE_FLAG_LEGACY) == 0u && (raw.flags & OD_STORE_FLAG_ADOPT) != 0u);
    assert((raw.flags & (OD_STORE_FLAG_WRITE_DIRECT | OD_STORE_FLAG_ERASE)) == 0u);
    assert(snapshot(OD_STORE_ESP_PARTITION_ID).proof == raw.proof);
    auto card = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(card.state == OD_STORE_STATE_READ_ONLY && card.location == OD_STORE_LOCATION_REMOVABLE);
    assert((card.flags & OD_STORE_FLAG_LEGACY) != 0u && card.proof != raw.proof);
    assert(card.stride_bytes == 0u && card.region_bytes == 0u);

    const uint64_t raw_proof = adopt(OD_STORE_ESP_PARTITION_ID);
    raw = snapshot(OD_STORE_ESP_PARTITION_ID);
    assert(raw.proof == raw_proof);
    const uint16_t mutations = OD_STORE_FLAG_WRITE_DIRECT | OD_STORE_FLAG_WRITE_PIPE |
                               OD_STORE_FLAG_ERASE | OD_STORE_FLAG_ERASE_ALL | OD_STORE_FLAG_DISPLAY;
    assert((raw.flags & mutations) == mutations && (raw.flags & OD_STORE_FLAG_ADOPT) == 0u);
    adopt(OD_STORE_ESP_SOCKET_ID);

    // Reinsertion of the same card is a new incarnation of the store.
    const uint64_t card_proof = snapshot(OD_STORE_ESP_SOCKET_ID).proof;
    ++fake_fatfs::changes;
    card = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(card.state == OD_STORE_STATE_AVAILABLE && card.proof != card_proof);

    // The adoption lives in the card's mark alone; another card is a new medium.
    fake_fatfs::inserted = &card_b;
    ++fake_fatfs::changes;
    card = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(card.state == OD_STORE_STATE_READ_ONLY && (card.flags & OD_STORE_FLAG_ADOPTED) == 0u);
    assert((card.flags & OD_STORE_FLAG_ADOPT) != 0u);
    fake_fatfs::inserted = &card_a;
    card = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(card.state == OD_STORE_STATE_AVAILABLE);

    // Removal and an unprovable partition give no proof.
    fake_fatfs::inserted = nullptr;
    card = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(card.state == OD_STORE_STATE_ABSENT && card.proof == 0u);
    probe_fails = true;
    raw = snapshot(OD_STORE_ESP_PARTITION_ID);
    assert(raw.state == OD_STORE_STATE_UNKNOWN && raw.proof == 0u);
    probe_fails = false;
    raw = snapshot(OD_STORE_ESP_PARTITION_ID);
    assert(raw.state == OD_STORE_STATE_AVAILABLE && raw.proof != raw_proof);
}

static void test_scoped_write_and_erase()
{
    fresh(true);
    adopt(OD_STORE_ESP_PARTITION_ID);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_PARTITION_ID, 0) == 0u);
    assert(write_slot(OD_STORE_ESP_PARTITION_ID, 1) == 0u);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 1) == 0u);
    assert(slot_state(OD_STORE_ESP_PARTITION_ID, 0) == OD_SLOT_VALID);
    assert(slot_state(OD_STORE_ESP_SOCKET_ID, 1) == OD_SLOT_VALID);
    assert(managed_files(card_a) == 2u);

    reload(true);
    const auto sd = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(sd.state == OD_STORE_STATE_AVAILABLE && sd.slot_count == OD_STORE_SLOT_MAX);
    assert(slot_state(OD_STORE_ESP_SOCKET_ID, 0) == OD_SLOT_VALID);
    assert(slot_state(OD_STORE_ESP_SOCKET_ID, 1) == OD_SLOT_VALID);

    // Erasing one store never reaches the other.
    const std::vector<uint8_t> raw_before(flash, flash + sizeof flash);
    assert(erase(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    assert(managed_files(card_a) == 1u && std::equal(raw_before.begin(), raw_before.end(), flash));
    const auto card_before = card_a.files;
    assert(erase(OD_STORE_ESP_PARTITION_ID, OD_STORE_ERASE_EVERY) == 0u);
    assert(slot_state(OD_STORE_ESP_PARTITION_ID, 0) == OD_SLOT_FREE);
    assert(slot_state(OD_STORE_ESP_PARTITION_ID, 1) == OD_SLOT_FREE);
    assert(same_files(card_a.files, card_before) && managed_files(card_a) == 1u);
    assert(write_slot(OD_STORE_ESP_PARTITION_ID, 0) == 0u);
    assert(erase(OD_STORE_ESP_SOCKET_ID, OD_STORE_ERASE_EVERY) == 0u);
    assert(managed_files(card_a) == 0u && slot_state(OD_STORE_ESP_PARTITION_ID, 0) == OD_SLOT_VALID);

    // The legacy erase keeps its legacy store: the card here.
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 2) == 0u);
    const std::vector<uint8_t> raw_kept(flash, flash + sizeof flash);
    assert(od_store_erase_all());
    assert(managed_files(card_a) == 0u && std::equal(raw_kept.begin(), raw_kept.end(), flash));

    // The partition is not the slideshow's source while the card is.
    od_slideshow_restore(4);
    od_slideshow_note_refresh(true, 4, 0x1234u);
    assert(od_slideshow_panel_slot() == 4);
    assert(write_slot(OD_STORE_ESP_PARTITION_ID, 4) == 0u);
    assert(erase(OD_STORE_ESP_PARTITION_ID, 4) == 0u);
    assert(od_slideshow_panel_slot() == 4);

}

static void test_card_file_protection()
{
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    card_a.files["/OD/notes.txt"] = {{1, 2, 3}, false};
    card_a.files["/OD/001.ODF"] = {{}, true};
    card_a.files["/OD/001.ODF/inner"] = {{7}, false};
    card_a.files["/photo.jpg"] = {{9}, false};
    od_store_slot_t slot = {};
    const auto snap = snapshot(OD_STORE_ESP_SOCKET_ID);

    // A directory at a managed path is not the device's to delete.
    od_store_erase_lease_t lease = {};
    assert(od_store_erase_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof, &lease) == 0u);
    assert(od_store_erase_app_check(binding(OD_STORE_ESP_SOCKET_ID), 1) == OD_ERR_STORE_CONFLICT);
    assert(od_store_erase_app_check(binding(OD_STORE_ESP_SOCKET_ID), 0) == 0u);
    assert(od_store_erase_app_finish(binding(OD_STORE_ESP_SOCKET_ID)) == 0u);
    (void)slot;

    assert(erase(OD_STORE_ESP_SOCKET_ID, OD_STORE_ERASE_EVERY) == 0u);
    assert(managed_files(card_a) == 0u);
    assert(card_a.files.count("/OD/notes.txt") && card_a.files.count("/OD/001.ODF/inner"));
    assert(card_a.files.count("/photo.jpg"));
}

/* A replacement card at each point is never written, and the proof is retired. */
static void test_card_swap()
{
    // Before the upload opens.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    auto snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    fake_fatfs::inserted = &card_b;
    ++fake_fatfs::changes;
    od_store_write_lease_t write = {};
    assert(od_store_write_app_acquire(binding(OD_STORE_ESP_SOCKET_ID), snap.proof, &write) ==
           OD_ERR_STORE_STALE);
    assert(card_b.files.empty() && !fake_fatfs::owns_bus());
    assert(snapshot(OD_STORE_ESP_SOCKET_ID).proof != snap.proof);

    // During a pending upload.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_write_app_acquire(binding(OD_STORE_ESP_SOCKET_ID), snap.proof, &write) == 0u);
    assert(od_store_write_app_open(4, sizeof frame) == 0u);
    write_bound = true;
    assert(od_store_write_app_write(od_span_make(frame, 1)));
    fake_fatfs::inserted = &card_b;
    ++fake_fatfs::changes;
    assert(!od_store_write_app_current());
    assert(!od_store_write_app_write(od_span_make(frame + 1, 1)));
    assert(!od_store_write_app_commit());
    od_store_write_app_release(false, true);
    write_bound = false;
    assert(card_b.files.empty() && replacements == 0u && !fake_fatfs::owns_bus());
    assert(snapshot(OD_STORE_ESP_SOCKET_ID).proof != snap.proof);

    // At publication: the gate sees the swap before the header is written.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_write_app_acquire(binding(OD_STORE_ESP_SOCKET_ID), snap.proof, &write) == 0u);
    assert(od_store_write_app_open(4, sizeof frame) == 0u);
    assert(od_store_write_app_write(od_span_make(frame, sizeof frame)));
    fake_fatfs::loss_call = fake_fatfs::call_count + 2u;
    assert(!od_store_write_app_commit());
    od_store_write_app_release(od_store_write_app_current(), true);
    assert(card_b.files.empty() && !fake_fatfs::owns_bus());

    // During an erase.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    card_b.files = card_a.files;
    const auto copy = card_b.files;
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    od_store_erase_lease_t erase_lease = {};
    assert(od_store_erase_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof, &erase_lease) == 0u);
    assert(od_store_erase_app_check(binding(OD_STORE_ESP_SOCKET_ID), 0) == 0u);
    fake_fatfs::inserted = &card_b;
    ++fake_fatfs::changes;
    assert(od_store_erase_app_slot(binding(OD_STORE_ESP_SOCKET_ID), 0) == OD_ERR_STORE_STALE);
    assert(od_store_erase_app_finish(binding(OD_STORE_ESP_SOCKET_ID)) == OD_ERR_STORE_STALE);
    assert(same_files(card_b.files, copy) && !fake_fatfs::owns_bus());

    // Before display: staging refuses the replacement, and close reports STALE.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    od_store_slot_t slot = {};
    uint8_t staged[sizeof frame] = {};
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof) == 0u);
    assert(od_store_inventory_app_slot(0, &slot) && slot.state == OD_SLOT_VALID);
    card_b.files = card_a.files;
    fake_fatfs::inserted = &card_b;
    ++fake_fatfs::changes;
    assert(!od_store_qualified_esp_stage(0, staged, sizeof staged, slot.digest));
    assert(od_store_inventory_app_close() == OD_ERR_STORE_STALE);

    // A change while the panel holds the bus is seen at close.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof) == 0u);
    assert(od_store_inventory_app_slot(0, &slot));
    assert(od_store_qualified_esp_stage(0, staged, sizeof staged, slot.digest));
    assert(std::memcmp(staged, frame, sizeof frame) == 0 && !fake_fatfs::owns_bus());
    ++fake_fatfs::changes;
    assert(od_store_inventory_app_close() == OD_ERR_STORE_STALE);

    // Without a change the staged image stands, and a wrong digest is refused.
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof) == 0u);
    assert(od_store_inventory_app_slot(0, &slot));
    assert(od_store_qualified_esp_stage(0, staged, sizeof staged, slot.digest));
    assert(od_store_inventory_app_close() == 0u);
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof) == 0u);
    assert(!od_store_qualified_esp_stage(0, staged, sizeof staged, slot.digest ^ 1u));
    assert(od_store_inventory_app_close() == 0u);
}

/* The two cardstore transfer replacements leave a bound qualified upload to its own lease. */
static void test_replace_guards()
{
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    const auto snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    od_store_write_lease_t write = {};

    // Discard after a card change.
    assert(od_store_write_app_acquire(binding(OD_STORE_ESP_SOCKET_ID), snap.proof, &write) == 0u);
    assert(od_store_write_app_open(5, sizeof frame) == 0u);
    write_bound = true;
    fake_fatfs::inserted = &card_b;
    ++fake_fatfs::changes;
    od_sd_esp_discard();
    assert(replacements == 0u && !od_cardstore_storing());
    od_store_write_app_release(false, true);

    // An ordinary unmount while the bound upload is open.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    const auto again = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_write_app_acquire(binding(OD_STORE_ESP_SOCKET_ID), again.proof, &write) == 0u);
    assert(od_store_write_app_open(5, sizeof frame) == 0u);
    write_bound = true;
    (void)od_sd_esp_finish();
    assert(replacements == 0u && !od_cardstore_storing());
    write_bound = false;
    od_store_write_app_release(false, true);
    assert(!fake_fatfs::owns_bus());

    // A legacy upload is still replaced.
    fresh(true);
    od_flash_store_wake();
    assert(od_store_begin(0, 8, 2, OD_COLOR_SCHEME_MONO, 1, sizeof frame));
    od_sd_esp_discard();
    assert(replacements == 1u);
    od_flash_store_sleep();
}

/* A raw slot header program that only sets the state byte to VALID, or only the digest. */
static bool valid_program(const uint8_t *src, size_t size)
{
    return size >= 20u && size <= 256u && src[0] == 0xffu && src[4] == OD_SLOT_VALID;
}

static uint8_t open_upload(uint8_t id, uint8_t slot)
{
    const auto snap = snapshot(id);
    od_store_write_lease_t lease = {};
    uint8_t error = od_store_write_app_acquire(binding(id), snap.proof, &lease);
    if (error == 0u) error = od_store_write_app_open(slot, sizeof frame);
    if (error == 0u && !od_store_write_app_write(od_span_make(frame, sizeof frame))) error = OD_ERR_STORE_IO;
    return error;
}

static bool commit_and_release()
{
    const bool committed = od_store_write_app_commit();
    const bool current = od_store_write_app_current();
    od_store_write_app_release(current, !current);
    return committed;
}

// Writes the VALID header at the start of a slot file; the upload starts with an all-zero one.
static bool valid_header(const uint8_t *src, size_t len, size_t pos)
{
    return pos == 0u && len >= 4u && (src[0] | src[1] | src[2] | src[3]) != 0u;
}

/* Publication verifies on the same medium: a raw slot that does not read back VALID with its
 * digest is erased, and a card that goes during the sync gets nothing written to its replacement.
 * The card itself may keep the image, reported as failed. */
static void test_publish_waits()
{
    fresh(true);
    adopt(OD_STORE_ESP_PARTITION_ID);
    on_partition_write = [](const uint8_t *src, size_t size) {
        if (valid_program(src, size)) flash[last_write_offset + 16u] ^= 1u;
    };
    assert(open_upload(OD_STORE_ESP_PARTITION_ID, 2) == 0u);
    assert(!commit_and_release());
    on_partition_write = nullptr;
    assert(slot_state(OD_STORE_ESP_PARTITION_ID, 2) == OD_SLOT_FREE);
    assert(snapshot(OD_STORE_ESP_PARTITION_ID).state == OD_STORE_STATE_AVAILABLE);

    // Display stages a raw image only when its payload matches the listed digest.
    assert(write_slot(OD_STORE_ESP_PARTITION_ID, 2) == 0u);
    const auto raw = snapshot(OD_STORE_ESP_PARTITION_ID);
    od_store_slot_t listed = {};
    uint8_t staged[sizeof frame] = {};
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_PARTITION_ID), raw.proof) == 0u);
    assert(od_store_inventory_app_slot(2, &listed));
    assert(!od_store_qualified_esp_stage(2, staged, sizeof staged, listed.digest ^ 1u));
    assert(od_store_qualified_esp_stage(2, staged, sizeof staged, listed.digest));
    assert(od_store_inventory_app_close() == 0u);

    // SD: the card goes while the sync waits. Nothing reaches the replacement, and the upload
    // is reported failed.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(open_upload(OD_STORE_ESP_SOCKET_ID, 3) == 0u);
    fake_fatfs::on_call = [](const char *name) {
        if (std::strcmp(name, "sync") == 0) {
            fake_fatfs::inserted = &card_b;
            ++fake_fatfs::changes;
        }
    };
    assert(!commit_and_release());
    fake_fatfs::on_call = nullptr;
    assert(card_b.files.empty() && !fake_fatfs::owns_bus());

    // The card left during the header's sync: failed and the old proof retired; the image the
    // card kept is listed as it is.
    fake_fatfs::inserted = &card_a;
    ++fake_fatfs::changes;
    const uint64_t proof = snapshot(OD_STORE_ESP_SOCKET_ID).proof;
    assert(open_upload(OD_STORE_ESP_SOCKET_ID, 4) == 0u);
    fake_fatfs::on_write = [](const uint8_t *src, size_t len, size_t pos) {
        if (valid_header(src, len, pos)) fake_fatfs::inserted = nullptr;
    };
    assert(!commit_and_release());
    fake_fatfs::on_write = nullptr;
    fake_fatfs::inserted = &card_a;
    ++fake_fatfs::changes;
    assert(snapshot(OD_STORE_ESP_SOCKET_ID).proof != proof);
    assert(slot_state(OD_STORE_ESP_SOCKET_ID, 4) == OD_SLOT_VALID);

    // SD: success is a reread. A header that does not read back VALID fails and is removed.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(open_upload(OD_STORE_ESP_SOCKET_ID, 3) == 0u);
    fake_fatfs::on_call = [](const char *name) {
        if (std::strcmp(name, "close") == 0) {
            auto entry = card_a.files.find("/OD/003.ODF");
            if (entry != card_a.files.end() && entry->second.data.size() > 21u) entry->second.data[21] ^= 1u;
        }
    };
    assert(!commit_and_release());
    fake_fatfs::on_call = nullptr;
    assert(card_a.files.count("/OD/003.ODF") == 0u && !fake_fatfs::owns_bus());
    assert(open_upload(OD_STORE_ESP_SOCKET_ID, 3) == 0u && commit_and_release());
    assert(slot_state(OD_STORE_ESP_SOCKET_ID, 3) == OD_SLOT_VALID);

    // SD: the payload and a zeroed header are synced before any VALID header byte is written.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(open_upload(OD_STORE_ESP_SOCKET_ID, 5) == 0u);
    static enum { Dirty, Zeroed, Synced } staged_header;
    static bool valid_after_sync;
    staged_header = Dirty;
    valid_after_sync = false;
    fake_fatfs::on_write = [](const uint8_t *src, size_t len, size_t pos) {
        if (valid_header(src, len, pos)) {
            valid_after_sync = staged_header == Synced;
        } else {
            staged_header = pos == 0u ? Zeroed : Dirty;
        }
    };
    fake_fatfs::on_call = [](const char *name) {
        if (std::strcmp(name, "sync") == 0 && staged_header == Zeroed) staged_header = Synced;
    };
    assert(commit_and_release());
    fake_fatfs::on_write = nullptr;
    fake_fatfs::on_call = nullptr;
    assert(valid_after_sync && slot_state(OD_STORE_ESP_SOCKET_ID, 5) == OD_SLOT_VALID);

    // SD: the card is swapped just after the VALID header's sync returns. The upload fails and the
    // replacement gets nothing.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(open_upload(OD_STORE_ESP_SOCKET_ID, 6) == 0u);
    fake_fatfs::replacement = &card_b;
    fake_fatfs::on_write = [](const uint8_t *src, size_t len, size_t pos) {
        if (valid_header(src, len, pos)) fake_fatfs::loss_after_call = fake_fatfs::call_count + 1u;
    };
    assert(!commit_and_release());
    fake_fatfs::on_write = nullptr;
    assert(fake_fatfs::inserted == &card_b && card_b.files.empty() && !fake_fatfs::owns_bus());
}

/* After the panel handoff any reread must find the held card by its ID, not by the detect count. */
static void test_handoff_identity()
{
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    card_b.files = card_a.files;
    auto snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    od_store_slot_t slot = {};
    uint8_t staged[sizeof frame] = {};

    // Same card: the reread after the handoff succeeds and the lease closes cleanly.
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof) == 0u);
    assert(od_store_inventory_app_slot(0, &slot));
    assert(od_store_qualified_esp_stage(0, staged, sizeof staged, slot.digest) && !fake_fatfs::owns_bus());
    od_store_slot_t again = {};
    assert(od_store_inventory_app_slot(0, &again) && again.digest == slot.digest);
    assert(od_store_inventory_app_close() == 0u);

    // A swap between detect polls, with identical slot files: the reread mounts the other card,
    // finds a different card ID and refuses; the lease ends STALE and the proof is retired.
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof) == 0u);
    assert(od_store_inventory_app_slot(0, &slot));
    assert(od_store_qualified_esp_stage(0, staged, sizeof staged, slot.digest));
    fake_fatfs::inserted = &card_b;
    assert(!od_store_inventory_app_slot(0, &again));
    assert(!od_store_inventory_app_slot(0, &again));
    assert(od_store_inventory_app_close() == OD_ERR_STORE_STALE && !fake_fatfs::owns_bus());
    assert(snapshot(OD_STORE_ESP_SOCKET_ID).proof != snap.proof);
}

/* A qualified card operation never takes the bus from the panel. */
static void test_panel_owns_bus()
{
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    const auto snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    fake_fatfs::panel_busy = true;
    const unsigned mounts = fake_fatfs::mounts;
    assert(snapshot(OD_STORE_ESP_SOCKET_ID).proof == snap.proof);
    od_store_erase_lease_t erase_lease = {};
    assert(od_store_erase_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof, &erase_lease) ==
           OD_ERR_STORE_BUSY);
    od_store_write_lease_t write_lease = {};
    assert(od_store_write_app_acquire(binding(OD_STORE_ESP_SOCKET_ID), snap.proof, &write_lease) ==
           OD_ERR_STORE_BUSY);
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof) == OD_ERR_STORE_BUSY);
    assert(fake_fatfs::mounts == mounts && !fake_fatfs::owns_bus());
    fake_fatfs::panel_busy = false;
    assert(snapshot(OD_STORE_ESP_SOCKET_ID).proof == snap.proof);
    assert(erase(OD_STORE_ESP_SOCKET_ID, 0) == 0u && managed_files(card_a) == 0u);
}

/* A reformat keeps the card ID and size but not the FAT serial: the mark no longer binds, even with
 * the mark file still there. */
static void test_reformat()
{
    fresh(true);
    const uint64_t adopted = adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    card_a.serial = 0x5eed;
    assert(card_a.files.count(OD_STORE_MARK_FILE));
    const auto after = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(after.proof != adopted && after.state == OD_STORE_STATE_READ_ONLY);
    assert((after.flags & OD_STORE_FLAG_ADOPT) != 0u);
    assert((after.flags & (OD_STORE_FLAG_ADOPTED | OD_STORE_FLAG_WRITE_DIRECT | OD_STORE_FLAG_ERASE)) == 0u);
    od_store_write_lease_t lease = {};
    assert(od_store_write_app_acquire(binding(OD_STORE_ESP_SOCKET_ID), adopted, &lease) == OD_ERR_STORE_STALE);
}

/* An unmounted partition reports what it holds: BLANK, FOREIGN or INCOMPATIBLE. */
static void test_raw_states()
{
    fresh(false);
    std::memset(flash, 0xff, sizeof flash);
    reload(false);
    auto raw = snapshot(OD_STORE_ESP_PARTITION_ID);
    assert(raw.state == OD_STORE_STATE_BLANK && raw.proof != 0u &&
           raw.flags == (OD_STORE_FLAG_LEGACY | OD_STORE_FLAG_INITIALIZE));

    // BLANK is a format-sector proof. Surviving payload bytes need no read.
    flash[spiffs.size - 1] = 0x00u;
    fail_read_at = sector_size;
    reload(false);
    assert(snapshot(OD_STORE_ESP_PARTITION_ID).state == OD_STORE_STATE_BLANK);
    fail_read_at = SIZE_MAX;
    flash[sector_size - 1] = 0x00u;
    reload(false);
    assert(snapshot(OD_STORE_ESP_PARTITION_ID).state == OD_STORE_STATE_FOREIGN);

    // A read error before anything but erased bytes was seen proves neither.
    fail_read_at = sector_size - 1u;
    reload(false);
    assert(snapshot(OD_STORE_ESP_PARTITION_ID).state == OD_STORE_STATE_UNKNOWN);
    fail_read_at = SIZE_MAX;

    std::memset(flash, 0xff, sizeof flash);
    flash[0] = 0x12u;
    reload(false);
    assert(snapshot(OD_STORE_ESP_PARTITION_ID).state == OD_STORE_STATE_FOREIGN);

    // A store formatted for another panel.
    std::memset(flash, 0xff, sizeof flash);
    DisplayConfig other = config.displays[0];
    other.pixel_width = 16u;
    uint8_t odf[OD_ODF_HEADER_SIZE];
    assert(od_odf_build(&other, 0u, od_mut_span_make(odf, sizeof odf)));
    assert(od_imgstore_mount(nullptr, od_odf_identity_crc(od_span_make(odf, sizeof odf)), 4u));
    od_imgstore_unmount();
    reload(false);
    raw = snapshot(OD_STORE_ESP_PARTITION_ID);
    assert(raw.state == OD_STORE_STATE_INCOMPATIBLE && raw.proof != 0u);
    assert((raw.flags & OD_STORE_FLAG_ADOPT) == 0u);
}

static constexpr uint8_t raw_id = OD_STORE_ESP_PARTITION_ID;
static bool owner = true;
extern "C" bool __real_od_store_initialize_authorized(const od_cmd_ctx_t *);
extern "C" bool __wrap_od_store_initialize_authorized(const od_cmd_ctx_t *ctx)
{
    return ctx ? __real_od_store_initialize_authorized(ctx) : owner;
}

static uint8_t reply[3 + OD_FLASH_MAX_SLOTS * sizeof(FlashSlotRecord)];
static uint16_t reply_len;
od_txq_status_t od_reply(od_tx_reservation_t *, const od_reply_t *, const uint8_t *data, uint16_t len)
{
    assert(len <= sizeof reply);
    reply_len = len;
    std::memcpy(reply, data, len);
    return OD_TXQ_OK;
}
uint16_t od_store_inventory_app_att_mtu(const od_reply_t *) { return 200u; }
static enum od_sec2_state sec2_state = OD_SEC2_CLAIMED;
static bool claim_on_probe;
enum od_sec2_state od_sec2_state()
{
    // A claim begins once the new mark exists, before the first erase.
    if (claim_on_probe && mark_generated) sec2_state = OD_SEC2_LOCKED;
    return sec2_state;
}
// A closed LAN socket keeps its owner word until the loop tears the session down.
bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    return (origin != OD_ORIGIN_BLE || !disconnected) && tag == owner_tag;
}
bool od_sec2_session_live(const od_reply_t *) { return true; }
bool od_sec2_session_snapshot(const od_reply_t *, uint8_t sid[16], uint32_t *now, uint32_t *remaining)
{
    std::memset(sid, 1, 16);
    *now = 0;
    *remaining = 500;
    return true;
}
void od_sec2_app_claim_mode(struct od_sec2_claim_mode *out) { *out = {}; }
void od_store_write_invalidate(uint8_t, uint64_t) {}
void od_store_write_cancel() { std::abort(); }
uint8_t od_store_write_parse(const od_cmd_ctx_t *, od_span_t, od_store_write_request_t *) { std::abort(); }
uint8_t od_store_write_admit(const od_cmd_ctx_t *, const od_store_binding_t *,
                             const od_store_inventory_snapshot_t *, const od_store_write_request_t *,
                             uint16_t, uint8_t *, uint8_t *) { std::abort(); }
void od_store_display_queue(const od_store_display_request_t *) { std::abort(); }
uint8_t od_store_display_admit(const od_store_binding_t *, const od_store_inventory_snapshot_t *,
                               uint8_t, uint32_t, uint32_t, uint16_t, od_store_display_request_t *)
{
    std::abort();
}

static uint8_t initialize(uint64_t proof, bool scrub = false)
{
    bool uncertain;
    uint64_t next;
    const auto result = od_store_initialize(nullptr, binding(raw_id), proof, true, true, scrub,
                                             true, true, &next, &uncertain);
    assert(!od_store_qualified_esp_busy());
    if (result == 0u) {
        const auto after = snapshot(raw_id);
        assert(!uncertain && next != 0u && next != proof && next == after.proof);
        assert(after.state == OD_STORE_STATE_AVAILABLE && (after.flags & OD_STORE_FLAG_ADOPTED));
        assert(!(after.flags & OD_STORE_FLAG_INITIALIZE));
    } else {
        assert(next == 0u);
    }
    return result;
}

static uint8_t request[12] = {OD_STORE_INITIALIZE, raw_id};

static constexpr uint8_t no_reply = 0xFE;
static od_origin_t wire_origin = OD_ORIGIN_BLE;
static uint8_t wire(const uint8_t *body, size_t size)
{
    od_cmd_ctx_t ctx = {};
    ctx.rp.origin = wire_origin;
    ctx.rp.tag = linkPackWord(wire_origin == OD_ORIGIN_BLE ? OWNER_BLE : OWNER_LAN, 7, 1);
    ctx.was_protected = wire_origin == OD_ORIGIN_BLE && sec2_state == OD_SEC2_CLAIMED;
    std::memset(reply, 0, sizeof reply);
    reply_len = 0;
    const auto result = od_cmd_store(&ctx, od_span_make(body, size));
    if (reply_len == 0) {
        assert(result == OD_CMD_NACK);
        return no_reply;
    }
    assert(reply[1] == CMD_STORE);
    if (result == OD_CMD_OK) {
        assert(reply[0] == RESP_ACK && reply[2] == body[0]);
        return 0u;
    }
    assert(reply[0] == RESP_NACK && reply[3] == body[0]);
    return reply[2];
}

static void raw_info(uint8_t state, bool scrub = false)
{
    const uint8_t info[] = {OD_STORE_INFO, raw_id};
    assert(wire(info, sizeof info) == 0u && reply[6] == state);
    std::memcpy(request + 2, reply + 26, OD_STORE_BINDING_SIZE);
    request[10] = state == OD_STORE_STATE_READ_ONLY ? OD_STORE_STATE_BLANK : state;
    request[11] = scrub ? OD_STORE_INITIALIZE_SCRUB : 0u;
}

static void test_raw_wire()
{
    fresh(true);
    erase_offsets.clear();
    const auto card = snapshot(OD_STORE_ESP_SOCKET_ID);
    for (size_t byte : {32u, 255u}) {
        fail_once = byte;
        reload(true);
        assert(fail_once == SIZE_MAX && !od_imgstore_status()->mounted);
        raw_info(OD_STORE_STATE_READ_ONLY);
        assert((reply[7] & OD_STORE_FLAG_INITIALIZE) == 0u && reply[9] != 0u);
    }
    for (bool compatible : {true, false}) {
        if (!compatible) {
            flash[0] = 0u;
            reload(true);
            raw_info(OD_STORE_STATE_FOREIGN);
        }
        fake_fatfs::panel_busy = true;
        request[2] ^= 0x80u;
        assert(wire(request, sizeof request) == OD_ERR_STORE_STALE);
        request[2] ^= 0x80u;
        flash[sector_size - 1] ^= 1u;
        assert(wire(request, sizeof request) == OD_ERR_STORE_BUSY);
        fake_fatfs::panel_busy = false;
        transfer = true;
        fail_once = 0u;
        assert(wire(request, sizeof request) == OD_ERR_STORE_BUSY && fail_once == 0u);
        transfer = false;
        assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), card.proof) == 0u);
        assert(wire(request, sizeof request) == OD_ERR_STORE_BUSY && fail_once == 0u);
        assert(od_store_inventory_app_close() == 0u);
        fail_once = SIZE_MAX;
        flash[sector_size - 1] ^= 1u;
        if (compatible) assert(wire(request, sizeof request) == OD_ERR_STORE_CONFLICT);
    }
    raw_info(OD_STORE_STATE_FOREIGN);
    uint8_t token[OD_STORE_BINDING_SIZE];
    std::memcpy(token, request + 2, sizeof token);
    fail_once = 0u;
    assert(wire(request, sizeof request) == OD_ERR_STORE_IO && fail_once == SIZE_MAX);
    assert(wire(request, sizeof request) == OD_ERR_STORE_CONFIRMATION);
    raw_info(OD_STORE_STATE_FOREIGN);
    assert(std::memcmp(token, request + 2, sizeof token) == 0);
    mark_generated = false;
    disconnect_on_read = true;
    assert(wire(request, sizeof request) == OD_ERR_STORE_FORBIDDEN && disconnected && !mark_generated);
    disconnected = disconnect_on_read = false;
    raw_info(OD_STORE_STATE_FOREIGN);
    mark_generated = false;
    disconnect_on_probe = true;
    assert(wire(request, sizeof request) == OD_ERR_STORE_FORBIDDEN && disconnected);
    disconnected = disconnect_on_probe = false;
    raw_info(OD_STORE_STATE_FOREIGN);
    ++owner_tag;
    assert(wire(request, sizeof request) == OD_ERR_STORE_FORBIDDEN);
    --owner_tag;
    raw_info(OD_STORE_STATE_FOREIGN);
    spiffs.readonly = true;
    assert(wire(request, sizeof request) == OD_ERR_STORE_STALE);
    assert(erase_offsets.empty());
}

// The same adapter for a client without a SEC2 session: plaintext while unclaimed, else LAN TLS.
static void test_raw_wire_direct(od_origin_t origin)
{
    const auto state = origin == OD_ORIGIN_LAN_TLS ? OD_SEC2_CLAIMED : OD_SEC2_UNCLAIMED;
    wire_origin = origin;
    owner_tag = linkPackWord(origin == OD_ORIGIN_BLE ? OWNER_BLE : OWNER_LAN, 7, 1);
    fresh(true);
    flash[0] = 0u;
    reload(true);
    erase_offsets.clear();
    sec2_state = state;
    raw_info(OD_STORE_STATE_FOREIGN);
    assert(reply[7] & OD_STORE_FLAG_INITIALIZE);
    mark_generated = false;
    disconnect_on_probe = true;
    assert(wire(request, sizeof request) ==
           (origin == OD_ORIGIN_BLE ? no_reply : OD_ERR_STORE_FORBIDDEN) && disconnected);
    disconnected = disconnect_on_probe = false;
    raw_info(OD_STORE_STATE_FOREIGN);
    mark_generated = false;
    claim_on_probe = true;
    assert(wire(request, sizeof request) == no_reply && sec2_state == OD_SEC2_LOCKED);
    claim_on_probe = false;
    assert(wire(request, sizeof request) == OD_ERR_STORE_FORBIDDEN);
    sec2_state = state;
    assert(erase_offsets.empty());
    raw_info(OD_STORE_STATE_FOREIGN);
    assert(wire(request, sizeof request) == 0u && !erase_offsets.empty());
    assert(snapshot(raw_id).flags & OD_STORE_FLAG_ADOPTED);
    sec2_state = OD_SEC2_CLAIMED;
}

// A two-sector stride loses its last slot when the installed RAW partition shrinks.
static void test_raw_initialize(bool scrub)
{
    fresh(true);
    const auto card = adopt(OD_STORE_ESP_SOCKET_ID);
    const auto files = card_a.files;
    std::memset(flash, 0xff, sizeof flash);
    spiffs.size = 143 * sector_size;
    od_store_esp_reload(config, sector_size);
    uint32_t identity;
    assert(od_store_esp_partition_identity(identity));
    assert(od_imgstore_mount(nullptr, identity, sector_size));
    od_store_esp_reload(config, sector_size);
    assert(snapshot(raw_id).slot_count == 71u);
    adopt(raw_id);
    od_store_mark_t old_mark;
    assert(od_store_mark_decode(flash + 256u, &old_mark));
    std::memset(flash + sector_size, 0xab, sizeof flash - sector_size);
    spiffs.size -= sector_size;
    settings.address = spiffs.address + spiffs.size;
    with_settings = true;
    assert(od_partition_esp_settings_state() == OD_ESP_SETTINGS_INVALID);
    const std::vector<uint8_t> before(flash, flash + sizeof flash);
    erase_offsets.clear();
    od_store_esp_reload(config, sector_size);
    const auto offer = snapshot(raw_id);
    assert(offer.state == OD_STORE_STATE_INCOMPATIBLE && (offer.flags & OD_STORE_FLAG_INITIALIZE));
    assert(offer.region_bytes == spiffs.size && offer.erase_bytes == sector_size);
    assert(erase_offsets.empty() && std::equal(before.begin(), before.end(), flash));
    raw_info(OD_STORE_STATE_INCOMPATIBLE, scrub);
    assert(reply[7] & OD_STORE_FLAG_INITIALIZE);
    assert(wire(request, sizeof request) == 0u);
    assert(od_partition_esp_settings_state() == OD_ESP_SETTINGS_READY);
    assert(erase_offsets.size() == (scrub ? 142u : 71u) && erase_offsets.front() == 0u);
    assert(std::equal(before.begin() + spiffs.size, before.end(), flash + spiffs.size));
    assert(snapshot(raw_id).slot_count == 70u);
    for (uint8_t i = 0; i < 70; ++i) {
        assert(slot_state(raw_id, i) == OD_SLOT_FREE);
        assert(flash[(2u + 2u * i) * sector_size] == (scrub ? 0xff : 0xab));
    }
    od_store_mark_t new_mark;
    assert(od_store_mark_decode(flash + 256u, &new_mark) && new_mark.nonce != old_mark.nonce);
    assert(new_mark.bind == od_store_mark_bind_raw(flash, spiffs.address, spiffs.size));
    assert(snapshot(OD_STORE_ESP_SOCKET_ID).proof == card && same_files(files, card_a.files));

    // Damaged IDIS, with an earlier mark. SCRUB includes the unused tail, up to the new bound.
    flash[255] = 0u;
    od_store_esp_reload(config, sector_size);
    const auto damaged = snapshot(raw_id);
    assert(damaged.state == OD_STORE_STATE_INCOMPATIBLE);
    erase_offsets.clear();
    assert(initialize(damaged.proof, true) == 0u);
    assert(erase_offsets.size() == 142u && erase_offsets.front() == 0u);
    assert(std::all_of(flash + sector_size, flash + spiffs.size, [](uint8_t b) { return b == 0xff; }));
    assert(flash[spiffs.size] == 0xab);
    od_store_esp_reload(config, sector_size);
    assert(snapshot(raw_id).state == OD_STORE_STATE_AVAILABLE);
}

static void test_raw_refusal()
{
    fresh(true);
    od_store_initialize_lease_t lease;
    const auto card = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(!(card.flags & OD_STORE_FLAG_INITIALIZE));
    assert(od_store_initialize_app_open(binding(OD_STORE_ESP_SOCKET_ID), card.proof, &lease) ==
           OD_ERR_STORE_UNSUPPORTED);
    assert(initialize(snapshot(raw_id).proof) == OD_ERR_STORE_STALE);
    adopt(raw_id);
    assert(initialize(snapshot(raw_id).proof) == OD_ERR_STORE_STALE);
    flash[0] = 0u;
    reload(true);
    const auto offer = snapshot(raw_id);
    assert(offer.state == OD_STORE_STATE_FOREIGN && offer.proof != 0u);
    erase_offsets.clear();
    owner = false;
    assert(initialize(offer.proof) == OD_ERR_STORE_FORBIDDEN);
    owner = true;
    fake_fatfs::panel_busy = true;
    assert(initialize(offer.proof) == OD_ERR_STORE_BUSY);
    fake_fatfs::panel_busy = false;
    assert(od_store_reset_app_acquire());
    assert(od_store_initialize_app_open(binding(raw_id), offer.proof, &lease) == OD_ERR_STORE_BUSY);
    od_store_reset_app_release();
    fail_read_at = sector_size - 1;
    assert(initialize(offer.proof) == OD_ERR_STORE_IO);
    fail_read_at = SIZE_MAX;
    assert(snapshot(raw_id).proof == offer.proof);
    assert(od_store_initialize_app_open(binding(raw_id), offer.proof, &lease) == 0u);
    assert(!od_store_reset_app_acquire());
    flash[sector_size - 1] = 0x12;
    assert(od_store_initialize_app_recheck(binding(raw_id), offer.proof) == OD_ERR_STORE_STALE);
    assert(od_store_initialize_app_finish(binding(raw_id), 0u, true));
    const auto changed = snapshot(raw_id);
    assert(changed.proof != offer.proof && changed.state == offer.state);
    spiffs.address += sector_size;
    assert(initialize(changed.proof) == OD_ERR_STORE_STALE);
    unstable_sector = true;
    assert(snapshot(raw_id).proof == 0u);
    unstable_sector = false;
    const auto moved = snapshot(raw_id);
    assert(moved.proof != 0u);
    probe_fails = true;
    assert(initialize(moved.proof) == OD_ERR_STORE_STALE);
    assert(snapshot(raw_id).proof == 0u);
    probe_fails = false;
    spiffs.encrypted = true;
    assert(snapshot(raw_id).proof == 0u);
    spiffs.encrypted = false;
    spiffs.size = sector_size;
    assert(snapshot(raw_id).proof == 0u);
    spiffs.size = partition_size;
    spiffs.address = 0x1000000;
    assert(snapshot(raw_id).proof == 0u);
    spiffs.address = 0xc90000;
    od_store_esp_reload(config, 0u);
    assert(snapshot(raw_id).proof == 0u);
    assert(erase_offsets.empty());
}

static void test_raw_cuts()
{
    fresh(false);
    std::memset(flash, 0, spiffs.size);
    reload(false);
    const auto offer = snapshot(raw_id);
    fail_erase = true;
    assert(initialize(offer.proof) == OD_ERR_STORE_IO);
    fail_erase = false;
    assert(initialize(offer.proof) == OD_ERR_STORE_STALE);
    // An erase reporting success with a dirty last byte must stop before prefix publication.
    dirty_erase = 3 * sector_size;
    assert(initialize(snapshot(raw_id).proof, true) == OD_ERR_STORE_IO);
    assert(flash[0] == 0xff && flash[4 * sector_size] == 0u);
    dirty_erase = SIZE_MAX;
    on_partition_write = [](const uint8_t *, size_t) {
        if (last_write_offset == 0u) flash[0] = 0u;
    };
    assert(initialize(snapshot(raw_id).proof) == OD_ERR_STORE_IO);
    assert(last_write_offset == 0u && snapshot(raw_id).state == OD_STORE_STATE_FOREIGN);
    on_partition_write = [](const uint8_t *, size_t) {
        if (last_write_offset == 0u) probe_fails = true;
    };
    assert(initialize(snapshot(raw_id).proof) == OD_ERR_STORE_IO);
    assert(last_write_offset == 0u);
    probe_fails = false;
    reload(false);
    assert(snapshot(raw_id).state == OD_STORE_STATE_READ_ONLY);
    flash[0] = 0u;
    reload(false);
    on_partition_write = [](const uint8_t *, size_t) {
        if (last_write_offset == 256u) flash[256] = 0u;
    };
    assert(initialize(snapshot(raw_id).proof) == OD_ERR_STORE_IO);
    assert(snapshot(raw_id).state == OD_STORE_STATE_READ_ONLY);
    const size_t count = erase_offsets.size();
    reload(false);
    assert(snapshot(raw_id).state == OD_STORE_STATE_READ_ONLY && erase_offsets.size() == count);

    // A complete mark may survive a lost read-back. Rediscovery must not erase it.
    flash[0] = 0u;
    reload(false);
    on_partition_write = [](const uint8_t *, size_t) {
        if (last_write_offset == 256u) fail_read_at = 256u;
    };
    assert(initialize(snapshot(raw_id).proof) == OD_ERR_STORE_IO);
    fail_read_at = SIZE_MAX;
    reload(false);
    assert(snapshot(raw_id).state == OD_STORE_STATE_AVAILABLE);
}

/* A removal detected after the handoff ends the hold even when the same card comes back, and the
 * draw decision itself rechecks the socket. */
static void test_handoff_removal()
{
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    od_store_slot_t slot = {};
    uint8_t staged[sizeof frame] = {};

    auto snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof) == 0u);
    assert(od_store_inventory_app_slot(0, &slot));
    assert(od_store_qualified_esp_stage(0, staged, sizeof staged, slot.digest));
    assert(od_store_qualified_esp_draw_current());
    ++fake_fatfs::changes;
    assert(!od_store_qualified_esp_draw_current() && !od_store_inventory_app_slot(0, &slot));
    assert(od_store_inventory_app_close() == OD_ERR_STORE_STALE && !fake_fatfs::owns_bus());

    // Pulled between detect polls, after the last verified reread.
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof) == 0u);
    assert(od_store_inventory_app_slot(0, &slot));
    assert(od_store_qualified_esp_stage(0, staged, sizeof staged, slot.digest));
    assert(od_store_inventory_app_slot(0, &slot));
    fake_fatfs::inserted = nullptr;
    assert(!od_store_qualified_esp_draw_current());
    fake_fatfs::inserted = &card_a;
    assert(!od_store_qualified_esp_draw_current());
    assert(od_store_inventory_app_close() == OD_ERR_STORE_STALE && !fake_fatfs::owns_bus());

    // Pulled and put back between detect polls: the lease's latch saw the edge.
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof) == 0u);
    assert(od_store_inventory_app_slot(0, &slot));
    assert(od_store_qualified_esp_stage(0, staged, sizeof staged, slot.digest));
    fake_fatfs::latch_edge = true;
    assert(!od_store_inventory_app_slot(0, &slot) && !od_store_qualified_esp_draw_current());
    assert(od_store_inventory_app_close() == OD_ERR_STORE_STALE && !fake_fatfs::lease_open);

    // Without a latch the socket is sampled at the draw decision.
    fake_fatfs::latch_unavailable = true;
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), snap.proof) == 0u);
    assert(od_store_inventory_app_slot(0, &slot));
    assert(od_store_qualified_esp_stage(0, staged, sizeof staged, slot.digest));
    assert(od_store_qualified_esp_draw_current());
    fake_fatfs::inserted = nullptr;
    assert(!od_store_qualified_esp_draw_current());
    fake_fatfs::inserted = &card_a;
    assert(od_store_inventory_app_close() == OD_ERR_STORE_STALE && !fake_fatfs::lease_open);
}

/* A qualified erase on the partition waits for panel work as one on the card does. */
static void test_raw_erase_busy()
{
    fresh(true);
    adopt(OD_STORE_ESP_PARTITION_ID);
    assert(write_slot(OD_STORE_ESP_PARTITION_ID, 1) == 0u);
    fake_fatfs::panel_busy = true;
    assert(erase(OD_STORE_ESP_PARTITION_ID, 1) == OD_ERR_STORE_BUSY);
    assert(slot_state(OD_STORE_ESP_PARTITION_ID, 1) == OD_SLOT_VALID);
    fake_fatfs::panel_busy = false;
    assert(erase(OD_STORE_ESP_PARTITION_ID, 1) == 0u);
    assert(slot_state(OD_STORE_ESP_PARTITION_ID, 1) == OD_SLOT_FREE);
}

/* A changed socket configuration is a new binding for the same card. */
static void test_socket_config()
{
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    const uint64_t proof = snapshot(OD_STORE_ESP_SOCKET_ID).proof;
    reload(true);
    assert(snapshot(OD_STORE_ESP_SOCKET_ID).proof == proof);
    config.flash_configs[0].card_detect_pin = 9;
    od_store_esp_reload(config, sizeof frame);
    const auto after = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(after.proof != proof && after.state == OD_STORE_STATE_AVAILABLE);
    od_store_write_lease_t lease = {};
    assert(od_store_write_app_acquire(binding(OD_STORE_ESP_SOCKET_ID), proof, &lease) == OD_ERR_STORE_STALE);
}

/* A powered idle panel keeps qualified card access from mounting, which would send it to sleep. */
static void test_panel_warm()
{
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    const auto cached = snapshot(OD_STORE_ESP_SOCKET_ID);
    fake_fatfs::panel_warm = true;
    const unsigned mounts = fake_fatfs::mounts;
    const auto again = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(again.proof == cached.proof && fake_fatfs::mounts == mounts);
    assert(od_store_inventory_app_open(binding(OD_STORE_ESP_SOCKET_ID), cached.proof) == OD_ERR_STORE_BUSY);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 1) == OD_ERR_STORE_BUSY);
    assert(fake_fatfs::mounts == mounts);
    fake_fatfs::panel_warm = false;
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 1) == 0u);

    // Nothing cached, here after a socket change retired the proof: BUSY rather than a mount.
    config.flash_configs[0].card_detect_pin = 9;
    od_store_esp_reload(config, sizeof frame);
    fake_fatfs::panel_warm = true;
    const unsigned cold = fake_fatfs::mounts;
    od_store_inventory_snapshot_t out = {};
    assert(od_store_inventory_app_snapshot(binding(OD_STORE_ESP_SOCKET_ID), &out) == OD_ERR_STORE_BUSY);
    assert(fake_fatfs::mounts == cold);
    fake_fatfs::panel_warm = false;
}

static fake_fatfs::File &mark_file(fake_fatfs::Volume &volume)
{
    return volume.files.at(OD_STORE_MARK_FILE);
}

static uint64_t le64(const uint8_t *p)
{
    uint64_t v = 0u;
    for (unsigned i = 8u; i-- > 0u;) v = (v << 8) | p[i];
    return v;
}

static void device_id(uint8_t (&out)[OD_STORE_MARK_ID_SIZE])
{
    std::memset(out, 0, sizeof out);
    std::memcpy(out, device_uid, sizeof device_uid);
}

/* ADOPT on a card writes exactly one mark naming this device, the CID and the FAT layout, reads it
 * back after a remount, and nothing that deletes images removes it. */
static void test_card_mark()
{
    fresh(true);
    const unsigned remounts = fake_fatfs::remounts;
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(fake_fatfs::remounts == remounts + 1u && !fake_fatfs::owns_bus());
    const auto &bytes = mark_file(card_a).data;
    assert(bytes.size() == OD_STORE_MARK_SIZE);
    od_store_mark_t mark = {};
    assert(od_store_mark_file(bytes.data(), static_cast<uint32_t>(bytes.size()), &mark));
    uint8_t device[OD_STORE_MARK_ID_SIZE];
    device_id(device);
    assert(std::memcmp(mark.device, device, sizeof device) == 0);
    const uint8_t cid[OD_STORE_MARK_ID_SIZE] = {
        card_a.cid, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x41u,
    };
    assert(std::memcmp(mark.medium, cid, sizeof cid) == 0);
    assert(mark.bind == od_store_mark_bind_sd(card_a.capacity, card_a.serial));
    assert(mark.nonce == le64(bytes.data() + 24) && mark.nonce != 0u);

    // Uploads, ERASE and ERASE_ALL keep the mark.
    const auto kept = bytes;
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 1) == 0u);
    assert(erase(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    assert(erase(OD_STORE_ESP_SOCKET_ID, OD_STORE_ERASE_EVERY) == 0u);
    assert(managed_files(card_a) == 0u && mark_file(card_a).data == kept);
    assert(od_store_erase_all() && mark_file(card_a).data == kept);
    assert(snapshot(OD_STORE_ESP_SOCKET_ID).state == OD_STORE_STATE_AVAILABLE);

    // An adopted card is a CONFLICT for ADOPT.
    auto snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    uint64_t proof = 0u;
    bool uncertain = true;
    assert(od_store_adopt(binding(OD_STORE_ESP_SOCKET_ID), snap.proof, true, true, &proof, &uncertain) ==
           OD_ERR_STORE_CONFLICT);
    assert(mark_file(card_a).data == kept);

    // A mark for another device, a torn file or one of the wrong length reads unadopted.
    std::vector<uint8_t> foreign = kept;
    od_store_mark_t other = mark;
    other.device[0] ^= 0xffu;
    od_store_mark_encode(&other, foreign.data());
    const std::vector<std::vector<uint8_t>> unadopted = {
        foreign,
        std::vector<uint8_t>(kept.begin(), kept.end() - 1),
        [&] { auto longer = kept; longer.push_back(0xffu); return longer; }(),
        [&] { auto torn = kept; torn[40] ^= 1u; return torn; }(),
    };
    for (const auto &file : unadopted) {
        mark_file(card_a).data = file;
        snap = snapshot(OD_STORE_ESP_SOCKET_ID);
        assert(snap.state == OD_STORE_STATE_READ_ONLY && (snap.flags & OD_STORE_FLAG_ADOPT) != 0u);
        assert((snap.flags & OD_STORE_FLAG_ADOPTED) == 0u);
    }

    // ADOPT replaces any such file with a fresh mark.
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(mark_file(card_a).data.size() == OD_STORE_MARK_SIZE && mark_file(card_a).data != kept);

    // The same mark on another card names the wrong CID.
    card_b.files["/OD"] = {{}, true};
    card_b.files[OD_STORE_MARK_FILE] = mark_file(card_a);
    fake_fatfs::inserted = &card_b;
    ++fake_fatfs::changes;
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(snap.state == OD_STORE_STATE_READ_ONLY && (snap.flags & OD_STORE_FLAG_ADOPT) != 0u);

    // A failed remount refuses the ACK; the complete mark already on the card reads adopted.
    fresh(true);
    fake_fatfs::fail_remount = true;
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_adopt(binding(OD_STORE_ESP_SOCKET_ID), snap.proof, true, true, &proof, &uncertain) != 0u);
    assert(proof == 0u && uncertain && !fake_fatfs::owns_bus());
    fake_fatfs::fail_remount = false;
    assert(mark_file(card_a).data.size() == OD_STORE_MARK_SIZE);
    snap = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(snap.state == OD_STORE_STATE_AVAILABLE && snap.proof != 0u);

    fresh(true);
    const auto initial = snapshot(OD_STORE_ESP_SOCKET_ID);
    fake_fatfs::on_call = [](const char *name) {
        if (std::strcmp(name, "read") == 0) fake_fatfs::fail_finish = true;
    };
    assert(od_store_adopt(binding(OD_STORE_ESP_SOCKET_ID), initial.proof, true, true, &proof,
                          &uncertain) == OD_ERR_STORE_STALE);
    assert(proof == 0u && uncertain && !fake_fatfs::owns_bus());
    fake_fatfs::on_call = nullptr;
    fake_fatfs::fail_finish = false;
    const auto found = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(found.state == OD_STORE_STATE_AVAILABLE && found.proof != initial.proof);
}

static bool page_erased(unsigned page)
{
    return std::all_of(flash + 256u * page, flash + 256u * (page + 1u), [](uint8_t b) { return b == 0xffu; });
}

/* ADOPT on the partition programs the next erased mark page and nothing else; with page 15 used
 * there is no room. */
static void test_raw_mark()
{
    fresh(false);
    std::vector<uint8_t> before(flash, flash + sizeof flash);
    adopt(OD_STORE_ESP_PARTITION_ID);
    assert(!page_erased(1u) && page_erased(2u));
    for (size_t i = 0; i < sizeof flash; ++i) {
        if (i < 256u || i >= 512u) assert(flash[i] == before[i]);
    }
    od_store_mark_t mark = {};
    assert(od_store_mark_decode(flash + 256u, &mark));
    uint8_t device[OD_STORE_MARK_ID_SIZE];
    device_id(device);
    assert(std::memcmp(mark.device, device, sizeof device) == 0);
    const uint8_t medium[OD_STORE_MARK_ID_SIZE] = {0xef, 0xcd, 0xab, 0x89, 0x67, 0x45, 0x23, 0x01,
                                                   0x20, 0x40, 0x18};
    assert(std::memcmp(mark.medium, medium, sizeof medium) == 0);
    assert(mark.bind == od_store_mark_bind_raw(flash, spiffs.address, spiffs.size));

    // A reload reads the same adoption from the medium.
    reload(false);
    auto raw = snapshot(OD_STORE_ESP_PARTITION_ID);
    assert(raw.state == OD_STORE_STATE_AVAILABLE);
    assert(od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_ADOPTED);

    // A failed identity probe under a lease invalidates legacy admission as well as the proof.
    probe_fails = true;
    od_store_write_lease_t lease = {};
    assert(od_store_write_app_acquire(binding(OD_STORE_ESP_PARTITION_ID), raw.proof, &lease) ==
           OD_ERR_STORE_STALE);
    assert(od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_UNPROVEN);
    reload(false);
    assert(od_store_adopt_app_legacy_mark(true) == OD_LEGACY_MARK_UNPROVEN);
    const auto unknown = snapshot(OD_STORE_ESP_PARTITION_ID);
    assert(unknown.state == OD_STORE_STATE_UNKNOWN && unknown.proof == 0u);
    assert(!od_store_esp_begin_legacy(0, 8, 2, OD_COLOR_SCHEME_MONO, sizeof frame, true));
    probe_fails = false;
    const auto recovered = snapshot(OD_STORE_ESP_PARTITION_ID);
    assert(recovered.state == OD_STORE_STATE_AVAILABLE && recovered.proof != raw.proof);
    assert(od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_ADOPTED);

    // A later mark for another device takes over; ADOPT then programs the page above it.
    od_store_mark_t other = mark;
    other.device[0] ^= 0xffu;
    od_store_mark_encode(&other, flash + 256u * 5u);
    reload(false);
    raw = snapshot(OD_STORE_ESP_PARTITION_ID);
    assert(raw.state == OD_STORE_STATE_READ_ONLY && (raw.flags & OD_STORE_FLAG_ADOPT) != 0u);
    assert(od_store_adopt_app_legacy_mark(false) != OD_LEGACY_MARK_ADOPTED);
    adopt(OD_STORE_ESP_PARTITION_ID);
    assert(!page_erased(6u) && page_erased(2u) && page_erased(7u));

    // Page 15 not erased: CAPACITY, and nothing is programmed.
    od_store_mark_encode(&other, flash + 256u * 15u);
    reload(false);
    raw = snapshot(OD_STORE_ESP_PARTITION_ID);
    assert(raw.state == OD_STORE_STATE_READ_ONLY);
    before.assign(flash, flash + sizeof flash);
    uint64_t proof = 0u;
    bool uncertain = true;
    assert(od_store_adopt(binding(OD_STORE_ESP_PARTITION_ID), raw.proof, true, true, &proof, &uncertain) ==
           OD_ERR_STORE_CAPACITY);
    assert(std::equal(before.begin(), before.end(), flash) && !uncertain);

    fail_read_at = OD_STORE_MARK_PAGE_SIZE;
    proof = UINT64_MAX;
    assert(od_store_adopt(binding(OD_STORE_ESP_PARTITION_ID), raw.proof, true, true, &proof, &uncertain) ==
           OD_ERR_STORE_IO);
    assert(proof == 0u && !uncertain && std::equal(before.begin(), before.end(), flash));
    fail_read_at = SIZE_MAX;
}

static void check_legacy_view(const od_cmd_ctx_t &ctx, bool card, uint32_t digest)
{
    const auto info = snapshot(card ? OD_STORE_ESP_SOCKET_ID : raw_id);
    assert(od_cmd_app_flash_info(&ctx, {}) == OD_CMD_OK);
    assert(reply_len == 2u + sizeof(FlashInfoResponse) + card);
    assert(reply[0] == RESP_ACK && reply[1] == CMD_FLASH_INFO && reply[2] == 1u);
    assert(reply[3] == info.slot_count && (!card || reply[12] == OD_FLASH_BACKEND_SD_CARD));

    assert(od_cmd_app_flash_list(&ctx, {}) == OD_CMD_OK);
    assert(reply[0] == RESP_ACK && reply[1] == CMD_FLASH_LIST && reply[2] >= 2u);
    assert(reply_len == 3u + reply[2] * sizeof(FlashSlotRecord));
    for (unsigned i = 0; i < 2; ++i) {
        FlashSlotRecord record;
        std::memcpy(&record, reply + 3 + i * sizeof record, sizeof record);
        assert(record.index == i && record.state == (digest ? OD_SLOT_VALID : OD_SLOT_FREE));
        assert(record.digest == digest);
    }
}

static void test_legacy_selection()
{
    const uint8_t other[] = {0x12, 0x34};
    const uint32_t raw_crc = od_imgstore_crc32(0, frame, sizeof frame);
    const uint32_t card_crc = od_imgstore_crc32(0, other, sizeof other);
    od_cmd_ctx_t ctx = {};
    ctx.rp.origin = OD_ORIGIN_BLE;
    ctx.rp.tag = owner_tag;
    const uint8_t slot = 0, all = FLASH_ERASE_ALL;

    for (bool card : {true, false}) {
        fresh(true);
        adopt(raw_id);
        adopt(OD_STORE_ESP_SOCKET_ID);
        for (uint8_t i = 0; i < 2; ++i) {
            assert(write_slot(raw_id, i) == 0u);
            assert(write_slot(OD_STORE_ESP_SOCKET_ID, i, other) == 0u);
        }
        const std::vector<uint8_t> raw(flash, flash + sizeof flash);
        const auto files = card_a.files;
        const auto mark = mark_file(card_a).data;

        ctx.was_protected = true;
        fake_fatfs::inserted = nullptr;
        assert(od_cmd_app_flash_info(&ctx, {}) == OD_CMD_OK);
        assert(reply_len == 13u && reply[0] == RESP_ACK && reply[1] == CMD_FLASH_INFO);
        assert(reply[2] == 0u && reply[12] == OD_FLASH_BACKEND_SD_CARD);
        assert(od_cmd_app_flash_list(&ctx, {}) == OD_CMD_NACK);
        assert(reply_len == 2u && reply[0] == RESP_NACK && reply[1] == CMD_FLASH_LIST);
        assert(od_cmd_app_flash_display(&ctx, od_span_make(&slot, 1)) == OD_CMD_NACK);
        assert(reply_len == 2u && reply[0] == RESP_NACK && reply[1] == CMD_FLASH_DISPLAY);
        assert(display_arms == 0u);
        assert(od_cmd_app_flash_erase(&ctx, od_span_make(&all, 1)) == OD_CMD_NACK);
        assert(reply_len == 2u && reply[0] == RESP_NACK && reply[1] == CMD_FLASH_ERASE);
        assert(std::equal(raw.begin(), raw.end(), flash));
        fake_fatfs::inserted = &card_a;

        reload(card);
        check_legacy_view(ctx, card, card ? card_crc : raw_crc);
        ctx.was_protected = false;
        assert(od_cmd_app_flash_erase(&ctx, od_span_make(&all, 1)) == OD_CMD_OK);
        assert(reply_len == 3u && reply[0] == RESP_ACK && reply[1] == CMD_FLASH_ERASE);
        assert(reply[2] == RESP_AUTH_REQUIRED);
        assert(std::equal(raw.begin(), raw.end(), flash) && same_files(card_a.files, files));

        ctx.was_protected = true;
        assert(od_cmd_app_flash_erase(&ctx, od_span_make(&all, 1)) == OD_CMD_OK);
        assert(reply_len == 3u && reply[0] == RESP_ACK && reply[1] == CMD_FLASH_ERASE && reply[2] == all);
        check_legacy_view(ctx, card, 0u);
        assert(std::equal(raw.begin(), raw.begin() + sector_size, flash));
        assert(mark_file(card_a).data == mark);
        if (card) {
            assert(managed_files(card_a) == 0u && std::equal(raw.begin(), raw.end(), flash));
        } else {
            assert(same_files(card_a.files, files));
        }
        reload(!card);
        check_legacy_view(ctx, !card, card ? raw_crc : card_crc);
    }
}

/* A mark-only read error leaves the compatible card visible for read-only inventory. */
static void test_legacy_mark()
{
    fresh(true);
    assert(od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_UNADOPTED);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    assert(od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_ADOPTED);

    mark_file(card_a).fail_read = true;
    assert(od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_UNREADABLE);
    const auto info = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(info.state == OD_STORE_STATE_READ_ONLY && info.proof != 0u);
    assert((info.flags & OD_STORE_FLAG_SLOT_LIST) != 0u);
    const auto *card = binding(OD_STORE_ESP_SOCKET_ID);
    assert(od_store_inventory_app_open(card, info.proof) == 0u);
    od_store_slot_t slot = {};
    assert(od_store_inventory_app_slot(0, &slot) && slot.state == OD_SLOT_VALID);
    assert(od_store_inventory_app_close() == 0u && !fake_fatfs::owns_bus());

    mark_file(card_a).fail_read = false;
    fake_fatfs::ignored_read_error_call = fake_fatfs::call_count + 3u;
    const auto read_error = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(read_error.state == OD_STORE_STATE_READ_ONLY && read_error.proof != 0u);
    assert(!fake_fatfs::owns_bus());
}
/* Factory reset erases the partition, format sector first, and never mounts the card. */
static void test_factory_reset()
{
    fresh(true);
    adopt(OD_STORE_ESP_PARTITION_ID);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_PARTITION_ID, 0) == 0u);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    const auto card_files = card_a.files;
    const unsigned mounts = fake_fatfs::mounts;
    erase_offsets.clear();
    reset_order = true;
    format_verified = false;
    assert(od_store_reset_run() == 0u && format_verified);
    reset_order = false;
    assert(!erase_offsets.empty() && erase_offsets.front() == 0u);
    assert(std::all_of(flash, flash + sizeof flash, [](uint8_t b) { return b == 0xff; }));
    assert(fake_fatfs::mounts == mounts && same_files(card_a.files, card_files));
    // The legacy store here is the card, whose mark the reset left in place.
    assert(!od_imgstore_status()->mounted && od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_ADOPTED);
    reload(true);
    assert(snapshot(OD_STORE_ESP_PARTITION_ID).state == OD_STORE_STATE_BLANK);
    assert(snapshot(OD_STORE_ESP_SOCKET_ID).state == OD_STORE_STATE_AVAILABLE);

    // A failed erase is reported, and the card is still left alone.
    fresh(true);
    adopt(OD_STORE_ESP_SOCKET_ID);
    const auto kept = card_a.files;
    fail_erase = true;
    assert(od_store_reset_run() == 1u);
    fail_erase = false;
    assert(same_files(card_a.files, kept) && !fake_fatfs::owns_bus());

    // An unproven partition is left untouched.
    fresh(false);
    const std::vector<uint8_t> before(flash, flash + sizeof flash);
    erase_offsets.clear();
    probe_fails = true;
    assert(od_store_reset_run() == 1u && erase_offsets.empty());
    assert(std::equal(before.begin(), before.end(), flash));
    probe_fails = false;

    // Without a partition there is nothing to erase.
    fresh(false);
    partition_missing = true;
    assert(od_store_reset_run() == 1u);
    partition_missing = false;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const std::string name = argv[1];
    if (name == "inventory") test_inventory_and_adoption();
    else if (name == "scoped") test_scoped_write_and_erase();
    else if (name == "card_files") test_card_file_protection();
    else if (name == "card_swap") test_card_swap();
    else if (name == "replace_guards") test_replace_guards();
    else if (name == "card_mark") test_card_mark();
    else if (name == "raw_mark") test_raw_mark();
    else if (name == "legacy_selection") test_legacy_selection();
    else if (name == "legacy_mark") test_legacy_mark();
    else if (name == "factory_reset") test_factory_reset();
    else if (name == "publish_waits") test_publish_waits();
    else if (name == "handoff_identity") test_handoff_identity();
    else if (name == "panel_owns_bus") test_panel_owns_bus();
    else if (name == "reformat") test_reformat();
    else if (name == "raw_initialize") test_raw_initialize(false);
    else if (name == "raw_scrub") test_raw_initialize(true);
    else if (name == "raw_wire") test_raw_wire();
    else if (name == "raw_wire_unclaimed") test_raw_wire_direct(OD_ORIGIN_BLE);
    else if (name == "raw_wire_lan") test_raw_wire_direct(OD_ORIGIN_LAN_PLAIN);
    else if (name == "raw_wire_lan_tls") test_raw_wire_direct(OD_ORIGIN_LAN_TLS);
    else if (name == "raw_refusal") test_raw_refusal();
    else if (name == "raw_cuts") test_raw_cuts();
    else if (name == "raw_states") test_raw_states();
    else if (name == "handoff_removal") test_handoff_removal();
    else if (name == "raw_erase_busy") test_raw_erase_busy();
    else if (name == "socket_config") test_socket_config();
    else if (name == "panel_warm") test_panel_warm();
    else return 2;
    return 0;
}
