#include "light_sleep.h"

#if OD_LIGHT_SLEEP

#include <string.h>

#include "esp_attr.h"
#include "esp_bt.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_private/esp_clk.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "soc/rtc.h"

#include "od_ble.h"
#include "od_claim_app.h"
#include "od_config.h"
#include "device_control.h"
#include "display_service.h"
#include "od_sd_esp.h"
#include "power_latch.h"
#include "usb_power.h"

extern struct od_config globalConfig;
extern bool wifiInitialized;

// Bluetooth and ESP-IDF's light sleep count the same internal 136 kHz clock, but each measures its
// speed for itself. The chip wakes 1.8 ms before Bluetooth's own sleep time is over; where the two
// values differ by more than that, Bluetooth is woken too late and stays silent until a restart.
//   - Light sleep takes Bluetooth's value instead of measuring over 10 cycles before every sleep.
//   - Bluetooth gets a value that is 3 % too short, so a drift of the clock can only make it early.
//     The advertising interval gets 3 % longer, and esp_timer loses 3 % while the chip sleeps.
//   - The wake-up for Bluetooth comes another 2 ms earlier.
// A new connection needs a fourth one. Its first packets come 7.5 to 100 ms apart and Bluetooth would sleep
// between them, before anyone knows of the connection. Each time it would listen 3 % of that sleep too late,
// and some connections would fail.
//   - Bluetooth stays awake where its next event is less than half a second away. Adverts are further apart.
// All of them hook into ESP-IDF at link time (main/CMakeLists.txt) and depend on how 5.5.4 and 5.5.5 do it.
static_assert(ESP_IDF_VERSION == ESP_IDF_VERSION_VAL(5, 5, 4) ||
              ESP_IDF_VERSION == ESP_IDF_VERSION_VAL(5, 5, 5),
              "check the hooks below against this ESP-IDF before trusting light sleep with it");

#define BT_CAL_SHORTER_PERCENT 3u
#define BT_WAKE_EARLIER_US     2000u
#define LIGHT_SLEEP_CAL_CYCLES 10u     // RTC_CLK_SRC_CAL_CYCLES in esp_hw_support/sleep_modes.c
#define BT_MIN_SLEEP_HALF_SLOTS 1600   // of 312.5 us

// Where the functions that ESP-IDF gives the controller have the one that decides about a sleep: struct
// osi_funcs_t in bt/controller/esp32c3/bt.c, which is also the ESP32-S3's.
#define BT_OSI_MAGIC           0xFADEBEADu
#define BT_OSI_VERSION         0x0001000Bu
#define BT_OSI_SLEEP_CHECK     37

// Bluetooth goes to sleep after every advert. If it did so before and then not for the time of four
// adverts, it hangs.
#define BT_SILENT_LIMIT_MS     8000u

static volatile bool s_low;                    // asleep between adverts, at 80 MHz when awake
static uint32_t s_rtcCal;                      // length of a clock cycle as measured at the start
static uint32_t s_btCal;                       // the same as Bluetooth believes it to be
static esp_timer_handle_t s_btTimer;           // wakes the chip for Bluetooth
static volatile uint32_t s_btSleeps;           // how often Bluetooth went to sleep
static uint32_t s_btSleepsSeen;                // as of the last lightSleepWait()
static bool s_btSlept;                         // it did since the controller started
static uint32_t s_btSilentMs;
static volatile bool s_linkUp;
static bool s_btMaySleep = true;               // as far as the loop task is concerned
static bool s_btResets;                        // from the start of the controller until NimBLE is ready
static SemaphoreHandle_t s_wake;
static SemaphoreHandle_t s_btSwitch;           // held to change what btSleepUpdate() looks at
static esp_pm_lock_handle_t s_awake;           // held outside of s_low

typedef bool (*bt_sleep_check_t)(int32_t *halfSlots);
static bt_sleep_check_t s_btSleepCheck;        // ESP-IDF's

static bool IRAM_ATTR btSleepCheck(int32_t *halfSlots)
{
    return *halfSlots >= BT_MIN_SLEEP_HALF_SLOTS && s_btSleepCheck(halfSlots);
}

