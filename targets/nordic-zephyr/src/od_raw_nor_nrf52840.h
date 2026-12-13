#ifndef OD_RAW_NOR_NRF52840_H
#define OD_RAW_NOR_NRF52840_H

#include "od_hal_spi.h"

/* Lease the soldered module NOR only from the loop thread with the image store offline. */
void od_nrf52840_nor_bind_loop_thread(void);
const od_hal_spi_pins_t *od_nrf52840_nor_claim(void);
bool od_nrf52840_nor_bus_acquire(void);
void od_nrf52840_nor_bus_release(void);
bool od_nrf52840_nor_bus_owned(void);
bool od_nrf52840_nor_board_id(uint8_t id[8]);
void od_nrf52840_nor_yield(void);

#endif
