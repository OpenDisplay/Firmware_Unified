// The pulls that button pins keep in the deep sleep of an ESP32-S3.

#include "device_control.h"
#include "driver/rtc_io.h"
#include "esp_sleep.h"
#include "od_check.h"
#include "structs.h"
#include "wake_button.h"

struct od_config globalConfig;
ButtonState buttonStates[MAX_BUTTONS];
uint8_t buttonStateCount;

static bool up[GPIO_NUM_MAX], down[GPIO_NUM_MAX];
static uint64_t armed;

static void button(uint8_t pin, bool activeLow)
{
    ButtonState &b = buttonStates[buttonStateCount];
    b.initialized = true;
    b.pin = pin;
    b.pin_offset = buttonStateCount++;
    b.inverted = activeLow;
}

int main()
{
    button(2u, true);
    button(3u, true);
    button(4u, false);
    globalConfig.binary_inputs[0].pullups = 1u << 1;
    globalConfig.binary_inputs[0].pulldowns = 1u << 2;
    down[2] = down[4] = true;   // as after a reset
    armButtonWakeSources();
    CHECK(armed == ((1u << 2) | (1u << 3) | (1u << 4)));

    CASE("a button with an external pull-up gets no pull");
    CHECK(!up[2] && !down[2]);
    CASE("the config's pulls stay");
    CHECK(up[3] && !down[3]);
    CHECK(!up[4] && down[4]);

    CASE("a button with an external pull-down gets no pull");
    buttonStateCount = 0u;
    globalConfig.binary_inputs[0] = {};
    armed = 0u;
    button(1u, false);
    up[1] = true;   // as after a reset
    armButtonWakeSources();
    CHECK(armed == 1u << 1 && !up[1] && !down[1]);
    return OD_CHECK_REPORT("esp32_wake_pulls");
}

int gpio_get_level(gpio_num_t pin) { return pin != 1 && pin != 4; }   // nobody presses a button
esp_err_t rtc_gpio_pullup_en(gpio_num_t pin) { up[pin] = true; return ESP_OK; }
esp_err_t rtc_gpio_pullup_dis(gpio_num_t pin) { up[pin] = false; return ESP_OK; }
esp_err_t rtc_gpio_pulldown_en(gpio_num_t pin) { down[pin] = true; return ESP_OK; }
esp_err_t rtc_gpio_pulldown_dis(gpio_num_t pin) { down[pin] = false; return ESP_OK; }
bool esp_sleep_is_valid_wakeup_gpio(gpio_num_t) { return true; }
esp_err_t esp_sleep_enable_ext0_wakeup(gpio_num_t pin, int) { armed |= 1ull << pin; return ESP_OK; }
esp_err_t esp_sleep_enable_ext1_wakeup(uint64_t mask, esp_sleep_ext1_wakeup_mode_t) { armed |= mask; return ESP_OK; }
uint64_t esp_sleep_get_ext1_wakeup_status() { return 0u; }
esp_sleep_wakeup_cause_t esp_sleep_get_wakeup_cause() { return ESP_SLEEP_WAKEUP_TIMER; }
