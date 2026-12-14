/* od_carrier_pins -- the carrier flash a loaded config's ManufacturerData names
 * (od_board_carrier_nor()), and parking its four SPI pins. The config is trusted: nothing here
 * checks what else it puts on those pins. */
#ifndef OD_CARRIER_PINS_H
#define OD_CARRIER_PINS_H

#include <stdbool.h>
#include <stddef.h>

#include "od_board.h"
#include "od_config.h"

/* Only nRF52840 boards declare a carrier flash; elsewhere these compile to nothing. */
#if !defined(OD_CARRIER_PINS) && defined(CONFIG_OD_PLATFORM_NRF52840)
#define OD_CARRIER_PINS 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if OD_CARRIER_PINS
/* The carrier flash of the board a loaded `cfg` names; NULL when none, or cfg is NULL or not
 * loaded (a failed load can leave a partial ManufacturerData). */
const struct od_board_carrier_nor *od_carrier_pins_declared(const struct od_config *cfg);

/* Disconnect the four SPI pins of `nor` through PIN_CNF (od_gpio_park_hard). NULL: no-op. */
void od_carrier_pins_park(const struct od_board_carrier_nor *nor);
#else
static inline const struct od_board_carrier_nor *
od_carrier_pins_declared(const struct od_config *cfg)
{
	(void)cfg;
	return NULL;
}

static inline void od_carrier_pins_park(const struct od_board_carrier_nor *nor)
{
	(void)nor;
}
#endif

#ifdef __cplusplus
}
#endif

#endif
