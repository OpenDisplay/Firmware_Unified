/* Adapter for the shared LED runner (shared/core/od_led.c): pins from the config's LedConfig
 * (0x21), levels latched in the pad in software mode so they hold through DLPS without the GPIO
 * block, and the delay the runner asks for folded into the app task's wait (od_rtk_led_due()). */
#include "od_rtk_pins.h"
#include "od_rtk_target.h"

#include "od_cmd_app.h"
#include "od_config.h"
#include "od_hal_time.h"
#include "od_led.h"
#include "od_led_app.h"
#include "od_reply.h"
#include "opendisplay_protocol.h"

#include "rtl876x_pinmux.h"

#include <string.h>

static bool s_running;
static uint32_t s_due_at;

static void pad_level(uint8_t pin, bool high)
{
    Pad_Config(pin, PAD_SW_MODE, PAD_IS_PWRON, PAD_PULL_NONE, PAD_OUT_ENABLE,
               high ? PAD_OUT_HIGH : PAD_OUT_LOW);
}

void od_led_app_write(uint8_t pin_cfg, bool level_high)
{
    if (od_rtk_pin_valid(pin_cfg)) {
        Pad_OutputControlValue(pin_cfg, level_high ? PAD_OUT_HIGH : PAD_OUT_LOW);
    }
}

static struct LedConfig *led_instance(uint8_t instance)
{
    struct od_config *c = od_rtk_config_rw();

    return (c == NULL || instance >= c->led_count) ? NULL : &c->leds[instance];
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

/* Every configured channel to its off level. */
void od_rtk_led_init(void)
{
    const struct od_config *c = od_rtk_config_loaded() ? od_rtk_config() : NULL;

    (void)od_led_stop(0u, false);
    s_running = false;
    if (c == NULL) {
        return;
    }
    for (uint8_t i = 0u; i < c->led_count; ++i) {
        const struct LedConfig *led = &c->leds[i];
        const uint8_t pins[4] = { led->led_1_r, led->led_2_g, led->led_3_b, led->led_4 };

        for (unsigned k = 0u; k < 4u; ++k) {
            if (od_rtk_pin_valid(pins[k])) {
                pad_level(pins[k], (led->led_flags & (1u << k)) != 0u);
            }
        }
    }
}

static void pump(uint32_t now)
{
    const uint32_t delay = od_led_service(now);

    if (delay == OD_LED_IDLE) {
        s_running = false;
        return;
    }
    s_due_at = now + delay;
}

uint32_t od_rtk_led_service(uint32_t now)
{
    if (!s_running) {
        return OD_LED_IDLE;
    }
    if ((int32_t)(now - s_due_at) >= 0) {
        pump(now);
        if (!s_running) {
            return OD_LED_IDLE;
        }
    }
    return s_due_at - now;
}

static int led_activate(uint8_t instance, const uint8_t *rest, uint16_t rest_len)
{
    struct LedConfig *led = led_instance(instance);
    struct od_led_pins pins;

    if (led == NULL) {
        return 2;
    }
    if (rest != NULL && rest_len >= OD_LED_PATTERN_LEN) {
        memcpy(led->reserved, rest, OD_LED_PATTERN_LEN);
    }
    pins.r = led->led_1_r;
    pins.g = led->led_2_g;
    pins.b = led->led_3_b;
    pins.flags = led->led_flags;
    if (od_led_activate(instance, &pins, led->reserved, od_hal_uptime_ms()) != 0) {
        /* Mode is not "run": the deployed contract answers success and leaves the LEDs off. */
        (void)od_led_stop(0u, false);
        s_running = false;
        return 0;
    }
    s_running = true;
    pump(od_hal_uptime_ms());
    return 0;
}

od_cmd_result_t od_cmd_app_led_activate(const od_cmd_ctx_t *ctx, od_span_t body)
{
    uint8_t ok[] = { RESP_ACK, RESP_LED_ACTIVATE_ACK, 0u, 0u };
    uint8_t err[] = { RESP_NACK, RESP_LED_ACTIVATE_ACK, 2u, 0u };

    if (body.n < 1u || led_activate(body.p[0], body.p + 1u, (uint16_t)(body.n - 1u)) != 0) {
        if (body.n < 1u) {
            err[2] = 1u;
        }
        (void)od_reply_refusal(ctx->r, &ctx->rp, err, sizeof err);
        return OD_CMD_NACK;
    }
    (void)od_reply(ctx->r, &ctx->rp, ok, sizeof ok);
    return OD_CMD_OK;
}

od_cmd_result_t od_cmd_app_led_stop(const od_cmd_ctx_t *ctx, od_span_t body)
{
    uint8_t ok[] = { RESP_ACK, RESP_LED_STOP_ACK, 0u, 0u };
    uint8_t err[] = { RESP_NACK, RESP_LED_STOP_ACK, 2u, 0u };
    const int rc = body.n ? od_led_stop(body.p[0], true) : od_led_stop(0u, false);

    if (rc != 0) {
        (void)od_reply_refusal(ctx->r, &ctx->rp, err, sizeof err);
        return OD_CMD_NACK;
    }
    s_running = false;
    (void)od_reply(ctx->r, &ctx->rp, ok, sizeof ok);
    return OD_CMD_OK;
}
