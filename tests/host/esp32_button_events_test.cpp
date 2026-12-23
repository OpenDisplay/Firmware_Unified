// Button edges that arrive while loop() is away, for example during a refresh: the real ISR and
// processButtonEvents() from device_control.cpp, with each pin's level set by the test.

#include "buzzer_control.h"
#include "device_control.h"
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
static bool claimReserved;
static std::vector<uint16_t> actions;

uint32_t od_hal_uptime_ms() { return now; }
void od_hal_delay_ms(uint32_t ms) { now += ms; }

int od_hal_gpio_read(uint8_t pin) { return down[pin] ? 0 : 1; }
void od_hal_gpio_write(uint8_t, bool) {}
void od_hal_gpio_config_input(uint8_t, bool, bool) {}
int od_hal_gpio_config_irq_arg(uint8_t pin, od_hal_gpio_edge_t, od_hal_gpio_irq_arg_fn fn, void *arg)
{
    isr[pin] = fn;
    isrArg[pin] = arg;
    return 0;
}
void od_hal_gpio_irq_disable(uint8_t) {}
void od_hal_gpio_irq_enable(uint8_t) {}
void od_hal_gpio_irq_lock() {}
void od_hal_gpio_irq_unlock() {}
bool od_hal_adc_pin_readable(uint8_t) { return false; }
void od_hal_adc_set_atten(uint8_t, od_hal_adc_atten_t) {}
int od_hal_adc_read(uint8_t) { return 0; }

bool touch_input_gpio_is_touch_int(uint8_t) { return false; }
void powerButtonPoll() {}
bool powerLatchDffConfigured() { return false; }
bool powerLatchMosfetConfigured() { return false; }
bool powerLatchClaimReserved() { return claimReserved; }
void powerLatchTriggerOff() {}
bool od_sd_esp_quiesce() { return true; }
void passiveBuzzerPowerOffAlert() {}
void passiveBuzzerButtonPressAlert() {}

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

static void press(uint8_t pin) { down[pin] = true; isr[pin](isrArg[pin]); }
static void release(uint8_t pin) { down[pin] = false; isr[pin](isrArg[pin]); }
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

// Only the end of the click that a wake makes is on the air. A host sees the press by its count: it
// has to differ from the one before the sleep, and from 0, which every start advertises first.
static void test_every_wake_press_counts()
{
    boot();
    uint8_t last = 0u;
    for (unsigned i = 0u; i < 40u; ++i) {
        wake();
        buttonWakeDeliverSyntheticClick(1);
        const uint8_t count = (dynamicreturndata[1] >> 3) & 0x0Fu;
        assert(dynamicreturndata[1] == msd(1u, count, false));
        assert(count != last && count != 0u);
        last = count;
    }
    assert(last == 10u);

    wake();
    tap(B, 80u);   // it was a timer that woke the display
    processButtonEvents();
    assert(dynamicreturndata[1] == msd(1u, 11u, false));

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

int main()
{
    test_one_press_acts_once();
    test_claim_discards_the_press();
    test_tap_between_two_passes();
    test_two_buttons_between_two_passes();
    test_every_wake_press_counts();
}
