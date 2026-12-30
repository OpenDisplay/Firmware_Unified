#include "buzzer_hw.h"
#include "device_control.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_sleep.h"
#include "od_action.h"
#include "od_adv_app.h"
#include "od_claim_mode.h"
#include "od_config.h"
#include "od_hal_adc.h"
#include "od_hal_gpio.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "od_sd_esp.h"
#include "od_touch_gt911.h"
#include "power_latch.h"
#include "structs.h"
#include "touch_input.h"
#include "wake_action.h"
#include "wake_button.h"

#include <cassert>
#include <csetjmp>
#include <cstring>
#include <initializer_list>
#include <vector>

void initButtons();
void handleButtonISR(uint8_t buttonIndex);

struct od_config globalConfig;
ButtonState buttonStates[MAX_BUTTONS];
uint8_t buttonPressCounts[MAX_BUTTONS];
uint8_t buttonStateCount;
uint8_t dynamicreturndata[11];
volatile bool buttonEventPending;
volatile uint8_t lastChangedButtonIndex;

static uint64_t wake_mask;
static unsigned wake_validation_calls;
static unsigned adc_calls;
static unsigned ledc_calls;
static bool ladder_registered;
static unsigned memory_pin_warnings;
static std::jmp_buf sleeping;
static uint32_t now;
static unsigned quiesce_attempts;
static bool claim_reserved;
static unsigned shutdown_alerts;

static void check_pin(int pin) { assert(pin >= 0 && pin < GPIO_NUM_MAX); }

void _od_log(int level, const char *format, ...)
{
    if (level == OD_LOG_INFO && std::strncmp(format, "ADC ladder: pin ", 16) == 0) {
        ladder_registered = true;
    }
    if (level == OD_LOG_WARN && std::strstr(format, "flash or PSRAM") != nullptr) {
        ++memory_pin_warnings;
    }
}

bool esp_sleep_is_valid_wakeup_gpio(gpio_num_t pin)
{
    check_pin(pin);
    ++wake_validation_calls;
    return true;
}

esp_err_t esp_deep_sleep_enable_gpio_wakeup(uint64_t mask, int)
{
    assert((mask >> GPIO_NUM_MAX) == 0u);
    wake_mask |= mask;
    return ESP_OK;
}

void esp_sleep_config_gpio_isolate() {}
void esp_deep_sleep_start() { std::longjmp(sleeping, 1); }
void sleepHoldForSleep() {}

esp_err_t gpio_config(const gpio_config_t *config)
{
    assert(config->pin_bit_mask != 0 && (config->pin_bit_mask >> GPIO_NUM_MAX) == 0);
    return gpio_set_direction(__builtin_ctzll(config->pin_bit_mask), config->mode);
}
esp_err_t gpio_install_isr_service(int) { return ESP_OK; }
esp_err_t gpio_set_intr_type(gpio_num_t pin, gpio_int_type_t) { check_pin(pin); return ESP_OK; }
esp_err_t gpio_isr_handler_remove(gpio_num_t pin) { check_pin(pin); return ESP_OK; }
esp_err_t gpio_isr_handler_add(gpio_num_t pin, gpio_isr_t, void *)
{
    check_pin(pin);
    return ESP_OK;
}
esp_err_t gpio_intr_enable(gpio_num_t pin) { check_pin(pin); return ESP_OK; }
esp_err_t gpio_intr_disable(gpio_num_t pin) { check_pin(pin); return ESP_OK; }
uint32_t od_hal_uptime_ms() { return now; }

bool powerLatchClaimReserved() { return claim_reserved; }
bool rtcConsumeWake() { return false; }

bool od_sd_esp_quiesce()
{
    return ++quiesce_attempts == 2u;
}

void passiveBuzzerPowerOffAlert() { ++shutdown_alerts; }
void passiveBuzzerButtonPressAlert() { assert(false); }
void WakeActions::noteInput() { assert(false); }
void od_adv_app_boost() { assert(false); }
void updatemsdata() { assert(false); }
bool od_claim_mode_active() { assert(false); return false; }
const od_action_stats_t *od_action_stats() { assert(false); return nullptr; }
void od_action_trigger(uint8_t, uint16_t) { assert(false); }

void od_hal_delay_ms(uint32_t) {}
void od_hal_delay_us(uint32_t) {}
uint32_t od_touch_gt911_init(const struct od_config *, uint32_t) { return 0; }
bool od_touch_gt911_is_int_pin(const struct od_config *, uint8_t) { return false; }
bool od_touch_gt911_sleep(const struct od_config *cfg, uint8_t index)
{
    return cfg->touch_controllers[index].int_pin != OD_PIN_UNUSED;
}

