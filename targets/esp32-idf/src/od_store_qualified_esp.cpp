#include "od_store_qualified_esp.h"

#if OD_ESP32_STORE_COEXISTENCE && OD_CAP_STORE_INVENTORY

#include <cstring>

#include "esp_partition.h"

#include "od_cardstore.h"
#include "od_flash_nor_esp.h"
#include "od_hal_nvs.h"
#include "od_imgstore.h"
#include "od_sd_esp.h"
#include "od_slideshow.h"
#include "od_store_inventory_app.h"
#include "od_store_records.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"
#include "opendisplay_protocol.h"
#if OD_CAP_STORE_ADOPT
#include "od_store_adopt.h"
#endif
#if OD_CAP_STORE_WRITE
#include "od_store_write.h"
#endif
#if OD_CAP_STORE_ERASE
#include "od_store_erase.h"
#endif
#if OD_STORE_FACTORY_RESET
#include "od_store_reset.h"
#endif
#if OD_STORE_ORDERED_NAV
#include "esp_attr.h"
#include "od_store_display.h"
#endif

#if !OD_STORE_RECORDS
#error "ESP32 qualified stores need durable store records"
#endif

namespace {
constexpr size_t kRaw = 0u;
constexpr size_t kCard = 1u;
constexpr size_t kLocations = 2u;
constexpr uint32_t kSector = 4096u;
constexpr uint32_t kEraseChunk = 64u * 1024u;

enum class Hold : uint8_t { None, Read, Adopt, Write, Erase, Reset };

// What a proof was published for. Any difference publishes a new proof.
struct Location {
    od_store_inventory_snapshot_t cached;
    od_store_evidence_t evidence;
    uint64_t nonce;
    uint32_t changes;
    uint8_t access;
};

Location s_locations[kLocations];
uint64_t s_last_proof;
od_store_records_t s_records;
Hold s_hold;
size_t s_held;
bool s_card_open;
// A card read hold opened a display lease before its first mount; only such a hold can put the
// card's image on the glass.
bool s_card_lease;
#if OD_CAP_STORE_ADOPT
uint64_t s_reserved;
#endif
#if OD_CAP_STORE_WRITE
uint8_t s_slot;
bool s_opened;
bool s_committed;
#endif
#if OD_STORE_FACTORY_RESET
size_t s_pinned = SIZE_MAX;
#endif

// The socket configuration the card binding was issued under.
FlashConfig s_socket;
bool s_socket_selected;
#if OD_STORE_ORDERED_NAV
bool s_refresh_pending;
// A config reload can change a layout without retiring its proof: snapshot every source.
bool s_refresh_all;
#endif

// Proofs are boot-local and never reused at any location.
uint64_t next_proof()
{
    return ++s_last_proof;
}

size_t location_of(const od_store_binding_t *binding)
{
    return binding != nullptr && binding->kind == OD_STORE_KIND_SD ? kCard : kRaw;
}


bool same_evidence(const od_store_evidence_t &a, const od_store_evidence_t &b)
{
    return a.capacity == b.capacity && a.start == b.start && a.length == b.length &&
           a.layout == b.layout && a.id == b.id && a.backend == b.backend &&
           a.proven == b.proven && a.compatible == b.compatible &&
           std::memcmp(a.identity, b.identity, sizeof a.identity) == 0;
}

// The proof stops being issued; a later snapshot publishes a fresh one.
void retire(size_t location)
{
    s_locations[location].cached.proof = 0u;
    s_locations[location].evidence = {};
}

bool partition_present()
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs") !=
           nullptr;
}

// Internal flash cannot be swapped, so the board MAC with the chip's unique ID, where the part
// has one, names the medium for good.
bool raw_evidence(uint8_t id, od_store_evidence_t &out)
{
    od_flash_nor_esp_media media;
    out = {};
    out.id = id;
    out.backend = OD_STORE_BACKEND_RAW;
    if (!od_flash_nor_esp_probe(&media) || media.board_mac_len == 0u) return false;
    out.identity[0] = 'I';
    std::memcpy(out.identity + 1, media.board_mac, 6u);
    if (media.has_flash_uid) {
        for (unsigned i = 0; i < 8u; ++i) out.identity[7 + i] = static_cast<uint8_t>(media.flash_uid >> (8u * i));
    }
    out.identity[15] = static_cast<uint8_t>(media.jedec_id);
    out.capacity = media.capacity;
    out.start = media.start;
    out.length = media.length;
    out.proven = true;
    out.compatible = od_store_esp_partition_layout(out.layout);
    return true;
}

void card_evidence(uint8_t id, const od_cardstore_medium &medium, od_store_evidence_t &out)
{
    out = {};
    out.id = id;
    out.backend = OD_STORE_BACKEND_SD;
    std::memcpy(out.identity, medium.id, sizeof out.identity);
    out.capacity = medium.capacity;
    out.layout = medium.layout;
    out.proven = true;
    out.compatible = medium.compatible;
}

