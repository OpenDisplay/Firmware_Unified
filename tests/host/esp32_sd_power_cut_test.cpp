#include <cassert>
#include <csetjmp>

#include "driver/gpio.h"
#include "esp_sleep.h"
#include "od_config.h"
#include "od_hal_gpio.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "od_sd_esp.h"
#include "od_watchdog_app.h"
#include "power_latch.h"
#include "rtc_pcf8563.h"
#if OD_ESP32_STORE_COEXISTENCE && OD_STORE_ORDERED_NAV
#include "od_action.h"
#include "od_store_qualified_esp.h"
#endif

struct od_config globalConfig;

namespace {
constexpr uint8_t latch_pin = 7u;
constexpr uint8_t clock_or_button_pin = 8u;
std::jmp_buf sleep_exit;
bool dff;
bool guarded;
bool data_low;
bool rail_cut;
unsigned rtc_cancels;
unsigned rtc_failures;
bool latch_held;
bool drained;
bool isolated;
bool sleeping;
unsigned discards;
unsigned failures;
unsigned waits;
unsigned feeds;
unsigned quiesce_attempts;
bool claim_reserved;
uint32_t now;
bool controlled;
bool held;
unsigned qualified_saves;
unsigned timing_drops;
#if OD_ESP32_STORE_COEXISTENCE && OD_STORE_ORDERED_NAV
constexpr unsigned kQualifiedSave = 1u;
#else
constexpr unsigned kQualifiedSave = 0u;
#endif

void run(bool flip_flop, bool card_mounted, unsigned drain_failures, unsigned cancel_failures = 0u)
{
    dff = flip_flop;
    guarded = card_mounted;
    data_low = rail_cut = latch_held = drained = isolated = sleeping = false;
    rtc_cancels = 0u;
    rtc_failures = cancel_failures;
    timing_drops = 0u;
    discards = waits = feeds = quiesce_attempts = qualified_saves = 0u;
    controlled = false;
    failures = drain_failures;
    globalConfig.system_config.device_flags = dff ? OD_DEVICE_FLAG_PWR_LATCH_DFF : OD_DEVICE_FLAG_PWR_LATCH;
    globalConfig.system_config.pwr_pin_2 = latch_pin;
    globalConfig.system_config.pwr_pin_3 = clock_or_button_pin;
    if (setjmp(sleep_exit) == 0) {
        powerLatchTriggerOff();
        assert(dff);
    }
    assert(rail_cut && latch_held && drained && isolated);
    assert(sleeping == !dff);
    // Cancelled before the rail goes, again after a failure, and the rail goes either way.
    const unsigned cancels = cancel_failures < RTC_CANCEL_ATTEMPTS ? cancel_failures + 1u : RTC_CANCEL_ATTEMPTS;
    assert(rtc_cancels == (dff ? 0u : cancels));
    assert(timing_drops == OD_SLIDE_DEBUG);
    assert(discards == static_cast<unsigned>(card_mounted));
    assert(waits == drain_failures && feeds == waits);
    assert(quiesce_attempts == 0u && qualified_saves == kQualifiedSave);
}

void test_button_retry()
{
    dff = false;
    guarded = controlled = true;
    data_low = rail_cut = latch_held = drained = isolated = sleeping = held = false;
    failures = discards = quiesce_attempts = now = qualified_saves = 0u;
    globalConfig.system_config.device_flags = OD_DEVICE_FLAG_PWR_LATCH;

    powerButtonPoll();
    held = true;
    powerButtonPoll();
    now = 2999u;
    powerButtonPoll();
    assert(!rail_cut && quiesce_attempts == 0u);

    now = 3000u;
    claim_reserved = true;
    powerButtonPoll();
    assert(quiesce_attempts == 0u);
    powerButtonPoll();
    assert(quiesce_attempts == 0u && guarded && !rail_cut && !data_low);

    claim_reserved = false;
    powerButtonPoll();
    assert(guarded && !rail_cut && !data_low && quiesce_attempts == 1u);

    if (setjmp(sleep_exit) == 0) {
        powerButtonPoll();
        assert(false);
    }
    assert(!guarded && discards == 0u && quiesce_attempts == 2u && qualified_saves == kQualifiedSave);
    assert(rail_cut && latch_held && drained && isolated && sleeping);
}
}

