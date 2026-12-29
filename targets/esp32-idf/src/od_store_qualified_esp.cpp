#include "od_log.h"
#include "od_store_qualified_esp.h"

#if OD_STORE_LEGACY_OWNER

#include <cstring>

#include "od_partition_esp.h"
#if OD_CAP_STORE_INITIALIZE
#include "ble_transport.h"
#include "link_owner.h"
#include "wifi_service.h"
#endif

#include "od_cardstore.h"
#include "od_flash_nor_esp.h"
#include "od_hal_nvs.h"
#include "od_imgstore.h"
#include "od_sd_esp.h"
#include "od_slideshow.h"
#include "od_store_inventory_app.h"
#include "od_store_mark.h"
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

#if OD_STORE_RUNTIME_SETTINGS
bool od_store_inventory_app_has_settings()
{
    return od_partition_esp_settings_state() == OD_ESP_SETTINGS_READY;
}
#endif

#if OD_CAP_STORE_INVENTORY && !OD_CAP_STORE_ADOPT
#error "ESP32 qualified stores need adoption"
#endif

namespace {
#if OD_CAP_STORE_INVENTORY
constexpr size_t kRaw = 0u;
constexpr size_t kCard = 1u;
constexpr size_t kLocations = 2u;
constexpr uint32_t kSector = 4096u;
constexpr uint32_t kEraseChunk = 64u * 1024u;

enum class Hold : uint8_t { None, Read, Adopt, Initialize, Write, Erase, Reset };
#endif

// What a store is read as: the medium a mark names, its bounds and the layout this config reads.
// identity is the flash part's unique ID and JEDEC ID, or the card's CID.
struct Evidence {
    uint64_t capacity;
    uint32_t start;
    uint32_t length;
    uint32_t layout;
    uint32_t serial;
    uint8_t identity[OD_STORE_MARK_ID_SIZE];
    bool compatible;
};

#if OD_CAP_STORE_INVENTORY
// What a proof was published for. Any difference publishes a new proof. nonce is the adopted
// incarnation read with the evidence (zero: unadopted). legacy_mark is the mark evidence from a mount
// or snapshot, for the legacy commands and refresh(); it outlives a retired proof.
struct Location {
    od_store_inventory_snapshot_t cached;
    Evidence evidence;
    uint64_t nonce;
    uint32_t changes;
    od_legacy_mark_t legacy_mark;
};

Location s_locations[kLocations];
#if OD_CAP_STORE_INITIALIZE
uint64_t s_sector_digest;
#endif
uint64_t s_last_proof;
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


bool same_evidence(const Evidence &a, const Evidence &b)
{
    return a.capacity == b.capacity && a.start == b.start && a.length == b.length &&
           a.layout == b.layout && a.serial == b.serial && a.compatible == b.compatible &&
           std::memcmp(a.identity, b.identity, sizeof a.identity) == 0;
}

// The proof stops being issued; a later snapshot publishes a fresh one.
void retire(size_t location)
{
    s_locations[location].cached.proof = 0u;
    s_locations[location].evidence = {};
}
#else
od_legacy_mark_t s_raw_mark;
#endif

const esp_partition_t *partition()
{
    return od_partition_esp_raw();
}

#if OD_CAP_STORE_INVENTORY
bool partition_present()
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs") != nullptr;
}
#endif

// The medium a mark names for the partition: the flash part's unique ID, where it has one, then
// its three JEDEC ID bytes. Internal flash cannot be swapped; the device identity names the chip.
bool raw_evidence(Evidence &out)
{
    od_flash_nor_esp_media media;
    out = {};
#if OD_CAP_STORE_INITIALIZE
    if (!od_flash_nor_esp_probe(&media, od_imgstore_status()->mounted)) return false;
#else
    if (!od_flash_nor_esp_probe(&media)) return false;
#endif
    if (media.has_flash_uid) {
        for (unsigned i = 0; i < 8u; ++i) out.identity[i] = static_cast<uint8_t>(media.flash_uid >> (8u * i));
    }
    out.identity[8] = static_cast<uint8_t>(media.jedec_id >> 16);
    out.identity[9] = static_cast<uint8_t>(media.jedec_id >> 8);
    out.identity[10] = static_cast<uint8_t>(media.jedec_id);
    out.capacity = media.capacity;
    out.start = media.start;
    out.length = media.length;
#if OD_CAP_STORE_INVENTORY
    out.compatible = od_store_esp_partition_layout(out.layout);
#else
    out.compatible = od_imgstore_status()->mounted;
#endif
    return true;
}

void card_evidence(const od_cardstore_medium &medium, Evidence &out)
{
    out = {};
    std::memcpy(out.identity, medium.id, sizeof out.identity);
    out.capacity = medium.capacity;
    out.serial = medium.serial;
    out.layout = medium.layout;
    out.compatible = medium.compatible;
}

enum class RawMarkRead { LayoutUnreadable, LogUnreadable, Complete };

