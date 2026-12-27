#ifndef OD_FLASH_SPI_TEST_H
#define OD_FLASH_SPI_TEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef unsigned NRF_GPIO_Type;
extern NRF_GPIO_Type ports[2];
#define NRF_P0 (&ports[0])
#define NRF_P1 (&ports[1])
#define NRF_SPIM1 1u
#define NRF_SPIM_FREQ_8M 8000000u
#define NRF_SPIM_BIT_ORDER_MSB_FIRST 0u
#define NRF_SPIM_MODE_0 0u
#define NRF_SPIM_PIN_NOT_CONNECTED UINT32_MAX
#define __DMB() ((void)0)
#define IS_ENABLED(setting) 0
void od_test_spim_reset(void);
typedef enum { NRF_SPIM_EVENT_END, NRF_SPIM_EVENT_STOPPED } nrf_spim_event_t;
enum { NRF_SPIM_TASK_START, NRF_SPIM_TASK_STOP };

bool nrf52_errata_58(void);
uint32_t k_uptime_get_32(void);
void nrf_gpio_port_out_set(NRF_GPIO_Type *port, uint32_t mask);
void nrf_gpio_port_out_clear(NRF_GPIO_Type *port, uint32_t mask);
uint32_t nrf_gpio_port_in_read(NRF_GPIO_Type *port);
bool nrf_dma_accessible_check(unsigned instance, const void *ptr);
void nrf_spim_pins_set(unsigned instance, uint32_t sck, uint32_t mosi, uint32_t miso);
void nrf_spim_configure(unsigned instance, unsigned mode, unsigned order);
void nrf_spim_frequency_set(unsigned instance, unsigned hz);
void nrf_spim_orc_set(unsigned instance, uint8_t value);
void nrf_spim_enable(unsigned instance);
bool nrf_spim_enable_check(unsigned instance);
void nrf_spim_disable(unsigned instance);
void nrf_spim_tx_buffer_set(unsigned instance, const uint8_t *data, size_t n);
void nrf_spim_rx_buffer_set(unsigned instance, uint8_t *data, size_t n);
size_t nrf_spim_tx_amount_get(unsigned instance);
size_t nrf_spim_rx_amount_get(unsigned instance);
bool nrf_spim_event_check(unsigned instance, nrf_spim_event_t event);
void nrf_spim_event_clear(unsigned instance, nrf_spim_event_t event);
void nrf_spim_task_trigger(unsigned instance, unsigned task);

#endif
