/* The ESP32 qualified store adapter over the internal partition and the SD card, through the
 * shared adoption, erase and reset flows. */
#include "esp_heap_caps.h"
#include "od_action_app.h"
#include "od_hal_adc.h"
#include "esp_partition.h"
#include "fake_fatfs.h"
#include "od_cardstore.h"
#include "od_config.h"
#include "od_flash_app.h"
#include "od_flash_nor_esp.h"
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
#include "od_store_inventory_app.h"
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
static esp_partition_t spiffs = {0xc90000, partition_size, false};
static uint8_t flash[partition_size];
static bool partition_missing;
static bool fail_erase;
static size_t fail_read_at = SIZE_MAX;
// Called after each program of the partition, as a wait inside the flash driver would end.
static void (*on_partition_write)(const uint8_t *src, size_t size);
static bool probe_fails;

static std::vector<uint8_t> evidence_object;
static bool evidence_present;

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
    if (fail_read_at >= offset && fail_read_at < offset + size) return ESP_FAIL;
    std::memcpy(dst, flash + offset, size);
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

esp_err_t esp_partition_erase_range(const esp_partition_t *partition, size_t offset, size_t size)
{
    assert(partition == &spiffs && offset % sector_size == 0 && size % sector_size == 0);
    if (fail_erase) return ESP_FAIL;
    std::memset(flash + offset, 0xff, size);
    return ESP_OK;
}

bool od_flash_nor_esp_probe(od_flash_nor_esp_media *out)
{
    *out = {};
    if (partition_missing || probe_fails) return false;
    out->start = spiffs.address;
    out->length = spiffs.size;
    out->capacity = 16u * 1024u * 1024u;
    out->jedec_id = 0x204018u;
    out->flash_uid = 0x0123456789abcdefull;
    out->has_flash_uid = true;
    const uint8_t mac[] = {0x24, 0x6f, 0x28, 0x01, 0x02, 0x03};
    std::memcpy(out->board_mac, mac, sizeof mac);
    out->board_mac_len = 6u;
    return true;
}

size_t heap_caps_get_largest_free_block(uint32_t) { return 1u << 20; }
void *heap_caps_malloc(size_t size, uint32_t) { return std::malloc(size); }
void heap_caps_free(void *p) { std::free(p); }

