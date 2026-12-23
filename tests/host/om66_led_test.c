/* om66_led_test.c -- the config's LEDs: off when nothing runs, and a pattern that wakes the loop
 * for each step (targets/onmicro-om6626/src/od_om66_led.c). */
#include "od_om66_target.h"

#include "od_check.h"
#include "od_config.h"
#include "od_hal_time.h"
#include "od_led.h"

#include "evt_timer.h"

#include <string.h>

static struct od_config config;
static uint32_t now = 1000u, wake_in;
static bool level[32], output[32];
static unsigned flashes;

uint32_t od_hal_uptime_ms(void) { return now; }
void od_hal_delay_us(uint32_t us) { (void)us; }
const struct od_config *od_om66_config(void) { return &config; }
bool od_om66_config_loaded(void) { return true; }
void od_om66_pin_level(uint8_t pin, bool high)
{
    if (pin < 32u) {
        flashes += (level[pin] && !high) ? 1u : 0u;
        level[pin] = high;
    }
}
void od_om66_pin_output(uint8_t pin, bool high)
{
    if (pin < 32u) {
        output[pin] = true;
        level[pin] = high;
    }
}
bool evt_timer_set(evt_timer_t *timer, uint32_t delay, evt_timer_mode_t mode,
                   evt_timer_callback_t callback, void *param)
{
    (void)timer;
    (void)mode;
    (void)callback;
    (void)param;
    wake_in = delay;
    return true;
}
void evt_timer_del(evt_timer_t *timer)
{
    (void)timer;
    wake_in = 0u;
}

int main(void)
{
    /* Full red twice, then done. */
    const uint8_t pattern[OD_LED_PATTERN_LEN] = { 0xF1u, 0xE0u, 0x12u, 0x01u };
    const uint8_t stop[OD_LED_PATTERN_LEN] = { 0 };
    struct LedConfig *led = &config.leds[0];

    config.led_count = 1u;
    led->led_1_r = 12u;
    led->led_2_g = 25u;
    led->led_3_b = 24u;
    led->led_4 = 0xFFu;
    led->led_flags = 0x07u;

    CASE("active-low LEDs are off after init");
    od_om66_led_init();
    CHECK(output[12] && output[24] && output[25]);
    CHECK(level[12] && level[24] && level[25]);

    CASE("an instance the config does not have is refused");
    CHECK(od_om66_led_activate(1u, pattern, sizeof pattern) == 2);

    CASE("each step sets the timer that wakes the loop, and the end leaves the LEDs off");
    flashes = 0u;
    CHECK(od_om66_led_activate(0u, pattern, sizeof pattern) == 0);
    for (int i = 0; i < 50 && wake_in != 0u; i++) {
        now += wake_in;
        od_om66_led_service();
    }
    CHECK(wake_in == 0u);
    CHECK(flashes == 2u * 16u);
    CHECK(level[12] && level[24] && level[25]);

    CASE("a pattern that is not \"run\" stops the current one");
    CHECK(od_om66_led_activate(0u, pattern, sizeof pattern) == 0);
    CHECK(wake_in != 0u);
    CHECK(od_om66_led_activate(0u, stop, sizeof stop) == 0);
    CHECK(wake_in == 0u);

    CASE("a new config stops the pattern");
    CHECK(od_om66_led_activate(0u, pattern, sizeof pattern) == 0);
    config.led_count = 0u;
    od_om66_led_init();
    CHECK(wake_in == 0u && level[12]);
    return OD_CHECK_REPORT("om66_led");
}