// True when the durable records were readable; access and nonce describe this evidence.
bool records_access(const od_store_evidence_t &evidence, uint8_t &access, uint64_t &nonce)
{
    nonce = 0u;
    const od_store_record_result_t loaded = od_store_records_load(&s_records);
    if (loaded == OD_STORE_RECORD_RECOVERY) {
        access = OD_STORE_RECORD_BLOCKED;
        return true;
    }
    if (loaded != OD_STORE_RECORD_OK) return false;
    access = od_store_records_lookup(&s_records, &evidence, &nonce);
    return true;
}

// The state and flags STORE INFO reports for this access.
void cache_access(Location &at, const od_store_binding_t *binding, uint8_t access)
{
    uint16_t flags = OD_STORE_FLAG_SLOT_LIST;
    uint8_t state = OD_STORE_STATE_READ_ONLY;
    if (access == OD_STORE_RECORD_BLOCKED) {
        state = OD_STORE_STATE_QUARANTINED;
        flags = 0u;
    } else if (access == OD_STORE_RECORD_ADOPTED) {
        state = OD_STORE_STATE_AVAILABLE;
        flags |= OD_STORE_FLAG_ADOPTED | OD_STORE_FLAG_DISPLAY | OD_STORE_FLAG_WRITE_DIRECT |
                 OD_STORE_FLAG_WRITE_PIPE | OD_STORE_FLAG_ERASE | OD_STORE_FLAG_ERASE_ALL;
    } else {
        flags |= OD_STORE_FLAG_ADOPT;
    }
    const od_store_registry_t *registry = od_store_esp_registry();
    if (registry->legacy_id == binding->id) flags |= OD_STORE_FLAG_LEGACY;
    at.cached.flags = flags;
    at.cached.state = state;
}

void publish(size_t location, const od_store_binding_t *binding, const od_store_evidence_t &evidence,
             uint32_t changes, uint8_t access, uint64_t nonce, uint32_t frame_bytes,
             uint8_t slot_count, uint32_t stride, od_store_inventory_snapshot_t &out)
{
    Location &at = s_locations[location];
    if (at.cached.proof == 0u || !same_evidence(at.evidence, evidence) || at.changes != changes ||
        at.access != access || at.nonce != nonce) {
        at.cached.proof = next_proof();
        at.evidence = evidence;
        at.changes = changes;
        at.access = access;
        at.nonce = nonce;
    }
    const bool card = location == kCard;
    cache_access(at, binding, access);
    const uint8_t state = at.cached.state;
    at.cached.location = card ? OD_STORE_LOCATION_REMOVABLE : OD_STORE_LOCATION_INTERNAL;
    at.cached.frame_bytes = state == OD_STORE_STATE_QUARANTINED ? 0u : frame_bytes;
    at.cached.slot_count = state == OD_STORE_STATE_QUARANTINED ? 0u : slot_count;
    at.cached.stride_bytes = card ? 0u : stride;
    at.cached.region_bytes = card ? 0u : evidence.length;
    at.cached.erase_bytes = card ? 0u : kSector;
    out = at.cached;
}

// A store without a proof: nothing can be addressed through it.
void unproven(size_t location, const od_store_binding_t *binding, uint8_t state,
              od_store_inventory_snapshot_t &out)
{
    retire(location);
    Location &at = s_locations[location];
    at.cached = {};
    at.cached.location = location == kCard ? OD_STORE_LOCATION_REMOVABLE : OD_STORE_LOCATION_INTERNAL;
    at.cached.state = state;
    const od_store_registry_t *registry = od_store_esp_registry();
    if (registry->legacy_id == binding->id) at.cached.flags = OD_STORE_FLAG_LEGACY;
    out = at.cached;
}

uint8_t raw_snapshot(const od_store_binding_t *binding, od_store_inventory_snapshot_t &out)
{
    od_store_evidence_t evidence;
    if (!partition_present()) {
        unproven(kRaw, binding, OD_STORE_STATE_ABSENT, out);
        return 0u;
    }
    uint8_t access;
    uint64_t nonce;
    if (!raw_evidence(binding->id, evidence) || !records_access(evidence, access, nonce)) {
        unproven(kRaw, binding, OD_STORE_STATE_UNKNOWN, out);
        return 0u;
    }
    // Not mounted for this layout: what reload found there, with nothing addressable.
    if (!evidence.compatible && access != OD_STORE_RECORD_BLOCKED) {
        const uint8_t state = od_store_esp_partition_state();
        unproven(kRaw, binding, state == OD_STORE_STATE_AVAILABLE ? OD_STORE_STATE_UNKNOWN : state, out);
        return 0u;
    }
    const od_imgstore_info_t *info = od_imgstore_status();
    publish(kRaw, binding, evidence, 0u, access, nonce, od_store_esp_frame_size(), info->slot_count,
            info->slot_stride, out);
    return 0u;
}

