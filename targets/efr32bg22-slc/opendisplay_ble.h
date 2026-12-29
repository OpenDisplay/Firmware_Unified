#ifndef OPENDISPLAY_BLE_H
#define OPENDISPLAY_BLE_H

#include "sl_bt_api.h"
#include "opendisplay_runtime.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void opendisplay_ble_on_boot(uint8_t advertising_set_handle);

const struct GlobalConfig *opendisplay_get_global_config(void);

void opendisplay_ble_reload_config_from_nvm(void);

/* The stored config was rewritten by the SEC2 policy: reload it at the next loop pass (or, at
 * boot, right after od_security_boot). */
void opendisplay_ble_config_changed(void);

/* Erase every image-store slot, mounting the store first if needed (factory reset R5a). */
bool opendisplay_ble_erase_images(void);

void opendisplay_ble_on_event(sl_bt_msg_t *evt);
void opendisplay_ble_process(void);
bool opendisplay_ble_claim_reserved(void);
/* Stop or resume connectable OpenDisplay advertising (the finding-network sets are untouched).
 * Used around work that blocks the superloop, so no peer can open a link the host cannot serve. */
void opendisplay_ble_set_connectable(bool connectable);
/* Whether the boot screen has yet to be drawn, for a start after a brown-out. */
void opendisplay_ble_boot_screen_due(bool due);
/* A drawing begins. While the boot screen is due, a start after a brown-out has only a few tries. */
void opendisplay_ble_boot_screen_try(void);
void opendisplay_ble_schedule_dfu(void);
/* A write to the OpenDisplay characteristic was dispatched: the running image serves GATT. */
void opendisplay_ble_health_served(void);
void opendisplay_ble_schedule_deep_sleep(void);
/* The host sent an accepted command: the time limit of the link starts again. */
void opendisplay_ble_stamp_activity(void);

uint16_t opendisplay_ble_get_app_version(void);
uint8_t opendisplay_ble_get_app_version_patch(void);

void opendisplay_ble_copy_msd_bytes(uint8_t out[16]);

/* Tag I/O is shared/core/od_nfc_app.h's, implemented in opendisplay_ble.c. */

#ifdef __cplusplus
}
#endif

#endif
