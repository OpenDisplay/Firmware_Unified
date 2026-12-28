// Button edges that arrive while loop() is away, for example during a refresh: the real ISR and
// processButtonEvents() from device_control.cpp, with each pin's level set by the test.

#include "buzzer_control.h"
#include "device_control.h"
#include "driver/gpio.h"
#include "light_sleep.h"
#include "od_action.h"
#include "od_adv_app.h"
#include "od_claim_mode.h"
#include "od_config.h"
#include "od_hal_adc.h"
#include "od_hal_gpio.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_sd_esp.h"
#include "power_latch.h"
#include "structs.h"
#include "touch_input.h"
#include "wake_action.h"

#include <algorithm>
#include <cassert>
#include <vector>

struct od_config globalConfig;
ButtonState buttonStates[MAX_BUTTONS];
uint8_t buttonPressCounts[MAX_BUTTONS];
uint8_t buttonStateCount;
uint8_t dynamicreturndata[11];
volatile bool buttonEventPending;
volatile uint8_t lastChangedButtonIndex;

static constexpr uint8_t A = 4u, B = 5u;   // pins; A is button 0 in MSD byte 0, B is 1 in byte 1
static uint32_t now;
static bool down[8];
static od_hal_gpio_irq_arg_fn isr[8];
static void *isrArg[8];
static bool irqOn[8];
static uint8_t pressedAtEnable;   // the pin that goes down as soon as its interrupt is on again
static void (*afterRead)(), (*everyMs)();   // what happens right after the next read of a pin, and in a wait
static bool claimReserved, latch, switchedOff;
static std::vector<uint16_t> actions;

uint32_t od_hal_uptime_ms() { return now; }
void od_hal_delay_ms(uint32_t ms)
{
    for (; ms != 0u; --ms) {
        ++now;
        if (everyMs) everyMs();
    }
}

int od_hal_gpio_read(uint8_t pin)
{
    const int level = down[pin] ? 0 : 1;
    if (const auto then = afterRead) {
        afterRead = nullptr;
        then();
    }
    return level;
}
void od_hal_gpio_write(uint8_t, bool) {}
void od_hal_gpio_config_input(uint8_t, bool, bool) {}
int od_hal_gpio_config_irq_arg(uint8_t pin, od_hal_gpio_edge_t, od_hal_gpio_irq_arg_fn fn, void *arg)
{
    isr[pin] = fn;
    isrArg[pin] = arg;
    irqOn[pin] = true;
    return 0;
}
void od_hal_gpio_irq_disable(uint8_t pin) { irqOn[pin] = false; }
void od_hal_gpio_irq_enable(uint8_t pin) { irqOn[pin] = true; }
void od_hal_gpio_irq_lock() {}
void od_hal_gpio_irq_unlock() {}
bool od_hal_adc_pin_readable(uint8_t) { return false; }
void od_hal_adc_set_atten(uint8_t, od_hal_adc_atten_t) {}
int od_hal_adc_read(uint8_t) { return 0; }

bool touch_input_gpio_is_touch_int(uint8_t) { return false; }
void powerButtonPoll() {}
bool powerLatchDffConfigured() { return latch; }
bool powerLatchMosfetConfigured() { return false; }
bool powerLatchClaimReserved() { return claimReserved; }
void powerLatchTriggerOff() { switchedOff = true; }
bool od_sd_esp_quiesce() { return true; }
void passiveBuzzerPowerOffAlert() {}
void passiveBuzzerButtonPressAlert() {}

int gpio_get_level(gpio_num_t pin) { return down[pin] ? 0 : 1; }
esp_err_t gpio_set_intr_type(gpio_num_t, gpio_int_type_t) { return ESP_OK; }
esp_err_t gpio_wakeup_enable(gpio_num_t, gpio_int_type_t) { return ESP_OK; }
esp_err_t gpio_wakeup_disable(gpio_num_t) { return ESP_OK; }
esp_err_t gpio_sleep_sel_dis(gpio_num_t) { return ESP_OK; }
esp_err_t gpio_intr_disable(gpio_num_t pin) { irqOn[pin] = false; return ESP_OK; }
void lightSleepWakeFromIsr() {}

void WakeActions::noteInput() {}
void od_adv_app_boost() {}
void updatemsdata() {}
bool od_claim_mode_active() { return false; }
const od_action_stats_t *od_action_stats()
{
    static od_action_stats_t stats;
    stats.tables = 1u;
    return &stats;
}
void od_action_trigger(uint8_t trigger, uint16_t arg)
{
    assert(trigger == OD_TRIG_BUTTON_PRESS);
    actions.push_back(arg);
}

