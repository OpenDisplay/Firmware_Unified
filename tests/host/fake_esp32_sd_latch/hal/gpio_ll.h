#pragma once
#include <stdint.h>

#define GPIO_LL_GET_HW(port) ((void *)(uintptr_t)(port))

#ifdef __cplusplus
extern "C" {
#endif
void gpio_ll_clear_intr_status(void *gpio, uint32_t mask);
void gpio_ll_clear_intr_status_high(void *gpio, uint32_t mask);
#ifdef __cplusplus
}
#endif
