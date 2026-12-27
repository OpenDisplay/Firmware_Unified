#pragma once
#include "esp_err.h"

#define CONFIG_FREERTOS_NUMBER_OF_CORES 2

#ifdef __cplusplus
extern "C" {
#endif
esp_err_t esp_ipc_call_blocking(uint32_t cpu, void (*function)(void *), void *arg);
#ifdef __cplusplus
}
#endif