// Read the partition's marks against its current layout.
RawMarkRead raw_marks(const Evidence &evidence, od_store_mark_log_t &log, uint32_t &bind)
{
    static uint8_t page[OD_STORE_MARK_PAGE_SIZE];
    const esp_partition_t *part = partition();
    od_store_mark_log_init(&log);
    if (part == nullptr || esp_partition_read(part, 0u, page, OD_STORE_MARK_PREFIX_SIZE) != ESP_OK) {
        return RawMarkRead::LayoutUnreadable;
    }
    bind = od_store_mark_bind_raw(page, evidence.start, evidence.length);
    for (uint8_t i = OD_STORE_MARK_PAGE_FIRST; i <= OD_STORE_MARK_PAGE_LAST; ++i) {
        if (esp_partition_read(part, static_cast<uint32_t>(i) * OD_STORE_MARK_PAGE_SIZE, page,
                               sizeof page) != ESP_OK ||
            !od_store_mark_log_page(&log, i, page)) {
            return RawMarkRead::LogUnreadable;
        }
    }
    return RawMarkRead::Complete;
}

od_legacy_mark_t raw_live(const Evidence &evidence, od_store_mark_live_t &out)
{
    od_store_mark_log_t log;
    uint8_t device[OD_STORE_MARK_ID_SIZE];
    uint32_t bind = 0u;
    out = {};
    switch (raw_marks(evidence, log, bind)) {
    case RawMarkRead::LayoutUnreadable:
        return OD_LEGACY_MARK_UNPROVEN;
    case RawMarkRead::LogUnreadable:
        return OD_LEGACY_MARK_UNREADABLE;
    case RawMarkRead::Complete:
        od_store_mark_device(device);
        od_store_mark_log_live(&log, device, evidence.identity, bind, &out);
        return out.nonce != 0u ? OD_LEGACY_MARK_ADOPTED : OD_LEGACY_MARK_UNADOPTED;
    }
    return OD_LEGACY_MARK_UNPROVEN;
}

// The adopted incarnation a card's mark file names for this card, or zero.
uint64_t card_nonce(const Evidence &evidence, const uint8_t *file)
{
    od_store_mark_t mark;
    uint8_t device[OD_STORE_MARK_ID_SIZE];
    if (file == nullptr || !od_store_mark_file(file, OD_STORE_MARK_SIZE, &mark)) return 0u;
    od_store_mark_device(device);
    return od_store_mark_adopted(&mark, device, evidence.identity,
                                 od_store_mark_bind_sd(evidence.capacity, evidence.serial));
}

