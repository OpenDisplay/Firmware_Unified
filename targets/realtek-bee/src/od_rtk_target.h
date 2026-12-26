/* Target-internal interfaces between this target's own files. */
#ifndef OD_RTK_TARGET_H
#define OD_RTK_TARGET_H

#include <stdbool.h>
#include <stdint.h>

struct od_config;

/* od_rtk_cmd.c: the parsed config and the one config workspace. */
bool od_rtk_config_load(void);
const struct od_config *od_rtk_config(void);
/* The parsed config, writable for the LED runner's mode nibble; NULL when none is loaded. */
struct od_config *od_rtk_config_rw(void);
bool od_rtk_config_loaded(void);
void od_rtk_config_reload(void);
void od_rtk_cmd_reset(void);
uint8_t *od_rtk_config_workspace(uint32_t *cap);
bool od_rtk_config_assembling(void);

/* main.c: wake the app task for one loop pass; callable from an interrupt. */
void od_rtk_app_kick(void);

/* od_rtk_board.c: the unused NOR and NFC parts to their lowest-current state, once at boot. */
void od_rtk_board_idle_init(void);


/* od_rtk_led.c */
void od_rtk_led_init(void);
/* Advance a running pattern; ms until the next call, or OD_LED_IDLE. */
uint32_t od_rtk_led_service(uint32_t now_ms);

/* od_rtk_hal.c */
/* The updater's install request, read once and cleared (od_rtk_install.c). */
bool od_rtk_hal_install_take(uint32_t *len, uint8_t sha[32]);
void od_rtk_hal_boot(void);
/* The public address, least significant byte first; false until the stack has reported it. */
bool od_rtk_mac(uint8_t mac[6]);
void od_rtk_mac_set(const uint8_t mac[6]);
float od_rtk_chip_temperature_c(void);
uint16_t od_rtk_battery_mv(void);

/* od_rtk_ble.c: a BLE claim owns the panel and the shared buffers. */
bool od_rtk_ble_claim_reserved(void);

/* od_rtk_display.c */
void od_rtk_display_init(void);
/* Draw the boot screen once the app task is free (at boot). */
void od_rtk_display_request_boot(void);
/* The config changed: draw the boot screen again with it. */
void od_rtk_display_config_changed(void);
/* From the app task loop: runs a pending boot screen when nothing else holds the panel. */
void od_rtk_display_service(void);
/* No boot screen pending and no transfer on the panel. */
bool od_rtk_display_idle(void);

#endif /* OD_RTK_TARGET_H */