static void edge(uint8_t pin, bool closed)
{
    down[pin] = closed;
    if (irqOn[pin]) isr[pin](isrArg[pin]);
}
static void press(uint8_t pin) { edge(pin, true); }
static void release(uint8_t pin) { edge(pin, false); }
esp_err_t gpio_intr_enable(gpio_num_t pin)
{
    irqOn[pin] = true;
    if (pressedAtEnable == pin) {
        pressedAtEnable = 0u;
        press((uint8_t)pin);
    }
    return ESP_OK;
}
static void tap(uint8_t pin, uint32_t ms)
{
    press(pin);
    now += ms;
    release(pin);
}

static uint8_t msd(uint8_t id, uint8_t count, bool pressed)
{
    return (uint8_t)(id | (count << 3) | (pressed ? 0x80u : 0u));
}

static void wake()
{
    globalConfig = {};
    globalConfig.binary_input_count = 2u;
    for (uint8_t i = 0; i < 2u; ++i) {
        auto &input = globalConfig.binary_inputs[i];
        input.input_type = OD_INPUT_TYPE_BUTTON;
        input.pins_used = input.invert = (uint8_t)(1u << i);
        (i == 0u ? input.input_pin_1 : input.input_pin_2) = i == 0u ? A : B;
        input.button_data_byte_index = i;
    }
    dynamicreturndata[0] = dynamicreturndata[1] = 0u;
    actions.clear();
    initButtons();
    assert(buttonStateCount == 2u);
}

static void boot()
{
    std::fill_n(buttonPressCounts, MAX_BUTTONS, 0u);   // RTC memory lasts through deep sleep only
    wake();
}

// A host that hears only the end of a press sees it by its count: it has to differ from the one before
// the sleep, and from 0, which every start advertises first.
static void test_every_press_after_a_wake_counts()
{
    for (const bool byTimer : {false, true}) {
        boot();
        uint8_t last = 0u;
        for (unsigned i = 0u; i < 40u; ++i) {
            wake();
            if (byTimer) {
                tap(B, 80u);
                processButtonEvents();
            } else {
                buttonWakeDeliverSyntheticClick(1);
            }
            const uint8_t count = (dynamicreturndata[1] >> 3) & 0x0Fu;
            assert(dynamicreturndata[1] == msd(1u, count, false));
            assert(count != last && count != 0u);
            last = count;
        }
        assert(last == 10u);
    }

    wake();
    buttonWakeDeliverSyntheticClick(0);   // a button counts its own presses
    assert(dynamicreturndata[0] == msd(0u, 1u, false));
}

static void test_tap_between_two_passes()
{
    boot();
    tap(A, 80u);
    processButtonEvents();
    assert(dynamicreturndata[0] == msd(0u, 1u, false));
    assert(actions == std::vector<uint16_t>{1u << 0});
    processButtonEvents();
    assert(actions.size() == 1u);

    now += 40u;   // a fast double press
    tap(A, 80u);
    now += 1u;
    tap(A, 2u);   // the contact bounces as it opens
    processButtonEvents();
    assert(actions.size() == 2u);
}

static void test_two_buttons_between_two_passes()
{
    boot();
    tap(A, 80u);
    tap(B, 80u);
    processButtonEvents();
    assert(dynamicreturndata[0] == msd(0u, 1u, false));
    assert(dynamicreturndata[1] == msd(1u, 1u, false));
    // The action runner keeps the newest event, so the newest press has to come last.
    assert((actions == std::vector<uint16_t>{1u << 0, 1u << 1}));

    actions.clear();
    now += 40u;
    tap(B, 80u);
    tap(A, 80u);
    processButtonEvents();
    assert((actions == std::vector<uint16_t>{1u << 1, 1u << 0}));
}

static void test_one_press_acts_once()
{
    boot();
    press(A);
    processButtonEvents();
    assert(dynamicreturndata[0] == msd(0u, 1u, true));
    assert(actions.size() == 1u);
    now += 500u;
    release(A);
    now += 1u;
    tap(A, 2u);
    processButtonEvents();
    assert(actions.size() == 1u);
    assert((dynamicreturndata[0] & 0x80u) == 0u);

    boot();
    tap(A, 2u);   // nothing but a glitch on the line
    processButtonEvents();
    assert(actions.empty());

    down[A] = true;   // held since before the ISR was attached
    boot();
    now += 500u;
    release(A);
    processButtonEvents();
    assert(actions.empty());
}