// Reads only: an unguarded mount neither latches nor writes.
uint8_t card_snapshot(const od_store_binding_t *binding, od_store_inventory_snapshot_t &out)
{
    if (!od_store_esp_card_selected()) {
        unproven(kCard, binding, OD_STORE_STATE_ABSENT, out);
        return 0u;
    }
    // The panel holds the bus or is powered; a mount now would send it to sleep. The card cannot
    // be read now, which says nothing about it.
    if (od_sd_esp_panel_held()) {
        if (s_locations[kCard].cached.proof == 0u) return OD_ERR_STORE_BUSY;
        out = s_locations[kCard].cached;
        return 0u;
    }
    od_cardstore_medium medium = {};
    switch (od_cardstore_medium_open(od_sd_mount_intent::ReadOnly, medium)) {
    case od_cardstore_open::Ok:
        break;
    case od_cardstore_open::Absent:
        unproven(kCard, binding, OD_STORE_STATE_ABSENT, out);
        return 0u;
    case od_cardstore_open::Busy:
        if (s_locations[kCard].cached.proof == 0u) return OD_ERR_STORE_BUSY;
        out = s_locations[kCard].cached;
        return 0u;
    default:
        unproven(kCard, binding, OD_STORE_STATE_UNKNOWN, out);
        return 0u;
    }
    od_store_evidence_t evidence;
    card_evidence(binding->id, medium, evidence);
    uint8_t access;
    uint64_t nonce;
    const bool known = records_access(evidence, access, nonce);
    const bool closed = od_cardstore_medium_close();
    if (!known || !closed || (!evidence.compatible && access != OD_STORE_RECORD_BLOCKED)) {
        unproven(kCard, binding, OD_STORE_STATE_UNKNOWN, out);
        return 0u;
    }
    publish(kCard, binding, evidence, medium.changes, access, nonce, medium.frame_bytes,
            medium.slot_count, 0u, out);
    return 0u;
}

void release_lease()
{
    if (s_card_lease) (void)od_sd_esp_lease_latch_release();
    s_card_lease = false;
}

// Re-prove the published evidence for proof, holding the medium on success. intent selects
// the card mount; a qualified mutation needs the guarded one.
uint8_t hold(const od_store_binding_t *binding, uint64_t proof, Hold kind, od_sd_mount_intent intent)
{
    if (s_hold != Hold::None) return OD_ERR_STORE_BUSY;
    const size_t location = location_of(binding);
    Location &at = s_locations[location];
    if (proof == 0u || at.cached.proof != proof) return OD_ERR_STORE_STALE;
    od_store_evidence_t evidence;
    if (location == kRaw) {
        // An erase excludes transfers and display work on any medium.
        if (kind == Hold::Erase && od_sd_esp_panel_owns_bus()) return OD_ERR_STORE_BUSY;
        if (!raw_evidence(binding->id, evidence) || !same_evidence(evidence, at.evidence)) {
            retire(location);
            return OD_ERR_STORE_STALE;
        }
    } else {
        // Mounting would send the panel to sleep; the panel's work and power go first.
        if (od_sd_esp_panel_held()) return OD_ERR_STORE_BUSY;
        s_card_lease = kind == Hold::Read && od_sd_esp_lease_latch_arm();
        od_cardstore_medium medium = {};
        switch (od_cardstore_medium_open(intent, medium)) {
        case od_cardstore_open::Ok:
            break;
        case od_cardstore_open::Busy:
            release_lease();
            return OD_ERR_STORE_BUSY;
        default:
            release_lease();
            retire(location);
            return OD_ERR_STORE_STALE;
        }
        card_evidence(binding->id, medium, evidence);
        if (!same_evidence(evidence, at.evidence) || medium.changes != at.changes) {
            (void)od_cardstore_medium_close();
            release_lease();
            retire(location);
            return OD_ERR_STORE_STALE;
        }
        s_card_open = true;
    }
    s_hold = kind;
    s_held = location;
    return 0u;
}

// The held medium is still the one its proof was published for. Reads only.
bool held_current()
{
    // A removal edge since the lease armed its latch ends the hold, even with the same card back.
    if (s_held == kCard) {
        return s_card_open && od_cardstore_medium_current() && (!s_card_lease || od_sd_esp_lease_latch_current());
    }
    uint32_t layout;
    return od_store_esp_partition_layout(layout) && layout == s_locations[kRaw].evidence.layout;
}

// False when continuity was lost on the way; the proof is then retired.
bool release_hold()
{
    bool current = true;
    if (s_held == kCard) {
        const bool latched = !s_card_lease || od_sd_esp_lease_latch_current();
        current = (!s_card_open || od_cardstore_medium_close()) && latched;
        s_card_open = false;
        release_lease();
    } else {
        current = held_current();
    }
    if (!current) retire(s_held);
    s_hold = Hold::None;
    return current;
}

bool slot_is(uint8_t index, uint8_t state)
{
    od_store_slot_t slot;
    return od_imgstore_slot(index, &slot) && slot.state == state;
}
} // namespace

bool od_store_qualified_esp_busy()
{
    return s_hold != Hold::None;
}

namespace {
// A lease holds s_records for its own update; lookups then use the copy it was admitted with.
bool blocked(const od_store_evidence_t &evidence)
{
    if (s_hold == Hold::Adopt || s_hold == Hold::Write || s_hold == Hold::Erase) {
        return od_store_records_lookup(&s_records, &evidence, nullptr) == OD_STORE_RECORD_BLOCKED;
    }
    uint8_t access;
    uint64_t nonce;
    return !records_access(evidence, access, nonce) || access == OD_STORE_RECORD_BLOCKED;
}
} // namespace

