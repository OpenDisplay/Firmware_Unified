/* Drive the ESP32 low-battery tick with the action runner and a low voltage source. */
#include "od_check.h"

#include "low_battery.h"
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

float readBatteryVoltageNow() { return 3.2f; }
void esp_restart(void) { CHECK(false); }
void od_log_flush(void) {}
void od_hal_delay_ms(uint32_t ms) { s_now += ms; }
uint32_t od_hal_uptime_ms(void) { return s_now; }
void od_sensor_bq27220_poll(const struct od_config *, uint32_t) {}
uint8_t od_sensor_bq27220_soc(void) { return UINT8_MAX; }
int8_t od_sensor_bq27220_charging(const struct od_config *) { return 0; }

void enterDeepSleep(bool force, uint32_t)
{
    CHECK(!force && lowBatterySleepPending());
    ++s_sleep_calls;
}

extern "C" int test_esp32_low_battery(void)
{
    CASE("a held action defers a due low-battery sleep until it has been serviced");
    globalConfig.power_option.power_mode = OD_POWER_MODE_BATTERY;
    globalConfig.power_option.capacity_estimator = OD_CAPACITY_EST_LI_ION;
    globalConfig.manufacturer_data.manufacturer_id = OD_MANUFACTURER_SEEED;
    globalConfig.manufacturer_data.board_type = 8u;   // reTerminal E1003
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
    return OD_CHECK_REPORT("esp32_low_battery");
}