int od_hal_nvs_store_size(uint32_t *len_out)
{
    if (!evidence_present) return OD_HAL_NVS_ENOENT;
    *len_out = static_cast<uint32_t>(evidence_object.size());
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_store_read(uint32_t offset, void *buf, uint32_t len)
{
    if (!evidence_present) return OD_HAL_NVS_ENOENT;
    if (offset > evidence_object.size() || len > evidence_object.size() - offset) return OD_HAL_NVS_E2BIG;
    std::memcpy(buf, evidence_object.data() + offset, len);
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_store_write(const void *record, uint32_t len)
{
    const auto *bytes = static_cast<const uint8_t *>(record);
    evidence_object.assign(bytes, bytes + len);
    evidence_present = true;
    return OD_HAL_NVS_OK;
}

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    static uint8_t next = 1u;
    for (uint16_t i = 0; i < len; ++i) buf[i] = next++;
    return OD_HAL_CRYPTO_OK;
}

uint32_t od_hal_uptime_ms() { return 0u; }
void od_watchdog_app_service(void) {}

/* Collaborators outside the adapter. */
bool od_xfer_active(void) { return false; }
void od_xfer_replace_active() { ++replacements; }
bool od_store_write_active(void) { return write_bound; }
bool od_store_write_bound_to(uint8_t) { return write_bound; }
void od_store_display_invalidate(uint8_t, uint64_t) {}
void od_store_display_invalidate_slot(uint8_t, uint64_t, uint8_t) {}
void od_store_display_forget_glass(void) {}
float od_hal_adc_die_temp_c(void) { return -999.0f; }
bool od_display_from_slot_arm(uint8_t) { return true; }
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
    assert(lease.records != nullptr && lease.nonce != 0u && od_store_write_app_current());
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
    evidence_object.clear();
    evidence_present = false;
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

    // The records live in the evidence object alone; another card is a new medium.
    const std::vector<uint8_t> durable = evidence_object;
    fake_fatfs::inserted = &card_b;
    ++fake_fatfs::changes;
    card = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(card.state == OD_STORE_STATE_READ_ONLY && (card.flags & OD_STORE_FLAG_ADOPTED) == 0u);
    fake_fatfs::inserted = &card_a;
    card = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(card.state == OD_STORE_STATE_AVAILABLE && evidence_object == durable);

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

/* A reformat keeps the card ID and size but not the FAT serial: the adoption does not survive. */
static void test_reformat()
{
    fresh(true);
    const uint64_t adopted = adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    card_a.serial = 0x5eed;
    card_a.files.clear();
    const auto after = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(after.proof != adopted && after.state == OD_STORE_STATE_QUARANTINED);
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
    assert(raw.state == OD_STORE_STATE_BLANK && raw.proof == 0u && raw.flags == OD_STORE_FLAG_LEGACY);

    // An erased superblock with data behind it is not blank.
    flash[sizeof flash - 1] = 0x00u;
    reload(false);
    assert(snapshot(OD_STORE_ESP_PARTITION_ID).state == OD_STORE_STATE_FOREIGN);

    // A read error before anything but erased bytes was seen proves neither.
    fail_read_at = sector_size * 3u;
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
    assert(raw.state == OD_STORE_STATE_INCOMPATIBLE && raw.proof == 0u);
    assert((raw.flags & OD_STORE_FLAG_ADOPT) == 0u);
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

static uint8_t outcome(uint8_t id)
{
    od_store_records_t records = {};
    od_store_record_report_t report = {};
    assert(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    assert(od_store_records_report(&records, &report) == OD_STORE_RECORD_OK && report.epoch != 0u);
    for (uint16_t i = 0; i < report.count; ++i) {
        od_store_record_item_t item = {};
        assert(od_store_records_report_entry(&records, report.epoch, i, &item) == OD_STORE_RECORD_OK);
        if (item.id == id) return item.outcome;
    }
    return 0xffu;
}

static void factory_reset(bool expect_incomplete)
{
    bool incomplete = true;
    assert(od_store_reset_finish(false, false, &incomplete) == OD_STORE_RECORD_OK);
    assert(od_store_reset_begin() == OD_STORE_RECORD_OK);
    assert(od_store_reset_finish(true, true, &incomplete) == OD_STORE_RECORD_OK);
    assert(incomplete == expect_incomplete && !fake_fatfs::owns_bus());
}

static void test_partial_reset()
{
    // Both stores present and qualified: both scrubbed and verified.
    fresh(true);
    adopt(OD_STORE_ESP_PARTITION_ID);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_PARTITION_ID, 0) == 0u);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    card_a.files["/OD/notes.txt"] = {{1}, false};
    factory_reset(false);
    assert(outcome(OD_STORE_ESP_PARTITION_ID) == OD_STORE_RESET_VERIFIED);
    assert(outcome(OD_STORE_ESP_SOCKET_ID) == OD_STORE_RESET_VERIFIED);
    assert(std::all_of(flash, flash + sizeof flash, [](uint8_t b) { return b == 0xff; }));
    assert(managed_files(card_a) == 0u && card_a.files.count("/OD/notes.txt"));

    // The report is durable: a fresh workspace reads it back after a reboot.
    const std::vector<uint8_t> durable = evidence_object;
    od_store_records_t reread = {};
    assert(od_store_records_load(&reread) == OD_STORE_RECORD_OK && evidence_object == durable);

    // A removed card keeps its files and reports its own outcome; the partition is still scrubbed.
    fresh(true);
    adopt(OD_STORE_ESP_PARTITION_ID);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_PARTITION_ID, 0) == 0u);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    fake_fatfs::inserted = nullptr;
    factory_reset(true);
    assert(outcome(OD_STORE_ESP_PARTITION_ID) == OD_STORE_RESET_VERIFIED);
    const uint8_t card = outcome(OD_STORE_ESP_SOCKET_ID);
    assert(card != OD_STORE_RESET_VERIFIED && card != OD_STORE_RESET_PENDING);
    assert(managed_files(card_a) == 1u);
    assert(std::all_of(flash, flash + sizeof flash, [](uint8_t b) { return b == 0xff; }));

    // A foreign card in the socket, even one holding slot files, is preserved: the adopted card
    // is reported unverified and the independently proven partition is still scrubbed.
    fresh(true);
    adopt(OD_STORE_ESP_PARTITION_ID);
    adopt(OD_STORE_ESP_SOCKET_ID);
    assert(write_slot(OD_STORE_ESP_PARTITION_ID, 0) == 0u);
    assert(write_slot(OD_STORE_ESP_SOCKET_ID, 0) == 0u);
    card_b.files = card_a.files;
    const auto copy = card_b.files;
    fake_fatfs::inserted = &card_b;
    ++fake_fatfs::changes;
    factory_reset(true);
    assert(outcome(OD_STORE_ESP_PARTITION_ID) == OD_STORE_RESET_VERIFIED);
    const uint8_t foreign = outcome(OD_STORE_ESP_SOCKET_ID);
    assert(foreign != OD_STORE_RESET_VERIFIED && foreign != OD_STORE_RESET_PENDING);
    assert(same_files(card_b.files, copy) && managed_files(card_a) == 1u);
    assert(std::all_of(flash, flash + sizeof flash, [](uint8_t b) { return b == 0xff; }));

    // The unresolved card is quarantined when it returns: INFO says so and legacy access to its
    // images, listing and playback are refused as well.
    fake_fatfs::inserted = &card_a;
    reload(true);
    const auto quarantined = snapshot(OD_STORE_ESP_SOCKET_ID);
    assert(quarantined.state == OD_STORE_STATE_QUARANTINED && quarantined.flags == OD_STORE_FLAG_LEGACY);
    od_store_slot_t legacy = {};
    od_flash_store_wake();
    assert(!od_store_slot(0, &legacy));
    uint8_t mask[OD_SHUFFLE_BYTES(OD_STORE_SLOT_MAX)] = {};
    assert(od_store_playable(od_mut_span_make(mask, sizeof mask)) == 0u);
    assert(!od_store_status()->mounted);
    assert(!od_store_begin(1, 8, 2, OD_COLOR_SCHEME_MONO, 1, sizeof frame));
    od_flash_store_sleep();
    assert(managed_files(card_a) == 1u);
    // The foreign card is not affected by the other card's record.
    fake_fatfs::inserted = &card_b;
    ++fake_fatfs::changes;
    od_flash_store_wake();
    assert(od_store_slot(0, &legacy) && legacy.state == OD_SLOT_VALID);
    od_flash_store_sleep();

    // A partition whose scrub failed stays quarantined after the reboot, for legacy image
    // access and playback as well.
    fresh(false);
    adopt(OD_STORE_ESP_PARTITION_ID);
    assert(write_slot(OD_STORE_ESP_PARTITION_ID, 0) == 0u);
    fail_erase = true;
    factory_reset(true);
    fail_erase = false;
    assert(outcome(OD_STORE_ESP_PARTITION_ID) == OD_STORE_RESET_IO);
    reload(false);
    assert(snapshot(OD_STORE_ESP_PARTITION_ID).state == OD_STORE_STATE_QUARANTINED);
    assert(od_imgstore_slot(0, &legacy) && legacy.state == OD_SLOT_VALID);
    assert(!od_store_slot(0, &legacy) && !od_store_status()->mounted);
    uint8_t pixels[sizeof frame] = {};
    assert(!od_store_read(0, 0u, pixels, sizeof pixels));
    assert(od_store_playable(od_mut_span_make(mask, sizeof mask)) == 0u);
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
    else if (name == "partial_reset") test_partial_reset();
    else if (name == "publish_waits") test_publish_waits();
    else if (name == "handoff_identity") test_handoff_identity();
    else if (name == "panel_owns_bus") test_panel_owns_bus();
    else if (name == "reformat") test_reformat();
    else if (name == "raw_states") test_raw_states();
    else if (name == "handoff_removal") test_handoff_removal();
    else if (name == "raw_erase_busy") test_raw_erase_busy();
    else if (name == "socket_config") test_socket_config();
    else if (name == "panel_warm") test_panel_warm();
    else return 2;
    return 0;
}
