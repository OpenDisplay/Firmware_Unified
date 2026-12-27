#include "opendisplay_button.h"
#include "od_log.h"
#include "opendisplay_ble.h"
#include "od_adv_app.h"
#include "opendisplay_config_parser.h"
#include "od_runtime_types.h"
#include "opendisplay_touch.h"
#include "od_gpio.h"
#include "od_claim_app.h"
#include "od_sec2_app.h"
#include "opendisplay_buzzer.h"
#include "opendisplay_idle_wake.h"
#include "opendisplay_led.h"
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
#include "od_action.h"
#include "od_claim_mode.h"
#endif

#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>

#define MAX_BUTTONS 8u
#define NO_BUTTON 0xFFu
#define NOT_READ 0xFFu
/* A level counts when two reads this far apart agree, so a bouncing contact counts once. */
#define BUTTON_SETTLE_MS 10u

typedef struct {
  bool initialized;
  uint8_t button_id;
  uint8_t press_count;
  uint8_t current_state;
  uint8_t read_state; /* at the timer's last read */
  uint8_t byte_index;
  uint8_t pin;
  bool inverted;
  bool has_irq;
  bool changed; /* not reported yet */
  bool in_claim; /* the press began during a claim */
  uint32_t press_order; /* 0 while the button is up */
} ButtonState;

static ButtonState s_buttons[MAX_BUTTONS];
static uint8_t s_button_count;
static uint8_t s_last_changed;
static uint8_t s_last_pressed = NO_BUTTON; /* until its action has been triggered */
static uint32_t s_last_pressed_order;
static uint32_t s_press_order;
static struct k_timer s_settle_timer;
static volatile bool s_settling;

static bool read_logical_pressed(const ButtonState *btn)
{
  bool level = od_gpio_read(btn->pin) != 0;
  return btn->inverted ? !level : level;
}

/* The first edge of a press, or the first look at it on a pin without an interrupt, decides when it
 * was made and whether that was during a claim. No later edge does, of this button or another,
 * until two reads have found the button up. */
static void begin_press(ButtonState *btn)
{
  if (btn->press_order == 0u) {
    btn->press_order = ++s_press_order;
    btn->in_claim = opendisplay_ble_claim_reserved();
    btn->read_state = NOT_READ;
  }
}

/* Takes over a button's level and counts a new press. With interrupts locked. */
static void update_button(uint8_t idx, uint8_t logical_state)
{
  ButtonState *btn = &s_buttons[idx];

  if (logical_state == 0u) {
    btn->press_order = 0u;
  }
  if (logical_state == btn->current_state) {
    return;
  }
  btn->current_state = logical_state;
  btn->changed = true;
  s_last_changed = idx;
  if (logical_state != 0u) {
    btn->press_count = (uint8_t)((btn->press_count + 1u) & 0x0Fu);
    begin_press(btn); /* the loop's look at a pin without an interrupt */
    /* A press made during a claim belongs to the claim. The newest press wins, whichever settles
     * first. */
    if (!btn->in_claim && !opendisplay_ble_claim_reserved() &&
        btn->press_order > s_last_pressed_order) {
      s_last_pressed = idx;
      s_last_pressed_order = btn->press_order;
    }
  }
}

/* More edges do not restart the wait, so a noisy pin cannot hold the others up. */
static void read_soon(void)
{
  if (!s_settling) {
    s_settling = true;
    k_timer_start(&s_settle_timer, K_MSEC(BUTTON_SETTLE_MS), K_NO_WAIT);
  }
}

/* GPIO interrupt of every button. The timer's interrupt can be the more urgent one, hence the lock. */
static void button_edge(void)
{
  od_gpio_irq_lock();
  /* Pins without an interrupt first: the edge is not theirs, so what is down there is older. */
  for (uint8_t n = 0; n < 2u * s_button_count; n++) {
    ButtonState *btn = &s_buttons[n % s_button_count];

    if (btn->initialized && btn->has_irq == (n >= s_button_count) && read_logical_pressed(btn)) {
      begin_press(btn);
    }
  }
  read_soon();
  od_gpio_irq_unlock();
}

