// The fast advertising window after a button press or touch, on the real ble/od_ble_nimble.cpp,
// ble_transport_esp32.cpp and advertising controller. fake_nimble/ stands in for the stack.
#include <mutex>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ble_transport.h"
#include "fake_nimble.h"
#include "od_adv_app.h"
#include "od_ble.h"
#include "od_check.h"
#include "od_config.h"
#include "od_health_app.h"
#include "od_rxq.h"
#include "od_smp.h"

struct od_config globalConfig;
std::mutex od_ble_security_link;

static uint32_t now_ms = 1000u;
static ble_gap_event_fn *on_gap;
static bool on_air;
static uint16_t interval_max;   // 0.625 ms units

static const uint16_t IDLE = 1600u, FAST = 48u, USB = 240u, SLOW = 3200u;

static void run(uint32_t ms)
{
    for (uint32_t t = 0u; t < ms; t += 5u) {
        (void)od_ble_service_advertising(true);
        now_ms += 5u;
    }
}

static bool advertises(uint16_t interval) { return on_air && interval_max == interval; }

// publishButtonMsd() and the GT911 driver: boost first, then the new payload.
static void press(uint8_t value)
{
    uint8_t msd[16] = { value };

    od_adv_app_boost();
    ble.setManufacturerData(msd, sizeof msd);
    run(20);
}

int main()
{
    const uint8_t idle[16] = {};
    struct ble_gap_event event = {};

    CASE("without an event the display advertises slowly");
    CHECK(ble.begin("OD"));
    ble.setManufacturerData(idle, sizeof idle);
    ble.startAdvertising();
    CHECK(advertises(IDLE));

    CASE("a press is advertised at the fast interval");
    press(0x88u);
    CHECK(advertises(FAST));

    CASE("so is what is published during the next 3 s");
    run(2900u);
    CHECK(advertises(FAST));
    ble.setManufacturerData(idle, sizeof idle);
    run(20);
    CHECK(advertises(FAST));

    CASE("then the slow interval comes back");
    run(100);
    CHECK(advertises(IDLE));

    CASE("a connection ends the fast interval");
    press(0x90u);
    event.type = BLE_GAP_EVENT_CONNECT;
    on_air = false;
    (void)on_gap(&event, nullptr);
    run(20);
    CHECK(!on_air);
    event.type = BLE_GAP_EVENT_DISCONNECT;
    (void)on_gap(&event, nullptr);
    ble.restartAdvertising();
    run(20);
    CHECK(advertises(IDLE));

    CASE("the loop sets how often a display advertises that nobody is connected to");
    od_ble_set_adv_pace(OD_BLE_ADV_SLOW);
    run(20);
    CHECK(advertises(SLOW) && !od_ble_advertising_boosted());
    od_ble_set_adv_pace(OD_BLE_ADV_USB);
    run(20);
    CHECK(advertises(USB));

    CASE("a press is fast from the slow pace too, and the slow pace comes back");
    od_ble_set_adv_pace(OD_BLE_ADV_SLOW);
    press(0x98u);
    CHECK(advertises(FAST) && od_ble_advertising_boosted());
    run(3000u);
    CHECK(advertises(SLOW) && !od_ble_advertising_boosted());
    return OD_CHECK_REPORT("esp32_adv_boost");
}

int ble_gap_adv_start(uint8_t, const ble_addr_t *, int32_t, const struct ble_gap_adv_params *params,
                      ble_gap_event_fn *cb, void *)
{
    on_gap = cb;
    on_air = true;
    interval_max = params->itvl_max;
    return 0;
}

int ble_gap_adv_stop(void)
{
    on_air = false;
    return 0;
}

void nimble_port_freertos_init(void (*)(void *)) { ble_hs_cfg.sync_cb(); }

extern "C" {
uint32_t od_hal_uptime_ms(void) { return now_ms; }
void vTaskDelay(TickType_t ticks) { now_ms += ticks; }
void od_health_app_link_opened(void) {}
void od_health_app_link_closed(void) {}
void od_health_app_att_seen(void) {}
void od_health_app_served(void) {}
void od_smp_link_lost(void) {}
void od_smp_rx(uint16_t, const uint8_t *, size_t) {}
bool od_rxq_push(const uint8_t *, uint16_t, uint32_t) { return true; }
}
