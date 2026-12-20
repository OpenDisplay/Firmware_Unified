#pragma once

#include "fake_esp32.h"

typedef unsigned nvs_handle_t;
enum { ESP_ERR_NVS_NOT_FOUND = 0x1102, ESP_ERR_NVS_TYPE_MISMATCH = 0x1103,
       ESP_ERR_NVS_INVALID_LENGTH = 0x110c };
enum nvs_open_mode_t { NVS_READONLY, NVS_READWRITE };
#ifndef __cplusplus
typedef enum nvs_open_mode_t nvs_open_mode_t;
#endif

esp_err_t nvs_open(const char *name, enum nvs_open_mode_t mode, nvs_handle_t *handle);
esp_err_t nvs_get_u8(nvs_handle_t handle, const char *key, uint8_t *value);
esp_err_t nvs_set_u8(nvs_handle_t handle, const char *key, uint8_t value);
esp_err_t nvs_commit(nvs_handle_t handle);
void nvs_close(nvs_handle_t handle);
const char *esp_err_to_name(esp_err_t err);
esp_err_t nvs_open_from_partition(const char *part, const char *name, enum nvs_open_mode_t mode,
                                  nvs_handle_t *handle);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *length);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length);
esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key);
