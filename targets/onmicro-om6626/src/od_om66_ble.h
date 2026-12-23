/* BLE on the OM6626 ROM stack: the OpenDisplay service, advertising and the radio HAL. */
#ifndef OD_OM66_BLE_H
#define OD_OM66_BLE_H

#include <stdbool.h>
#include <stdint.h>

/* Bring up the controller and host, take mac as the public address, register the 0x2446
 * service and start advertising. false when the stack refused any step. */
bool od_om66_ble_init(const uint8_t mac[6]);

/* From the main loop, after evt_schedule(): advertising cadence and the transmit queue. */
void od_om66_ble_loop(uint32_t now_ms);

bool od_om66_ble_connected(void);

/* Nothing queued, received or in flight on the link. */
bool od_om66_ble_idle(void);

/* The current 16-byte manufacturer data, for CMD_MSD_READ. */
void od_om66_ble_copy_msd(uint8_t out[16]);

/* Rebuild the advertising data soon (a config change, a reboot-flag change). */
void od_om66_ble_refresh_adv(void);
/* From every wait of a panel pass, and once the panel is down again. */
void od_om66_ble_refresh_tick(void);
void od_om66_ble_refresh_done(void);
/* Raise the advert's reboot flag (a config reload) until the next connection. */
void od_om66_ble_flag_reboot(void);

#endif /* OD_OM66_BLE_H */
