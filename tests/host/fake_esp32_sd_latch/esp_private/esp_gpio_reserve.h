#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
uint64_t esp_gpio_reserve(uint64_t mask);
uint64_t esp_gpio_revoke(uint64_t mask);
bool esp_gpio_is_reserved(uint64_t mask);
#ifdef __cplusplus
}
#endif