static void button_settled(struct k_timer *timer)
{
  ARG_UNUSED(timer);
  od_gpio_irq_lock();
  /* Before the reads, so an edge from here on is followed by another read. */
  s_settling = false;
  for (uint8_t i = 0; i < s_button_count; i++) {
    ButtonState *btn = &s_buttons[i];
    uint8_t logical_state;

    if (!btn->initialized) {
      continue;
    }
    logical_state = read_logical_pressed(btn) ? 1u : 0u;
    if (logical_state != 0u) {
      begin_press(btn);
    }
    if (logical_state == btn->read_state) {
      update_button(i, logical_state);
    } else {
      btn->read_state = logical_state;
      read_soon();
    }
  }
  od_gpio_irq_unlock();
  opendisplay_idle_wake();
}

void opendisplay_button_init(void)
{
  const struct od_config *cfg = opendisplay_get_global_config();

  memset(s_buttons, 0, sizeof(s_buttons));
  s_button_count = 0;
  s_last_pressed = NO_BUTTON;
  k_timer_init(&s_settle_timer, button_settled, NULL);
  if (cfg == NULL || !cfg->loaded || cfg->binary_input_count == 0u) {
    return;
  }

  for (uint8_t instance_idx = 0; instance_idx < cfg->binary_input_count; instance_idx++) {
    const struct BinaryInputs *input = &cfg->binary_inputs[instance_idx];
    uint8_t *instance_pins[8] = {
      &input->input_pin_1, &input->input_pin_2, &input->input_pin_3, &input->input_pin_4,
      &input->input_pin_5, &input->input_pin_6, &input->input_pin_7, &input->input_pin_8,
    };

    if (input->input_type != 1u || input->button_data_byte_index > 10u) {
      continue;
    }

    for (uint8_t pin_idx = 0; pin_idx < 8u; pin_idx++) {
      if (input->pins_used != 0u && (input->pins_used & (1u << pin_idx)) == 0u) {
        continue;
      }
      uint8_t pin = *instance_pins[pin_idx];
      if (pin == 0xFFu) {
        continue;
      }
      /* The contract allows 4 blocks x 8 pins; this target tracks MAX_BUTTONS. Refusing
       * quietly leaves a host with a configured button that never reports and no way to
       * find out. */
      if (s_button_count >= MAX_BUTTONS) {
        od_log_warn("button pin=0x%02X refused: %u configured, this target tracks %u",
               (unsigned)pin, (unsigned)(s_button_count + 1u), (unsigned)MAX_BUTTONS);
        continue;
      }
      if (opendisplay_touch_gpio_is_touch_int(pin)) {
        od_log_info("button: skip pin 0x%02X (reserved for GT911 INT)", (unsigned)pin);
        continue;
      }

      ButtonState *btn = &s_buttons[s_button_count++];
      btn->button_id = (uint8_t)((input->instance_number * 8u) + pin_idx);
      if (btn->button_id > 7u) {
        btn->button_id = (uint8_t)(btn->button_id % 8u);
      }
      btn->byte_index = input->button_data_byte_index;
      btn->pin = pin;
      btn->inverted = (input->invert & (1u << pin_idx)) != 0u;
      bool pull_up = (input->pullups & (1u << pin_idx)) != 0u;
      bool pull_down = (input->pulldowns & (1u << pin_idx)) != 0u;
      od_gpio_configure_input(pin, pull_up, pull_down);
      btn->current_state = read_logical_pressed(btn) ? 1u : 0u;
      btn->read_state = btn->current_state;
      btn->initialized = true;
      od_log_info("button id=%u pin=0x%02X byte=%u pull=%s", (unsigned)btn->button_id,
             (unsigned)pin, (unsigned)btn->byte_index,
             pull_up ? "up" : (pull_down ? "down" : "none"));
      int err = od_gpio_config_irq(pin, OD_GPIO_EDGE_BOTH, button_edge);
      btn->has_irq = err == 0;
      if (err != 0) {
        od_log_warn("button pin=0x%02X has no interrupt (%d), a short press can be missed",
               (unsigned)pin, err);
      }
    }
  }
}

/* SECURITY_V2 7.11: the buttons opendisplay_button_init() registers from the config in use, by
 * the same rules, without any the config flags as a power-off button. Reads the config only, so
 * it is valid before opendisplay_button_init() has run. */
