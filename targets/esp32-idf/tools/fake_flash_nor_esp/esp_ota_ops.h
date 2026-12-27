#pragma once
#include "esp_partition.h"
#include "esp_app_desc.h"

using esp_ota_handle_t = int;
enum esp_ota_img_states_t { ESP_OTA_IMG_VALID, ESP_OTA_IMG_PENDING_VERIFY };
constexpr int OTA_WITH_SEQUENTIAL_WRITES = -1;
const esp_partition_t *esp_ota_get_running_partition();
const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *);
inline const esp_partition_t *esp_ota_get_boot_partition() { return esp_ota_get_running_partition(); }
inline int esp_ota_get_state_partition(const esp_partition_t *, esp_ota_img_states_t *state)
{
    *state = ESP_OTA_IMG_PENDING_VERIFY;
    return ESP_OK;
}
inline bool esp_ota_check_rollback_is_possible() { return true; }
int esp_ota_mark_app_invalid_rollback();
inline int esp_ota_get_partition_description(const esp_partition_t *, esp_app_desc_t *desc)
{
    *desc = *esp_app_get_description();
    return ESP_OK;
}
int esp_partition_get_sha256(const esp_partition_t *, uint8_t *);
int esp_ota_begin(const esp_partition_t *, int, esp_ota_handle_t *);
int esp_ota_write(esp_ota_handle_t, const void *, size_t);
inline int esp_ota_abort(esp_ota_handle_t) { return ESP_OK; }
inline int esp_ota_end(esp_ota_handle_t) { return ESP_OK; }
int esp_ota_set_boot_partition(const esp_partition_t *);
int esp_ota_mark_app_valid_cancel_rollback();
