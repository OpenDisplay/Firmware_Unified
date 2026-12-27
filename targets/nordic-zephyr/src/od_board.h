#ifndef OD_BOARD_H
#define OD_BOARD_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

const char *od_board_name(void);
void od_board_early_init(void);
void od_board_prepare_epd_rail(void);
bool od_board_epd_requires_cold_cycle(void);
bool od_board_epd_pin_reserved(uint8_t port, uint8_t pin);
/* A SPI NOR fitted on the carrier and powered from the switched panel rail, not from the
 * module's always-on supply. Absolute pin codes. `rail` is the rail's enable pin; the config's
 * pwr_pin must name it before the part is used. */
struct od_board_carrier_nor {
	uint8_t rail;
	uint8_t cs;
	uint8_t sck;
	uint8_t miso;
	uint8_t mosi;
};

/* The carrier flash of the board a config's ManufacturerData names; NULL when it has none. */
const struct od_board_carrier_nor *od_board_carrier_nor(uint16_t manufacturer_id,
							 uint8_t board_type);
bool od_board_spim_pin_ok(uint8_t sck_port, uint8_t sck_pin,
			  uint8_t mosi_port, uint8_t mosi_pin);
#ifdef CONFIG_OD_PLATFORM_NRF52840
/* SPIM1 retained its pins after reset. GPIO flash commands must also stop. */
bool od_board_flash_bus_faulted(void);
#endif
/* Deep-power-down (0xB9) then park SPI lines. miso/wp/hold may be 0 or 0xFF to skip. */
void od_board_flash_powerdown(uint8_t mosi_cfg, uint8_t sck_cfg, uint8_t cs_cfg,
			      uint8_t miso_cfg, uint8_t wp_cfg, uint8_t hold_cfg);

#ifdef __cplusplus
}
#endif

#endif
