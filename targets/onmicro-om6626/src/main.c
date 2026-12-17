/* Boot and main loop. */
#include "od_om66_sdk.h"
#include "od_om66_target.h"
#include "od_om66_ble.h"
#include "od_om66_mac.h"

#include "evt.h"

#include "od_hal_log.h"
#include "od_hal_time.h"
#include "od_log.h"

int main(void)
{
    uint32_t next = 0u;
    uint8_t mac[6];

    od_om66_hal_boot();
    od_hal_log_open();
    od_log_init();
    od_log_info("om6626 boot, OpenDisplay %d.%d.%d", OD_FW_MAJOR, OD_FW_MINOR, OD_FW_PATCH);
    od_om66_mac(mac);
    od_log_info("address %02X:%02X:%02X:%02X:%02X:%02X", mac[5], mac[4], mac[3], mac[2], mac[1],
                mac[0]);
    if (!od_om66_ble_init(mac)) {
        od_log_error("BLE stack init failed");
    }
    __enable_irq();

    for (;;) {
        od_om66_feed_watchdog();
        evt_schedule();
        od_om66_ble_loop(od_hal_uptime_ms());
        if ((int32_t)(od_hal_uptime_ms() - next) >= 0) {
            od_log_info("om6626 up %lu%s", (unsigned long)od_hal_uptime_ms(),
                        od_om66_ble_connected() ? " connected" : "");
            next += 10000u;
        }
    }
}
