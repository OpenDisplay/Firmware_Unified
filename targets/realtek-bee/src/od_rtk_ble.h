/* BLE on the Realtek upper stack: advertising, the OpenDisplay GATT service 0x2446 and the
 * pipe. Stack callbacks run in the app task (gap_handle_msg) and only copy and flag;
 * od_rtk_ble_loop() acts, after each message the task handles. */
#ifndef OD_RTK_BLE_H
#define OD_RTK_BLE_H

#include <stdbool.h>
#include <stdint.h>

#include "app_msg.h"
#include "profile_server.h"

/* Before gap_start_bt_stack(): GAP parameters, the advertising set and the GATT service. */
void od_rtk_ble_init(void);
/* An IO_MSG_TYPE_BT_STATUS message from the app task. */
void od_rtk_ble_handle_gap_msg(T_IO_MSG *msg);
/* Once per app-task wake. Returns how long the task may block before the next call, in ms. */
uint32_t od_rtk_ble_loop(uint32_t now_ms);

/* Nothing on the radio side wants the CPU: no link, nothing queued, no claim. */
bool od_rtk_ble_idle(void);


/* Rebuild the MSD and the advertising payload (config change, state change). */
void od_rtk_ble_refresh_adv(void);
void od_rtk_ble_copy_msd(uint8_t out[16]);

/* Close the link if `tag` still owns it. */
void od_rtk_ble_close(uint32_t tag);

#endif /* OD_RTK_BLE_H */
