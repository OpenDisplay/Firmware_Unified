/* od_om66_button.c -- the config's buttons (packet 0x25, input_type 1): each press and release
 * goes into its dynamic advertising byte as [state:1][press count:4][button id:3], and the
 * claim hold (SECURITY_V2 7.11) reads the same buttons.
 *
 * Polled from the superloop. A press and release that both fall between two polls is missed;
 * the loop runs far faster than a finger, and SlideTag's single button needs no interrupt. */
#include "od_om66_pins.h"
#include "od_om66_target.h"
#include "od_om66_ble.h"

#include "od_action.h"
#include "od_adv_app.h"
#include "od_advert.h"
#include "od_claim_app.h"
#include "od_config.h"
#include "od_log.h"
#include "od_sec2_app.h"

#include <string.h>

#define MAX_BUTTONS 8u

struct button {
    uint8_t pin;
    uint8_t id;          /* 0..7, the low three bits of its byte */
    uint8_t byte_index;  /* 0..10 in the dynamic area */
    uint8_t presses;     /* 4-bit wrapping count */
    bool inverted;
    bool pressed;
};

static struct button s_btn[MAX_BUTTONS];
static uint8_t s_count;
static uint8_t s_dynamic[OD_ADVERT_DYNAMIC_LEN];

static uint8_t pin_of(const struct BinaryInputs *in, uint8_t k)
{
    const uint8_t pins[8] = {
        in->input_pin_1, in->input_pin_2, in->input_pin_3, in->input_pin_4,
        in->input_pin_5, in->input_pin_6, in->input_pin_7, in->input_pin_8,
    };

    return pins[k];
}

/* Calls `fn` for each button pin of the config in use, in config order, by the rules every
 * target applies: input_type 1, a byte index in range, a used and configured pin. */
typedef bool (*button_fn)(const struct BinaryInputs *in, uint8_t idx, void *ctx);

static void each_button(button_fn fn, void *ctx)
{
    const struct od_config *c = od_om66_config_loaded() ? od_om66_config() : NULL;

    if (c == NULL) {
        return;
    }
    for (uint8_t i = 0; i < c->binary_input_count; i++) {
        const struct BinaryInputs *in = &c->binary_inputs[i];

        if (in->input_type != 1u || in->button_data_byte_index >= OD_ADVERT_DYNAMIC_LEN) {
            continue;
        }
        for (uint8_t k = 0; k < 8u; k++) {
            if ((in->pins_used != 0u && (in->pins_used & (1u << k)) == 0u) ||
                !od_om66_pin_usable(pin_of(in, k))) {
                continue;
            }
            if (!fn(in, k, ctx)) {
                return;
            }
        }
    }
}

static bool read_pressed(const struct button *b)
{
    const int level = od_claim_app_pin_read(b->pin);

    return level >= 0 && ((level != 0) != b->inverted);
}

static uint8_t button_byte(const struct button *b)
{
    return (uint8_t)((b->id & 0x07u) | ((b->presses & 0x0Fu) << 3) | (b->pressed ? 0x80u : 0u));
}

static bool add_button(const struct BinaryInputs *in, uint8_t k, void *ctx)
{
    struct button *b;
    const uint8_t bit = (uint8_t)(1u << k);
    (void)ctx;

    if (s_count >= MAX_BUTTONS) {
        od_log_warn("button pin %u refused: this target tracks %u", (unsigned)pin_of(in, k),
                    (unsigned)MAX_BUTTONS);
        return false;
    }
    b = &s_btn[s_count];
    memset(b, 0, sizeof *b);
    b->pin = pin_of(in, k);
    b->id = (uint8_t)((in->instance_number * 8u + k) & 0x07u);
    b->byte_index = in->button_data_byte_index;
    b->inverted = (in->invert & bit) != 0u;
    if (!od_claim_app_pin_input(b->pin, (in->pullups & bit) != 0u, (in->pulldowns & bit) != 0u)) {
        return true;
    }
    b->pressed = read_pressed(b);
    s_dynamic[b->byte_index] = button_byte(b);
    s_count++;
    od_log_info("button id %u pin %u byte %u", (unsigned)b->id, (unsigned)b->pin,
                (unsigned)b->byte_index);
    return true;
}

void od_om66_button_init(void)
{
    s_count = 0u;
    memset(s_dynamic, 0, sizeof s_dynamic);
    each_button(add_button, NULL);
}

void od_om66_button_poll(void)
{
    for (uint8_t i = 0; i < s_count; i++) {
        struct button *b = &s_btn[i];
        const bool pressed = read_pressed(b);

        if (pressed == b->pressed) {
            continue;
        }
        b->pressed = pressed;
        if (pressed) {
            b->presses = (uint8_t)((b->presses + 1u) & 0x0Fu);
            od_action_trigger(OD_TRIG_BUTTON_PRESS, (uint16_t)(1u << b->id));
        }
        s_dynamic[b->byte_index] = button_byte(b);
        od_om66_ble_refresh_adv();
        od_adv_app_boost();
        od_log_info("button id %u %s, count %u", (unsigned)b->id, pressed ? "down" : "up",
                    (unsigned)b->presses);
    }
}

uint32_t od_om66_button_pin_mask(void)
{
    uint32_t mask = 0u;

    for (uint8_t i = 0; i < s_count; i++) {
        mask |= 1u << s_btn[i].pin;
    }
    return mask;
}

bool od_om66_button_any_pressed(void)
{
    for (uint8_t i = 0; i < s_count; i++) {
        if (s_btn[i].pressed) {
            return true;
        }
    }
    return false;
}

const uint8_t *od_om66_button_dynamic(void)
{
    return s_count != 0u ? s_dynamic : NULL;
}

/* ---- od_claim_app.h: the claim hold reads the same buttons ---- */

struct hold_ctx {
    struct od_hold_button *out;
    uint8_t cap;
    uint8_t n;
};

static bool add_hold(const struct BinaryInputs *in, uint8_t k, void *ctx)
{
    struct hold_ctx *h = ctx;
    const uint8_t bit = (uint8_t)(1u << k);

    if ((in->power_off_flags & bit) != 0u) {
        return true;
    }
    if (h->n >= h->cap) {
        return false;
    }
    h->out[h->n].pin = pin_of(in, k);
    h->out[h->n].flags = (uint8_t)(((in->invert & bit) != 0u ? OD_HOLD_BTN_ACTIVE_LOW : 0u) |
                                   ((in->pullups & bit) != 0u ? OD_HOLD_BTN_PULL_UP : 0u) |
                                   ((in->pulldowns & bit) != 0u ? OD_HOLD_BTN_PULL_DOWN : 0u));
    h->n++;
    return true;
}

uint8_t od_claim_app_buttons(struct od_hold_button *out, uint8_t cap)
{
    struct hold_ctx h = { out, cap, 0u };

    each_button(add_hold, &h);
    return h.n;
}

bool od_claim_app_hold_blank(void)
{
    return od_sec2_app_display_busy() || od_om66_buzzer_running();
}

bool od_claim_app_link_open(void)
{
    return od_om66_ble_connected();
}
