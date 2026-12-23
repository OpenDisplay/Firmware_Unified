/* od_om66_led.c -- the config's LEDs (packet 0x21), driven by the shared CMD_LED_ACTIVATE runner
 * (od_led).
 *
 * The runner is serviced from the superloop, and from the panel bus's waits, so a pattern goes on
 * through a refresh. Between steps a timer ends the idle wait, so the chip can sleep: the pins
 * hold their levels. */
#include "od_om66_target.h"

#include "od_config.h"
#include "od_hal_time.h"
#include "od_led.h"
#include "od_led_app.h"

#include "evt.h"
#include "evt_timer.h"

#include <string.h>

#define FLAG_INVERT(channel) (1u << (channel))

static evt_timer_t s_wake;
static bool s_running;
static uint32_t s_due;

static struct LedConfig *led_instance(uint8_t instance)
{
    /* The runner's pattern and mode nibble live in the parsed config's reserved bytes. */
    struct od_config *c = od_om66_config_loaded() ? (struct od_config *)od_om66_config() : NULL;

    return (c == NULL || instance >= c->led_count) ? NULL : &c->leds[instance];
}

/* ---- od_led_app ---- */

void od_led_app_write(uint8_t pin_cfg, bool level_high)
{
    od_om66_pin_level(pin_cfg, level_high);
}

uint8_t od_led_app_mode(uint8_t instance)
{
    const struct LedConfig *led = led_instance(instance);

    return led == NULL ? 0u : (uint8_t)(led->reserved[0] & 0x0Fu);
}

void od_led_app_finished(uint8_t instance)
{
    struct LedConfig *led = led_instance(instance);

    if (led != NULL) {
        led->reserved[0] = 0u;
    }
}

/* ---- the target side ---- */

static void wake(evt_timer_t *timer, void *param)
{
    (void)timer;
    (void)param; /* its interrupt is the point: it ends the wait */
}

static void halt(void)
{
    if (s_running) {
        evt_timer_del(&s_wake);
        s_running = false;
    }
}

void od_om66_led_init(void)
{
    const struct LedConfig *led;

    halt();
    (void)od_led_stop(0u, false);
    for (uint8_t i = 0; (led = led_instance(i)) != NULL; i++) {
        const uint8_t pins[] = { led->led_1_r, led->led_2_g, led->led_3_b, led->led_4 };

        for (uint8_t ch = 0; ch < sizeof pins; ch++) {
            od_om66_pin_output(pins[ch], (led->led_flags & FLAG_INVERT(ch)) != 0u);
        }
    }
}

int od_om66_led_activate(uint8_t instance, const uint8_t *pattern, uint16_t len)
{
    struct LedConfig *led = led_instance(instance);
    struct od_led_pins pins;

    if (led == NULL) {
        return 2;
    }
    if (pattern != NULL && len >= OD_LED_PATTERN_LEN) {
        memcpy(led->reserved, pattern, OD_LED_PATTERN_LEN);
    }
    pins.r = led->led_1_r;
    pins.g = led->led_2_g;
    pins.b = led->led_3_b;
    pins.flags = led->led_flags;
    halt();
    if (od_led_activate(instance, &pins, led->reserved, od_hal_uptime_ms()) != 0) {
        /* A mode other than "run" stops the current pattern and is a success on the wire. */
        (void)od_led_stop(0u, false);
        return 0;
    }
    s_running = true;
    s_due = od_hal_uptime_ms();
    od_om66_led_service();
    return 0;
}

int od_om66_led_stop(uint8_t instance, bool instance_given)
{
    const int rc = od_led_stop(instance, instance_given);

    if (rc == 0) {
        halt();
    }
    return rc;
}

void od_om66_led_service(void)
{
    const uint32_t now = od_hal_uptime_ms();
    uint32_t delay;

    if (!s_running || (int32_t)(now - s_due) < 0) {
        return;
    }
    delay = od_led_service(now);
    if (delay == OD_LED_IDLE) {
        halt();
        return;
    }
    s_due = now + delay;
    (void)evt_timer_set(&s_wake, delay, EVT_TIMER_ONE_SHOT, wake, NULL);
}
