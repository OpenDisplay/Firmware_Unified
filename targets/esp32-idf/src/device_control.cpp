#include "od_smp.h"
#include "device_control.h"
#include "od_adv_app.h"
#include "structs.h"
#include "touch_input.h"
#include "power_latch.h"
#include "od_sd_esp.h"
#include "buzzer_control.h"
#include "od_log.h"
#include "wake_action.h"
#include "wake_button.h"
#include <string.h>

void enterDeepSleep(bool force = false, uint32_t overrideSleepSeconds = 0);

#include <esp_system.h>
#include "driver/gpio.h"
#include "od_esp_gpio_range.h"
#include "od_hal_adc.h"
#include "od_hal_gpio.h"
#include "od_action.h"
#include "od_led.h"
#include "od_led_app.h"
#include "od_hal_time.h"
#include "od_hal_sleep.h"
#include "od_txq.h"
#include "wifi_service.h"      // OPENDISPLAY_HAS_WIFI + opendisplay_lan_teardown()

#include "ble_transport.h"
#include "link_owner.h"

extern uint8_t rebootFlag;
extern struct od_config globalConfig;
extern uint8_t activeLedInstance;
extern uint8_t dynamicreturndata[11];
extern uint8_t buttonStateCount;
extern volatile bool buttonEventPending;
extern volatile uint8_t lastChangedButtonIndex;
void updatemsdata();
#include "od_cmd_reply.h"
#include "od_deep_sleep.h"
#include "config_parser.h"
#include "od_config_store.h"
#include "od_claim_app.h"
#include "od_claim_mode.h"
#include "od_sec2_app.h"

extern ButtonState buttonStates[MAX_BUTTONS];
extern uint8_t buttonPressCounts[MAX_BUTTONS];

// The two powerLatch*Configured() predicates return false unless the board actually
// declares a latch (DEVICE_FLAG_BATTERY_LATCH / DEVICE_FLAG_PWR_LATCH_DFF plus the
// pins), so this runs on every board and does nothing on those without one.
static bool s_pwrOffReleased[MAX_BUTTONS];
static bool s_pwrOffPressing[MAX_BUTTONS];
static bool s_pwrOffDone[MAX_BUTTONS];
static uint8_t s_pwrOffPress[MAX_BUTTONS];
static uint32_t s_pwrOffStartMs[MAX_BUTTONS];

static void pollConfiguredPowerOffButtons() {
    if (!powerLatchDffConfigured() && !powerLatchMosfetConfigured()) {
        return;
    }
    for (uint8_t i = 0; i < buttonStateCount; i++) {
        ButtonState* btn = &buttonStates[i];
        if (!btn->initialized || !btn->power_off) {
            continue;
        }
        bool pinState = (od_hal_gpio_read(btn->pin) != 0);
        bool down = btn->inverted ? !pinState : pinState;
        if (!down) {
            s_pwrOffReleased[i] = true;
            s_pwrOffPressing[i] = false;
            s_pwrOffDone[i] = false;
            continue;
        }
        if (!s_pwrOffReleased[i]) {
            continue;
        }
        // A draw blocks this poll, so a release can go unseen. The interrupt still counts presses.
        if (!s_pwrOffPressing[i] || s_pwrOffPress[i] != btn->press_count) {
            s_pwrOffPressing[i] = true;
            s_pwrOffPress[i] = btn->press_count;
            s_pwrOffStartMs[i] = od_hal_uptime_ms();
            continue;
        }
        if (!s_pwrOffDone[i] && od_hal_uptime_ms() - s_pwrOffStartMs[i] >= btn->power_off_hold_ms &&
            !powerLatchClaimReserved() && od_sd_esp_quiesce()) {
            s_pwrOffDone[i] = true;
            passiveBuzzerPowerOffAlert();
            powerLatchTriggerOff();
        }
    }
}

// --- ADC resistor-ladder buttons (e.g. XTEINK X4) -------------------------
// Several buttons share one ADC pin via a resistor ladder, distinguished by
// voltage. They have no edge interrupt, so they are polled. Reported through
// the same MSD button byte as digital buttons for a uniform host contract.
//
// The single SoC-specific call (input range) is shimmed in adcLadderConfigurePin()
// below. Everything else is the HAL's ADC, GPIO and clock.
#define MAX_ADC_LADDERS     4
#define MAX_LADDER_BUTTONS  4    // reserved[] holds at most N+1 = 5 LE uint16 thresholds
#define ADC_LADDER_POLL_MS  5
#define ADC_LADDER_DEBOUNCE 3    // consecutive equal samples required to accept a change

// Thresholds for N+1 buttons must fit in BinaryInputs.reserved[]; fail the build if not.
static_assert(2 + 2 * (MAX_LADDER_BUTTONS + 1) <= sizeof(BinaryInputs::reserved),
              "ADC ladder thresholds would overflow BinaryInputs.reserved[]");

struct AdcLadder {
    uint8_t  pin;
    uint8_t  num_buttons;
    uint8_t  id_base;
    uint8_t  byte_index;
    uint16_t thresholds[MAX_LADDER_BUTTONS + 1];  // descending; [0] = idle ceiling
    int8_t   current_button;     // -1 = none pressed
    int8_t   candidate_button;   // debounce: last raw classification
    uint8_t  candidate_count;    // consecutive samples equal to candidate
    uint8_t  press_count;        // 0-15, increments per press (5 s reset window)
    uint8_t  last_button_id;     // id of most recent press (for clean release reporting)
    uint32_t last_press_time;
};
static AdcLadder adcLadders[MAX_ADC_LADDERS];
static uint8_t   adcLadderCount = 0;