bool od_store_qualified_esp_partition_blocked()
{
    od_store_evidence_t evidence;
    return !raw_evidence(OD_STORE_ESP_PARTITION_ID, evidence) || blocked(evidence);
}

bool od_store_qualified_esp_card_blocked(const od_cardstore_medium &medium)
{
    od_store_evidence_t evidence;
    card_evidence(OD_STORE_ESP_SOCKET_ID, medium, evidence);
    return blocked(evidence);
}

void od_store_qualified_esp_reload(const FlashConfig *socket)
{
    // A different socket configuration is a different binding, even for the same card.
    const bool selected = socket != nullptr;
    if (selected != s_socket_selected ||
        (selected && std::memcmp(socket, &s_socket, sizeof s_socket) != 0)) {
        retire(kCard);
    }
    s_socket_selected = selected;
    s_socket = selected ? *socket : FlashConfig{};
#if OD_STORE_ORDERED_NAV
    s_refresh_pending = s_refresh_all = true;
#endif
}

#if OD_STORE_SLIDESHOW
extern "C" uint8_t od_store_inventory_app_cached_snapshot(const od_store_binding_t *binding,
                                                          od_store_inventory_snapshot_t *out)
{
    *out = s_locations[location_of(binding)].cached;
    return 0u;
}
#endif

#if OD_STORE_ORDERED_NAV
extern "C" uint64_t od_slideshow_app_incarnation(const od_store_binding_t *binding, uint64_t proof)
{
    const size_t location = location_of(binding);
    const Location &at = s_locations[location];
    if (s_hold != Hold::Read || s_held != location || proof == 0u || at.cached.proof != proof ||
        at.access != OD_STORE_RECORD_ADOPTED) {
        return 0u;
    }
    return at.nonce;
}

namespace {
constexpr uint32_t kRefreshRetryMs = 1000u;
// Navigation kept across deep sleep. The bootloader zeroes it on every other reset.
RTC_DATA_ATTR od_slideshow_retained_t s_retained;
uint32_t s_refresh_at;
uint32_t s_insertions;

// Navigation reads cached snapshots only. Take one for each ordered source that has no proof,
// or for every source after a reload; an unchanged medium keeps its proof.
void refresh()
{
    if (s_hold != Hold::None) return;
    const bool all = s_refresh_all;
    s_refresh_pending = s_refresh_all = false;
    od_slideshow_preference_t preference;
    if (od_slideshow_sources_get(&preference) != 0u || preference.mode != OD_SLIDESHOW_MODE_ORDERED) return;
    const od_store_registry_t *registry = od_store_esp_registry();
    for (uint8_t i = 0u; i < preference.count; ++i) {
        const od_store_binding_t *binding = od_store_registry_find(registry, preference.ids[i]);
        if (binding == nullptr || (!all && s_locations[location_of(binding)].cached.proof != 0u)) continue;
        od_store_inventory_snapshot_t snapshot;
        if (od_store_inventory_app_snapshot(binding, &snapshot) == OD_ERR_STORE_BUSY) {
            s_refresh_pending = true;
            s_refresh_all = all;
        }
    }
}

// The persisted cursor: version, mode, then the cursor's fields. Packed so that an unchanged
// cursor compares equal and costs no write.
constexpr uint32_t kCursorBytes = 2u + 8u + 4u + 4u + 3u;
// The stored layout is fixed: a wider shared field must break the build, not the cursor.
static_assert(sizeof(od_slideshow_retained_t::version) == 1u && sizeof(od_slideshow_retained_t::mode) == 1u,
              "cursor header bytes");
static_assert(sizeof(od_slideshow_retained_ref_t::incarnation) == 8u &&
                  sizeof(od_slideshow_retained_ref_t::digest) == 4u &&
                  sizeof(od_slideshow_retained_ref_t::fingerprint) == 4u,
              "cursor field widths");
static_assert(sizeof(od_store_ref_t::store_id) == 1u && sizeof(od_store_ref_t::slot) == 1u &&
                  sizeof(od_slideshow_retained_ref_t::role) == 1u,
              "cursor reference bytes");

void encode_cursor(const od_slideshow_retained_t &record, uint8_t (&out)[kCursorBytes])
{
    const od_slideshow_retained_ref_t &cursor = record.cursor;
    out[0] = record.version;
    out[1] = record.mode;
    std::memcpy(out + 2, &cursor.incarnation, 8u);
    std::memcpy(out + 10, &cursor.digest, 4u);
    std::memcpy(out + 14, &cursor.fingerprint, 4u);
    out[18] = cursor.ref.store_id;
    out[19] = cursor.ref.slot;
    out[20] = cursor.role;
}

void decode_cursor(const uint8_t (&in)[kCursorBytes], od_slideshow_retained_t &record)
{
    od_slideshow_retained_ref_t &cursor = record.cursor;
    record.version = in[0];
    record.mode = in[1];
    std::memcpy(&cursor.incarnation, in + 2, 8u);
    std::memcpy(&cursor.digest, in + 10, 4u);
    std::memcpy(&cursor.fingerprint, in + 14, 4u);
    cursor.ref.store_id = in[18];
    cursor.ref.slot = in[19];
    cursor.role = in[20];
}

// No cursor to keep: erase a stored one a cold boot could restore. A key that is absent,
// unreadable or of another size restores nothing, so it is left alone.
bool drop_cursor()
{
    uint8_t stored[kCursorBytes];
    return od_hal_nvs_store_cursor_read(stored, sizeof stored) != OD_HAL_NVS_OK ||
           od_hal_nvs_store_cursor_erase() == OD_HAL_NVS_OK;
}

// Rail-cut boards keep the ordered cursor only, written when it changed.
bool persist_cursor()
{
    if (s_retained.mode != OD_SLIDESHOW_MODE_ORDERED || s_retained.cursor.incarnation == 0u) {
        return drop_cursor();
    }
    uint8_t bytes[kCursorBytes];
    uint8_t stored[kCursorBytes];
    encode_cursor(s_retained, bytes);
    if (od_hal_nvs_store_cursor_read(stored, sizeof stored) == OD_HAL_NVS_OK &&
        std::memcmp(bytes, stored, sizeof bytes) == 0) {
        return true;
    }
    return od_hal_nvs_store_cursor_write(bytes, sizeof bytes) == OD_HAL_NVS_OK;
}
} // namespace

