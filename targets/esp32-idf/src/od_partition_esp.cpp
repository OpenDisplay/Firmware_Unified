#include "od_partition_esp.h"

#include <cstring>
#include <initializer_list>

#include "esp_flash.h"
#include "od_log.h"
#include "od_imgstore.h"
#include "sdkconfig.h"

namespace {
constexpr uint32_t kSector = 0x1000;
constexpr uint32_t kTableEnd = CONFIG_PARTITION_TABLE_OFFSET + kSector;
#ifndef OD_ESP32_MIN_FLASH_BYTES
#define OD_ESP32_MIN_FLASH_BYTES 0u
#endif

const esp_partition_t *unique(esp_partition_type_t type, esp_partition_subtype_t subtype,
                               const char *label, const char *role, bool *missing = nullptr)
{
    auto it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
    if (it == nullptr) {
        od_log_error("partition layout: cannot inspect %s", role);
        return nullptr;
    }
    const esp_partition_t *part = nullptr;
    for (; it != nullptr; it = esp_partition_next(it)) {
        const auto *candidate = esp_partition_get(it);
        if ((type != ESP_PARTITION_TYPE_ANY && candidate->type != type) ||
            (subtype != ESP_PARTITION_SUBTYPE_ANY && candidate->subtype != subtype) ||
            (label != nullptr && std::strcmp(candidate->label, label) != 0)) {
            continue;
        }
        if (part != nullptr) {
            esp_partition_iterator_release(it);
            od_log_error("partition layout: ambiguous %s", role);
            return nullptr;
        }
        part = candidate;
    }
    if (part == nullptr) {
        if (missing != nullptr) *missing = true;
        od_log_warn("partition layout: missing %s", role);
        return nullptr;
    }
    if (part->flash_chip != esp_flash_default_chip || part->erase_size != kSector) {
        od_log_error("partition layout: %s is not on the boot flash", role);
        return nullptr;
    }
    return part;
}
}

bool od_partition_esp_layout_valid(void)
{
    uint32_t physical, usable;
    if (esp_flash_get_physical_size(esp_flash_default_chip, &physical) != ESP_OK ||
        esp_flash_get_size(esp_flash_default_chip, &usable) != ESP_OK) {
        od_log_error("partition layout: cannot measure flash capacity");
        return false;
    }
#if OD_ESP32_MIN_FLASH_BYTES
    if (physical < OD_ESP32_MIN_FLASH_BYTES) {
        od_log_error("partition layout: physical flash is %lu bytes, need at least %u",
                     (unsigned long)physical, OD_ESP32_MIN_FLASH_BYTES);
        return false;
    }
#endif

    // The IDF table has at most 95 entries. Compare only entries on the boot flash.
    const esp_partition_t *seen[95];
    size_t count = 0;
    auto it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
    for (; it != nullptr; it = esp_partition_next(it)) {
        const auto *part = esp_partition_get(it);
        if (part->flash_chip != esp_flash_default_chip) continue;
        const bool app = part->type == ESP_PARTITION_TYPE_APP;
        const bool data = part->type == ESP_PARTITION_TYPE_DATA;
        if (((app || data) && part->address < kTableEnd) ||
            part->address % (app ? 0x10000u : kSector) != 0u ||
            part->size == 0u || part->size % kSector != 0u ||
            part->address > physical || part->size > physical - part->address ||
            part->address > usable || part->size > usable - part->address ||
            count == sizeof seen / sizeof seen[0]) {
            od_log_error("partition layout: invalid bounds or alignment for %s", part->label);
            break;
        }
        bool overlap = false;
        for (size_t i = 0; i < count; ++i) {
            const auto *other = seen[i];
            if (part->address < other->address + other->size &&
                other->address < part->address + part->size) {
                od_log_error("partition layout: %s overlaps %s", part->label, other->label);
                overlap = true;
                break;
            }
        }
        if (overlap) break;
        seen[count++] = part;
    }
    if (it != nullptr) {
        esp_partition_iterator_release(it);
        return false;
    }
    if (count == 0) od_log_error("partition layout: no valid installed table");
    return count != 0;
}

