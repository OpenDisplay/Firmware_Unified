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

#endif /* OD_OM66_BLE_H */
