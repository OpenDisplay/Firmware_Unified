/* Boot and main loop. The order follows targets/telink-tlsr/src/main.c: the stored config and
 * the SEC2 boot policy come before the radio, so the first advertisement already carries the
 * device state. */
#include "od_om66_sdk.h"

#include "od_om66_ble.h"
#include "od_om66_mac.h"
#include "od_om66_target.h"

#include "od_cfg_index.h"
#include "od_claim_mode.h"
#include "od_hal_log.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "od_sec2_app.h"

#include "evt.h"
#ifdef OD_OM66_OTA
#include "ota/service.h"
#endif

int main(void)
{
    struct od_security_boot_report rep;
    uint8_t mac[6];
    bool loaded;

    od_om66_hal_boot();
    od_om66_board_idle();
    od_hal_log_open();
    od_log_init();
    od_log_info("om6626 boot, OpenDisplay %d.%d.%d", OD_FW_MAJOR, OD_FW_MINOR, OD_FW_PATCH);

    loaded = od_om66_config_load();
    od_security_boot(od_sec2_app_security(), loaded, false, &rep);
    od_log_info("config %s", loaded ? "loaded" : "absent");
    (void)od_cfg_index_build();
    od_om66_display_init();
    od_om66_button_init();
    od_om66_buzzer_init();
    od_om66_led_init();
    od_om66_imgstore_mount();
    od_om66_display_request_boot();
    od_om66_action_reload(true);

    od_om66_mac(mac);
    od_log_info("address %02X:%02X:%02X:%02X:%02X:%02X", mac[5], mac[4], mac[3], mac[2], mac[1],
                mac[0]);
    if (!od_om66_ble_init(mac)) {
        od_log_error("BLE stack init failed");
    }
    od_om66_sleep_init();
    __enable_irq();

    for (;;) {
        od_om66_feed_watchdog();
        evt_schedule();
        od_om66_button_poll();
        od_om66_buzzer_service();
        od_om66_led_service();
        od_claim_mode_tick();
        od_om66_ble_loop(od_hal_uptime_ms());
#ifdef OD_OM66_OTA
        if (om_ota_active()) continue;
#endif
        od_om66_action_service();
        od_om66_display_service();
        od_om66_sleep_service(od_hal_uptime_ms());
    }
}
