#include "od_flash_nor.h"
#include "od_flash_nor_esp.h"

#include "esp_flash.h"
#include "esp_mac.h"
#include "esp_partition.h"

bool od_flash_nor_esp_probe(od_flash_nor_esp_media *out)
{
    if (out == nullptr) return false;
    *out = {};

    // Match the same selection as mount and reset, and require a unique label.
    auto it = esp_partition_find(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs");
    if (it == nullptr) return false;
    const esp_partition_t *partition = esp_partition_get(it);
    it = esp_partition_next(it);
    if (it != nullptr) {
        esp_partition_iterator_release(it);
        return false;
    }
    if (partition->subtype != ESP_PARTITION_SUBTYPE_DATA_SPIFFS || partition->encrypted ||
        partition->readonly || partition->flash_chip == nullptr ||
        partition->flash_chip != esp_flash_default_chip ||
        partition->erase_size != OD_NOR_SECTOR_SIZE ||
        partition->address % OD_NOR_SECTOR_SIZE != 0u ||
        partition->size < OD_NOR_SECTOR_SIZE || partition->size % OD_NOR_SECTOR_SIZE != 0u) {
        return false;
    }

    auto *chip = partition->flash_chip;
    uint32_t jedec_id;
    uint32_t capacity;
    uint32_t usable;
    if (esp_flash_read_id(chip, &jedec_id) != ESP_OK || jedec_id == 0u ||
        jedec_id == 0xffffffu || jedec_id != chip->chip_id ||
        esp_flash_get_physical_size(chip, &capacity) != ESP_OK ||
        esp_flash_get_size(chip, &usable) != ESP_OK ||
        partition->address > capacity || partition->size > capacity - partition->address ||
        partition->address > usable || partition->size > usable - partition->address) {
        return false;
    }

    uint8_t byte;
    if (esp_partition_read(partition, 0, &byte, sizeof byte) != ESP_OK) return false;

    // ESP-IDF 5.5.4 returns NOT_SUPPORTED both for a missing capability (output untouched)
    // and for an empty RDUID response (output zero or all ones). Use distinct initial values
    // so even a repeated response equal to one of them cannot establish non-support.
    constexpr uint64_t untouched = UINT64_C(0xa55aa55aa55aa55a);
    uint64_t uid = untouched;
    uint64_t again = ~untouched;
    const esp_err_t result = esp_flash_read_unique_chip_id(chip, &uid);
    if (result == ESP_ERR_NOT_SUPPORTED) {
        if (uid != untouched || esp_flash_read_unique_chip_id(chip, &again) != ESP_ERR_NOT_SUPPORTED ||
            again != ~untouched) {
            return false;
        }
    } else {
        if (result != ESP_OK || esp_flash_read_unique_chip_id(chip, &again) != ESP_OK ||
            uid != again || uid == 0u || uid == UINT64_MAX) {
            return false;
        }
        out->flash_uid = uid;
        out->has_flash_uid = true;
    }

    out->start = partition->address;
    out->length = partition->size;
    out->capacity = capacity;
    out->jedec_id = jedec_id;

    // The factory API writes EUI-64 on 802.15.4 targets and MAC-48 elsewhere.
    auto *mac = out->board_mac;
    if (esp_efuse_mac_get_default(mac) == ESP_OK &&
        (mac[0] & 1u) == 0u && (mac[0] | mac[1] | mac[2]) != 0u) {
        const size_t ieee_mac_len = esp_mac_addr_len_get(ESP_MAC_IEEE802154);
        out->board_mac_len = ieee_mac_len == 8u ? 8u : 6u;
    }

    return true;
}