void od_store_qualified_esp_poll(uint32_t now_ms)
{
    if (s_hold != Hold::None) return;
    // A removal the socket saw retires the card's proof now, so the next step skips the card
    // instead of stopping on it.
    Location &card = s_locations[kCard];
    if (card.cached.proof != 0u && card.changes != od_sd_esp_card_changes()) {
        const uint64_t proof = card.cached.proof;
        retire(kCard);
        od_store_display_invalidate(OD_STORE_ESP_SOCKET_ID, proof);
    }
    const uint32_t insertions = od_sd_esp_card_insertions();
    if (insertions != s_insertions) {
        s_insertions = insertions;
        s_refresh_pending = true;
        s_refresh_at = now_ms - kRefreshRetryMs;
    }
    if (s_refresh_pending && now_ms - s_refresh_at >= kRefreshRetryMs) {
        s_refresh_at = now_ms;
        refresh();
    }
}

void od_store_qualified_esp_wake(bool retained, bool persisted, uint32_t now_ms)
{
    if (retained) {
        (void)od_slideshow_restore_qualified(&s_retained);
    } else if (persisted) {
        uint8_t bytes[kCursorBytes];
        s_retained = {};
        if (od_hal_nvs_store_cursor_read(bytes, sizeof bytes) == OD_HAL_NVS_OK) {
            decode_cursor(bytes, s_retained);
            (void)od_slideshow_restore_qualified(&s_retained);
        }
    }
    // Each record is restored once: a later deep-sleep wake that no save preceded restores nothing.
    s_retained = {};
    s_insertions = od_sd_esp_card_insertions();
    // Every proof is new this boot: only sources the restore did not prove need a snapshot.
    s_refresh_all = false;
    s_refresh_at = now_ms;
    refresh();
}

bool od_store_qualified_esp_sleep(bool persist)
{
    // Refused while busy: every board restarts from the first source.
    if (!od_slideshow_save_qualified(&s_retained)) {
        s_retained = {};
        return !persist || drop_cursor();
    }
    return !persist || persist_cursor();
}
#endif

#if OD_CAP_STORE_DISPLAY
bool od_store_qualified_esp_draw_current()
{
    if (s_hold != Hold::Read) return false;
    // For the card this includes the lease's removal latch, where the socket has one, standing in
    // for detect polls since the handoff.
    return s_held == kCard ? held_current() && od_cardstore_medium_continuous() : held_current();
}
#endif

extern "C" const od_store_registry_t *od_store_inventory_app_registry(void)
{
    return od_store_esp_registry();
}

extern "C" uint8_t od_store_inventory_app_snapshot(const od_store_binding_t *binding,
                                                   od_store_inventory_snapshot_t *out)
{
    const size_t location = location_of(binding);
    // A held store reports the coherent state it was admitted under.
    if (s_hold != Hold::None) {
        if (s_held != location && location == kRaw) return raw_snapshot(binding, *out);
        if (s_locations[location].cached.proof == 0u) return OD_ERR_STORE_BUSY;
        *out = s_locations[location].cached;
        return 0u;
    }
    return location == kRaw ? raw_snapshot(binding, *out) : card_snapshot(binding, *out);
}

extern "C" uint8_t od_store_inventory_app_open(const od_store_binding_t *binding, uint64_t proof)
{
    return hold(binding, proof, Hold::Read, od_sd_mount_intent::ReadOnly);
}

extern "C" bool od_store_inventory_app_slot(uint8_t index, od_store_slot_t *out)
{
    if (s_hold == Hold::None) return false;
    if (s_held == kCard) {
        return s_card_open && (!s_card_lease || od_sd_esp_lease_latch_current()) &&
               od_cardstore_medium_slot(index, out);
    }
    return held_current() && od_imgstore_slot(index, out);
}

