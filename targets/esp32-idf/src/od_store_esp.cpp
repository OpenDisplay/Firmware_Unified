#include "od_store_esp.h"

#include "esp_heap_caps.h"
#include "esp_partition.h"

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

static uint8_t s_backend;
static uint32_t s_frame_size;
static const od_store_info_t s_unmounted = {};
static const od_store_info_t s_sd_unmounted = {false, 0, OD_FLASH_BACKEND_SD_CARD, 0, 0};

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

void od_store_esp_reload(const struct od_config &config, uint32_t frame_size, bool retained)
{
    s_backend = 0u;
    s_frame_size = frame_size;
    if (!config.loaded) {
        od_imgstore_unmount();
        return;
    }

    const struct FlashConfig *sd;
    if (od_sd_record_select(config.flash_configs, config.flash_config_count, &sd) != OD_SD_RECORD_NONE) {
        s_backend = OD_FLASH_BACKEND_SD_CARD;
        od_cardstore_reload(config.display_count != 0u ? &config.displays[0] : nullptr, frame_size,
                            retained);
        // Raw flash starts unmounted on wake. Its unmount would clear the SD panel identity.
        if (!retained) od_imgstore_unmount();
        return;
    }

    uint8_t odf[OD_ODF_HEADER_SIZE];
    if (config.display_count != 0u && od_store_esp_frame_fits(frame_size) &&
        od_odf_build(&config.displays[0], 0u, od_mut_span_make(odf, sizeof odf))) {
        const uint32_t identity = od_odf_identity_crc(od_span_make(odf, sizeof odf));
        if (od_imgstore_mount(nullptr, identity, frame_size)) {
            return;
        }
    }
    od_imgstore_unmount();
}

bool od_store_esp_erase_partition(void)
{
#if OD_CAP_SLIDESHOW
    od_slideshow_reset();
#if OD_CAP_WAKE_ACTION
    if (powerLatchConfigured()) (void)slideshowSaveCursor();
#endif
#endif
    od_imgstore_unmount();
    // Factory reset can run before displayReloadStore(), using the configured socket.
    const bool card_ok = od_cardstore_factory_reset();
    const esp_partition_t *partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs");
    if (partition == nullptr) {
        return card_ok;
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
    return card_ok;
}

const od_store_info_t *od_store_status(void)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) {
        return od_store_storing() || od_store_esp_frame_fits(s_frame_size) ? od_cardstore_status() : &s_sd_unmounted;
    }
    const od_store_info_t *info = od_imgstore_status();
    return info->mounted && od_store_esp_frame_fits(s_frame_size) ? info : &s_unmounted;
}

bool od_store_storing(void)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) return od_cardstore_storing();
    return od_imgstore_storing();
}

bool od_store_slot(uint8_t index, od_store_slot_t *out)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) return od_cardstore_slot(index, out);
    return od_imgstore_slot(index, out);
}

#if OD_CAP_SLIDESHOW
uint8_t od_store_playable(od_mut_span_t mask)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) return od_cardstore_playable(mask);
    return od_store_status()->mounted ? od_imgstore_playable(mask) : 0u;
}
#endif

bool od_store_erase(uint8_t index)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) return od_cardstore_erase(index);
    return od_imgstore_erase(index);
}

bool od_store_erase_all(void)
{
#if OD_CAP_WAKE_ACTION && OD_CAP_SLIDESHOW
    if (powerLatchConfigured()) (void)slideshowSaveCursor();
#endif
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) return od_cardstore_erase_all();
    return od_imgstore_erase_all();
}

bool od_store_begin(uint8_t index, uint16_t w, uint16_t h, uint8_t scheme,
                    uint8_t passes, uint32_t payload_len)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) {
        return od_store_esp_frame_fits(payload_len) && od_cardstore_begin(index, payload_len);
    }
    return od_store_status()->mounted && payload_len == s_frame_size &&
           od_imgstore_begin(index, w, h, scheme, passes, payload_len);
}

bool od_store_write(const uint8_t *data, uint32_t len)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) return od_cardstore_write(data, len);
    return od_imgstore_write(data, len);
}

bool od_store_finish(uint32_t *digest_out)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) return od_cardstore_finish(digest_out);
    return od_imgstore_finish(digest_out);
}

void od_store_abort(void)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) {
        od_cardstore_abort();
    } else {
        od_imgstore_abort();
    }
}

bool od_store_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) return od_cardstore_read(index, offset, dst, len);
    return od_imgstore_read(index, offset, dst, len);
}

void od_flash_store_wake(void)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) od_cardstore_wake();
}

void od_flash_store_sleep(void)
{
    if (s_backend == OD_FLASH_BACKEND_SD_CARD) od_cardstore_sleep();
}

bool od_store_esp_upload_lost(uint32_t now)
{
    return s_backend == OD_FLASH_BACKEND_SD_CARD && od_cardstore_upload_lost(now);
}