esp_err_t adc_oneshot_io_to_channel(int pin, adc_unit_t *unit, adc_channel_t *channel)
{
    check_pin(pin);
    ++adc_calls;
    *unit = ADC_UNIT_1;
    *channel = 0;
    return ESP_OK;
}
esp_err_t adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *, adc_oneshot_unit_handle_t *unit)
{
    *unit = &adc_calls;
    return ESP_OK;
}
esp_err_t adc_oneshot_config_channel(adc_oneshot_unit_handle_t, adc_channel_t,
                                     const adc_oneshot_chan_cfg_t *) { return ESP_OK; }
esp_err_t adc_oneshot_read(adc_oneshot_unit_handle_t, adc_channel_t, int *raw)
{
    *raw = 1;
    return ESP_OK;
}

esp_err_t ledc_timer_config(const ledc_timer_config_t *) { return ESP_OK; }
esp_err_t ledc_channel_config(const ledc_channel_config_t *channel)
{
    check_pin(channel->gpio_num);
    ++ledc_calls;
    return ESP_OK;
}
esp_err_t ledc_set_duty(int, ledc_channel_t, uint32_t) { return ESP_OK; }
esp_err_t ledc_update_duty(int, ledc_channel_t) { return ESP_OK; }
esp_err_t ledc_stop(int, ledc_channel_t, uint32_t) { return ESP_OK; }

// GPIO12 and 13 of the ESP32-C3 stay usable: the Xteink X4 has its power latch on 13.
static bool memory_pin(uint8_t pin)
{
#if CONFIG_IDF_TARGET_ESP32C3
    return pin >= 14u && pin <= 17u;
#elif CONFIG_SPIRAM_MODE_OCT
    return pin >= 26u && pin <= 37u;
#else
    return pin >= 27u && pin <= 32u;
#endif
}

static void test_hal(uint8_t pin, bool usable)
{
    fake_esp32_reset();
    od_hal_gpio_config_output(pin, true);
    od_hal_gpio_config_input(pin, true, false);
    od_hal_gpio_set_mode_output(pin);
    od_hal_gpio_write(pin, true);
    assert((fake_esp32_gpio_calls != 0u) == usable);
    assert(od_hal_gpio_pin_valid(pin) == usable);
}

static void test_buttons(uint8_t pin, bool usable)
{
    globalConfig = {};
    globalConfig.binary_input_count = 1;
    auto &input = globalConfig.binary_inputs[0];
    input.input_type = OD_INPUT_TYPE_BUTTON;
    uint8_t BinaryInputs::* const fields[] = {
        &BinaryInputs::input_pin_1, &BinaryInputs::input_pin_2, &BinaryInputs::input_pin_3,
        &BinaryInputs::input_pin_4, &BinaryInputs::input_pin_5, &BinaryInputs::input_pin_6,
        &BinaryInputs::input_pin_7, &BinaryInputs::input_pin_8,
    };
    for (unsigned i = 0; i < 8; ++i) {
        input.pins_used = 1u << i;
        input.*fields[i] = pin;
        initButtons();
        assert(buttonStateCount == (usable ? 1u : 0u));

        // Exercise wake admission independently of registration.
        buttonStateCount = 1;
        buttonStates[0].initialized = true;
        buttonStates[0].pin = pin;
        buttonStates[0].instance_index = 0;
        buttonStates[0].pin_offset = i;
        fake_esp32_input_level = 0;
        wake_mask = wake_validation_calls = 0;
        armButtonWakeSources();
        assert(wake_validation_calls == (usable ? 1u : 0u));
        assert(wake_mask == (usable ? UINT64_C(1) << pin : 0u));
    }

    input.input_type = 3;  // ADC ladder
    input.input_pin_1 = pin;
    input.reserved[0] = 1; // one button, thresholds 2 and 0
    input.reserved[2] = 2;
    adc_calls = 0;
    ladder_registered = false;
    initButtons();
    assert(adc_calls == (usable ? 3u : 0u));
    assert(ladder_registered == usable);
}

static void test_latch(uint8_t pin, bool usable)
{
    globalConfig = {};
    auto &system = globalConfig.system_config;
    system.device_flags = OD_DEVICE_FLAG_PWR_LATCH_DFF;
    system.pwr_pin_2 = pin;
    system.pwr_pin_3 = 2;
    fake_esp32_reset();
    powerLatchBegin();
    powerLatchHoldForSleep();
    assert(powerLatchConfigured() == usable);
    assert(fake_esp32_pin_held(pin) == usable);
    system.pwr_pin_2 = 2;
    system.pwr_pin_3 = pin;
    fake_esp32_reset();
    powerLatchBegin();
    assert(powerLatchConfigured() == usable);
    if (!usable) assert(fake_esp32_gpio_calls == 0u);

    system.device_flags = OD_DEVICE_FLAG_PWR_LATCH;
    buttonStateCount = 0;
    fake_esp32_input_level = 1;
    wake_mask = wake_validation_calls = 0;
    armButtonWakeSources();
    assert(wake_validation_calls == (usable ? 1u : 0u));
    assert(wake_mask == (usable ? UINT64_C(1) << pin : 0u));
    wake_mask = 0;
    if (setjmp(sleeping) == 0) powerLatchTriggerOff();
    assert(wake_mask == (usable ? UINT64_C(1) << pin : 0u));
}