extern "C" bool od_store_inventory_app_detail(uint8_t, uint8_t[OD_STORE_INDEX_DETAIL_SIZE])
{
    return false;
}

extern "C" uint8_t od_store_inventory_app_close(void)
{
    if (s_hold != Hold::Read) return 0u;
    return release_hold() ? 0u : OD_ERR_STORE_STALE;
}

#if OD_CAP_STORE_DISPLAY
bool od_store_qualified_esp_stage(uint8_t slot, uint8_t *dst, uint32_t len, uint32_t digest)
{
    if (s_hold != Hold::Read || dst == nullptr || !held_current()) return false;
    if (s_held == kCard) {
        // The card reader checks the payload against its own header digest.
        od_store_slot_t meta;
        return s_card_lease && od_sd_esp_lease_latch_current() && od_cardstore_slot(slot, &meta) &&
               meta.state == OD_SLOT_VALID && meta.digest == digest && od_cardstore_read(slot, 0u, dst, len) &&
               od_cardstore_medium_handoff();
    }
    if (!od_imgstore_read(slot, 0u, dst, len)) return false;
    uint32_t crc = 0u;
    for (uint32_t off = 0u; off < len; off += kSector) {
        const uint32_t step = len - off < kSector ? len - off : kSector;
        crc = od_imgstore_crc32(crc, dst + off, step);
        od_watchdog_app_service();
    }
    return crc == digest && held_current();
}
#endif

#if OD_CAP_STORE_ADOPT
extern "C" uint8_t od_store_adopt_app_open(const od_store_binding_t *binding, uint64_t proof,
                                           od_store_adopt_lease_t *out)
{
    const uint8_t error = hold(binding, proof, Hold::Adopt, od_sd_mount_intent::Modify);
    if (error != 0u) return error;
    s_reserved = next_proof();
    *out = {&s_records, s_locations[s_held].evidence, s_reserved};
    return 0u;
}

extern "C" uint8_t od_store_adopt_app_recheck(const od_store_binding_t *binding, uint64_t proof)
{
    if (s_hold != Hold::Adopt || location_of(binding) != s_held ||
        s_locations[s_held].cached.proof != proof) {
        return OD_ERR_STORE_STALE;
    }
    return held_current() ? 0u : OD_ERR_STORE_STALE;
}

extern "C" void od_store_adopt_app_finish(const od_store_binding_t *binding, uint64_t nonce, bool invalidate)
{
    if (s_hold != Hold::Adopt) return;
    const size_t location = s_held;
    const bool current = release_hold();
    Location &at = s_locations[location];
    if (nonce != 0u && current) {
        at.cached.proof = s_reserved;
        at.nonce = nonce;
        at.access = OD_STORE_RECORD_ADOPTED;
        // Navigation reads the cached snapshot, which must report the adoption as INFO would.
        cache_access(at, binding, at.access);
    } else if (nonce != 0u || invalidate) {
        retire(location);
    }
    s_reserved = 0u;
}
#endif

#if OD_CAP_STORE_WRITE
extern "C" uint8_t od_store_write_app_acquire(const od_store_binding_t *binding, uint64_t proof,
                                              od_store_write_lease_t *out)
{
    const uint8_t error = hold(binding, proof, Hold::Write, od_sd_mount_intent::Upload);
    if (error != 0u) return error;
    s_opened = false;
    s_committed = false;
    *out = {&s_records, s_locations[s_held].evidence, s_locations[s_held].nonce};
    return 0u;
}

extern "C" bool od_store_write_app_current(void)
{
    // A committed card upload closed its file and card with continuity checked at each step.
    return s_hold == Hold::Write && (s_committed || held_current());
}

extern "C" uint8_t od_store_write_app_open(uint8_t slot, uint32_t frame_bytes)
{
    if (s_hold != Hold::Write || s_opened) return OD_ERR_STORE_IO;
    if (!held_current()) return OD_ERR_STORE_STALE;
    if (frame_bytes != od_store_esp_frame_size()) return OD_ERR_STORE_CONFLICT;
    bool opened;
    if (s_held == kCard) {
        opened = od_cardstore_begin(slot, frame_bytes);
    } else {
        uint16_t width, height;
        uint8_t scheme;
        opened = od_store_esp_panel(width, height, scheme) &&
                 od_imgstore_begin(slot, width, height, scheme, 1u, frame_bytes);
    }
    if (!opened) return held_current() ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
    s_slot = slot;
    s_opened = true;
    return 0u;
}

extern "C" bool od_store_write_app_write(od_span_t data)
{
    if (s_hold != Hold::Write || !s_opened || s_committed || !held_current()) return false;
    return s_held == kCard ? od_cardstore_write(data.p, static_cast<uint32_t>(data.n))
                           : od_imgstore_write(data.p, static_cast<uint32_t>(data.n));
}

