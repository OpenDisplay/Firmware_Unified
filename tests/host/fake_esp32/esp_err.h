#ifndef FAKE_ESP_ERR_H
#define FAKE_ESP_ERR_H
#include "fake_esp32.h"
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_INVALID_RESPONSE 0x108
#define ESP_ERR_INVALID_CRC 0x109
#ifdef __cplusplus
extern "C" {
#endif
const char *esp_err_to_name(esp_err_t rc);
#ifdef __cplusplus
}
#endif
#endif