#if OD_CAP_STORE_INVENTORY
// The state and flags STORE INFO reports for the cached incarnation.
void cache_access(Location &at, const od_store_binding_t *binding)
{
    uint16_t flags = OD_STORE_FLAG_SLOT_LIST;
    uint8_t state = OD_STORE_STATE_READ_ONLY;
    if (at.nonce != 0u) {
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

bool matches(const Location &at, const Evidence &evidence, uint32_t changes, uint64_t nonce)
{
    return at.cached.proof != 0u && same_evidence(at.evidence, evidence) &&
           at.changes == changes && at.nonce == nonce;
}

void publish(size_t location, const od_store_binding_t *binding, const Evidence &evidence,
             uint32_t changes, uint64_t nonce, uint32_t frame_bytes, uint8_t slot_count,
             uint32_t stride, od_store_inventory_snapshot_t &out)
{
    Location &at = s_locations[location];
    if (!matches(at, evidence, changes, nonce)) {
        at.cached.proof = next_proof();
        at.evidence = evidence;
        at.changes = changes;
        at.nonce = nonce;
    }
    const bool card = location == kCard;
    cache_access(at, binding);
    at.cached.location = card ? OD_STORE_LOCATION_REMOVABLE : OD_STORE_LOCATION_INTERNAL;
    at.cached.frame_bytes = frame_bytes;
    at.cached.slot_count = slot_count;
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

#if OD_CAP_STORE_INITIALIZE
struct RawLayout {
    uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
    od_imgstore_info_t geometry;
    uint32_t identity;
};

bool intended(const Evidence &evidence, RawLayout &layout)
{
    const auto *part = partition();
    return !evidence.compatible && !od_imgstore_status()->mounted &&
           part != nullptr && !part->encrypted && part->address == evidence.start &&
           part->size == evidence.length && evidence.start % kSector == 0u &&
           evidence.length % kSector == 0u && evidence.start <= evidence.capacity &&
           evidence.length <= evidence.capacity - evidence.start &&
           od_store_esp_partition_identity(layout.identity) &&
           od_imgstore_encode_prefix(evidence.length, layout.identity, od_store_esp_frame_size(),
                                     layout.prefix, &layout.geometry);
}

// Two independent reads of the whole format sector, including any earlier ownership marks.
// Only the format sector determines BLANK, even if earlier payload bytes survive.
uint8_t inspect_raw(const Evidence &evidence, const RawLayout &layout, uint64_t &result, uint8_t &state)
{
    const auto *part = partition();
    if (part == nullptr || part->address != evidence.start || part->size != evidence.length) return OD_ERR_STORE_STALE;
    uint8_t page[OD_STORE_MARK_PAGE_SIZE];
    uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
    bool erased = true;
    bool padding = true;
    for (unsigned pass = 0; pass < 2; ++pass) {
        // FNV-1a avoids the constant CRC residue of valid marks with an appended CRC32.
        uint64_t digest = UINT64_C(14695981039346656037);
        for (uint32_t off = 0; off < kSector; off += sizeof page) {
            if (esp_partition_read(part, off, page, sizeof page) != ESP_OK) return OD_ERR_STORE_IO;
            if (off == 0u) {
                std::memcpy(prefix, page, sizeof prefix);
                padding = od_store_esp_partition_padding(page);
            }
            for (uint8_t byte : page) digest = (digest ^ byte) * UINT64_C(1099511628211);
            for (uint8_t byte : page) erased = erased && byte == 0xffu;
        }
        if (pass != 0u && digest != result) return OD_ERR_STORE_STALE;
        result = digest;
    }
    od_imgstore_info_t geometry;
    switch (od_imgstore_decode_prefix(od_span_make(prefix, sizeof prefix), evidence.length,
                                      layout.identity, od_store_esp_frame_size(), &geometry)) {
    case OD_IMGSTORE_INSPECT_ERASED_PREFIX:
        state = erased ? OD_STORE_STATE_BLANK : OD_STORE_STATE_FOREIGN;
        break;
    case OD_IMGSTORE_INSPECT_FOREIGN:
        state = OD_STORE_STATE_FOREIGN;
        break;
    case OD_IMGSTORE_INSPECT_COMPATIBLE:
        if (padding) return OD_ERR_STORE_STALE;
        [[fallthrough]];
    case OD_IMGSTORE_INSPECT_CORRUPT:
    case OD_IMGSTORE_INSPECT_UNSUPPORTED_VERSION:
    case OD_IMGSTORE_INSPECT_MISMATCH:
        state = OD_STORE_STATE_INCOMPATIBLE;
        break;
    default:
        return OD_ERR_STORE_STALE;
    }
    return 0u;
}

uint8_t raw_offer(const od_store_binding_t *binding, const Evidence &evidence,
                  od_store_inventory_snapshot_t &out)
{
    Location &at = s_locations[kRaw];
    RawLayout layout;
    uint64_t digest = 0u;
    uint8_t state = OD_STORE_STATE_UNKNOWN;
    const uint8_t error = intended(evidence, layout) ? inspect_raw(evidence, layout, digest, state)
                                                     : OD_ERR_STORE_STALE;
    if (error != 0u) {
        if (error == OD_ERR_STORE_IO && at.cached.proof != 0u && same_evidence(evidence, at.evidence)) {
            return error;
        }
        unproven(kRaw, binding, OD_STORE_STATE_UNKNOWN, out);
        return 0u;
    }
    if (at.cached.proof == 0u || !same_evidence(evidence, at.evidence) ||
        at.cached.state != state || s_sector_digest != digest) {
        unproven(kRaw, binding, state, out);
        at.evidence = evidence;
        at.nonce = 0u;
        s_sector_digest = digest;
        at.cached.proof = next_proof();
        at.cached.flags |= OD_STORE_FLAG_INITIALIZE;
        at.cached.region_bytes = evidence.length;
        at.cached.erase_bytes = kSector;
    }
    out = at.cached;
    return 0u;
}
#endif

uint8_t raw_snapshot(const od_store_binding_t *binding, od_store_inventory_snapshot_t &out)
{
    Evidence evidence;
    if (!partition_present()) {
        s_locations[kRaw].legacy_mark = OD_LEGACY_MARK_UNPROVEN;
        unproven(kRaw, binding, OD_STORE_STATE_ABSENT, out);
        return 0u;
    }
    if (!raw_evidence(evidence)) {
        s_locations[kRaw].legacy_mark = OD_LEGACY_MARK_UNPROVEN;
        unproven(kRaw, binding, OD_STORE_STATE_UNKNOWN, out);
        return 0u;
    }
#if OD_CAP_STORE_INITIALIZE
    // A transient page read can leave a valid layout unmounted. Retry without formatting.
    if (!evidence.compatible && !od_imgstore_status()->mounted && !od_imgstore_storing() &&
        !od_xfer_active() && s_hold == Hold::None &&
        od_store_esp_partition_remount()) {
        evidence.compatible = od_store_esp_partition_layout(evidence.layout);
    }
#endif
    if (!evidence.compatible) {
        s_locations[kRaw].legacy_mark = OD_LEGACY_MARK_UNPROVEN;
#if OD_CAP_STORE_INITIALIZE
        return raw_offer(binding, evidence, out);
#else
        const uint8_t state = od_store_esp_partition_state();
        unproven(kRaw, binding, state == OD_STORE_STATE_AVAILABLE ? OD_STORE_STATE_UNKNOWN : state, out);
        return 0u;
#endif
    }
    od_store_mark_live_t live;
    s_locations[kRaw].legacy_mark = raw_live(evidence, live);
    const od_imgstore_info_t *info = od_imgstore_status();
    publish(kRaw, binding, evidence, 0u, live.nonce, od_store_esp_frame_size(), info->slot_count,
            info->slot_stride, out);
    return 0u;
}

// A draw can retain the mount only if publication will preserve its proof.
uint8_t card_snapshot(const od_store_binding_t *binding, od_store_inventory_snapshot_t &out,
                      uint64_t draw_proof = 0u)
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
    if (draw_proof != 0u) s_card_lease = od_sd_esp_lease_latch_arm();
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
    Evidence evidence;
    card_evidence(medium, evidence);
    uint8_t file[OD_STORE_MARK_SIZE];
    // An unreadable mark file reads unadopted.
    const int found = od_cardstore_medium_mark(file);
    const uint64_t nonce = card_nonce(evidence, found == 1 ? file : nullptr);
    s_locations[kCard].legacy_mark = found < 0 ? OD_LEGACY_MARK_UNREADABLE
                                   : nonce != 0u ? OD_LEGACY_MARK_ADOPTED : OD_LEGACY_MARK_UNADOPTED;
    const Location &at = s_locations[kCard];
    const bool keep = draw_proof != 0u && draw_proof == at.cached.proof && nonce != 0u &&
                      evidence.compatible && matches(at, evidence, medium.changes, nonce) &&
                      od_cardstore_medium_current();
    if ((!keep && !od_cardstore_medium_close(found < 0)) || !evidence.compatible) {
        unproven(kCard, binding, OD_STORE_STATE_UNKNOWN, out);
        return 0u;
    }
    if (keep) {
        s_hold = Hold::Read;
        s_held = kCard;
        s_card_open = true;
    }
    publish(kCard, binding, evidence, medium.changes, nonce, medium.frame_bytes, medium.slot_count,
            0u, out);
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
    Evidence evidence;
    if (location == kRaw) {
        if (!at.evidence.compatible) return OD_ERR_STORE_STALE;
        // An erase excludes transfers and display work on any medium.
        if (kind == Hold::Erase && od_sd_esp_panel_owns_bus()) return OD_ERR_STORE_BUSY;
        if (!raw_evidence(evidence) || !same_evidence(evidence, at.evidence)) {
            at.legacy_mark = OD_LEGACY_MARK_UNPROVEN;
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
        card_evidence(medium, evidence);
        if (!same_evidence(evidence, at.evidence) || medium.changes != at.changes) {
            (void)od_cardstore_medium_close();
            release_lease();
            retire(location);
#if OD_STORE_ORDERED_NAV
            s_refresh_pending = true;   // the detect pin is sampled too rarely to see a quick swap
#endif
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
        current = (!s_card_open || od_cardstore_medium_close(s_hold == Hold::Read)) && latched;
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
#endif
} // namespace

void od_store_qualified_esp_partition_mounted()
{
    Evidence evidence;
    od_store_mark_live_t live;
#if OD_CAP_STORE_INVENTORY
    auto &mark = s_locations[kRaw].legacy_mark;
#else
    auto &mark = s_raw_mark;
#endif
    mark = raw_evidence(evidence) && evidence.compatible ? raw_live(evidence, live)
                                                         : OD_LEGACY_MARK_UNPROVEN;
}

od_legacy_mark_t od_store_qualified_esp_card_mounted(const od_cardstore_medium &medium,
                                                    const uint8_t *mark)
{
    Evidence evidence;
    card_evidence(medium, evidence);
    return card_nonce(evidence, mark) != 0u ? OD_LEGACY_MARK_ADOPTED : OD_LEGACY_MARK_UNADOPTED;
}

extern "C" od_legacy_mark_t od_store_adopt_app_legacy_mark(bool erase)
{
#if OD_CAP_STORE_INVENTORY
    const od_store_binding_t *binding = od_store_registry_legacy(od_store_esp_registry());
    if (binding == nullptr) return OD_LEGACY_MARK_UNPROVEN;
    if (binding->kind == OD_STORE_KIND_SD) return od_cardstore_legacy_mark(erase);
    return s_locations[kRaw].legacy_mark;
#else
    return od_store_esp_card_selected() ? od_cardstore_legacy_mark(erase)
         : od_imgstore_status()->mounted ? s_raw_mark : OD_LEGACY_MARK_UNPROVEN;
#endif
}

#if OD_CAP_STORE_INVENTORY
bool od_store_qualified_esp_busy()
{
    return s_hold != Hold::None;
}

void od_store_qualified_esp_reload(const FlashConfig *socket)
{
#if OD_CAP_STORE_INITIALIZE
    // An offer belongs to the configuration that inspected the unmounted partition.
    if (s_locations[kRaw].cached.flags & OD_STORE_FLAG_INITIALIZE) retire(kRaw);
#endif
    // A different socket configuration is a different binding, even for the same card.
    const bool selected = socket != nullptr;
    if (selected != s_socket_selected ||
        (selected && std::memcmp(socket, &s_socket, sizeof s_socket) != 0)) {
#if OD_STORE_ORDERED_NAV
        od_store_display_invalidate(OD_STORE_ESP_SOCKET_ID, s_locations[kCard].cached.proof);
#endif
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
#if OD_STORE_SHUFFLE_LIST
extern "C" bool od_slideshow_app_list(od_mut_span_t mask)
{
    return s_hold == Hold::Read && s_held == kCard && held_current() &&
           od_cardstore_medium_list(mask) && held_current();
}
#endif

extern "C" uint64_t od_slideshow_app_incarnation(const od_store_binding_t *binding, uint64_t proof)
{
    const size_t location = location_of(binding);
    const Location &at = s_locations[location];
    if (s_hold != Hold::Read || s_held != location || proof == 0u || at.cached.proof != proof ||
        at.nonce == 0u) {
        return 0u;
    }
    return at.nonce;
}

namespace {
constexpr uint32_t kRefreshRetryMs = 1000u;
constexpr uint32_t kFailedRetryMs = 60000u;
// Navigation kept across deep sleep. The bootloader zeroes it on every other reset.
RTC_DATA_ATTR od_slideshow_retained_t s_retained;
uint32_t s_refresh_at;
uint32_t s_insertions;

// The store and its mark could be read when it was last asked.
bool answered(const Location &at)
{
    return at.cached.proof != 0u && at.legacy_mark != OD_LEGACY_MARK_UNREADABLE;
}

// Navigation reads cached snapshots only. Take one for each ordered source that did not answer,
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
        if (binding == nullptr || (!all && answered(s_locations[location_of(binding)]))) continue;
        od_store_inventory_snapshot_t snapshot;
        // A card with a proof answers from the cache while the panel is in use, unread.
        if (od_store_inventory_app_snapshot(binding, &snapshot) == OD_ERR_STORE_BUSY ||
            (binding->kind == OD_STORE_KIND_SD && od_sd_esp_panel_held())) {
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
    // One failed access takes a card out of navigation that is still in the socket, and no event
    // follows it. Ask the card again, once a minute while it keeps failing.
    if (!answered(card) && card.cached.state != OD_STORE_STATE_ABSENT &&
        now_ms - s_refresh_at >= kFailedRetryMs) {
        s_refresh_pending = true;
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

#if OD_STORE_JOIN_DRAW
extern "C" uint8_t od_store_display_app_open(const od_store_binding_t *binding, uint64_t proof,
                                              od_store_inventory_snapshot_t *out)
{
    if (s_hold != Hold::None) return OD_ERR_STORE_BUSY;
    const uint8_t error = card_snapshot(binding, *out, proof);
    if (s_hold == Hold::None) {
        release_lease();
        if (error != 0u) return error;
        return out->proof == proof ? OD_ERR_STORE_BUSY : OD_ERR_STORE_STALE;
    }
    OD_SLIDE(stage(SLIDE_OPEN));
    if (!held_current() || od_sd_esp_card_changes() != s_locations[kCard].changes) {
        release_hold();
        retire(kCard);
#if OD_STORE_ORDERED_NAV
        s_refresh_pending = true;
#endif
        return OD_ERR_STORE_STALE;
    }
    return 0u;
}
#endif

extern "C" uint8_t od_store_inventory_app_open(const od_store_binding_t *binding, uint64_t proof)
{
    OD_SLIDE(stage(SLIDE_OPEN));
    return hold(binding, proof, Hold::Read, od_sd_mount_intent::ReadOnly);
}

static bool held_slot(uint8_t index, od_store_slot_t *out, bool direct)
{
    if (s_hold == Hold::None) return false;
    if (s_held == kCard) {
        return s_card_open && (!s_card_lease || od_sd_esp_lease_latch_current()) &&
               od_cardstore_medium_slot(index, out, direct);
    }
    return held_current() && od_imgstore_slot(index, out);
}

extern "C" bool od_store_inventory_app_slot(uint8_t index, od_store_slot_t *out)
{
    return held_slot(index, out, false);
}

#if OD_STORE_JOIN_DRAW
extern "C" bool od_store_display_app_slot(uint8_t index, od_store_slot_t *out)
{
    return held_slot(index, out, true);
}
#endif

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
bool od_store_qualified_esp_recheck(uint8_t slot, od_store_slot_t &loaded)
{
    return s_hold == Hold::Read && s_held == kCard && s_card_lease && held_current() &&
           (od_sd_esp_lease_latched() || held_slot(slot, &loaded, true));
}

bool od_store_qualified_esp_stage(uint8_t slot, uint8_t *buf, uint32_t size, uint32_t digest,
                                  od_store_slot_t *loaded)
{
    od_store_slot_t meta;
    if (s_hold != Hold::Read || buf == nullptr || size == 0u || !held_current()) return false;
    if (s_held == kCard) {
        // The card reader checks the payload against its own header digest.
        if (!s_card_lease || !od_sd_esp_lease_latch_current() ||
            !od_cardstore_read(slot, 0u, buf, size, &meta) || meta.digest != digest ||
            !held_current() || od_sd_esp_card_changes() != s_locations[kCard].changes ||
            !od_cardstore_medium_handoff()) return false;
        if (loaded != nullptr) *loaded = meta;
        return true;
    }
    if (!od_imgstore_slot(slot, &meta)) return false;
    uint32_t crc = 0u;
    for (uint32_t off = 0u; off < meta.payload_len; off += size) {
        const uint32_t step = meta.payload_len - off < size ? meta.payload_len - off : size;
        if (!od_imgstore_read(slot, off, buf, step)) return false;
        crc = od_imgstore_crc32(crc, buf, step);
        od_watchdog_app_service();
    }
    return crc == digest && held_current();
}
#endif

extern "C" uint8_t od_store_adopt_app_open(const od_store_binding_t *binding, uint64_t proof,
                                           od_store_adopt_lease_t *out)
{
    const uint8_t error = hold(binding, proof, Hold::Adopt, od_sd_mount_intent::Modify);
    if (error != 0u) return error;
    const Evidence &evidence = s_locations[s_held].evidence;
    *out = {};
    if (s_held == kRaw) {
        const od_legacy_mark_t mark = raw_live(evidence, out->live);
        if (mark == OD_LEGACY_MARK_UNPROVEN || mark == OD_LEGACY_MARK_UNREADABLE) {
            return release_hold() ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
        }
    } else {
        uint8_t file[OD_STORE_MARK_SIZE];
        const int found = od_cardstore_medium_mark(file);
        if (found < 0) {
            const bool current = release_hold();
            return current ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
        }
        std::memcpy(out->live.medium, evidence.identity, sizeof out->live.medium);
        out->live.bind = od_store_mark_bind_sd(evidence.capacity, evidence.serial);
        out->live.nonce = card_nonce(evidence, found == 1 ? file : nullptr);
        out->live.room = true;
    }
    s_reserved = next_proof();
    out->next_proof = s_reserved;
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

namespace {
// Program the next mark page of the partition and read it back whole.
uint8_t raw_mark(const uint8_t (&mark)[OD_STORE_MARK_SIZE])
{
    static uint8_t back[OD_STORE_MARK_PAGE_SIZE];
    od_store_mark_log_t log;
    uint32_t bind;
    const esp_partition_t *part = partition();
    if (part == nullptr || raw_marks(s_locations[kRaw].evidence, log, bind) != RawMarkRead::Complete) {
        return held_current() ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
    }
    const uint8_t page = od_store_mark_log_next(&log);
    if (page == 0u) return OD_ERR_STORE_CAPACITY;
    const uint32_t offset = static_cast<uint32_t>(page) * OD_STORE_MARK_PAGE_SIZE;
    if (esp_partition_write(part, offset, mark, sizeof mark) != ESP_OK ||
        esp_partition_read(part, offset, back, sizeof back) != ESP_OK ||
        !od_store_mark_page_holds(back, mark)) {
        return held_current() ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
    }
    return 0u;
}
} // namespace

extern "C" uint8_t od_store_adopt_app_mark(const od_store_binding_t *binding,
                                           const uint8_t mark[OD_STORE_MARK_SIZE])
{
    if (s_hold != Hold::Adopt || location_of(binding) != s_held) return OD_ERR_STORE_STALE;
    if (!held_current()) return OD_ERR_STORE_STALE;
    const auto &bytes = *reinterpret_cast<const uint8_t(*)[OD_STORE_MARK_SIZE]>(mark);
    if (s_held == kRaw) return raw_mark(bytes);
    if (od_cardstore_medium_mark_write(bytes)) return 0u;
    return held_current() ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
}

extern "C" bool od_store_adopt_app_finish(const od_store_binding_t *binding, uint64_t nonce, bool invalidate)
{
    if (s_hold != Hold::Adopt) return false;
    const size_t location = s_held;
    const bool current = release_hold();
    Location &at = s_locations[location];
    if (nonce != 0u && current) {
        at.cached.proof = s_reserved;
        at.nonce = nonce;
        at.legacy_mark = OD_LEGACY_MARK_ADOPTED;
        // Navigation reads the cached snapshot, which must report the adoption as INFO would.
        cache_access(at, binding);
    } else if (nonce != 0u || invalidate) {
        at.legacy_mark = OD_LEGACY_MARK_UNPROVEN;
        retire(location);
    }
    s_reserved = 0u;
    return current;
}

#if OD_CAP_STORE_INITIALIZE
namespace {
bool raw_binding(const od_store_binding_t *binding)
{
    return binding != nullptr && binding->id == OD_STORE_ESP_PARTITION_ID &&
           binding->kind == OD_STORE_KIND_INTERNAL;
}

bool raw_current()
{
    Evidence now;
    return raw_evidence(now) && same_evidence(now, s_locations[kRaw].evidence);
}

uint8_t reprove(uint64_t proof, RawLayout &layout)
{
    const Location &at = s_locations[kRaw];
    if (proof == 0u || at.cached.proof != proof ||
        (at.cached.flags & OD_STORE_FLAG_INITIALIZE) == 0u) return OD_ERR_STORE_STALE;
    if (raw_current() && intended(at.evidence, layout)) {
        uint64_t digest = 0u;
        uint8_t state = OD_STORE_STATE_UNKNOWN;
        const uint8_t error = inspect_raw(at.evidence, layout, digest, state);
        if (raw_current()) {
            if (error == OD_ERR_STORE_IO) return error;
            if (error == 0u && digest == s_sector_digest && state == at.cached.state) return 0u;
        }
    }
    retire(kRaw);
    return OD_ERR_STORE_STALE;
}

bool erase_verified(const esp_partition_t *part, uint32_t offset)
{
    // Sector zero's probe precedes the final owner check.
    if (offset != 0u) {
        od_watchdog_app_service();
        if (!raw_current()) return false;
    }
    if (offset > part->size - kSector ||
        esp_partition_erase_range(part, offset, kSector) != ESP_OK) return false;
    uint8_t page[OD_STORE_MARK_PAGE_SIZE];
    for (uint32_t off = 0u; off < kSector; off += sizeof page) {
        if (esp_partition_read(part, offset + off, page, sizeof page) != ESP_OK) return false;
        for (uint8_t byte : page) if (byte != 0xffu) return false;
    }
    return true;
}
} // namespace

extern "C" bool od_store_initialize_app_live(const od_reply_t *rp)
{
    const auto owner = linkUnpackWord(rp->tag);
    if (!linkIsOwnerWord(rp->tag)) return false;
#ifdef OPENDISPLAY_HAS_WIFI
    if (owner.who == OWNER_LAN) return wifiLanClientConnected();
#endif
    return owner.who == OWNER_BLE && ble.instanceLive(owner.handle, owner.epoch);
}

static uint8_t initialize_guard(const od_store_binding_t *binding, uint64_t proof)
{
    if (!raw_binding(binding)) return OD_ERR_STORE_UNSUPPORTED;
    if (proof == 0u || proof != s_locations[kRaw].cached.proof) return OD_ERR_STORE_STALE;
    if (s_hold != Hold::None || od_xfer_active() || od_imgstore_storing() ||
        od_sd_esp_panel_owns_bus()) return OD_ERR_STORE_BUSY;
#if OD_STORE_ORDERED_NAV
    if (od_store_display_busy()) return OD_ERR_STORE_BUSY;
#endif
    return 0u;
}

extern "C" uint8_t od_store_initialize_app_snapshot(const od_store_binding_t *binding, uint64_t proof,
                                                    od_store_inventory_snapshot_t *out)
{
    if (raw_binding(binding)) {
        const uint8_t error = initialize_guard(binding, proof);
        if (error != 0u) return error;
        // An offer is re-proven under the exclusive hold. Do not probe it before admission.
        if (s_locations[kRaw].cached.flags & OD_STORE_FLAG_INITIALIZE) {
            *out = s_locations[kRaw].cached;
            return 0u;
        }
    }
    return od_store_inventory_app_snapshot(binding, out);
}

extern "C" uint8_t od_store_initialize_app_open(const od_store_binding_t *binding, uint64_t proof,
                                                od_store_initialize_lease_t *out)
{
    const uint8_t guard = initialize_guard(binding, proof);
    if (guard != 0u) return guard;
    s_hold = Hold::Initialize;
    s_held = kRaw;
    RawLayout layout;
    const uint8_t error = reprove(proof, layout);
    if (error != 0u) {
        s_hold = Hold::None;
        return error;
    }
    const Evidence &evidence = s_locations[kRaw].evidence;
    std::memcpy(out->medium, evidence.identity, sizeof out->medium);
    out->bind = od_store_mark_bind_raw(layout.prefix, evidence.start, evidence.length);
    s_reserved = next_proof();
    out->next_proof = s_reserved;
    return 0u;
}

extern "C" uint8_t od_store_initialize_app_recheck(const od_store_binding_t *binding, uint64_t proof)
{
    RawLayout layout;
    if (s_hold != Hold::Initialize || !raw_binding(binding)) return OD_ERR_STORE_STALE;
    return reprove(proof, layout);
}

extern "C" uint8_t od_store_initialize_app_format(const od_store_binding_t *binding,
                                                  const od_store_initialize_lease_t *lease, bool scrub,
                                                  const uint8_t mark[OD_STORE_MARK_SIZE])
{
    Location &at = s_locations[kRaw];
    RawLayout layout;
    if (s_hold != Hold::Initialize || !raw_binding(binding) || at.cached.proof == 0u ||
        lease->next_proof != s_reserved ||
        !intended(at.evidence, layout)) return OD_ERR_STORE_IO;
    const auto *part = partition();
    if (part == nullptr || part->address != at.evidence.start || part->size != at.evidence.length) {
        return OD_ERR_STORE_IO;
    }
    const auto &g = layout.geometry;
    od_watchdog_app_service();
    if (!raw_current()) return OD_ERR_STORE_IO;
    if (!od_store_initialize_authorized(lease->ctx)) return OD_ERR_STORE_FORBIDDEN;
#if OD_STORE_ORDERED_NAV
    od_store_display_invalidate(binding->id, at.cached.proof);
#endif
    if (at.cached.flags & OD_STORE_FLAG_LEGACY) od_slideshow_media_changed();
    at.cached.proof = 0u;
    // Invalidate the old prefix and mark first. Even the unused tail belongs to SCRUB.
    if (!erase_verified(part, 0u)) return OD_ERR_STORE_IO;
    if (scrub) {
        for (uint32_t off = kSector; off < g.capacity; off += kSector) {
            if (!erase_verified(part, off)) return OD_ERR_STORE_IO;
        }
    } else {
        for (uint8_t i = 0u; i < g.slot_count; ++i) {
            if (!erase_verified(part, od_imgstore_slot_address(&g, i))) return OD_ERR_STORE_IO;
        }
    }
    uint8_t back[OD_STORE_MARK_PAGE_SIZE];
    constexpr uint32_t offset = OD_STORE_MARK_PAGE_FIRST * OD_STORE_MARK_PAGE_SIZE;
    if (!raw_current() || esp_partition_write(part, 0u, layout.prefix, sizeof layout.prefix) != ESP_OK ||
        esp_partition_read(part, 0u, back, sizeof layout.prefix) != ESP_OK ||
        std::memcmp(back, layout.prefix, sizeof layout.prefix) != 0 ||
        !raw_current() || esp_partition_write(part, offset, mark, OD_STORE_MARK_SIZE) != ESP_OK ||
        esp_partition_read(part, offset, back, sizeof back) != ESP_OK ||
        !od_store_mark_page_holds(back, mark) || !raw_current() || !od_store_esp_partition_remount()) {
        return OD_ERR_STORE_IO;
    }
    for (uint8_t i = 0u; i < g.slot_count; ++i) {
        if (!slot_is(i, OD_SLOT_FREE)) return OD_ERR_STORE_IO;
    }
    return 0u;
}

extern "C" bool od_store_initialize_app_finish(const od_store_binding_t *binding, uint64_t nonce,
                                              bool invalidate)
{
    if (s_hold != Hold::Initialize || !raw_binding(binding)) return false;
    Location &at = s_locations[kRaw];
    bool current = true;
    if (nonce != 0u) {
        Evidence now;
        od_store_mark_live_t live;
        at.evidence.compatible = true;
        current = raw_evidence(now) && same_evidence(now, at.evidence) &&
                  raw_live(now, live) == OD_LEGACY_MARK_ADOPTED && live.nonce == nonce;
        if (current) {
            at.cached.proof = s_reserved;
            at.nonce = nonce;
            at.legacy_mark = OD_LEGACY_MARK_ADOPTED;
            const auto *info = od_imgstore_status();
            publish(kRaw, binding, now, 0u, nonce, od_store_esp_frame_size(), info->slot_count,
                    info->slot_stride, at.cached);
        }
    }
    if (invalidate || !current) {
        const bool attempted = at.evidence.length != 0u;
        retire(kRaw);
        // A failed program may still have published a complete prefix or even the mark.
        // Recover through a read-only mount, never by resuming an erase.
        if (attempted && od_store_esp_partition_remount()) od_store_qualified_esp_partition_mounted();
    }
    s_reserved = 0u;
    s_hold = Hold::None;
    return current;
}
#endif

namespace {
// The incarnation the held medium's mark names now: the cached one for the fixed partition,
// the mark file reread for a card. False when the file cannot be read.
bool held_mark(uint64_t &nonce)
{
    const Location &at = s_locations[s_held];
    if (s_held == kRaw) {
        nonce = at.nonce;
        return true;
    }
    uint8_t file[OD_STORE_MARK_SIZE];
    const int found = od_cardstore_medium_mark(file);
    nonce = card_nonce(at.evidence, found == 1 ? file : nullptr);
    return found >= 0;
}

// The lease for a write or erase hold, or the error that ends it.
uint8_t mutation_lease(uint64_t &nonce, uint64_t &mark)
{
    nonce = s_locations[s_held].nonce;
    if (held_mark(mark)) return 0u;
    const bool current = release_hold();
    return current ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
}
} // namespace

#if OD_CAP_STORE_WRITE
extern "C" uint8_t od_store_write_app_acquire(const od_store_binding_t *binding, uint64_t proof,
                                              od_store_write_lease_t *out)
{
    const uint8_t error = hold(binding, proof, Hold::Write, od_sd_mount_intent::Upload);
    if (error != 0u) return error;
    s_opened = false;
    s_committed = false;
    return mutation_lease(out->nonce, out->mark);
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
    return mutation_lease(out->nonce, out->mark);
}

extern "C" uint8_t od_store_erase_app_check(const od_store_binding_t *, uint8_t slot)
{
    if (s_hold != Hold::Erase) return OD_ERR_STORE_IO;
    if (!held_current()) return OD_ERR_STORE_STALE;
    // ERASE_ALL removes managed slot files and raw headers only; the mark stays.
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
// The partition's erase reaches whole 64 KiB blocks where it can: erased_to is the end of the
// last block erased, so a later sector call inside it erases nothing more.
uint32_t s_erased_to;
const esp_partition_t *s_reset_partition;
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
    s_pinned = SIZE_MAX;
    s_reset_partition = nullptr;
    s_hold = Hold::None;
}

// The partition is the device's own: whatever it holds is erased. A card is never opened.
extern "C" bool od_store_reset_app_open(const od_store_binding_t *binding, uint32_t *region_bytes)
{
    od_flash_nor_esp_media media;
    if (s_hold != Hold::Reset || s_pinned != SIZE_MAX || binding->kind == OD_STORE_KIND_SD ||
        !od_flash_nor_esp_probe(&media)) {
        return false;
    }
    const esp_partition_t *part = partition();
    if (part == nullptr || part->address != media.start || part->size != media.length) return false;
#if OD_CAP_SLIDESHOW
    od_slideshow_reset();
#endif
    od_imgstore_unmount();
    retire(kRaw);
    s_locations[kRaw].nonce = 0u;
    s_locations[kRaw].legacy_mark = OD_LEGACY_MARK_UNPROVEN;
    s_pinned = kRaw;
    s_erased_to = 0u;
    s_reset_partition = part;
    *region_bytes = media.length;
    return true;
}

extern "C" bool od_store_reset_app_erase(uint32_t offset)
{
    const esp_partition_t *part = s_reset_partition;
    if (s_hold != Hold::Reset || s_pinned != kRaw || part == nullptr) return false;
    od_watchdog_app_service();
    if (offset < s_erased_to) return true;
    const uint32_t len = offset != 0u && offset % kEraseChunk == 0u &&
                         part->size - offset >= kEraseChunk ? kEraseChunk : kSector;
    if (esp_partition_erase_range(part, offset, len) != ESP_OK) return false;
    s_erased_to = offset + len;
    return true;
}

extern "C" bool od_store_reset_app_erased(uint32_t offset, uint32_t len)
{
    static uint8_t buf[256];
    const esp_partition_t *part = s_reset_partition;
    if (s_hold != Hold::Reset || s_pinned != kRaw || part == nullptr) return false;
    for (uint32_t off = 0u; off < len; off += sizeof buf) {
        if (esp_partition_read(part, offset + off, buf, sizeof buf) != ESP_OK) return false;
        for (uint8_t b : buf) {
            if (b != 0xffu) return false;
        }
    }
    return true;
}

extern "C" void od_store_reset_app_close(void)
{
    if (s_hold != Hold::Reset) return;
    s_pinned = SIZE_MAX;
    s_reset_partition = nullptr;
}
#endif

#endif
#endif