extern "C" bool od_store_write_app_commit(void)
{
    if (s_hold != Hold::Write || !s_opened || s_committed || !held_current()) return false;
    uint32_t digest = 0u;
    if (s_held == kCard) {
        s_committed = od_cardstore_medium_publish(&digest);
        return s_committed;
    }
    // The program can wait inside the flash driver: a medium lost by its end revokes the
    // publication before the reply.
    const bool programmed = od_imgstore_finish(&digest);
    od_store_slot_t slot;
    s_committed = programmed && held_current() && od_imgstore_slot(s_slot, &slot) &&
                  slot.state == OD_SLOT_VALID && slot.digest == digest;
    if (!s_committed && held_current() && !slot_is(s_slot, OD_SLOT_FREE)) {
        (void)(od_imgstore_erase(s_slot) && slot_is(s_slot, OD_SLOT_FREE));
    }
    return s_committed;
}

extern "C" void od_store_write_app_release(bool cleanup, bool invalidate)
{
    if (s_hold != Hold::Write) return;
    if (s_opened && !s_committed) {
        if (s_held == kRaw) {
            od_imgstore_abort();
        } else if (cleanup) {
            od_cardstore_abort();
        } else {
            od_cardstore_medium_discard();
        }
    }
    const size_t location = s_held;
    if (s_committed && location == kCard) {
        // Publication closed the card; its proof stands.
        (void)od_cardstore_medium_close();
        s_card_open = false;
        s_hold = Hold::None;
    } else {
        (void)release_hold();
    }
    if (invalidate) retire(location);
    s_opened = false;
    s_committed = false;
}
#endif

#if OD_CAP_STORE_ERASE
extern "C" uint8_t od_store_erase_app_open(const od_store_binding_t *binding, uint64_t proof,
                                           od_store_erase_lease_t *out)
{
    const uint8_t error = hold(binding, proof, Hold::Erase, od_sd_mount_intent::Modify);
    if (error != 0u) return error;
    *out = {&s_records, s_locations[s_held].evidence, s_locations[s_held].nonce};
    return 0u;
}

extern "C" uint8_t od_store_erase_app_check(const od_store_binding_t *, uint8_t slot)
{
    if (s_hold != Hold::Erase) return OD_ERR_STORE_IO;
    if (!held_current()) return OD_ERR_STORE_STALE;
    // ERASE_ALL removes managed slot files and raw headers only, so it has nothing to protect.
    if (slot == OD_STORE_ERASE_EVERY) return 0u;
    if (s_held == kRaw) {
        od_store_slot_t meta;
        return od_imgstore_slot(slot, &meta) ? 0u : OD_ERR_STORE_IO;
    }
    switch (od_cardstore_medium_check(slot)) {
    case 0u:
        return 0u;
    case 1u:
        return OD_ERR_STORE_CONFLICT;
    default:
        return held_current() ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
    }
}

extern "C" uint8_t od_store_erase_app_slot(const od_store_binding_t *, uint8_t slot)
{
    if (s_hold != Hold::Erase) return OD_ERR_STORE_IO;
    if (!held_current()) return OD_ERR_STORE_STALE;
    const bool erased = s_held == kCard ? od_cardstore_medium_erase(slot)
                                        : od_imgstore_erase(slot) && slot_is(slot, OD_SLOT_FREE);
    if (erased) return 0u;
    return held_current() ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
}

extern "C" uint8_t od_store_erase_app_all(const od_store_binding_t *)
{
    if (s_hold != Hold::Erase) return OD_ERR_STORE_IO;
    if (!held_current()) return OD_ERR_STORE_STALE;
    bool erased;
    if (s_held == kCard) {
        erased = od_cardstore_medium_erase_all();
    } else {
        erased = od_imgstore_erase_all();
        const uint8_t count = od_imgstore_status()->slot_count;
        for (uint8_t i = 0; erased && i < count; ++i) erased = slot_is(i, OD_SLOT_FREE);
    }
    if (erased) return 0u;
    return held_current() ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
}

extern "C" uint8_t od_store_erase_app_finish(const od_store_binding_t *)
{
    if (s_hold != Hold::Erase) return 0u;
    return release_hold() ? 0u : OD_ERR_STORE_STALE;
}
#endif

