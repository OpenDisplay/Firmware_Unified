#ifndef OPENDISPLAY_BLE_H
#define OPENDISPLAY_BLE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct od_config;

void opendisplay_ble_init(void);
void opendisplay_ble_process(void);
bool opendisplay_ble_claim_reserved(void);
void opendisplay_ble_advertising_tick(void);
bool opendisplay_ble_is_connected(void);
/* Any thread. The link is in use: its time limit without a command starts again. */
void opendisplay_ble_stamp_activity(void);
bool opendisplay_ble_advertising_active(void);
/* True while od_adv_process() still has a step to take toward the wanted advertiser state (a
 * stop, a payload install or a start). Each opendisplay_ble_process() pass takes one step, so an
 * idle wait must keep passes short until this clears or the advertiser stays off air. */
bool opendisplay_ble_advertising_settling(void);

const struct od_config *opendisplay_get_global_config(void);
void opendisplay_ble_reload_config_from_nvm(void);

/* The SEC2 policy rewrote the stored config: reload it at the next security tick (or, at boot,
 * right after od_security_boot). */
void opendisplay_ble_config_changed(void);

/* Factory reset R5b: delete every bond once the BT stack and settings are up. */
void opendisplay_ble_request_unpair_all(void);

/* Every main-loop pass: claim mode and the boot-history clock (od_claim_mode_tick). */
void opendisplay_ble_security_tick(void);

uint16_t opendisplay_ble_get_app_version(void);
uint8_t opendisplay_ble_get_app_version_patch(void);
void opendisplay_ble_copy_msd_bytes(uint8_t out[16]);
void opendisplay_ble_update_msd(bool refresh_advertising);
void opendisplay_ble_set_dynamic_byte(uint8_t index, uint8_t value);
float opendisplay_ble_get_chip_temperature(void);
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
/* Samples the die now (after bt_enable()) and returns it; -999 when the sensor gives nothing. */
float opendisplay_ble_read_chip_temperature(void);
#endif

const struct od_bc_controller *opendisplay_ble_reservation(void);
uint16_t opendisplay_ble_pipe_mtu(uint32_t tag);
/* Called with scheduler locked after checking the live subscribed connection. */
int opendisplay_ble_pipe_notify(const uint8_t *data, uint16_t len);

/* Low 24 bits of the advertised identity -- the "xxxxxx" in OD<xxxxxx>. Boards differ in
 * which FICR word this comes from, so every consumer must call this rather than re-derive it.
 * NOT the session-auth device id, which is a different word by contract. */
uint32_t opendisplay_ble_chip_id_last24(void);

void opendisplay_ble_schedule_dfu(void);
void opendisplay_ble_schedule_deep_sleep(void);
/* Tag I/O is shared/core/od_nfc_app.h's, implemented in opendisplay_nfc.c. */

#ifdef __cplusplus
}
#endif

#endif