uint8_t od_claim_app_buttons(struct od_hold_button *out, uint8_t cap)
{
  const struct od_config *cfg = opendisplay_get_global_config();
  uint8_t registered = 0;
  uint8_t n = 0;

  if (cfg == NULL || !cfg->loaded) {
    return 0;
  }
  for (uint8_t instance_idx = 0; instance_idx < cfg->binary_input_count; instance_idx++) {
    const struct BinaryInputs *input = &cfg->binary_inputs[instance_idx];
    const uint8_t instance_pins[8] = {
      input->input_pin_1, input->input_pin_2, input->input_pin_3, input->input_pin_4,
      input->input_pin_5, input->input_pin_6, input->input_pin_7, input->input_pin_8,
    };

    if (input->input_type != 1u || input->button_data_byte_index > 10u) {
      continue;
    }
    for (uint8_t pin_idx = 0; pin_idx < 8u; pin_idx++) {
      const uint8_t bit = (uint8_t)(1u << pin_idx);
      const uint8_t pin = instance_pins[pin_idx];

      if ((input->pins_used != 0u && (input->pins_used & bit) == 0u) || pin == 0xFFu ||
          registered >= MAX_BUTTONS || opendisplay_touch_gpio_is_touch_int(pin)) {
        continue;
      }
      registered++;
      if ((input->power_off_flags & bit) != 0u) {
        continue;
      }
      if (n >= cap) {
        return n;
      }
      out[n].pin = pin;
      out[n].flags = (uint8_t)(((input->invert & bit) != 0u ? OD_HOLD_BTN_ACTIVE_LOW : 0u) |
                               ((input->pullups & bit) != 0u ? OD_HOLD_BTN_PULL_UP : 0u) |
                               ((input->pulldowns & bit) != 0u ? OD_HOLD_BTN_PULL_DOWN : 0u));
      n++;
    }
  }
  return n;
}

bool od_claim_app_hold_blank(void)
{
  return od_sec2_app_display_busy() || opendisplay_led_running() || opendisplay_buzzer_running();
}

/* The loop's look, for a pin without an interrupt: there a press that is over between two looks is
 * missed. With interrupts locked. */
static void look_at_pins(void)
{
  for (uint8_t i = 0; i < s_button_count && !s_settling; i++) {
    const uint8_t logical_state = read_logical_pressed(&s_buttons[i]) ? 1u : 0u;

    if (!s_buttons[i].has_irq) {
      update_button(i, logical_state);
    } else if (logical_state != s_buttons[i].current_state) {
      read_soon(); /* its interrupt waits for the unlock */
    }
  }
}

/* Reports what changed since the last call. */
void opendisplay_button_process(void)
{
  ButtonState now[MAX_BUTTONS];
  uint8_t last;
  uint8_t pressed;

  od_gpio_irq_lock();
  look_at_pins();
  last = s_last_changed;
  memcpy(now, s_buttons, sizeof(now));
  for (uint8_t i = 0; i < s_button_count; i++) {
    s_buttons[i].changed = false;
  }
  od_gpio_irq_unlock();

  /* The button that changed last is served last: it keeps a shared MSD byte. */
  for (uint8_t n = 1; n <= s_button_count; n++) {
    const ButtonState *btn = &now[(last + n) % s_button_count];
    uint8_t button_data;

    if (!btn->changed) {
      continue;
    }
    button_data = (uint8_t)((btn->button_id & 0x07u) | ((btn->press_count & 0x0Fu) << 3) |
                            ((btn->current_state & 0x01u) << 7));
    opendisplay_ble_set_dynamic_byte(btn->byte_index, button_data);
    opendisplay_ble_update_msd(true);
    od_adv_app_boost();
    od_log_info("button id=%u state=%u count=%u", (unsigned)btn->button_id,
           (unsigned)btn->current_state, (unsigned)btn->press_count);
  }

  /* The action runner holds one event: the newest press, once the advertisement reports it. */
  od_gpio_irq_lock();
  pressed = s_last_pressed;
  if (pressed == NO_BUTTON || s_buttons[pressed].changed) {
    od_gpio_irq_unlock();
    return;
  }
  s_last_pressed = NO_BUTTON;
  od_gpio_irq_unlock();
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
  /* Not in claim mode, which runs none of the device's own content and reads the buttons itself
   * (SECURITY_V2 7.11). */
  if (!od_claim_mode_active()) {
    od_action_trigger(OD_TRIG_BUTTON_PRESS, (uint16_t)(1u << s_buttons[pressed].button_id));
  }
#endif
}