const esp_partition_t *od_partition_esp_raw(void)
{
    const auto *part = unique(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, "spiffs", "spiffs");
    if (part == nullptr) return nullptr;
    if (part->readonly || part->encrypted || part->type != ESP_PARTITION_TYPE_DATA ||
        part->subtype != ESP_PARTITION_SUBTYPE_DATA_SPIFFS) {
        od_log_error("partition layout: spiffs must be a writable unencrypted SPIFFS data partition");
        return nullptr;
    }
    return od_partition_esp_layout_valid() ? part : nullptr;
}

static bool outside_raw(const esp_partition_t *part, const esp_partition_t *slot = nullptr)
{
    bool missing = false;
    const auto *raw = unique(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, "spiffs",
                             "spiffs", &missing);
    if (raw == nullptr) return missing;
    if (raw->type != ESP_PARTITION_TYPE_DATA ||
        raw->subtype != ESP_PARTITION_SUBTYPE_DATA_SPIFFS || raw->encrypted) {
        od_log_error("partition layout: cannot establish RAW geometry before writing %s", part->label);
        return false;
    }
    // The validated table excludes overlap before the RAW base, even on a read failure.
    if (part->address < raw->address && (!slot || slot->address < raw->address)) return true;
    uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
    if (esp_partition_read(raw, 0u, prefix, sizeof prefix) != ESP_OK) {
        od_log_error("partition layout: cannot check RAW header before writing %s", part->label);
        return false;
    }
    const uint32_t extent = od_imgstore_claimed_extent(od_span_make(prefix, sizeof prefix));
    for (const auto *target : {part, slot}) {
        if (target && target->address > raw->address && target->address - raw->address < extent) {
            od_log_error("partition layout: retained RAW slot geometry overlaps %s", target->label);
            return false;
        }
    }
    return true;
}

static od_esp_settings_state_t nvs_state(const char *label)
{
    if (!od_partition_esp_layout_valid()) return OD_ESP_SETTINGS_INVALID;
    bool missing = false;
    const auto *part = unique(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, label,
                              label, &missing);
    if (part == nullptr) return missing ? OD_ESP_SETTINGS_ABSENT : OD_ESP_SETTINGS_INVALID;
    if (part->readonly || part->type != ESP_PARTITION_TYPE_DATA ||
        part->subtype != ESP_PARTITION_SUBTYPE_DATA_NVS || part->size < 3u * kSector) {
        od_log_error("partition layout: %s needs a writable NVS partition of at least 12 KiB", label);
        return OD_ESP_SETTINGS_INVALID;
    }

    // NVS initialization can mutate flash.
    return outside_raw(part) ? OD_ESP_SETTINGS_READY : OD_ESP_SETTINGS_INVALID;
}

bool od_partition_esp_nvs_writable(void)
{
    return nvs_state("nvs") == OD_ESP_SETTINGS_READY;
}

od_esp_settings_state_t od_partition_esp_settings_state(void)
{
    return nvs_state("odstore");
}

static bool ota_writable(const esp_partition_t *slot)
{
    const auto *data = unique(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA,
                              nullptr, "otadata");
    return data && !data->readonly && data->size == 2u * kSector &&
           od_partition_esp_layout_valid() && outside_raw(data, slot);
}

bool od_partition_esp_otadata_writable(void)
{
    return ota_writable(nullptr);
}

const esp_partition_t *od_partition_esp_ota(const esp_partition_t *running,
                                             const esp_partition_t *next)
{
    if (running == nullptr || next == nullptr || next->address == running->address ||
        next->readonly || next->type != ESP_PARTITION_TYPE_APP ||
        next->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MIN ||
        next->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX) {
        od_log_error("partition layout: no writable inactive OTA slot");
        return nullptr;
    }
    const auto *slot = unique(ESP_PARTITION_TYPE_APP, next->subtype, nullptr, "inactive OTA slot");
    if (slot != next || !ota_writable(slot)) {
        od_log_error("partition layout: invalid OTA slot or otadata");
        return nullptr;
    }
    return slot;
}