#if OD_ESP32_STORE_COEXISTENCE && OD_STORE_ORDERED_NAV
// Power-off keeps the qualified navigation as deep sleep does: in RTC memory for a button wake
// whose rail held, and the cursor in NVS for the cold boot after the rail drops.
bool od_store_qualified_esp_sleep(bool persist)
{
    assert(persist && !guarded && !rail_cut && !data_low);
    ++qualified_saves;
    return true;
}

bool slideshowSaveCursor()
{
    assert(!guarded && !rail_cut && qualified_saves == 0u);
    return true;
}

const od_action_stats_t *od_action_stats(void)
{
    static od_action_stats_t stats;
    stats.tables = 1u;
    return &stats;
}
#endif

#if OD_SLIDE_DEBUG
void od_slide_drop()
{
    assert(!rail_cut);
    ++timing_drops;
}
#endif

void od_sd_esp_discard_for_power_cut()
{
    assert(!rail_cut);
    if (guarded) {
        ++discards;
        guarded = false;
    }
}

bool powerLatchClaimReserved() { return claim_reserved; }

bool od_sd_esp_quiesce()
{
    assert(controlled && guarded && !rail_cut && !data_low);
    if (++quiesce_attempts == 1u) return false;
    guarded = held = false;
    return true;
}

bool od_sd_esp_guard_quiesce()
{
    assert(!guarded && rail_cut && !isolated && !sleeping);
    if (failures != 0u) {
        --failures;
        return false;
    }
    drained = true;
    return true;
}

void od_watchdog_app_service()
{
    assert(rail_cut && latch_held && !drained);
    ++feeds;
}

void od_hal_delay_ms(uint32_t ms)
{
    if (!rail_cut) {
        assert(ms == 10u && rtc_cancels != 0u);
        return;
    }
    assert(ms == 50u && rail_cut && latch_held && !isolated && !sleeping);
    ++waits;
}

void od_hal_delay_us(uint32_t us)
{
    assert(dff && us == 50u);
}

uint32_t od_hal_uptime_ms()
{
    return now;
}

void od_hal_gpio_config_output(uint8_t pin, bool high)
{
    assert(!guarded);
    if (pin == latch_pin) {
        assert(!high);
        data_low = true;
        if (!dff) rail_cut = true;
    } else {
        assert(dff && pin == clock_or_button_pin && !high);
    }
}

bool rtcCancelWake()
{
    assert(!rail_cut);
    return ++rtc_cancels > rtc_failures;
}

void od_hal_gpio_write(uint8_t pin, bool high)
{
    assert(!guarded && dff && pin == clock_or_button_pin && data_low && high);
    rail_cut = true;
}

void od_hal_gpio_config_input(uint8_t pin, bool pull_up, bool pull_down)
{
    assert(!guarded && !dff && pin == clock_or_button_pin && pull_up && !pull_down);
    if (rail_cut) assert(drained);
}

int od_hal_gpio_read(uint8_t pin)
{
    assert(pin == clock_or_button_pin);
    return held ? 0 : 1;
}

esp_err_t gpio_hold_dis(gpio_num_t pin)
{
    assert(pin == latch_pin || (dff && pin == clock_or_button_pin));
    return ESP_OK;
}

esp_err_t gpio_hold_en(gpio_num_t pin)
{
    assert(pin == latch_pin && rail_cut);
    latch_held = true;
    return ESP_OK;
}

void gpio_deep_sleep_hold_en() {}

void esp_sleep_config_gpio_isolate()
{
    assert(rail_cut && drained && !sleeping);
    isolated = true;
}

esp_err_t esp_deep_sleep_enable_gpio_wakeup(uint64_t pins, int level)
{
    assert(drained && isolated && pins == (UINT64_C(1) << clock_or_button_pin));
    assert(level == ESP_GPIO_WAKEUP_GPIO_LOW);
    return ESP_OK;
}

void sleepHoldForSleep()
{
    assert(drained && isolated && latch_held);
}

void esp_deep_sleep_start()
{
    assert(drained && isolated && latch_held);
    sleeping = true;
    longjmp(sleep_exit, 1);
}

int main()
{
    run(false, false, 0u);
    run(false, false, 0u, 1u);
    run(false, false, 0u, RTC_CANCEL_ATTEMPTS);
    run(false, true, 2u);
    run(true, true, 2u);
    test_button_retry();
}
