#ifndef TEST_NORDIC_RECOVERY_NRF_GPIO_H
#define TEST_NORDIC_RECOVERY_NRF_GPIO_H

#include <stdint.h>

typedef struct {
    uint32_t pins;
} NRF_GPIO_Type;

extern NRF_GPIO_Type fake_nrf_p0, fake_nrf_p1;
#define NRF_P0 (&fake_nrf_p0)
#define NRF_P1 (&fake_nrf_p1)

static inline void nrf_gpio_port_out_set(NRF_GPIO_Type *port, uint32_t pins)
{
    port->pins |= pins;
}

static inline void nrf_gpio_port_out_clear(NRF_GPIO_Type *port, uint32_t pins)
{
    port->pins &= ~pins;
}

static inline uint32_t nrf_gpio_port_in_read(const NRF_GPIO_Type *port)
{
    return port->pins;
}

#endif
