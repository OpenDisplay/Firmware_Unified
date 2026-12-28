/* od_om66_buzzer.c -- the config's buzzers (packet 0x29), played by the shared CMD_BUZZER runner
 * (od_buzzer) through a TIMER0 PWM output (od_om66_tone.h).
 *
 * The tone is hardware PWM, not a pin toggled from a timer interrupt: a flash erase masks
 * interrupts for tens of milliseconds, which would garble a toggled tone. The runner's steps are
 * serviced from the superloop, and from the panel bus's waits, so a melody keeps time through a
 * refresh. Between tones the drive pin is a GPIO output held low. */
#include "od_om66_pins.h"
#include "od_om66_sdk.h"
#include "od_om66_target.h"
#include "od_om66_tone.h"

#include "od_buzzer.h"
#include "od_buzzer_app.h"
#include "od_config.h"
#include "od_hal_time.h"
#include "od_log.h"

#include <string.h>

static const uint8_t k_tone_mux[4] = {
    PINMUX_TIMER0_IO1_CFG, PINMUX_TIMER0_IO2_CFG, PINMUX_TIMER0_IO3_CFG, PINMUX_TIMER0_IO4_CFG,
};

static bool s_tim_ready;
static bool s_running;
static uint32_t s_due;

/* ---- od_buzzer_app: tone generation ---- */

void od_buzzer_app_tone_stop(uint8_t drive_pin)
{
    if (od_om66_tone_channel(drive_pin) >= 0 && s_tim_ready) {
        /* All channels, so the counter stops and the next tone loads its own period. */
        drv_tim_pwm_output_stop(OM_TIM0, TIM_CHAN_ALL);
    }
    od_om66_pin_output(drive_pin, false);
}

bool od_buzzer_app_tone_start(uint8_t drive_pin, uint32_t centihz, uint8_t duty_percent)
{
    const int ch = od_om66_tone_channel(drive_pin);
    tim_pwm_output_config_t cfg;
    uint16_t period;
    uint16_t compare;

    od_buzzer_app_tone_stop(drive_pin);
    if (ch < 0 || !od_om66_pin_usable(drive_pin) ||
        !od_om66_tone_counts(centihz, duty_percent, &period, &compare)) {
        return false;
    }
    if (!s_tim_ready) {
        if (drv_tim_init(OM_TIM0) != OM_ERROR_OK) {
            return false;
        }
        s_tim_ready = true;
    }
    memset(&cfg, 0, sizeof cfg);
    cfg.cnt_freq = OD_OM66_TONE_CLK_HZ;
    cfg.period_cnt = period;
    cfg.chan[ch].en = 1u;
    cfg.chan[ch].cfg.pol = TIM_PWM_POL_ACTIVE_HIGH;
    cfg.chan[ch].cfg.oc_val = compare;
    if (drv_tim_pwm_output_start(OM_TIM0, &cfg) != OM_ERROR_OK) {
        return false;
    }
    {
        const pin_config_t mux[] = {
            { drive_pin, { k_tone_mux[ch] }, PMU_PIN_MODE_PP, PMU_PIN_DRIVER_CURRENT_NORMAL },
        };
        drv_pin_init(mux, 1u);
    }
    return true;
}

void od_buzzer_app_enable_write(uint8_t enable_pin, bool level_high)
{
    od_om66_pin_output(enable_pin, level_high);
}

/* ---- the target side ---- */

void od_om66_buzzer_init(void)
{
    const struct od_config *c = od_om66_config_loaded() ? od_om66_config() : NULL;

    if (s_running) {
        od_buzzer_stop();
        s_running = false;
    }
    if (c == NULL) {
        return;
    }
    for (uint8_t i = 0; i < c->passive_buzzer_count; i++) {
        const struct BuzzerConfig *b = &c->passive_buzzers[i];

        if (!od_om66_pin_usable(b->drive_pin)) {
            continue;
        }
        od_om66_pin_output(b->drive_pin, false);
        if (od_om66_pin_usable(b->enable_pin)) {
            od_om66_pin_output(b->enable_pin,
                               (b->flags & OD_BUZZER_FLAG_ENABLE_ACTIVE_HIGH) == 0u);
        }
        if (od_om66_tone_channel(b->drive_pin) < 0) {
            od_log_warn("buzzer %u: pin %u has no TIMER0 output, it stays silent",
                        (unsigned)b->instance_number, (unsigned)b->drive_pin);
        } else {
            od_log_info("buzzer %u pin %u", (unsigned)b->instance_number,
                        (unsigned)b->drive_pin);
        }
    }
}

/* CMD_BUZZER: 0 accepted, 1 too short, 2 no such instance, 3 no drive pin, else od_buzzer's. */
int od_om66_buzzer_activate(const uint8_t *payload, uint16_t payload_len)
{
    const struct od_config *c = od_om66_config_loaded() ? od_om66_config() : NULL;
    const struct BuzzerConfig *b;
    struct od_buzzer_config config;
    uint8_t instance;
    int rc;

    if (payload == NULL || payload_len < 3u) {
        return 1;
    }
    instance = payload[0] & (uint8_t)~OD_BUZZER_APPEND;
    if (c == NULL || instance >= c->passive_buzzer_count) {
        return 2;
    }
    b = &c->passive_buzzers[instance];
    if (!od_om66_pin_usable(b->drive_pin)) {
        return 3;
    }
    config.drive_pin = b->drive_pin;
    config.enable_pin = od_om66_pin_usable(b->enable_pin) ? b->enable_pin : OD_PIN_UNUSED;
    config.flags = b->flags;
    config.duty_percent = b->duty_percent;
    rc = od_buzzer_activate(&config, payload, payload_len, od_hal_uptime_ms());
    if (rc != 0) {
        return rc;
    }
    s_running = true;
    s_due = od_hal_uptime_ms();
    od_om66_buzzer_service();
    return 0;
}

void od_om66_buzzer_service(void)
{
    const uint32_t now = od_hal_uptime_ms();
    uint32_t delay;

    if (!s_running || (int32_t)(now - s_due) < 0) {
        return;
    }
    delay = od_buzzer_service(now);
    if (delay == OD_BUZZER_IDLE) {
        s_running = false;
        return;
    }
    s_due = now + delay;
}

bool od_om66_buzzer_running(void)
{
    return s_running;
}
