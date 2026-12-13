#ifndef TEST_ESP_PARTITION_H
#define TEST_ESP_PARTITION_H

#include <stddef.h>
#include "esp_flash.h"

constexpr int ESP_PARTITION_TYPE_DATA = 1;
constexpr int ESP_PARTITION_SUBTYPE_DATA_SPIFFS = 0x82;
constexpr int ESP_PARTITION_SUBTYPE_ANY = 0xff;
struct esp_partition_t {
    esp_flash_t *flash_chip;
    int subtype;
    uint32_t address;
    uint32_t size;
    uint32_t erase_size;
    bool encrypted;
    bool readonly;
};
struct esp_partition_iterator;
using esp_partition_iterator_t = esp_partition_iterator *;
esp_partition_iterator_t esp_partition_find(int type, int subtype, const char *label);
esp_partition_iterator_t esp_partition_next(esp_partition_iterator_t it);
const esp_partition_t *esp_partition_get(esp_partition_iterator_t it);
void esp_partition_iterator_release(esp_partition_iterator_t it);
const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label);
esp_err_t esp_partition_read(const esp_partition_t *partition, size_t offset, void *out, size_t len);
esp_err_t esp_partition_write(const esp_partition_t *partition, size_t offset, const void *src, size_t len);
esp_err_t esp_partition_erase_range(const esp_partition_t *partition, size_t offset, size_t len);

#endif
