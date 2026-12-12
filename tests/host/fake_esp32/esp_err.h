#ifndef FAKE_ESP_ERR_H
#define FAKE_ESP_ERR_H
#include "fake_esp32.h"
#ifdef __cplusplus
extern "C" {
#endif
const char *esp_err_to_name(esp_err_t rc);
#ifdef __cplusplus
}
#endif
#endif
