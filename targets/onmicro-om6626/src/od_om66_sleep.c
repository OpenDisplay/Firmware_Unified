/* od_om66_sleep.c -- idle power: the SDK power manager, called from the superloop.
 *
 * Between advertising events the loop has nothing to do. With the link down and nothing
 * pending it hands the wait to pm_power_manage(): the BLE baseband, the PMU timer and the
 * calibration driver each say how long they can be left alone, and the chip either light-sleeps
 * (32 kHz clock on, RAM kept, woken by the PMU timer or a wake pin) or just gates the CPU clock.
 *
 * Kept deliberately narrow for now:
 *   - with a central connected, only when nothing is queued in either direction; the stack then
 *     wakes the chip for each connection event (OD_OM66_CONN_IDLE);
 *   - never during an OTA, a panel job, a melody, claim mode, or with a button held;
 *   - light sleep only after OD_OM66_SLEEP_GRACE_MS of uptime, so a power cycle always gives
 *     a fully awake window in which a bad build can be replaced over BLE. That window also
 *     covers the power-cycle gesture count (od_claim_mode, T_CLEAR = 10 s).
 * An event timer bounds every wait, which keeps the watchdog fed and the loop's own timers
 * running: 100 ms while only the CPU clock is gated (claim mode and the power-cycle count tick
 * at that rate), 4 s in light sleep, where each advertising event already runs the loop once
 * and a wake costs about 3 uC. The buttons are PMU wake pins on both edges, so a press is seen
 * at once. */
#include "od_om66_sdk.h"

#include "od_om66_ble.h"
#include "od_om66_target.h"

#include "od_claim_mode.h"
#include "od_hal_time.h"

#include "evt.h"
#include "evt_timer.h"
#include "pm.h"

#ifdef OD_OM66_OTA
#include "ota/service.h"
#endif

/* OD_OM66_LIGHT_SLEEP=0 (CMake option of the same name) keeps every wait at CPU clock gating:
 * about 0.5 mA idle instead of about 25 uA on the SlideTag. */
#ifndef OD_OM66_LIGHT_SLEEP
#define OD_OM66_LIGHT_SLEEP 1
#endif
/* With a central connected and nothing queued either way: 0 keeps the loop spinning, 1 gates the
 * CPU clock until the next interrupt, 2 also allows light sleep between connection events. */
#ifndef OD_OM66_CONN_IDLE
#define OD_OM66_CONN_IDLE 2
#endif
#ifndef OD_OM66_SLEEP_GRACE_MS
#define OD_OM66_SLEEP_GRACE_MS 30000u
#endif
#define OD_OM66_IDLE_TICK_MS 100u
#define OD_OM66_SLEEP_TICK_MS 4000u

static evt_timer_t s_tick;
static uint32_t s_tick_ms;

static void tick(evt_timer_t *timer, void *param)
{
    (void)timer;
    (void)param; /* its interrupt is the point: it ends the wait */
}

static void tick_every(uint32_t ms)
{
    if (ms != s_tick_ms && evt_timer_set(&s_tick, ms, EVT_TIMER_REPEAT, tick, NULL)) {
        s_tick_ms = ms;
    }
}

void od_om66_sleep_wake_pins(void)
{
    const uint32_t wake = od_om66_button_pin_mask();

    drv_pmu_wakeup_pin_set(~wake, PMU_PIN_WAKEUP_DISABLE);
    if (wake != 0u) {
        drv_pmu_wakeup_pin_set(wake, PMU_PIN_WAKEUP_RISING_FAILING_EDGE);
    }
}

void od_om66_sleep_init(void)
{
    pm_sleep_enable(false);
    od_om66_sleep_wake_pins();
    tick_every(OD_OM66_IDLE_TICK_MS);
}

/* The cycle counter that times od_hal_delay_us lives in the core, which a sleep powers down. */
static void cyccnt_restore(void)
{
    if ((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) == 0u) {
        CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
        DWT->CYCCNT = 0u;
        DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    }
}

static evt_timer_t s_wait;

/* A wait inside a panel pass (BUSY polls, settle delays): the panel needs nothing from the CPU
 * meanwhile, and a refresh is 30 s of them. The pins hold their levels through a light sleep,
 * the BLE stack wakes itself for its events and the caller runs them after each slice. Short
 * waits, and any with a tone playing (its PWM timer stops in sleep), stay a timed loop. With a
 * central connected, or inside the boot grace, only the CPU clock is gated. */
void od_om66_sleep_wait_ms(uint32_t ms)
{
    const uint32_t start = od_hal_uptime_ms();

    if (ms < 5u || od_om66_buzzer_running()) {
        od_hal_delay_us(ms * 1000u);
        return;
    }
    if (!evt_timer_set(&s_wait, ms, EVT_TIMER_ONE_SHOT, tick, NULL)) {
        od_hal_delay_us(ms * 1000u);
        return;
    }
    while ((uint32_t)(od_hal_uptime_ms() - start) < ms) {
        pm_sleep_enable(OD_OM66_LIGHT_SLEEP && !od_om66_ble_connected() &&
                        start >= OD_OM66_SLEEP_GRACE_MS && !od_claim_mode_active() &&
                        !od_om66_button_any_pressed());
        OM_CRITICAL_BEGIN();
        if (evt_get_all() == 0u) {
            pm_power_manage();
        }
        OM_CRITICAL_END();
        cyccnt_restore();
        evt_schedule();
    }
    evt_timer_del(&s_wait);
    pm_sleep_enable(false);
}

void od_om66_sleep_service(uint32_t now_ms)
{
    const bool connected = od_om66_ble_connected();

    if (!od_om66_ble_idle() || !od_om66_display_idle() || od_om66_buzzer_running()) {
        return;
    }
    if (connected && OD_OM66_CONN_IDLE == 0) {
        return;
    }
#ifdef OD_OM66_OTA
    if (om_ota_active()) {
        return;
    }
#endif
    {
        const bool sleep = OD_OM66_LIGHT_SLEEP && now_ms >= OD_OM66_SLEEP_GRACE_MS &&
                           !od_claim_mode_active() && !od_om66_button_any_pressed() &&
                           (!connected || OD_OM66_CONN_IDLE == 2);

        pm_sleep_enable(sleep);
        tick_every(sleep ? OD_OM66_SLEEP_TICK_MS : OD_OM66_IDLE_TICK_MS);
    }

    OM_CRITICAL_BEGIN();
    if (evt_get_all() == 0u) {
        pm_power_manage();
    }
    OM_CRITICAL_END();

    cyccnt_restore();
}
