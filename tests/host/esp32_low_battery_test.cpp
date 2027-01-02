/* Drive the ESP32 low-battery path with the action runner and a variable voltage source. */
#include "od_check.h"

#include "low_battery.h"
#include "esp_system.h"   // ESP_RST_* for lowBatteryBoot()
#include "od_action.h"
#include "od_batt_low.h"
#include "od_config.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "od_sensor_bq27220.h"

struct od_config globalConfig;

static uint32_t s_now;
static unsigned s_sleep_calls;
static unsigned s_restarts;
static float s_voltage = 3.2f;
static bool s_usb_power;

float readBatteryVoltageNow() { return s_voltage; }
void esp_restart(void) { ++s_restarts; }
void od_log_flush(void) {}
void od_hal_delay_ms(uint32_t ms) { s_now += ms; }
uint32_t od_hal_uptime_ms(void) { return s_now; }
void od_sensor_bq27220_poll(const struct od_config *, uint32_t) {}
uint8_t od_sensor_bq27220_soc(void) { return UINT8_MAX; }
int8_t od_sensor_bq27220_charging(const struct od_config *) { return 0; }
void usbPowerPoll(void) {}
bool usbPowerPresent(void) { return s_usb_power; }

void enterDeepSleep(bool force, uint32_t)
{
    CHECK(!force && lowBatterySleepPending());
    ++s_sleep_calls;
}

static void asE1003(void)
{
    globalConfig.manufacturer_data.manufacturer_id = OD_MANUFACTURER_SEEED;
    globalConfig.manufacturer_data.board_type = 8u;   // reTerminal E1003
}

/* The action runner case trips the shared RTC state (it ends in a tripped low
 * battery), which the following cases reuse. */
static void testHeldAction(void)
{
    CASE("a held action defers a due low-battery sleep until it has been serviced");
    globalConfig.power_option.power_mode = OD_POWER_MODE_BATTERY;
    globalConfig.power_option.capacity_estimator = OD_CAPACITY_EST_LI_ION;
    asE1003();
    od_action_reload(s_now);
    for (unsigned strike = 1u; strike < OD_BATT_LOW_STRIKES; ++strike) {
        s_now += 60000u;
        lowBatteryTick(false);
    }
    CHECK(s_sleep_calls == 0u);

    s_now += 60000u;
    od_action_trigger(OD_TRIG_BOOT, 0u);
    CHECK(od_action_busy());
    lowBatteryTick(false);
    CHECK(s_sleep_calls == 0u);

    (void)od_action_service(s_now);
    CHECK(!od_action_busy());
    lowBatteryTick(false);
    CHECK(s_sleep_calls == 1u);
}

static void testUsbPower(void)
{
    CASE("USB power defers the low-battery sleep, and charging on USB lets the battery recover");
    CHECK(s_sleep_calls == 1u);
    s_usb_power = true;
    lowBatteryBoot(ESP_RST_DEEPSLEEP, true);       // tripped, on USB: no sleep, no restart
    CHECK(s_sleep_calls == 1u && s_restarts == 0u);
    s_now += 60000u;
    lowBatteryTick(false);
    CHECK(s_sleep_calls == 1u);

    s_usb_power = false;
    s_voltage = 4.1f;                              // charge recovered while plugged in
    lowBatteryBoot(ESP_RST_DEEPSLEEP, true);       // the wake now lands on a healthy battery
    CHECK(s_sleep_calls == 1u && s_restarts == 1u);
    s_voltage = 3.2f;
}

static void testOtherBoard(void)
{
    CASE("a board that is not an E1003 does not sleep at a low voltage, even while tripped");
    // Seeed reTerminal E1001: same build, same code path; only the config says which board.
    // The tripped state from the previous case must not produce a sleep here.
    globalConfig.manufacturer_data.board_type = 12u;
    for (unsigned i = 0u; i <= OD_BATT_LOW_STRIKES; ++i) {
        s_now += 60000u;
        lowBatteryTick(false);
    }
    lowBatteryBoot(ESP_RST_POWERON, false);
    lowBatteryBoot(ESP_RST_DEEPSLEEP, true);
    CHECK(s_sleep_calls == 1u && s_restarts == 0u);
    asE1003();
}

extern "C" int test_esp32_low_battery(void)
{
    testHeldAction();
    testOtherBoard();
    testUsbPower();
    return OD_CHECK_REPORT("esp32_low_battery");
}