static void power_off_button_edge(int level)
{
    fake_esp32_input_level = level;
    handleButtonISR(0);
    buttonEventPending = false;  // reporting the press is not under test
}

static void test_configured_power_off()
{
    constexpr uint8_t latch_pin = 2u;
    globalConfig = {};
    globalConfig.system_config.device_flags = OD_DEVICE_FLAG_PWR_LATCH_DFF;
    globalConfig.system_config.pwr_pin_2 = latch_pin;
    globalConfig.system_config.pwr_pin_3 = 3u;
    initButtons();
    buttonStateCount = 1;
    buttonStates[0] = {};
    buttonStates[0].initialized = true;
    buttonStates[0].power_off = true;
    buttonStates[0].inverted = true;
    buttonStates[0].pin = 4u;
    buttonStates[0].power_off_hold_ms = 1000u;

    fake_esp32_reset();
    processButtonEvents();
    fake_esp32_input_level = 0;
    processButtonEvents();
    now = 1000u;
    claim_reserved = true;
    processButtonEvents();
    assert(quiesce_attempts == 0u);
    processButtonEvents();
    assert(quiesce_attempts == 0u && shutdown_alerts == 0u && !fake_esp32_pin_held(latch_pin));

    claim_reserved = false;
    processButtonEvents();
    assert(quiesce_attempts == 1u && shutdown_alerts == 0u);
    assert(fake_esp32_gpio_write_count == 0u && !fake_esp32_pin_held(latch_pin));

    processButtonEvents();
    assert(quiesce_attempts == 2u && shutdown_alerts == 1u);
    assert(fake_esp32_pin_held(latch_pin));
    processButtonEvents();
    assert(quiesce_attempts == 2u && shutdown_alerts == 1u);

    // Two taps, the second one at the end of a draw that blocked the loop since the first.
    power_off_button_edge(1);
    processButtonEvents();
    power_off_button_edge(0);
    processButtonEvents();
    now += 5000u;
    power_off_button_edge(1);
    power_off_button_edge(0);
    processButtonEvents();
    assert(quiesce_attempts == 2u);

    // Held on through the next draw.
    now += 5000u;
    processButtonEvents();
    assert(quiesce_attempts == 3u);
}

static void test_touch(uint8_t pin, bool usable)
{
    globalConfig = {};
    globalConfig.touch_controller_count = 1;
    auto &touch = globalConfig.touch_controllers[0];
    for (auto field : {&TouchController::rst_pin, &TouchController::enable_pin, &TouchController::int_pin}) {
        touch.rst_pin = touch.enable_pin = touch.int_pin = OD_PIN_UNUSED;
        touch.*field = pin;
        fake_esp32_reset();
        touchPrepareForDeepSleep();
        assert(fake_esp32_pin_held(pin) == usable);
        initTouchInput();
        assert(fake_esp32_hold_released(pin) == usable);
        if (!usable) assert(fake_esp32_gpio_calls == 0u);
    }
}

int main()
{
    std::vector<uint8_t> pins = {GPIO_NUM_MAX, 63, 64, 254, GPIO_NUM_MAX - 1, OD_PIN_UNUSED};
    for (uint8_t pin = 12u; pin <= 37u; ++pin) {
        if (GPIO_IS_VALID_GPIO(pin)) pins.push_back(pin);
    }
    for (uint8_t pin : pins) {
        const bool usable = pin < GPIO_NUM_MAX && !memory_pin(pin);
        memory_pin_warnings = 0;
        test_hal(pin, usable);
        test_buttons(pin, usable);
        test_latch(pin, usable);
        test_touch(pin, usable);
        adc_calls = 0;
        assert(od_hal_adc_read(pin) == (usable ? 1 : 0));
        assert(adc_calls == (usable ? 1u : 0u));
        ledc_calls = 0;
        assert(buzzer_hw_tone_start(pin, 44000u, 50) == usable);
        assert(ledc_calls == (usable ? 1u : 0u));
        buzzer_hw_tone_stop(pin);
        assert(memory_pin_warnings == (memory_pin(pin) ? 1u : 0u));
    }
    test_configured_power_off();
}
