#ifndef OD_PARTITION_ESP_H
#define OD_PARTITION_ESP_H

#include <stdbool.h>

#ifdef __cplusplus
#include "esp_partition.h"

extern "C" {

/* ESP-IDF validates the table checksum before exposing its entries. */
bool od_partition_esp_layout_valid(void);
const esp_partition_t *od_partition_esp_raw(void);
bool od_partition_esp_otadata_writable(void);
const esp_partition_t *od_partition_esp_ota(const esp_partition_t *running,
                                             const esp_partition_t *next);
#endif
typedef enum {
    OD_ESP_SETTINGS_READY,
    OD_ESP_SETTINGS_ABSENT,
    OD_ESP_SETTINGS_INVALID,
} od_esp_settings_state_t;

bool od_partition_esp_nvs_writable(void);
od_esp_settings_state_t od_partition_esp_settings_state(void);

#ifdef __cplusplus
}
#endif

#endif