extern "C" {

int __real_btdm_osi_funcs_register(void *funcs);
int __wrap_btdm_osi_funcs_register(void *funcs)
{
    uintptr_t *f = static_cast<uintptr_t *>(funcs);
    if (f[0] == BT_OSI_MAGIC && f[1] == BT_OSI_VERSION) {
        s_btSleepCheck = reinterpret_cast<bt_sleep_check_t>(f[BT_OSI_SLEEP_CHECK]);
        f[BT_OSI_SLEEP_CHECK] = reinterpret_cast<uintptr_t>(&btSleepCheck);
    }
    return __real_btdm_osi_funcs_register(funcs);
}

esp_err_t __real_esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out);
esp_err_t __wrap_esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
    const esp_err_t err = __real_esp_timer_create(args, out);
    if (err == ESP_OK && args->name != nullptr && strcmp(args->name, "btSlp") == 0) {
        s_btTimer = *out;
    }
    return err;
}

esp_err_t __real_esp_timer_start_once(esp_timer_handle_t timer, uint64_t us);
esp_err_t IRAM_ATTR __wrap_esp_timer_start_once(esp_timer_handle_t timer, uint64_t us)
{
    if (timer != nullptr && timer == s_btTimer) {
        s_btSleeps = s_btSleeps + 1u;
        if (us > BT_WAKE_EARLIER_US + 1000u) us -= BT_WAKE_EARLIER_US;
    }
    return __real_esp_timer_start_once(timer, us);
}

uint32_t __real_rtc_clk_cal(rtc_cal_sel_t clk, uint32_t cycles);
uint32_t IRAM_ATTR __wrap_rtc_clk_cal(rtc_cal_sel_t clk, uint32_t cycles)
{
    if (s_low && cycles == LIGHT_SLEEP_CAL_CYCLES) return s_btCal;
    return __real_rtc_clk_cal(clk, cycles);
}

}  // extern "C"

void lightSleepWake(void)
{
    xSemaphoreGive(s_wake);
}

void IRAM_ATTR lightSleepWakeFromIsr(void)
{
    if (s_wake == nullptr) return;   // buttons come up before Bluetooth
    BaseType_t higher = pdFALSE;
    xSemaphoreGiveFromISR(s_wake, &higher);
    portYIELD_FROM_ISR(higher);
}

// A link needs the accuracy of the main crystal. The controller keeps it running, and the whole chip
// awake, for as long as it may not sleep itself.
// It decides about its sleep at the end of an advert, so it has the permission before the chip is to
// sleep: one that comes later costs an interval at full current. And it needs it during a reset, which
// NimBLE does at the start and after a fault: without, it does not set its sleep up and refuses it until
// the next one.
static void btSleepUpdate(void)
{
    if (s_btResets || (s_btMaySleep && !s_linkUp)) {
        (void)esp_bt_sleep_enable();
    } else {
        (void)esp_bt_sleep_disable();
    }
}

void lightSleepBtStarting(void)
{
    s_btResets = true;
    if (s_wake == nullptr) {
        static StaticSemaphore_t wake, btSwitch;
        s_wake = xSemaphoreCreateBinaryStatic(&wake);
        s_btSwitch = xSemaphoreCreateMutexStatic(&btSwitch);
        s_rtcCal = esp_clk_slowclk_cal_get();
        s_btCal = s_rtcCal - (uint32_t)((uint64_t)s_rtcCal * BT_CAL_SHORTER_PERCENT / 100u);
    }
    esp_clk_slowclk_cal_set(s_btCal);   // the controller reads it once, while it starts
}

void lightSleepBtStarted(void)
{
    esp_clk_slowclk_cal_set(s_rtcCal);
}

static void btMaySleep(bool may)
{
    if (may == s_btMaySleep) return;
    xSemaphoreTake(s_btSwitch, portMAX_DELAY);
    s_btMaySleep = may;
    btSleepUpdate();
    xSemaphoreGive(s_btSwitch);
}