static void test_a_bouncing_contact_acts_once()
{
    // One press that bounces at both ends. The loop looks after any of its edges, awake or woken by it.
    static const uint8_t gaps[] = {0u, 1u, 15u, 80u, 1u, 2u};
    for (unsigned looks = 0u; looks < 128u; ++looks) {
        boot();
        for (unsigned edge = 0u; edge < 6u; ++edge) {
            const bool look = (looks & (1u << edge)) != 0u, asleep = look && looks >= 64u;
            if (asleep) buttonsArmWake(true);
            now += gaps[edge];
            if (edge % 2u == 0u) {
                press(A);
            } else {
                release(A);
            }
            if (asleep) buttonsArmWake(false);
            if (look) processButtonEvents();
        }
        processButtonEvents();
        assert(actions.size() == 1u);
    }

    down[A] = true;   // the press that woke the display
    boot();
    buttonWakeDeliverSyntheticClick(0);
    now += 500u;
    release(A);
    now += 1u;
    press(A);
    processButtonEvents();
    now += 2u;
    release(A);
    processButtonEvents();
    assert(actions.size() == 1u);
}

static void test_a_press_while_the_loop_looks()
{
    boot();
    tap(A, 80u);
    afterRead = [] { now += 40u; press(A); };   // a fast double press: the pin was still open when the loop read it
    processButtonEvents();
    assert(afterRead == nullptr);
    now += 80u;
    release(A);
    processButtonEvents();
    assert(actions.size() == 2u);
    now += 1u;
    press(A);
    processButtonEvents();
    now += 2u;
    release(A);
    processButtonEvents();
    assert(actions.size() == 2u);
}

static void test_the_waking_press_ends_while_the_buttons_start()
{
    // Its contact opens 5 ms before the interrupts are on again, and closes once more for 32 ms.
    static uint32_t off, opened;
    off = opened = 0u;
    boot();
    down[A] = true;
    everyMs = [] {
        if (!irqOn[A] && ++off == 45u) {
            release(A);
            opened = now;
        } else if (opened != 0u && now == opened + 8u) {
            press(A);
        } else if (opened != 0u && now == opened + 40u) {
            release(A);
        }
    };
    boot();
    buttonWakeDeliverSyntheticClick(0);
    everyMs = nullptr;
    assert(off == 50u && buttonEventPending);
    processButtonEvents();
    assert(actions.size() == 1u);
}

static void test_claim_discards_the_press()
{
    boot();
    claimReserved = true;
    tap(A, 3000u);
    claimReserved = false;
    processButtonEvents();
    assert(dynamicreturndata[0] == msd(0u, 1u, false));
    assert(actions.empty());
}

// A pin ends light sleep by its level, and its interrupt goes off with that. Afterwards it reports edges.
static void test_buttons_after_light_sleep()
{
    boot();
    for (uint8_t atEnable : {0u, 4u, 5u}) {
        now += 40u;
        buttonsArmWake(true);
        if (atEnable == 0u) press(A);
        pressedAtEnable = atEnable;
        buttonsArmWake(false);
        const uint8_t pin = atEnable == 0u ? A : atEnable;
        now += 80u;
        release(pin);
        processButtonEvents();
        assert(actions.size() == 1u && !(dynamicreturndata[pin - A] & 0x80u));
        now += 40u;
        tap(pin, 80u);
        processButtonEvents();
        assert(actions.size() == 2u);
        actions.clear();
    }
}

// The loop times the hold, so it may not sleep before the button is up again.
static void test_a_held_power_button_keeps_the_loop_awake()
{
    boot();
    ButtonState &button = buttonStates[0];
    button.power_off = true;
    button.power_off_hold_ms = 3000u;
    assert(!powerOffButtonDown());
    press(A);
    assert(!powerOffButtonDown());    // without a latch it switches nothing off
    latch = true;
    assert(powerOffButtonDown());
    release(A);
    assert(!powerOffButtonDown());
    press(B);
    assert(!powerOffButtonDown());
    release(B);

    processButtonEvents();
    press(A);
    for (const uint32_t start = now; powerOffButtonDown() && now - start < 2900u; now += 5u) processButtonEvents();
    assert(!switchedOff);
    for (unsigned i = 0; i < 40u; ++i, now += 5u) processButtonEvents();
    assert(switchedOff);
    release(A);
    latch = false;
}

int main()
{
    test_a_held_power_button_keeps_the_loop_awake();
    test_buttons_after_light_sleep();
    test_one_press_acts_once();
    test_a_bouncing_contact_acts_once();
    test_a_press_while_the_loop_looks();
    test_the_waking_press_ends_while_the_buttons_start();
    test_claim_discards_the_press();
    test_tap_between_two_passes();
    test_two_buttons_between_two_passes();
    test_every_press_after_a_wake_counts();
}
