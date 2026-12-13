#ifndef OD_STORE_ESP_H
#define OD_STORE_ESP_H

#include <stdint.h>

struct od_config;

void od_store_esp_reload(const struct od_config &config, uint32_t frame_size, bool retained = false);
bool od_store_esp_erase_partition(void);
uint8_t *od_store_esp_alloc_frame(uint32_t frame_size);
bool od_store_esp_frame_fits(uint32_t frame_size);
bool od_store_esp_upload_lost(uint32_t now);

#endif
