#include "od_store_esp.h"

#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "od_partition_esp.h"

#include "od_cardstore.h"
#include "od_config.h"
#include "od_flash_app.h"
#include "od_imgstore.h"
#include "od_odf.h"
#include "od_flash_record.h"
#include "od_slideshow.h"
#include "od_slideshow_esp.h"
#include "power_latch.h"
#include "od_watchdog_app.h"

#if OD_STORE_REGISTRY
#include "od_store_registry.h"
#endif
#if OD_STORE_LEGACY_OWNER
#include "od_store_qualified_esp.h"
#include "opendisplay_protocol.h"
#endif

#if OD_STORE_REGISTRY
enum class StoreBackend : uint8_t { Partition, Card, Unavailable, CardUnavailable };

// Stable board locations. The SDK resolves the existing partition by label, and
// the SD adapter continues to own qualification and access for the one socket.
static constexpr uint8_t kPartitionId = OD_STORE_ESP_PARTITION_ID;
#if OD_STORE_REGISTRY_SD
static constexpr uint8_t kSocketId = OD_STORE_ESP_SOCKET_ID;
#else
static constexpr uint8_t kSocketId = OD_STORE_ID_NONE;
#endif
static constexpr od_store_binding_t kBindings[] = {
    {kPartitionId, OD_STORE_KIND_INTERNAL, 0u, 0u, OD_STORE_CS_NONE, 0u, 0u},
#if OD_STORE_REGISTRY_SD
    {kSocketId, OD_STORE_KIND_SD, 0u, 0u, OD_STORE_CS_NONE, 0u, 0u},
#endif
};
static od_store_registry_t s_registry;
static constexpr od_store_info_t kOffline = {};
static constexpr od_store_info_t kOfflineCard = {false, 0, OD_FLASH_BACKEND_SD_CARD, 0, 0};
static od_sd_record_result_t s_card_selection;
#else
enum class StoreBackend : bool { Partition, Card };
static StoreBackend s_backend = StoreBackend::Partition;
#endif
static uint32_t s_frame_size;
#if OD_ESP32_STORE_COEXISTENCE
static bool s_partition_ready;
static uint32_t s_partition_layout;
static uint16_t s_panel_width, s_panel_height;
static uint8_t s_panel_scheme;
#if OD_CAP_STORE_INITIALIZE
static uint32_t s_partition_identity;
#elif OD_CAP_STORE_INVENTORY
static uint8_t s_partition_state;
#endif
#endif

static inline StoreBackend legacy_backend()
{
#if OD_STORE_REGISTRY
    const auto *binding = od_store_registry_legacy(&s_registry);
    if (s_card_selection != OD_SD_RECORD_NONE) {
#if OD_STORE_REGISTRY_SD
        if (s_card_selection == OD_SD_RECORD_SELECTED && binding != nullptr &&
            binding->kind == OD_STORE_KIND_SD) {
            return StoreBackend::Card;
        }
#endif
        return StoreBackend::CardUnavailable;
    }
#if OD_ESP32_STORE_COEXISTENCE
    if (!s_partition_ready) return StoreBackend::Unavailable;
#endif
    return binding != nullptr && binding->kind == OD_STORE_KIND_INTERNAL
        ? StoreBackend::Partition : StoreBackend::Unavailable;
#else
    return s_backend;
#endif
}

bool od_store_esp_frame_fits(uint32_t size)
{
    return size != 0u &&
           (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) >= size ||
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= size);
}

