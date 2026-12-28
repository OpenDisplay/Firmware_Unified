// Whether a board on battery may sleep between its adverts.
#include "device_control.h"
#include "display_service.h"
#include "esp_timer.h"
#include "light_sleep.h"
#include "od_ble.h"
#include "od_claim_app.h"
#include "od_config.h"
#include "od_sd_esp.h"
#include "power_latch.h"
#include "soc/rtc.h"
#include "usb_power.h"

#undef NDEBUG
#include <cassert>
#include <initializer_list>

struct od_config globalConfig;
bool wifiInitialized;

static bool cardInUse, usbPower, adcButtons, mosfetLatch, powerOffButton, panelPowered, claimScreen, fastAdverts;

bool od_sd_esp_idle() { return !cardInUse; }
#if !CONFIG_ESP_CONSOLE_USB_CDC
static bool usbKnown;
bool usbPowerKnown(void) { return usbKnown; }
#endif
bool usbPowerPresent(void) { return usbPower; }
void usbPowerArmWake(bool) {}
bool buttonsNeedPolling(void) { return adcButtons; }
void buttonsArmWake(bool) {}
bool powerOffButtonDown(void) { return powerOffButton; }
bool powerLatchMosfetConfigured(void) { return mosfetLatch; }
bool epdSessionIsWarm(void) { return panelPowered; }
bool od_claim_app_hold_blank(void) { return claimScreen; }
bool od_ble_advertising_fast(void) { return fastAdverts; }
bool od_ble_advertising_active(void) { return true; }

extern "C" {
esp_err_t __wrap_esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out);
esp_err_t __real_esp_timer_create(const esp_timer_create_args_t *, esp_timer_handle_t *out)
{
    static int timer;
    *out = reinterpret_cast<esp_timer_handle_t>(&timer);
    return ESP_OK;
}
esp_err_t __real_esp_timer_start_once(esp_timer_handle_t, uint64_t) { return ESP_OK; }
uint32_t __real_rtc_clk_cal(rtc_cal_sel_t, uint32_t) { return 0u; }
int __real_btdm_osi_funcs_register(void *) { return 0; }
}

static bool sleeps() { return lightSleepWait(1000u); }

int main()
{
    globalConfig.power_option.power_mode = OD_POWER_MODE_BATTERY;
    lightSleepBtStarting();
    esp_timer_create_args_t args = {};
    args.name = "btSlp";
    esp_timer_handle_t timer;
    assert(__wrap_esp_timer_create(&args, &timer) == ESP_OK);
    lightSleepBtStarted();
    lightSleepBtResets(false);
    assert(sleeps());

    for (bool *awake : {&cardInUse, &usbPower, &wifiInitialized, &adcButtons, &mosfetLatch, &powerOffButton,
                        &panelPowered, &claimScreen, &fastAdverts}) {
        *awake = true;
        assert(!sleeps());
        *awake = false;
        assert(sleeps());
    }

    globalConfig.power_option.power_mode = OD_POWER_MODE_USB;
    assert(!sleeps());
    globalConfig.power_option.power_mode = OD_POWER_MODE_SOLAR;
    assert(sleeps());

    // Touch is off while it sleeps, so the board has to notice USB power.
    globalConfig.touch_controller_count = 1;
    assert(!sleeps());
#if !CONFIG_ESP_CONSOLE_USB_CDC
    usbKnown = true;
    assert(sleeps());
#endif
    return 0;
}
