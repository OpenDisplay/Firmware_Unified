#ifndef OD_FLASH_RELOAD_H
#define OD_FLASH_RELOAD_H

#include <string.h>

#include "od_board.h"
#include "od_caps.h"
#ifdef CONFIG_OD_CARRIER_NOR
#include "od_carrier_nor.h"
#endif
#if OD_CAP_IMGSTORE
#include "od_cmd_flash.h"
#endif
#include "od_flash_record.h"
#include "od_log.h"
#include "od_rail.h"
#include "opendisplay_config_parser.h"

/* Put a configured external SPI NOR flash into deep power-down after every
 * config load (matches nRF52840 Firmware powerDownExternalFlashFromConfig). */
static inline void od_flash_powerdown_from_config(const struct od_config *cfg)
{
	if (!cfg->loaded) {
		return;
	}
	const struct FlashConfig *fc = od_nor_record_select(cfg->flash_configs,
							   cfg->flash_config_count, NULL);
	if (fc == NULL || fc->mosi_pin == 0xFFu || fc->sck_pin == 0xFFu || fc->cs_pin == 0xFFu) {
		return;
	}
	od_log_info("flash powerdown MOSI=%u SCK=%u CS=%u MISO=%u WP=%u HOLD=%u",
		    fc->mosi_pin, fc->sck_pin, fc->cs_pin,
		    fc->miso_pin, fc->wp_pin, fc->hold_pin);
	od_board_flash_powerdown(fc->mosi_pin, fc->sck_pin, fc->cs_pin,
				 fc->miso_pin, fc->wp_pin, fc->hold_pin);
}

static inline void od_flash_reload_config(struct od_config *cfg)
{
#ifdef CONFIG_OD_CARRIER_NOR
	/* The session was admitted against the config being replaced. */
	od_carrier_nor_abort();
#endif
	if (!loadGlobalConfig(cfg)) {
		memset(cfg, 0, sizeof(*cfg));
	}
	od_flash_powerdown_from_config(cfg);
	od_rail_park_carrier_pins();
#if OD_CAP_IMGSTORE
	od_flash_store_mount();
#endif
}

#endif
