/* om66_sleep_test.c -- when the idle loop hands its wait to the SDK's power manager
 * (targets/onmicro-om6626/src/od_om66_sleep.c). */
#include "od_om66_sdk.h"

#include "od_om66_ble.h"
#include "od_om66_target.h"

#include "od_check.h"
#include "od_claim_mode.h"
#include "od_hal_time.h"

#include "evt.h"
#include "evt_timer.h"
#include "pm.h"

fake_dwt_t fake_dwt;
fake_core_debug_t fake_core_debug;

static bool connected, melody, light_sleep;
static unsigned waits;

void pm_sleep_enable(bool enable) { light_sleep = enable; }
void pm_power_manage(void) { ++waits; }
void evt_schedule(void) {}
uint32_t evt_get_all(void) { return 0u; }
void evt_timer_del(evt_timer_t *timer) { (void)timer; }
void drv_pmu_wakeup_pin_set(uint32_t pin_mask, pmu_pin_wakeup_type_t trigger_type)
{
    (void)pin_mask;
    (void)trigger_type;
}
bool evt_timer_set(evt_timer_t *timer, uint32_t delay, evt_timer_mode_t mode,
                   evt_timer_callback_t callback, void *param)
{
    (void)timer;
    (void)delay;
    (void)mode;
    (void)callback;
    (void)param;
    return true;
}

uint32_t od_hal_uptime_ms(void) { return 0u; }
void od_hal_delay_us(uint32_t us) { (void)us; }
bool od_claim_mode_active(void) { return false; }
bool od_om66_ble_connected(void) { return connected; }
bool od_om66_ble_idle(void) { return true; }
bool od_om66_display_idle(void) { return true; }
bool od_om66_buzzer_running(void) { return melody; }
uint32_t od_om66_button_pin_mask(void) { return 1u << 11; }
bool od_om66_button_any_pressed(void) { return false; }

/* One superloop pass, long after the boot grace: did it wait in the power manager? */
static bool pass_waits(void)
{
    const unsigned before = waits;

    od_om66_sleep_service(60000u);
    return waits != before;
}

int main(void)
{
    od_om66_sleep_init();

    for (int link = 0; link < 2; ++link) {
        connected = link != 0;

        CASE(connected ? "connected" : "advertising");
        CHECK(pass_waits() && light_sleep);
        /* The tone's timer stops in sleep, and its steps are timed by the loop. */
        melody = true;
        CHECK(!pass_waits());
        melody = false;
        CHECK(pass_waits() && light_sleep);
    }
    return OD_CHECK_REPORT("om66_sleep");
}