// The one SoC-specific step: put the pad in its widest input range and fix the
// reading scale, so a single set of config thresholds means the same thing on both.
//
// ESP32: 11 dB attenuation widens the usable span to roughly 0..2.5 V; analogRead is
// already 12-bit there by default.
// nRF52840: the SAADC needs no per-pad attenuation call, but the Adafruit core
// defaults analogRead to 10-bit, which would silently quarter every reading against
// thresholds written for a 12-bit part. Match the scale explicitly.
//
// UNVALIDATED ON nRF HARDWARE -- no nRF board with a ladder exists yet. The reference
// voltages still differ, so thresholds remain a per-board calibration carried in
// BinaryInputs.reserved[]; this only makes the SCALE comparable.
static void adcLadderConfigurePin(uint8_t pin) {
    // 12 dB, which is what Arduino's ADC_11db mapped to: IDF 5.x deprecated ADC_ATTEN_DB_11 in
    // favour of DB_12 -- the same setting under a name that matches the silicon.
    od_hal_adc_set_atten(pin, OD_ADC_ATTEN_12DB);
}

// Returns button index 0..num_buttons-1, or -1 when nothing is pressed.
static int classifyAdcLadder(int adc, const AdcLadder* l) {
    if (adc > (int)l->thresholds[0]) return -1;            // above idle ceiling
    for (uint8_t i = 0; i < l->num_buttons; i++) {
        if (adc > (int)l->thresholds[i + 1]) return (int)i; // thr[i+1] < adc <= thr[i]
    }
    return (int)l->num_buttons - 1;                        // catch-all bottom bucket
}

static void registerAdcLadder(const struct BinaryInputs* input) {
    if (adcLadderCount >= MAX_ADC_LADDERS || !od_esp_gpio_in_range(input->input_pin_1)) return;
    uint8_t n = input->reserved[0];                        // num_buttons
    if (n == 0 || n > MAX_LADDER_BUTTONS) {
        od_log_warn("ADC ladder: count %u out of range 1..%u on pin %u, skipping",
                    n, MAX_LADDER_BUTTONS, input->input_pin_1);
        return;
    }
    if (input->button_data_byte_index > 10) {              // index into the 11-byte MSD block
        od_log_warn("ADC ladder: byte_index %u out of range 0..10 on pin %u, skipping",
                    input->button_data_byte_index, input->input_pin_1);
        return;
    }
    if ((int)input->reserved[1] + n > 8) {                 // 3-bit id field: id_base..id_base+n-1 must be <= 7
        od_log_warn("ADC ladder: id_base %u + count %u exceeds 3-bit id space on pin %u, skipping",
                    input->reserved[1], n, input->input_pin_1);
        return;
    }
    AdcLadder* l = &adcLadders[adcLadderCount];
    l->pin = input->input_pin_1;                            // ADC GPIO
    l->num_buttons = n;
    l->id_base = input->reserved[1];
    l->byte_index = input->button_data_byte_index;
    for (uint8_t k = 0; k <= n; k++) {
        l->thresholds[k] = (uint16_t)input->reserved[2 + 2 * k] |
                           ((uint16_t)input->reserved[3 + 2 * k] << 8);
    }
    for (uint8_t k = 0; k < n; k++) {                      // contract: thresholds strictly descending
        if (l->thresholds[k] <= l->thresholds[k + 1]) {    // reject malformed config from any host
            od_log_warn("ADC ladder: thresholds not strictly descending on pin %u, skipping", input->input_pin_1);
            return;
        }
    }
    l->current_button = -1;
    l->candidate_button = -1;
    l->candidate_count = 0;
    l->press_count = 0;
    l->last_button_id = (uint8_t)(l->id_base & 0x07);
    l->last_press_time = 0;
    od_hal_gpio_config_input(l->pin, /*pull_up=*/false, /*pull_down=*/false);
    // A throwaway read, kept: it forces the channel to be configured before the attenuation is
    // applied below, which is the order this was found working in.
    (void)od_hal_adc_read(l->pin);
    adcLadderConfigurePin(l->pin);
    if (!od_hal_adc_pin_readable(l->pin)) {
        // One line at registration. Every later read returns 0, and the classifier puts 0 in
        // its catch-all bottom bucket -- so the failure presents as the last button
        // permanently pressed, not as nothing happening. See od_hal_adc.h.
        od_log_warn("ADC ladder: pin %u is not an ADC1 input -- readings will be 0", l->pin);
    }
    adcLadderCount++;
    od_log_info("ADC ladder: pin %u n %u idBase %u byteIdx %u", l->pin, n, l->id_base, l->byte_index);
}

static void pollAdcButtons() {
    if (adcLadderCount == 0) return;
    static uint32_t lastPoll = 0;
    uint32_t now = od_hal_uptime_ms();
    if (now - lastPoll < ADC_LADDER_POLL_MS) return;
    lastPoll = now;
    for (uint8_t i = 0; i < adcLadderCount; i++) {
        AdcLadder* l = &adcLadders[i];
        int adc = od_hal_adc_read(l->pin);
        int btn = classifyAdcLadder(adc, l);
        if (btn == l->candidate_button) {
            if (l->candidate_count < 255) l->candidate_count++;
        } else {
            l->candidate_button = (int8_t)btn;
            l->candidate_count = 1;
        }
        if (l->candidate_count < ADC_LADDER_DEBOUNCE) continue;  // not yet stable
        if (btn == l->current_button) continue;                 // no change
        uint8_t state;
        if (btn >= 0) {
            if (l->last_press_time == 0 || now - l->last_press_time > 5000) l->press_count = 0;
            l->press_count = (uint8_t)((l->press_count + 1) & 0x0F);
            l->last_press_time = now;
            l->last_button_id = (uint8_t)((l->id_base + btn) & 0x07);
            state = 1;
        } else {
            state = 0;  // released; last_button_id identifies which button
        }
        l->current_button = (int8_t)btn;
        uint8_t data = (uint8_t)((l->last_button_id & 0x07) |
                                 ((l->press_count & 0x0F) << 3) |
                                 ((state & 0x01) << 7));
        if (l->byte_index < 11) {
            dynamicreturndata[l->byte_index] = data;
            WakeActions::noteInput();
        }
        if (state != 0u) od_adv_app_boost();   // before the publish, which picks the interval
        updatemsdata();
        if (state != 0u) buttonPressFeedback(l->last_button_id);
        od_log_debug("ADC btn pin %u adc=%d idx=%d id=%u cnt=%u state=%u",
                    l->pin, adc, btn, l->last_button_id, l->press_count, state);
    }
}

