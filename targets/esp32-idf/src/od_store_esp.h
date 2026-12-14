#ifndef OD_STORE_ESP_H
#define OD_STORE_ESP_H

#include <stdint.h>

#ifndef OD_ESP32_STORE_COEXISTENCE
#define OD_ESP32_STORE_COEXISTENCE 0
#endif

#if OD_ESP32_STORE_COEXISTENCE
#include "od_store_registry.h"

#if !OD_STORE_REGISTRY || !OD_STORE_REGISTRY_SD
#error "ESP32 store coexistence requires both registry backends"
#endif

const od_store_registry_t *od_store_esp_registry();
bool od_store_esp_status(uint8_t store_id, od_store_info_t &status);
#endif

struct od_config;

void od_store_esp_reload(const struct od_config &config, uint32_t frame_size, bool retained = false);
bool od_store_esp_erase_partition(void);
uint8_t *od_store_esp_alloc_frame(uint32_t frame_size);
bool od_store_esp_frame_fits(uint32_t frame_size);
bool od_store_esp_upload_lost(uint32_t now);

#endif
