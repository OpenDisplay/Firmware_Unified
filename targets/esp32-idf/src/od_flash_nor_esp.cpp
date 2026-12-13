#include "od_flash_nor.h"
#include "od_flash_nor_esp.h"

#include "esp_flash.h"
#include "esp_mac.h"
#include "esp_partition.h"

static const esp_partition_t *s_partition;

static bool in_range(uint32_t addr, uint32_t len)
{
    return s_partition != nullptr && len != 0u &&
           addr <= s_partition->size && len <= s_partition->size - addr;
}

bool od_flash_nor_init(const od_hal_spi_pins_t *, od_flash_nor_info_t *out)
{
    s_partition = nullptr;
    if (out != nullptr) {
        *out = {};
    }

    const esp_partition_t *partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs");
    // Slot headers are programmed in place, which encrypted writes cannot support.
    if (partition == nullptr || partition->encrypted ||
        partition->address % OD_NOR_SECTOR_SIZE != 0u ||
        partition->size < OD_NOR_SECTOR_SIZE || partition->size % OD_NOR_SECTOR_SIZE != 0u) {
        return false;
    }

    s_partition = partition;
    if (out != nullptr) {
        out->size_bytes = partition->size;
        out->present = true;
    }
    return true;
}

bool od_flash_nor_read(uint32_t addr, uint8_t *dst, uint32_t len)
{
    return dst != nullptr && in_range(addr, len) &&
           esp_partition_read(s_partition, addr, dst, len) == ESP_OK;
}

// ESP-IDF's partition writes and erases block until completion.
bool od_flash_nor_program_page_sync(uint32_t addr, const uint8_t *src, uint32_t len, uint32_t)
{
    return src != nullptr && len <= OD_NOR_PAGE_SIZE - addr % OD_NOR_PAGE_SIZE &&
           in_range(addr, len) && esp_partition_write(s_partition, addr, src, len) == ESP_OK;
}

bool od_flash_nor_erase_sector_sync(uint32_t addr, uint32_t)
{
    return addr % OD_NOR_SECTOR_SIZE == 0u && in_range(addr, OD_NOR_SECTOR_SIZE) &&
           esp_partition_erase_range(s_partition, addr, OD_NOR_SECTOR_SIZE) == ESP_OK;
}

void od_flash_nor_deinit(void)
{
    s_partition = nullptr;
}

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

    uint64_t uid;
    uint64_t again;
    if (esp_flash_read_unique_chip_id(chip, &uid) == ESP_OK &&
        esp_flash_read_unique_chip_id(chip, &again) == ESP_OK && uid == again &&
        uid != 0u && uid != UINT64_MAX) {
        out->flash_uid = uid;
        out->has_flash_uid = true;
    }
    return true;
}