// The BLE connect/disconnect application hooks that used to live here are gone
// as of Phase 3. Both targets now service connect and disconnect from loop():
// serviceBleEvents() does the connect-side work (rebootFlag, MSD refresh, link
// tuning) and calls requestTransferSessionCleanup(), and
// serviceBleDisconnectCleanup() owns the session teardown -- which is where the
// mid-refresh and LAN-ownership guards live. nRF used to run that teardown
// inline on the SoftDevice callback task with neither guard.

// Tear NimBLE down before esp_restart(): esp_restart() resets the CPU but NOT the
// BT controller hardware, so on the next (software-reset) boot BLEDevice::init()
// tries to enable an already-enabled controller and aborts -> PANIC boot loop that
// only a physical power cycle clears. Mirrors the deep-sleep teardown in
// enterDeepSleep() (main.cpp), which is why sleep->wake re-inits cleanly.
static void esp32_ble_deinit_before_restart() {
#ifdef OPENDISPLAY_HAS_WIFI
    // F5 (extends PR #114): esp_restart() resets the CPU but not the WiFi radio or
    // open sockets/TLS context. Tear the LAN listener + mbedTLS state down first so
    // the next boot re-inits WiFi cleanly (mirrors the BLE deinit below).
    opendisplay_lan_teardown();
#endif
    ble.stopAdvertising();
    od_hal_delay_ms(200);
    // F7: THIS is the path where a failed teardown actually costs something. esp_restart()
    // resets the CPU but NOT the controller, so if the stack is still up here, the next boot
    // re-enters od_ble_init() against a live controller, nimble_port_init() fails, and BLE is
    // dead for that entire boot with only a log line to explain it. The restart proceeds --
    // refusing to reboot on this would be worse -- but the log now names the cause in advance
    // instead of leaving the next boot's failure unexplained.
    if (ble.end()) {              // clearAll: disables + releases the BT controller
        od_log_info("BLE deinitialized before restart");
    } else {
        od_log_error("BLE teardown FAILED before restart -- the controller is still "
                     "enabled; expect nimble_port_init() to fail on the next boot");
    }
    od_hal_delay_ms(100);
}

void reboot(){
    // Banner logged by the dispatcher (commandName() in communication.cpp).
    od_hal_delay_ms(100);
    esp32_ble_deinit_before_restart();
    esp_restart();
}
/* ESP32 adapter for the shared LED runner.
 *
 * The pattern machine, the software PWM and the group/loop accounting are shared/core/od_led.c.
 * This target has no timer for it: the loop task calls processLedFlash() and the machine's
 * returned delay becomes a deadline compared against od_hal_uptime_ms().
 */

static bool s_led_running = false;
static uint32_t s_led_due_ms = 0;

static struct LedConfig* led_instance(uint8_t instance) {
    if (instance >= globalConfig.led_count) {
        return nullptr;
    }
    return &globalConfig.leds[instance];
}

extern "C" void od_led_app_write(uint8_t pin_cfg, bool level_high) {
    if (pin_cfg == 0xFF) {
        return;
    }
    od_hal_gpio_write(pin_cfg, level_high);
}

extern "C" uint8_t od_led_app_mode(uint8_t instance) {
    const struct LedConfig* led = led_instance(instance);
    return (led == nullptr) ? 0u : (uint8_t)(led->reserved[0] & 0x0F);
}

extern "C" void od_led_app_finished(uint8_t instance) {
    struct LedConfig* led = led_instance(instance);
    if (led != nullptr) {
        led->reserved[0] = 0x00;
    }
}

static void led_pump(void) {
    const uint32_t now = od_hal_uptime_ms();
    const uint32_t delay_ms = od_led_service(now);

    if (delay_ms == OD_LED_IDLE) {
        s_led_running = false;
        activeLedInstance = 0xFF;
        return;
    }
    s_led_due_ms = now + delay_ms;
}

void processLedFlash() {
    if (!s_led_running) {
        return;
    }
    /* Wrap-safe: the machine returns the remaining delay on an early call, but skipping the call
     * entirely is cheaper on a loop task that runs every few milliseconds. */
    if ((int32_t)(od_hal_uptime_ms() - s_led_due_ms) < 0) {
        return;
    }
    led_pump();
}

od_cmd_result_t handleLedActivate(const od_cmd_ctx_t *ctx, uint8_t* data, uint16_t len) {
    if (len < 1) {
        uint8_t errorResponse[] = {RESP_NACK, RESP_LED_ACTIVATE_ACK, 0x01, 0x00};
        (void)od_cmd_reply_refusal(ctx, errorResponse, sizeof(errorResponse));
        return OD_CMD_NACK;
    }
    uint8_t ledInstance = data[0];
    struct LedConfig* led = led_instance(ledInstance);
    if (led == nullptr) {
        uint8_t errorResponse[] = {RESP_NACK, RESP_LED_ACTIVATE_ACK, 0x02, 0x00};
        (void)od_cmd_reply_refusal(ctx, errorResponse, sizeof(errorResponse));
        return OD_CMD_NACK;
    }
    if (len >= 1 + OD_LED_PATTERN_LEN) {
        memcpy(led->reserved, data + 1, OD_LED_PATTERN_LEN);
    }

    struct od_led_pins pins;
    pins.r = led->led_1_r;
    pins.g = led->led_2_g;
    pins.b = led->led_3_b;
    pins.flags = led->led_flags;

    if (od_led_activate(ledInstance, &pins, led->reserved, od_hal_uptime_ms()) != 0) {
        /* Mode is not "run": the deployed contract answers success with the LEDs off. */
        (void)od_led_stop(0, false);
        s_led_running = false;
        activeLedInstance = 0xFF;
    } else {
        s_led_running = true;
        activeLedInstance = ledInstance;
        led_pump();
    }
    uint8_t successResponse[] = {RESP_ACK, RESP_LED_ACTIVATE_ACK, 0x00, 0x00};
    (void)od_cmd_reply(ctx, successResponse, sizeof(successResponse));
    return OD_CMD_OK;
}

