/* od_carrier_pins.c -- see od_carrier_pins.h. */
#include "od_carrier_pins.h"

#include "od_gpio.h"

const struct od_board_carrier_nor *od_carrier_pins_declared(const struct od_config *cfg)
{
	if (cfg == NULL || !cfg->loaded) {
		return NULL;
	}
	return od_board_carrier_nor(cfg->manufacturer_data.manufacturer_id,
				    cfg->manufacturer_data.board_type);
}

void od_carrier_pins_park(const struct od_board_carrier_nor *nor)
{
	if (nor == NULL) {
		return;
	}
	od_gpio_park_hard(nor->cs);
	od_gpio_park_hard(nor->sck);
	od_gpio_park_hard(nor->miso);
	od_gpio_park_hard(nor->mosi);
}