#if OD_STORE_FACTORY_RESET
namespace {
void unpin()
{
    if (s_pinned == kCard && s_card_open) {
        (void)od_cardstore_medium_close();
        s_card_open = false;
    }
    s_pinned = SIZE_MAX;
}

// Reset runs before the registry is loaded, so it names the fixed board locations. Its evidence
// carries no layout: the partition is not mounted yet then.
bool raw_reset_evidence(od_store_evidence_t &out)
{
    if (!raw_evidence(OD_STORE_ESP_PARTITION_ID, out)) return false;
    out.layout = 0u;
    out.compatible = true;
    return true;
}

// Opens the card on success; the caller closes it.
od_cardstore_open card_reset_evidence(od_sd_mount_intent intent, od_store_evidence_t &out)
{
    out = {};
    out.id = OD_STORE_ESP_SOCKET_ID;
    out.backend = OD_STORE_BACKEND_SD;
    od_cardstore_medium medium = {};
    const od_cardstore_open opened = od_cardstore_medium_open(intent, medium);
    if (opened != od_cardstore_open::Ok) return opened;
    card_evidence(OD_STORE_ESP_SOCKET_ID, medium, out);
    out.layout = 0u;
    out.compatible = true;
    return opened;
}

bool verify_blank(const esp_partition_t *partition)
{
    static uint8_t buf[256];
    for (uint32_t off = 0u; off < partition->size; off += sizeof buf) {
        if (esp_partition_read(partition, off, buf, sizeof buf) != ESP_OK) return false;
        for (uint8_t b : buf) {
            if (b != 0xffu) return false;
        }
        if ((off & (kEraseChunk - 1u)) == 0u) od_watchdog_app_service();
    }
    return true;
}

uint8_t scrub_partition(const od_store_evidence_t &pinned)
{
    const esp_partition_t *partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs");
    od_store_evidence_t current;
    if (partition == nullptr || !raw_reset_evidence(current) || !same_evidence(current, pinned)) {
        return OD_STORE_RESET_UNPROVEN;
    }
#if OD_CAP_SLIDESHOW
    od_slideshow_reset();
#endif
    od_imgstore_unmount();
    for (uint32_t off = 0u; off < partition->size; off += kEraseChunk) {
        const uint32_t len = partition->size - off < kEraseChunk ? partition->size - off : kEraseChunk;
        if (esp_partition_erase_range(partition, off, len) != ESP_OK) return OD_STORE_RESET_IO;
        od_watchdog_app_service();
    }
    if (!verify_blank(partition)) return OD_STORE_RESET_IO;
    return OD_STORE_RESET_VERIFIED;
}
} // namespace

extern "C" bool od_store_reset_app_acquire(void)
{
    if (s_hold != Hold::None) return false;
    s_hold = Hold::Reset;
    s_pinned = SIZE_MAX;
    return true;
}

extern "C" void od_store_reset_app_release(void)
{
    if (s_hold != Hold::Reset) return;
    unpin();
    s_hold = Hold::None;
}

extern "C" uint8_t od_store_reset_app_inventory(od_store_evidence_t out[OD_STORE_RECORD_ACTIVE_MAX],
                                                size_t *count)
{
    *count = 0u;
    if (s_hold != Hold::Reset) return OD_ERR_STORE_BUSY;
    // The partition is the device's own: whatever it holds is provisioned image storage.
    if (partition_present()) {
        if (!raw_reset_evidence(out[*count])) return OD_ERR_STORE_RECOVERY;
        ++*count;
    }
    // An absent card keeps its files. A present one holding slot files is the implicit legacy
    // store unless the socket's records name another card: slot names alone do not make a
    // foreign card provisioned, so it is left alone and the recorded card is reported instead.
    od_store_evidence_t card;
    switch (card_reset_evidence(od_sd_mount_intent::ReadOnly, card)) {
    case od_cardstore_open::Ok: {
        const int images = od_cardstore_medium_holds_images();
        if (!od_cardstore_medium_close() || images < 0) return OD_ERR_STORE_RECOVERY;
        if (od_store_records_load(&s_records) != OD_STORE_RECORD_OK) return OD_ERR_STORE_RECOVERY;
        if (images > 0 && !od_store_records_implicit_replacement(&s_records, &card)) {
            out[(*count)++] = card;
        }
        break;
    }
    case od_cardstore_open::Absent:
        break;
    default:
        return OD_ERR_STORE_RECOVERY;
    }
    return 0u;
}

extern "C" uint8_t od_store_reset_app_probe(size_t candidate, od_store_evidence_t *current)
{
    if (s_hold != Hold::Reset) return OD_STORE_RESET_SCAN_END;
    unpin();
    if (candidate == kRaw) {
        *current = {};
        current->id = OD_STORE_ESP_PARTITION_ID;
        current->backend = OD_STORE_BACKEND_RAW;
        if (!partition_present()) return OD_STORE_RESET_ABSENT;
        if (!raw_reset_evidence(*current)) return OD_STORE_RESET_UNPROVEN;
        s_pinned = kRaw;
        return OD_STORE_RESET_PENDING;
    }
    if (candidate == kCard) {
        switch (card_reset_evidence(od_sd_mount_intent::Modify, *current)) {
        case od_cardstore_open::Ok:
            s_pinned = kCard;
            s_card_open = true;
            return OD_STORE_RESET_PENDING;
        case od_cardstore_open::Absent:
            return OD_STORE_RESET_ABSENT;
        default:
            return OD_STORE_RESET_UNPROVEN;
        }
    }
    return OD_STORE_RESET_SCAN_END;
}

extern "C" uint8_t od_store_reset_app_scrub(const od_store_evidence_t *current)
{
    if (s_hold != Hold::Reset || current == nullptr) return OD_STORE_RESET_UNPROVEN;
    if (s_pinned == kRaw) return scrub_partition(*current);
    if (s_pinned != kCard || !s_card_open) return OD_STORE_RESET_UNPROVEN;
    // Without a continuity guard nothing on the card may be deleted.
    if (!od_sd_esp_guarded() || !od_cardstore_medium_current()) return OD_STORE_RESET_UNPROVEN;
    if (od_cardstore_medium_scrub() && od_cardstore_medium_current()) return OD_STORE_RESET_VERIFIED;
    return od_cardstore_medium_current() ? OD_STORE_RESET_IO : OD_STORE_RESET_UNPROVEN;
}
#endif

#endif