od_cmd_result_t handleLedStop(const od_cmd_ctx_t *ctx, uint8_t* data, uint16_t len) {
    const bool instance_given = (len >= 1);
    const uint8_t instance = instance_given ? data[0] : 0u;

    if (od_led_stop(instance, instance_given) != 0) {
        uint8_t errorResponse[] = {RESP_NACK, RESP_LED_STOP_ACK, 0x02, 0x00};
        (void)od_cmd_reply_refusal(ctx, errorResponse, sizeof(errorResponse));
        return OD_CMD_NACK;
    }
    s_led_running = false;
    activeLedInstance = 0xFF;
    uint8_t successResponse[] = {RESP_ACK, RESP_LED_STOP_ACK, 0x00, 0x00};
    (void)od_cmd_reply(ctx, successResponse, sizeof(successResponse));
    return OD_CMD_OK;
}


static void ledButtonPressAlert(void) {
    if (s_led_running) {
        return;   // a LED_ACTIVATE run owns the pins
    }
    const struct LedConfig* led = nullptr;
    for (uint8_t i = 0; i < globalConfig.led_count; i++) {
        const struct LedConfig* cand = &globalConfig.leds[i];
        if ((cand->led_flags & OD_LED_FLAG_BUTTON_PRESS) == 0u) continue;
        if (cand->led_1_r == 0xFF && cand->led_2_g == 0xFF &&
            cand->led_3_b == 0xFF && fourthLedPin(cand) == 0xFF) continue;
        led = cand;
        break;
    }
    if (led == nullptr) {
        return;
    }
    const uint8_t pins[4] = {led->led_1_r, led->led_2_g, led->led_3_b, fourthLedPin(led)};
    const uint8_t inv[4] = {OD_LED_FLAG_LED1_INVERT, OD_LED_FLAG_LED2_INVERT,
                            OD_LED_FLAG_LED3_INVERT, OD_LED_FLAG_LED4_INVERT};
    for (int c = 0; c < 4; c++) {
        if (pins[c] != 0xFF) od_hal_gpio_write(pins[c], (led->led_flags & inv[c]) == 0u);
    }
    od_hal_delay_ms(60);
    for (int c = 0; c < 4; c++) {
        if (pins[c] != 0xFF) od_hal_gpio_write(pins[c], (led->led_flags & inv[c]) != 0u);
    }
}

void buttonPressFeedback(uint8_t button_id) {
    // Claim mode keeps the indicators its own (SECURITY_V2 7.4), and the accept hold of a
    // button claim ignores samples taken while an LED or the buzzer runs.
    if (od_claim_mode_active()) {
        return;
    }
    // A config carrying a 0xB2 table owns the press: the table's BUTTON_PRESS entry is the
    // feedback, and the flag bits would double it. Without a table the flag bits apply.
    if (od_action_stats()->tables != 0u) {
        OD_SLIDE(button(od_hal_uptime_ms()));
        od_action_trigger(OD_TRIG_BUTTON_PRESS, (uint16_t)(1u << (button_id & 0x07u)));
        return;
    }
    ledButtonPressAlert();
    passiveBuzzerButtonPressAlert();
}

/* od_action's LED effect: one flash on LED instance 0, as a LED_ACTIVATE run so it is
 * non-blocking and LED_STOP / a later LED_ACTIVATE displace it the usual way. The pattern is
 * the 12-byte LedFlashPattern: mode 1 | (brightness-1) << 4, colour, one loop, one repeat. */
void ledActionFlash(uint8_t colour, uint8_t brightness) {
    struct LedConfig* led = led_instance(0);
    if (led == nullptr) {
        return;
    }
    const uint8_t b = (brightness == 0u) ? 1u : (brightness > 16u ? 16u : brightness);
    uint8_t pat[OD_LED_PATTERN_LEN] = {0};
    pat[0] = (uint8_t)(0x01u | ((uint8_t)(b - 1u) << 4));
    pat[1] = colour;
    pat[2] = 0x11u;   // stage 1: one loop, shortest on-time
    pat[3] = 0x02u;   // inter-loop delay
    pat[10] = 1u;     // group_repeats
    memcpy(led->reserved, pat, OD_LED_PATTERN_LEN);

    struct od_led_pins pins;
    pins.r = led->led_1_r;
    pins.g = led->led_2_g;
    pins.b = led->led_3_b;
    pins.flags = led->led_flags;
    if (od_led_activate(0, &pins, led->reserved, od_hal_uptime_ms()) == 0) {
        s_led_running = true;
        activeLedInstance = 0;
        led_pump();
    }
}

void ledActionStop(void) {
    (void)od_led_stop(0, false);
    s_led_running = false;
    activeLedInstance = 0xFF;
}

// Boost first, publish second: on a target with interval states the publish picks the interval,
// so a boost after it would only reach the release.
static void publishButtonMsd(ButtonState* btn, uint8_t pressed) {
    if (btn == nullptr || btn->byte_index >= 11) {
        return;
    }
    buttonPressCounts[btn - buttonStates] = btn->press_count;
    dynamicreturndata[btn->byte_index] = (uint8_t)((btn->button_id & 0x07u) |
                                                   ((btn->press_count & 0x0Fu) << 3) |
                                                   (pressed ? 0x80u : 0u));
    WakeActions::noteInput();
    od_adv_app_boost();
    updatemsdata();
}

// From 15 to 1: released with count 0 is what every boot advertises before the first press.
static inline uint8_t nextPressCount(uint8_t count) {
    return (uint8_t)(count % 15u + 1u);
}

void buttonWakeDeliverSyntheticClick(int idx) {
    ButtonState* btn = &buttonStates[idx];
    btn->press_count = nextPressCount(btn->press_count);
    od_log_info("Button wake: synthetic click id=%u pin=%u", btn->button_id, btn->pin);
    publishButtonMsd(btn, 1u);   // before the blocking feedback, so scanners see it first
    buttonPressFeedback(btn->button_id);
    // Still held: the real release edge fires the ISR. Released during boot: publish the release,
    // or a host never sees the lift.
    const bool pinState = (od_hal_gpio_read(btn->pin) != 0);
    const bool stillHeld = btn->inverted ? !pinState : pinState;
    if (!stillHeld) {
        od_hal_delay_ms(80);
        publishButtonMsd(btn, 0u);
    }
}