uint8_t *od_store_esp_alloc_frame(uint32_t frame_size)
{
    void *frame = heap_caps_malloc(frame_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (frame == nullptr) {
        frame = heap_caps_malloc(frame_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return static_cast<uint8_t *>(frame);
}

#if OD_ESP32_STORE_COEXISTENCE && OD_CAP_STORE_INVENTORY && !OD_CAP_STORE_INITIALIZE
// BLANK when every byte reads erased, FOREIGN at the first byte that does not, UNKNOWN when a read
// fails before either is known.
static uint8_t erased_partition_state(const esp_partition_t *partition)
{
    static uint8_t buf[256];
    for (uint32_t off = 0u; off < partition->size; off += sizeof buf) {
        if (esp_partition_read(partition, off, buf, sizeof buf) != ESP_OK) return OD_STORE_STATE_UNKNOWN;
        for (uint8_t b : buf) {
            if (b != 0xffu) return OD_STORE_STATE_FOREIGN;
        }
        if ((off & 0xffffu) == 0u) od_watchdog_app_service();
    }
    return OD_STORE_STATE_BLANK;
}

// The INFO state of a partition that did not mount for the current layout, from read-only
// evidence. An erased superblock alone proves nothing about the rest of the region.
static uint8_t classify_partition(uint32_t identity, uint32_t frame_size)
{
    const auto *partition = od_partition_esp_raw();
    if (partition == nullptr) {
        return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs")
            == nullptr ? OD_STORE_STATE_ABSENT : OD_STORE_STATE_UNKNOWN;
    }
    switch (od_imgstore_inspect(nullptr, identity, frame_size)) {
    case OD_IMGSTORE_INSPECT_ERASED_PREFIX:
        return erased_partition_state(partition);
    case OD_IMGSTORE_INSPECT_FOREIGN:
        return OD_STORE_STATE_FOREIGN;
    case OD_IMGSTORE_INSPECT_UNSUPPORTED_VERSION:
    case OD_IMGSTORE_INSPECT_MISMATCH:
        return OD_STORE_STATE_INCOMPATIBLE;
    default:
        return OD_STORE_STATE_UNKNOWN;
    }
}
#endif

void od_store_esp_reload(const struct od_config &config, uint32_t frame_size, bool retained)
{
    s_frame_size = frame_size;
    const struct FlashConfig *sd;
    const od_sd_record_result_t sd_selection = config.loaded
        ? od_sd_record_select(config.flash_configs, config.flash_config_count, &sd) : OD_SD_RECORD_NONE;
#if OD_STORE_REGISTRY
    s_card_selection = sd_selection;
    const uint8_t id = sd_selection == OD_SD_RECORD_NONE ? kPartitionId : kSocketId;
    if (!od_store_registry_init(&s_registry, kBindings, sizeof kBindings / sizeof kBindings[0], id)) {
        s_registry = {};
    }
#else
    s_backend = sd_selection == OD_SD_RECORD_NONE ? StoreBackend::Partition : StoreBackend::Card;
#endif
#if OD_ESP32_STORE_COEXISTENCE
    const auto *display = config.loaded && config.display_count != 0u ? &config.displays[0] : nullptr;
    uint8_t odf[OD_ODF_HEADER_SIZE];
    const bool valid_layout = display != nullptr && frame_size != 0u &&
        od_odf_build(display, 0u, od_mut_span_make(odf, sizeof odf));
    const uint32_t identity = valid_layout ? od_odf_identity_crc(od_span_make(odf, sizeof odf)) : 0u;
#if OD_CAP_STORE_INITIALIZE
    s_partition_identity = identity;
#else
    const bool partition_selected = sd_selection == OD_SD_RECORD_NONE &&
        od_store_registry_legacy(&s_registry) != nullptr;
    // A refused mount can leave a busy backend intact. Only a mount for this layout is visible.
    s_partition_ready = od_imgstore_mount_existing(nullptr, identity, valid_layout ? frame_size : 0u,
                                                   partition_selected);
#endif
    s_panel_width = valid_layout ? display->pixel_width : 0u;
    s_panel_height = valid_layout ? display->pixel_height : 0u;
    s_panel_scheme = valid_layout ? display->color_scheme : 0u;
    const uint32_t key[] = {identity, frame_size};
    s_partition_layout = od_imgstore_crc32(0u, reinterpret_cast<const uint8_t *>(key), sizeof key);
#if OD_CAP_STORE_INVENTORY
    od_store_qualified_esp_reload(sd_selection == OD_SD_RECORD_SELECTED ? sd : nullptr);
#if OD_CAP_STORE_INITIALIZE
    od_store_esp_partition_remount();
#else
    s_partition_state = s_partition_ready ? OD_STORE_STATE_AVAILABLE
                                          : classify_partition(identity, valid_layout ? frame_size : 0u);
#endif
    if (s_partition_ready) od_store_qualified_esp_partition_mounted();
#endif
    if (sd_selection != OD_SD_RECORD_NONE) {
        od_cardstore_reload(display, frame_size, retained);
    }
#else
    if (sd_selection != OD_SD_RECORD_NONE) {
        od_cardstore_reload(config.display_count != 0u ? &config.displays[0] : nullptr, frame_size,
                            retained);
        // Raw flash starts unmounted on wake. Its unmount would clear the SD panel identity.
        if (!retained) od_imgstore_unmount();
        return;
    }

    uint8_t odf[OD_ODF_HEADER_SIZE];
    if (legacy_backend() == StoreBackend::Partition && config.loaded && config.display_count != 0u &&
        frame_size != 0u && od_odf_build(&config.displays[0], 0u, od_mut_span_make(odf, sizeof odf))) {
        const uint32_t identity = od_odf_identity_crc(od_span_make(odf, sizeof odf));
        if (od_imgstore_mount(nullptr, identity, frame_size)) {
#if OD_STORE_LEGACY_OWNER
            od_store_qualified_esp_partition_mounted();
#endif
            return;
        }
    }
    od_imgstore_unmount();
#endif
}

#if OD_ESP32_STORE_COEXISTENCE
const od_store_registry_t *od_store_esp_registry()
{
    // Factory reset can run before the first config load; the board locations are fixed.
    if (s_registry.count == 0u &&
        !od_store_registry_init(&s_registry, kBindings, sizeof kBindings / sizeof kBindings[0], kPartitionId)) {
        s_registry = {};
    }
    return &s_registry;
}

#if OD_CAP_STORE_INITIALIZE
// Section 12.3 also constrains bytes the legacy prefix decoder does not use.
bool od_store_esp_partition_padding(const uint8_t *page)
{
    if (page[6] != 0u || page[7] != 0u) return false;
    for (unsigned i = 16u; i < OD_STORE_MARK_PREFIX_SIZE; ++i) if (page[i] != 0u) return false;
    for (unsigned i = OD_STORE_MARK_PREFIX_SIZE; i < OD_STORE_MARK_PAGE_SIZE; ++i) {
        if (page[i] != 0xffu) return false;
    }
    return true;
}

bool od_store_esp_partition_identity(uint32_t &identity)
{
    identity = s_partition_identity;
    return s_panel_width != 0u && s_panel_height != 0u && s_frame_size != 0u;
}

bool od_store_esp_partition_remount()
{
    uint8_t page[OD_STORE_MARK_PAGE_SIZE];
    const auto *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs");
    const bool valid = s_panel_width != 0u && s_panel_height != 0u && part != nullptr &&
        esp_partition_read(part, 0u, page, sizeof page) == ESP_OK && od_store_esp_partition_padding(page);
    s_partition_ready = od_imgstore_mount_existing(nullptr, s_partition_identity, valid ? s_frame_size : 0u,
                                                   s_card_selection == OD_SD_RECORD_NONE &&
                                                   od_store_registry_legacy(&s_registry) != nullptr);
    return s_partition_ready;
}
#elif OD_CAP_STORE_INVENTORY
uint8_t od_store_esp_partition_state()
{
    return s_partition_state;
}
#endif

bool od_store_esp_partition_layout(uint32_t &layout)
{
    layout = s_partition_layout;
    return s_partition_ready && od_imgstore_status()->mounted;
}

uint32_t od_store_esp_frame_size()
{
    return s_frame_size;
}

bool od_store_esp_panel(uint16_t &width, uint16_t &height, uint8_t &scheme)
{
    width = s_panel_width;
    height = s_panel_height;
    scheme = s_panel_scheme;
    return width != 0u && height != 0u;
}

bool od_store_esp_status(uint8_t store_id, od_store_info_t &status)
{
    const auto *binding = od_store_registry_find(&s_registry, store_id);
    if (binding == nullptr) return false;
    if (binding->kind == OD_STORE_KIND_INTERNAL) {
        status = s_partition_ready ? *od_imgstore_status() : kOffline;
    } else {
        status = legacy_backend() == StoreBackend::Card ? *od_cardstore_status() : kOfflineCard;
    }
    return true;
}
#endif

#if OD_ESP32_STORE_COEXISTENCE || OD_STORE_LEGACY_OWNER
bool od_store_esp_card_selected()
{
#if OD_STORE_REGISTRY
    return s_card_selection == OD_SD_RECORD_SELECTED;
#else
    return legacy_backend() == StoreBackend::Card;
#endif
}
#endif

bool od_store_esp_erase_partition(void)
{
#if OD_CAP_SLIDESHOW
    od_slideshow_reset();
#if OD_CAP_WAKE_ACTION
    if (powerLatchConfigured()) (void)slideshowSaveCursor();
#endif
#endif
    od_imgstore_unmount();
    const auto *partition = od_partition_esp_raw();
    if (partition == nullptr) {
        return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs")
            == nullptr;
    }

    // Bound each blocking erase so the loop watchdog can be fed on large partitions.
    constexpr size_t chunk_size = 64u * 1024u;
    for (size_t offset = 0; offset < partition->size;) {
        const size_t remaining = partition->size - offset;
        const size_t len = remaining < chunk_size ? remaining : chunk_size;
        if (esp_partition_erase_range(partition, offset, len) != ESP_OK) {
            return false;
        }
        offset += len;
        od_watchdog_app_service();
    }
    return true;
}

const od_store_info_t *od_store_status(void)
{
    const StoreBackend backend = legacy_backend();
    if (backend == StoreBackend::Card) return od_cardstore_status();
#if OD_STORE_REGISTRY
    if (backend == StoreBackend::CardUnavailable) return &kOfflineCard;
    if (backend == StoreBackend::Unavailable) return &kOffline;
#endif
    return od_imgstore_status();
}

bool od_store_storing(void)
{
    const StoreBackend backend = legacy_backend();
    if (backend == StoreBackend::Card) return od_cardstore_storing();
    return backend == StoreBackend::Partition && od_imgstore_storing();
}

bool od_store_slot(uint8_t index, od_store_slot_t *out)
{
    const StoreBackend backend = legacy_backend();
    if (backend == StoreBackend::Card) return od_cardstore_slot(index, out);
    return backend == StoreBackend::Partition && od_imgstore_slot(index, out);
}

#if OD_CAP_SLIDESHOW
uint8_t od_store_playable(od_mut_span_t mask)
{
    const StoreBackend backend = legacy_backend();
    if (backend == StoreBackend::Card) return od_cardstore_playable(mask);
    return backend == StoreBackend::Partition && od_imgstore_status()->mounted
        ? od_imgstore_playable(mask) : 0u;
}
#endif

bool od_store_erase(uint8_t index)
{
    const StoreBackend backend = legacy_backend();
    if (backend == StoreBackend::Card) return od_cardstore_erase(index);
    return backend == StoreBackend::Partition && od_imgstore_erase(index);
}

bool od_store_erase_all(void)
{
#if OD_CAP_WAKE_ACTION && OD_CAP_SLIDESHOW
    if (powerLatchConfigured()) (void)slideshowSaveCursor();
#endif
    const StoreBackend backend = legacy_backend();
    if (backend == StoreBackend::Card) return od_cardstore_erase_all();
    return backend == StoreBackend::Partition && od_imgstore_erase_all();
}

bool od_store_begin(uint8_t index, uint16_t w, uint16_t h, uint8_t scheme,
                    uint8_t passes, uint32_t payload_len)
{
    if (!od_store_esp_frame_fits(payload_len)) {
        return false;
    }
    const StoreBackend backend = legacy_backend();
    if (backend == StoreBackend::Card) {
        return od_cardstore_begin(index, payload_len);
    }
    return backend == StoreBackend::Partition && od_imgstore_status()->mounted &&
           payload_len == s_frame_size &&
           od_imgstore_begin(index, w, h, scheme, passes, payload_len);
}

#if OD_STORE_LEGACY_OWNER
bool od_store_esp_begin_legacy(uint8_t slot, uint16_t width, uint16_t height, uint8_t scheme,
                               uint32_t len, bool was_protected)
{
    if (legacy_backend() == StoreBackend::Card) {
        return od_store_esp_frame_fits(len) && od_cardstore_begin_legacy(slot, len, was_protected);
    }
    return od_cmd_flash_owner_allows(od_store_adopt_app_legacy_mark(false), was_protected) &&
           od_store_begin(slot, width, height, scheme, 1u, len);
}
#endif

bool od_store_write(const uint8_t *data, uint32_t len)
{
    const StoreBackend backend = legacy_backend();
    if (backend == StoreBackend::Card) return od_cardstore_write(data, len);
    return backend == StoreBackend::Partition && od_imgstore_write(data, len);
}

bool od_store_finish(uint32_t *digest_out)
{
    const StoreBackend backend = legacy_backend();
    if (backend == StoreBackend::Card) return od_cardstore_finish(digest_out);
    return backend == StoreBackend::Partition && od_imgstore_finish(digest_out);
}

void od_store_abort(void)
{
    const StoreBackend backend = legacy_backend();
    if (backend == StoreBackend::Card) {
        od_cardstore_abort();
    } else if (backend == StoreBackend::Partition) {
        od_imgstore_abort();
    }
}

bool od_store_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len)
{
    const StoreBackend backend = legacy_backend();
    if (backend == StoreBackend::Card) return od_cardstore_read(index, offset, dst, len);
    return backend == StoreBackend::Partition && od_imgstore_read(index, offset, dst, len);
}

void od_flash_store_wake(void)
{
    if (legacy_backend() == StoreBackend::Card) od_cardstore_wake();
}

void od_flash_store_sleep(void)
{
    if (legacy_backend() == StoreBackend::Card) od_cardstore_sleep();
}

bool od_store_esp_upload_lost(uint32_t now)
{
    return legacy_backend() == StoreBackend::Card && od_cardstore_upload_lost(now);
}