void lightSleepBtResets(bool on)
{
    xSemaphoreTake(s_btSwitch, portMAX_DELAY);
    s_btResets = on;
    btSleepUpdate();
    xSemaphoreGive(s_btSwitch);
    if (!on) lightSleepWake();   // the loop has to start advertising
}

void lightSleepBtStopping(void)
{
    lightSleepEnd();
    s_btTimer = nullptr;
    s_linkUp = false;
    s_btSleepsSeen = s_btSleeps;
    s_btSlept = false;
    s_btSilentMs = 0;
}

void lightSleepLinkChanged(bool up)
{
    xSemaphoreTake(s_btSwitch, portMAX_DELAY);
    s_linkUp = up;
    btSleepUpdate();
    xSemaphoreGive(s_btSwitch);
    lightSleepWake();
}

// ADC buttons and a power button on a latch are polled at the loop's usual pace, and Wi-Fi has a power
// saving of its own. Touch is off on battery then (od_touch_app.cpp), so the board has to notice USB power.
bool lightSleepPossible(void)
{
    return s_btTimer != nullptr && globalConfig.power_option.power_mode == OD_POWER_MODE_BATTERY &&
           (globalConfig.touch_controller_count == 0u || usbPowerKnown()) && !buttonsNeedPolling() &&
           !powerLatchMosfetConfigured() && !powerLatchDffConfigured() && !wifiInitialized;
}

static bool begin(void)
{
    static const esp_pm_config_t kLow = {.max_freq_mhz = 80, .min_freq_mhz = 40, .light_sleep_enable = true};
    if (s_low) return true;
    if (s_awake == nullptr) {
        esp_log_level_set("pm", ESP_LOG_WARN);   // it logs every esp_pm_configure()
        if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "od_awake", &s_awake) != ESP_OK) return false;
        esp_pm_lock_acquire(s_awake);
    }
    if (esp_pm_configure(&kLow) != ESP_OK) return false;
    (void)esp_sleep_enable_gpio_wakeup();
    s_low = true;
    esp_pm_lock_release(s_awake);
    return true;
}

void lightSleepEnd(void)
{
    // Light sleep stays switched on and the lock prevents it: switching it off would give back the
    // memory for the CPU state, and getting it again later can fail.
    static const esp_pm_config_t kFull = {.max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
                                          .min_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
                                          .light_sleep_enable = true};
    if (!s_low) return;
    esp_pm_lock_acquire(s_awake);
    s_low = false;
    (void)esp_pm_configure(&kFull);
    // For a deep sleep: it picks its own wake-up pins, and ESP-IDF would leave on the RTC peripherals
    // that it needed for these.
    (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
    (void)esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_AUTO);
}

bool lightSleepWait(uint32_t maxMs)
{
    if (s_btTimer == nullptr) return false;   // Bluetooth is off
    const bool possible = lightSleepPossible() && !usbPowerPresent();
    btMaySleep(possible);
    if (maxMs == 0u || !possible || s_linkUp || epdSessionIsWarm() || od_claim_app_hold_blank() ||
        od_ble_advertising_fast() || !od_sd_esp_idle() || !begin()) {
        lightSleepEnd();
        return false;
    }
    buttonsArmWake(true);
    usbPowerArmWake(true);
    const bool woken = xSemaphoreTake(s_wake, pdMS_TO_TICKS(maxMs)) == pdTRUE;
    usbPowerArmWake(false);
    buttonsArmWake(false);
    // A sleep from before the wait counts too: the first one begins during the start.
    const uint32_t sleeps = s_btSleeps;
    if (sleeps != s_btSleepsSeen) {
        s_btSleepsSeen = sleeps;
        s_btSlept = true;
        s_btSilentMs = 0;
    } else if (!od_ble_advertising_active()) {
        s_btSilentMs = 0;
    } else if (!woken) {
        s_btSilentMs += maxMs;
    }
    if (woken) lightSleepEnd();
    return true;
}

bool lightSleepBluetoothHung(void)
{
    return s_btSlept && s_btSilentMs >= BT_SILENT_LIMIT_MS;
}

#endif  // OD_LIGHT_SLEEP
