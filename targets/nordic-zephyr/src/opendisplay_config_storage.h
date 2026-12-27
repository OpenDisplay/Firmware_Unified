#ifndef OPENDISPLAY_CONFIG_STORAGE_H
#define OPENDISPLAY_CONFIG_STORAGE_H

#include <stdbool.h>
#include <stdint.h>

#include "od_config_asm.h" /* OD_CONFIG_MAX_SIZE, defined there and overridden per target by shared/profiles.cmake */

/*
 * The stored record is [magic4][version4][crc4][data_len4][data[len]] = 16 + len
 * bytes, saved as a single Zephyr settings/NVS item. A replacement must
 * fit alongside the live record, security settings and Bluetooth bonds.
 * A config within the BLE upload limit can still exceed available space.
 */

bool initConfigStorage(void);

bool saveConfig(uint8_t *config_data, uint32_t len);

bool loadConfig(uint8_t *config_data, uint32_t *len);

bool clearStoredConfig(void);

/* The record workspace saveConfig uses, lent to the SEC2 policy (od_claim_app_workspace). */
uint8_t *opendisplay_config_workspace(uint32_t *cap);

#endif
