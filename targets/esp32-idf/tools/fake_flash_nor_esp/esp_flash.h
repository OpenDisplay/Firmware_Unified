#ifndef TEST_ESP_FLASH_H
#define TEST_ESP_FLASH_H

#include <stdint.h>

using esp_err_t = int;
#ifndef ESP_OK
constexpr esp_err_t ESP_OK = 0;
constexpr esp_err_t ESP_FAIL = -1;
#endif
constexpr esp_err_t ESP_ERR_NOT_SUPPORTED = 0x106;
struct esp_flash_t { uint32_t chip_id; };
extern esp_flash_t *esp_flash_default_chip;
esp_err_t esp_flash_read_id(esp_flash_t *chip, uint32_t *id);
esp_err_t esp_flash_get_size(esp_flash_t *chip, uint32_t *size);
esp_err_t esp_flash_get_physical_size(esp_flash_t *chip, uint32_t *size);
esp_err_t esp_flash_read_unique_chip_id(esp_flash_t *chip, uint64_t *uid);

#endif