void processButtonEvents() {
    powerButtonPoll();
    pollConfiguredPowerOffButtons();   // no-op unless the board declares a latch
    pollAdcButtons();                  // no-op off ESP32 (see the ADC ladder guard)
    if (buttonEventPending) {
        od_hal_gpio_irq_lock();
        buttonEventPending = false;
        uint8_t changedButtonIndex = lastChangedButtonIndex;
        lastChangedButtonIndex = 0xFF;
        od_hal_gpio_irq_unlock();
        od_log_debug("Button event pending: %u", changedButtonIndex);
        // The button that changed last is served last: it keeps a shared MSD byte, and the action
        // runner holds only the newest event.
        for (uint8_t n = 1; n <= buttonStateCount; n++) {
            ButtonState* btn = &buttonStates[(changedButtonIndex + n) % buttonStateCount];
            od_hal_gpio_irq_lock();
            const bool changed = btn->changed;
            const bool newPress = btn->press_waiting;
#if OD_SLIDE_DEBUG
            const uint32_t edge = btn->pressed_ms;
#endif
            btn->changed = false;
            btn->press_waiting = false;
            od_hal_gpio_irq_unlock();
            if (!changed) continue;
            bool pinState = (od_hal_gpio_read(btn->pin) != 0);
            bool logicalPressed = btn->inverted ? !pinState : pinState;
            od_log_debug("Pin state: %d, Logical pressed: %d, inverted: %d", pinState, logicalPressed, btn->inverted);
            uint8_t logicalState = logicalPressed ? 1 : 0;
            od_log_debug("Button: %u, Press count: %u, Current state: %u", btn->button_id, btn->press_count, logicalState);
            // Publish before feedback: the LED/buzzer delays would postpone the advertisement.
            publishButtonMsd(btn, logicalState);
            if (newPress) {
                buttonPressFeedback(btn->button_id);
                OD_SLIDE(button(edge));
            }
        }
    }
}

/* One-shot diagnostic blink on the selected instance -- boot patterns, not a LED_ACTIVATE run.
 * The ramp is the shared one; only instance selection is ESP32's. */
void flashLed(uint8_t color, uint8_t brightness) {
    if (activeLedInstance == 0xFF) {
        for (uint8_t i = 0; i < globalConfig.led_count; i++) {
            if (globalConfig.leds[i].led_type == 1) {
                activeLedInstance = i;
                break;
            }
        }
        if (activeLedInstance == 0xFF) return;
    }
    const struct LedConfig* led = led_instance(activeLedInstance);
    if (led == nullptr) return;

    struct od_led_pins pins;
    pins.r = led->led_1_r;
    pins.g = led->led_2_g;
    pins.b = led->led_3_b;
    pins.flags = led->led_flags;
    od_led_flash_once(&pins, color, brightness);
}

// A press that is over sooner, before the loop has seen it, is contact bounce or a glitch.
#define BUTTON_MIN_PRESS_MS 20u
// A press that begins sooner after the last one is that press again: its contact bounces.
#define BUTTON_MIN_GAP_MS 20u

void IRAM_ATTR handleButtonISR(uint8_t buttonIndex) {
    if (buttonIndex >= MAX_BUTTONS || !buttonStates[buttonIndex].initialized) return;
    ButtonState* btn = &buttonStates[buttonIndex];
    bool pinState = (od_hal_gpio_read(btn->pin) != 0);
    bool pressed = btn->inverted ? !pinState : pinState;
    uint8_t newState = pressed ? 1 : 0;
    if (newState != btn->current_state) {
        btn->current_state = newState;
        btn->changed = true;
        lastChangedButtonIndex = buttonIndex;
        if (pressed) {
            btn->press_count = nextPressCount(btn->press_count);
            // A waiting press keeps its start time, or bounce at its release would take it back.
            // A press made during a claim belongs to the claim.
            if (!btn->press_waiting && !powerLatchClaimReserved() &&
                od_hal_uptime_ms() - btn->released_ms >= BUTTON_MIN_GAP_MS) {
                btn->press_waiting = true;
                btn->pressed_ms = od_hal_uptime_ms();
            }
        } else if (btn->press_waiting && od_hal_uptime_ms() - btn->pressed_ms < BUTTON_MIN_PRESS_MS) {
            btn->press_waiting = false;
        } else {
            btn->released_ms = od_hal_uptime_ms();
        }
        buttonEventPending = true;
    }
}

#if OD_LIGHT_SLEEP
static volatile bool s_buttonsWake;
#endif

void IRAM_ATTR buttonISR(void* arg) {
    uint8_t buttonIndex = (uint8_t)(uintptr_t)arg;
#if OD_LIGHT_SLEEP
    if (s_buttonsWake) gpio_intr_disable((gpio_num_t)buttonStates[buttonIndex].pin);   // a level: it would fire again at once
#endif
    handleButtonISR(buttonIndex);
#if OD_LIGHT_SLEEP
    lightSleepWakeFromIsr();   // also when not armed: the loop may be just about to wait
#endif
}

#if OD_LIGHT_SLEEP
bool buttonsNeedPolling(void) {
    return adcLadderCount > 0u;
}

bool powerOffButtonDown(void) {
    if (!powerLatchDffConfigured() && !powerLatchMosfetConfigured()) return false;
    for (uint8_t i = 0; i < buttonStateCount; i++) {
        const ButtonState &btn = buttonStates[i];
        if (btn.initialized && btn.power_off && (od_hal_gpio_read(btn.pin) != 0) != btn.inverted) return true;
    }
    return false;
}

