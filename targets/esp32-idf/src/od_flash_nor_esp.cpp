#include "od_flash_nor.h"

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
