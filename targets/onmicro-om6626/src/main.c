/* Boot and main loop. */
#include "od_om66_sdk.h"
#include "od_om66_target.h"

#include "od_hal_log.h"
#include "od_hal_time.h"
#include "od_log.h"

int main(void)
{
    uint32_t next = 0u;

    od_om66_hal_boot();
    od_hal_log_open();
    od_log_init();
    od_log_info("om6626 boot, OpenDisplay %d.%d.%d", OD_FW_MAJOR, OD_FW_MINOR, OD_FW_PATCH);

    for (;;) {
        od_om66_feed_watchdog();
        if ((int32_t)(od_hal_uptime_ms() - next) >= 0) {
            od_log_info("om6626 up %lu", (unsigned long)od_hal_uptime_ms());
            next += 1000u;
        }
    }
}