// A pin ends light sleep by its level, not by an edge. While armed, every button wakes the chip with
// the level it does not have now.
void buttonsArmWake(bool arm) {
    if (arm) s_buttonsWake = true;
    for (uint8_t i = 0; i < buttonStateCount; i++) {
        if (!buttonStates[i].initialized) continue;
        const gpio_num_t pin = (gpio_num_t)buttonStates[i].pin;
        if (arm) {
            gpio_wakeup_enable(pin, gpio_get_level(pin) != 0 ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
            continue;
        }
        gpio_intr_disable(pin);
        gpio_wakeup_disable(pin);
        gpio_sleep_sel_dis(pin);   // gpio_wakeup_disable() hands the pin back to be cut off in light sleep
        gpio_set_intr_type(pin, GPIO_INTR_ANYEDGE);
    }
    if (arm) return;
    s_buttonsWake = false;   // before the first edge comes in: buttonISR() would switch its pin off
    for (uint8_t i = 0; i < buttonStateCount; i++) {
        if (buttonStates[i].initialized) gpio_intr_enable((gpio_num_t)buttonStates[i].pin);
    }
    // An edge while the interrupts were being switched over.
    od_hal_gpio_irq_lock();
    for (uint8_t i = 0; i < buttonStateCount; i++) handleButtonISR(i);
    od_hal_gpio_irq_unlock();
}
#endif

void initButtons() {
    od_log_info("=== Initializing Buttons ===");
    buttonStateCount = 0;
    for (uint8_t i = 0; i < MAX_BUTTONS; i++) {
        buttonStates[i].initialized = false;
        buttonStates[i].button_id = 0;
        buttonStates[i].press_count = 0;
        buttonStates[i].current_state = 0;
        buttonStates[i].byte_index = 0xFF;
        buttonStates[i].pin = 0xFF;
        buttonStates[i].instance_index = 0xFF;
        buttonStates[i].power_off = false;
        buttonStates[i].power_off_hold_ms = 0;
    }
    adcLadderCount = 0;
    if (globalConfig.binary_input_count == 0) return;
    for (uint8_t instanceIdx = 0; instanceIdx < globalConfig.binary_input_count; instanceIdx++) {
        struct BinaryInputs* input = &globalConfig.binary_inputs[instanceIdx];
        // The `continue` is the load-bearing half: a ladder input that falls through
        // to the digital path below gets a CHANGE interrupt attached to the ladder
        // pin, which is worse than the feature simply not working.
        if (input->input_type == BINARY_INPUT_TYPE_ADC_LADDER) {
            registerAdcLadder(input);
            continue;
        }
        if (input->input_type != OD_INPUT_TYPE_BUTTON) continue;
        if (input->button_data_byte_index > 10) continue;
        uint16_t instanceHoldMs = (input->power_off_hold_sec == 0) ? 3000u : (uint16_t)input->power_off_hold_sec * 1000u;
        uint8_t* instancePins[8] = {
            &input->input_pin_1,&input->input_pin_2,&input->input_pin_3,&input->input_pin_4,
            &input->input_pin_5,&input->input_pin_6,&input->input_pin_7,&input->input_pin_8
        };
        for (uint8_t pinIdx = 0; pinIdx < 8; pinIdx++) {
            if (input->pins_used != 0 && (input->pins_used & (1 << pinIdx)) == 0) {
                continue;
            }
            uint8_t pin = *instancePins[pinIdx];
            if (!od_esp_gpio_in_range(pin)) continue;
            if (touch_input_gpio_is_touch_int(pin)) {
                od_log_debug("Button: skip pin %u (reserved for GT911 INT)", pin);
                continue;
            }
            if (buttonStateCount >= MAX_BUTTONS) break;
            ButtonState* btn = &buttonStates[buttonStateCount];
            btn->button_id = (input->instance_number * 8) + pinIdx;
            if (btn->button_id > 7) btn->button_id = btn->button_id % 8;
            btn->byte_index = input->button_data_byte_index;
            btn->pin = pin;
            btn->instance_index = instanceIdx;
            btn->press_count = 0;
            btn->pin_offset = pinIdx;
            btn->inverted = (input->invert & (1 << pinIdx)) != 0;
            btn->power_off = (input->power_off_flags & (1 << pinIdx)) != 0;
            btn->power_off_hold_ms = instanceHoldMs;
            bool hasPullup = (input->pullups & (1 << pinIdx)) != 0;
            bool hasPulldown = (input->pulldowns & (1 << pinIdx)) != 0;
            // One call where Arduino needed two: pinMode(INPUT) followed by a conditional
            // re-pinMode with the pull. od_hal_gpio_config_input() takes both pulls, and
            // asking for neither is the plain-INPUT case, so the intermediate configuration
            // that existed only because Arduino had no combined form is gone. The pad ends in
            // the same state.
            od_hal_gpio_config_input(pin, hasPullup, hasPulldown);
            od_hal_delay_ms(10);
            bool initialPinState = (od_hal_gpio_read(pin) != 0);
            bool initialPressed = btn->inverted ? !initialPinState : initialPinState;
            btn->current_state = initialPressed ? 1 : 0;
            od_hal_gpio_config_irq_arg(pin, OD_GPIO_EDGE_BOTH, buttonISR,
                                       (void*)(uintptr_t)buttonStateCount);
            btn->initialized = true;
            buttonStateCount++;
        }
    }
    if (buttonStateCount > 0) {
        for (uint8_t i = 0; i < buttonStateCount; i++) {
            if (buttonStates[i].initialized) {
                od_hal_gpio_irq_disable(buttonStates[i].pin);
            }
        }
        od_hal_delay_ms(50);
        buttonEventPending = false;
        lastChangedButtonIndex = 0xFF;
        for (uint8_t i = 0; i < buttonStateCount; i++) {
            if (!buttonStates[i].initialized) continue;
            ButtonState* btn = &buttonStates[i];
            bool pinState = (od_hal_gpio_read(btn->pin) != 0);
            bool initialPressed = btn->inverted ? !pinState : pinState;
            if (btn->current_state && !initialPressed) btn->released_ms = od_hal_uptime_ms();
            btn->current_state = initialPressed ? 1 : 0;
            btn->press_count = buttonPressCounts[i];
            btn->changed = false;
            btn->press_waiting = false;
        }
        for (uint8_t i = 0; i < buttonStateCount; i++) {
            if (buttonStates[i].initialized) {
                od_hal_gpio_irq_enable(buttonStates[i].pin);
            }
        }
    }
}

// SECURITY_V2 7.11: the buttons initButtons() would register from the config in use, by the
// same rules, without the ones that switch the device off (a power_off flag, or the power
// latch's own button). Reads the config only, so it is valid before initButtons() has run.
extern "C" uint8_t od_claim_app_buttons(struct od_hold_button *out, uint8_t cap) {
    uint8_t n = 0;
    uint8_t registered = 0;
    const bool latchButton = powerLatchMosfetConfigured() || powerLatchDffConfigured();
    for (uint8_t instanceIdx = 0; instanceIdx < globalConfig.binary_input_count; instanceIdx++) {
        const struct BinaryInputs* input = &globalConfig.binary_inputs[instanceIdx];
        if (input->input_type != OD_INPUT_TYPE_BUTTON || input->button_data_byte_index > 10) continue;
        const uint8_t instancePins[8] = {
            input->input_pin_1, input->input_pin_2, input->input_pin_3, input->input_pin_4,
            input->input_pin_5, input->input_pin_6, input->input_pin_7, input->input_pin_8
        };
        for (uint8_t pinIdx = 0; pinIdx < 8; pinIdx++) {
            const uint8_t bit = (uint8_t)(1u << pinIdx);
            const uint8_t pin = instancePins[pinIdx];
            if (input->pins_used != 0 && (input->pins_used & bit) == 0) continue;
            if (pin == 0xFF || touch_input_gpio_is_touch_int(pin)) continue;
            if (registered >= MAX_BUTTONS) return n;
            registered++;
            if ((input->power_off_flags & bit) != 0) continue;
            if (latchButton && pin == globalConfig.system_config.pwr_pin_3) continue;
            if (n >= cap) return n;
            out[n].pin = pin;
            out[n].flags = (uint8_t)(((input->invert & bit) != 0 ? OD_HOLD_BTN_ACTIVE_LOW : 0u) |
                                     ((input->pullups & bit) != 0 ? OD_HOLD_BTN_PULL_UP : 0u) |
                                     ((input->pulldowns & bit) != 0 ? OD_HOLD_BTN_PULL_DOWN : 0u));
            n++;
        }
    }
    return n;
}

extern "C" bool od_claim_app_hold_blank(void) {
    return od_sec2_app_display_busy() || s_led_running || buzzerActive();
}

extern "C" uint32_t od_claim_app_link_id(bool verify) {
    (void)verify;
    const auto owner = linkOwnerId();
    return owner.who == OWNER_BLE && ble.instanceLive(owner.handle, owner.epoch) ? owner.epoch : 0u;
}

void enterDFUMode() {
    // Banner logged by the dispatcher (commandName() in communication.cpp).


    od_log_info("ENTER_DFU: unlocking SMP OTA");
    od_smp_unlock();
}

static od_cmd_result_t deepSleepNack(const od_cmd_ctx_t *ctx, uint8_t err) {
    uint8_t errorResponse[] = {RESP_NACK, RESP_DEEP_SLEEP, err, 0x00};
    (void)od_cmd_reply_refusal(ctx, errorResponse, sizeof(errorResponse));
    return OD_CMD_NACK;
}

// PERSIST: rewrite deep_sleep_time_seconds in the stored record, then in RAM. No config reload:
// nothing else changed, and a reload would clear the session the ACK is sealed under. Not in the
// scratch: a CONFIG_READ that has not sent everything yet still reads from there.
static bool persistDeepSleepCycle(uint16_t seconds) {
    uint32_t len;
    uint8_t *blob = od_config_store_payload(getConfigWorkspace(&len));
    len = OD_CONFIG_MAX_SIZE;
    if (!loadConfig(blob, &len)) {
        od_log_warn("Deep sleep cycle: stored config unreadable");
        return false;
    }
    if (od_deep_sleep_patch_config(blob, len, seconds) == 0u) {
        od_log_warn("Deep sleep cycle: no power_option in the stored config");
        return false;
    }
    if (!saveConfig(blob, len)) {
        od_log_warn("Deep sleep cycle: config save failed");
        return false;
    }
    globalConfig.power_option.deep_sleep_time_seconds = seconds;
    return true;
}

od_cmd_result_t handleDeepSleepCommand(const od_cmd_ctx_t *ctx, const uint8_t* payload, uint16_t payloadLen) {
    // Banner logged by the dispatcher (commandName() in communication.cpp).
    // Short forms: optional [seconds:2 BE] one-shot override, 60 s floor (clamped), no reply on
    // success. Extended form: first sleep, then a cycle, optionally persisted; ACKed before the
    // device sleeps. Wire contract: CMD_DEEP_SLEEP in opendisplay_protocol.h.
    struct od_deep_sleep_req req;
    const uint8_t parseErr = od_deep_sleep_parse(od_span_make(payload, payloadLen), &req);
    if (payloadLen == 1) {
        od_log_warn("Malformed 0x%04X payload length 1 -- ignoring", CMD_DEEP_SLEEP);
    }
    if (!deepSleepPowerMode(globalConfig.power_option.power_mode)) {
        od_log_warn("Device not battery powered - 0x%04X rejected", CMD_DEEP_SLEEP);
        return deepSleepNack(ctx, OD_ERR_DEEP_SLEEP_NOT_BATTERY);
    }
    if (globalConfig.power_option.deep_sleep_time_seconds == 0) {
        od_log_warn("Deep sleep disabled in config - 0x%04X rejected", CMD_DEEP_SLEEP);
        return deepSleepNack(ctx, OD_ERR_DEEP_SLEEP_DISABLED);
    }
    if (parseErr != OD_DEEP_SLEEP_PARSE_OK) {
        od_log_warn("0x%04X extended form rejected: first %u s, cycle %u s, persist %u",
                    CMD_DEEP_SLEEP, (unsigned)req.first_s, (unsigned)req.cycle_s, (unsigned)req.persist);
        return deepSleepNack(ctx, parseErr);
    }
    if (claimBlocksDeepSleep()) {
        // Match the SEC2 restoration refusal before accepting a cycle or a one-shot sleep.
        const uint8_t busy[] = {RESP_NACK, RESP_DEEP_SLEEP, OD_SEC_ERR_BUSY};
        (void)od_cmd_reply_refusal(ctx, busy, sizeof busy);
        return OD_CMD_NACK;
    }
    if (!req.extended) {
        /* No reply on success, deliberately: the device enters deep sleep and the link drops.
         * The reservation goes unused and the caller releases it. */
        enterDeepSleep(true, req.first_s);
        return OD_CMD_OK;
    }

    uint8_t status = OD_DEEP_SLEEP_CYCLE_RTC;
    if (req.persist) {
        const uint16_t cycle = (uint16_t)req.cycle_s;   // parse bounds PERSIST to 65535
        if (cycle == globalConfig.power_option.deep_sleep_time_seconds) {
            status = OD_DEEP_SLEEP_CYCLE_UNCHANGED;
        } else if (persistDeepSleepCycle(cycle)) {
            status = OD_DEEP_SLEEP_CYCLE_PERSISTED;
        } else {
            return deepSleepNack(ctx, OD_ERR_DEEP_SLEEP_PERSIST_FAILED);
        }
        deepSleepClearRtcCycle();   // the stored value is the cycle now
    } else if (req.cycle_s != 0u) {
        deepSleepSetRtcCycle(req.cycle_s);
    }
    const uint32_t inForce = deepSleepRtcCycle() ? deepSleepRtcCycle()
                                                 : globalConfig.power_option.deep_sleep_time_seconds;
    od_log_info("Deep sleep cycle %u s (%s), first sleep %u s", (unsigned)inForce,
                status == OD_DEEP_SLEEP_CYCLE_PERSISTED ? "persisted"
                : status == OD_DEEP_SLEEP_CYCLE_UNCHANGED ? "already stored" : "RTC",
                (unsigned)(req.first_s ? req.first_s : inForce));

    /* The extended form promises an ACK before the link drops, so flush it with a bounded wait
     * (as CMD_POWER_OFF does): after enterDeepSleep() there is no next loop pass. */
    uint8_t ok[] = {RESP_ACK, RESP_DEEP_SLEEP, status,
                    (uint8_t)(inForce & 0xFFu), (uint8_t)((inForce >> 8) & 0xFFu),
                    (uint8_t)((inForce >> 16) & 0xFFu), (uint8_t)((inForce >> 24) & 0xFFu)};
    (void)od_cmd_reply(ctx, ok, sizeof(ok));
    {
        const uint32_t deadline = od_hal_uptime_ms() + 300u;
        while (od_txq_flush(od_hal_uptime_ms(), deadline) == OD_TXQ_BUSY) {
            od_hal_delay_ms(5);
        }
    }
    enterDeepSleep(true, req.first_s);   // 0 = sleep one cycle
    return OD_CMD_OK;
}

od_cmd_result_t handlePowerOffCommand(const od_cmd_ctx_t *ctx, const uint8_t* payload, uint16_t payloadLen) {
    // Banner logged by the dispatcher (commandName() in communication.cpp).
    // CMD_POWER_OFF request is bare [0x00][0x52]; any trailing payload is RESERVED
    // and ignored (unlike CMD_DEEP_SLEEP 0x0053, this has no duration payload).
    (void)payload;
    (void)payloadLen;
    // Both predicates return false on a board without that latch, which falls through to the
    // NACK below. Callers need no guard of their own.
    if (powerLatchDffConfigured() || powerLatchMosfetConfigured()) {
        // Fire-and-forget hard rail-cut: queue the ACK, then release the latch (D-FF: clock D
        // low; MOSFET: drive pwr_pin_2 low, e.g. the M5Paper's GPIO2). On latch HW the rail
        // usually drops before the ACK is actually transmitted. On USB the MOSFET path parks in
        // deep sleep until reset or the pwr_pin_3 button.
        /* THE FLUSH IS NOT OPTIONAL, and it is the only reply site where that is true. Every other
         * queued response is drained by the loop; after powerLatchTriggerOff() there is no next
         * pass. Without this the ack is queued and then the rail is cut under it -- which on LAN
         * is a regression from delivered to never sent, because the shipped sender wrote LAN
         * replies straight to the socket rather than through a queue.
         *
         * Bounded, and the 100 ms is now the deadline rather than a bare sleep: on latch hardware
         * the rail usually drops before a BLE notification is really on air anyway, so this buys
         * the ack a chance, it does not promise delivery. */
        uint8_t ok[] = {RESP_ACK, RESP_POWER_OFF, 0x00, 0x00};
        (void)od_cmd_reply(ctx, ok, sizeof(ok));
        {
            const uint32_t deadline = od_hal_uptime_ms() + 100u;
            while (od_txq_flush(od_hal_uptime_ms(), deadline) == OD_TXQ_BUSY) {
                od_hal_delay_ms(5);
            }
        }
        powerLatchTriggerOff();
        return OD_CMD_OK;
    }
    // ANCHOR(power-off-no-latch-fallback): FUTURE WORK for a later agent/implementer.
    // On non-latch BATTERY targets, implement "enter deep sleep with NO wake timer"
    // (sleep indefinitely; wake only on button/reset) as the closest equivalent to a
    // hard power-off, instead of the unsupported NACK below. Caveats before doing so:
    //   1. This DEVIATES from the current protocol, which mandates
    //      OD_ERR_POWER_OFF_UNSUPPORTED (0x00) for non-latch targets — update the
    //      0x0052 @response contract in opendisplay-protocol/src/opendisplay_protocol.h
    //      FIRST, then propagate the header and implement here.
    //   2. enterDeepSleep(true, 0) currently means "use the configured duration", NOT
    //      "no timer" — a genuinely timer-less deep-sleep entry path must be added.
    //   3. Mains-powered targets (deepSleepPowerMode() false) must STILL NACK — never
    //      sleep a device that cannot self-repower.
    // Until that lands: capability-gated NACK. Scope: OD_ERR_POWER_OFF_* only — do NOT
    // conflate with 0x53 deep sleep (a device that refuses 0x52 may still accept 0x53).
    od_log_warn("No power latch on this target - 0x%04X rejected", CMD_POWER_OFF);
    uint8_t errorResponse[] = {RESP_NACK, RESP_POWER_OFF, OD_ERR_POWER_OFF_UNSUPPORTED, 0x00};
    (void)od_cmd_reply_refusal(ctx, errorResponse, sizeof(errorResponse));
    return OD_CMD_NACK;
}
