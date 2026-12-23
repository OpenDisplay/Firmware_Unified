// Advertising after an error of the radio, on the real ble/od_ble_nimble.cpp,
// ble_transport_esp32.cpp and advertising controller. fake_nimble/ stands in for the stack.
#include <mutex>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ble_transport.h"
#include "fake_nimble.h"
#include "od_ble.h"
#include "od_check.h"
#include "od_config.h"
#include "od_health_app.h"
#include "od_rxq.h"
#include "od_smp.h"

struct od_config globalConfig;
std::mutex od_ble_security_link;

static const int REFUSED = 0x20C;   // the radio's "command disallowed", as NimBLE returns it

static uint32_t now_ms = 5000u;
static ble_gap_event_fn *on_gap;
static bool host_on, radio_on;      // whether NimBLE and the radio take advertising for on
static bool slot_used;              // a connection, or an attempt at one, holds the only slot
static bool unchecked;              // NimBLE passes its next start on without its own checks
static bool refuse_start, refuse_stop;
static unsigned starts;

// NimBLE ignores a client that connects while it takes advertising for off.
static bool reachable(void) { return host_on && radio_on; }

// One pass of loop() every 5 ms, with its three steps.
static void run(uint32_t ms, bool start_allowed = true)
{
    for (uint32_t t = 0u; t < ms; t += 5u) {
        for (unsigned step = 0u; step < 3u && od_ble_service_advertising(start_allowed); ++step) {}
        now_ms += 5u;
    }
}

static void publish(uint8_t value)
{
    uint8_t msd[16] = { value };

    ble.setManufacturerData(msd, sizeof msd);
}

static void event(uint8_t type)
{
    struct ble_gap_event e = {};

    e.type = type;
    (void)on_gap(&e, nullptr);
}

// A client asks for a connection, and the advertised data changes before NimBLE reports it.
static void attempt(uint8_t value)
{
    host_on = radio_on = false;
    slot_used = true;
    publish(value);
    run(50u);
    CHECK(!reachable());
}

// The attempt comes to nothing. NimBLE of ESP-IDF 5.5.4 advertises again without an event and
// leaves its next start unchecked.
static void attempt_fails(void)
{
    slot_used = false;
    host_on = radio_on = unchecked = true;
}

int main()
{
    CHECK(ble.begin("OD"));
    publish(1u);
    ble.startAdvertising();
    CHECK(reachable());

    // Repaired in the same pass, because a draw can block the loop right after it.
    CASE("a connection attempt fails while the data changes");
    attempt(2u);
    attempt_fails();
    run(5u);
    CHECK(reachable());

    CASE("the data changes during the attempt after a failed one");
    run(1000u);
    unchecked = true;
    attempt(3u);
    event(BLE_GAP_EVENT_CONNECT);
    run(2000u);
    slot_used = false;
    event(BLE_GAP_EVENT_DISCONNECT);
    run(5u);
    CHECK(reachable());

    CASE("a radio that keeps refusing is asked once a second");
    run(1000u);
    refuse_start = true;
    publish(4u);
    starts = 0u;
    run(10000u);
    CHECK(!reachable() && starts >= 10u && starts <= 12u);
    refuse_start = false;
    run(1000u);
    CHECK(reachable());

    CASE("a refused stop");
    run(1000u);
    refuse_stop = true;
    publish(5u);
    run(5u);
    refuse_stop = false;
    run(1000u);
    CHECK(reachable());

    CASE("refused data");
    run(1000u);
    fake_nimble_fields_rc = REFUSED;
    publish(6u);
    run(5u);
    fake_nimble_fields_rc = 0;
    run(1000u);
    CHECK(reachable());

    CASE("NimBLE restarts itself: no call until it is back, then the data and the start");
    run(1000u);
    refuse_start = true;
    fake_nimble_synced = false;
    publish(7u);
    starts = 0u;
    run(5000u);
    CHECK(!reachable() && starts == 1u);
    refuse_start = fake_nimble_fields_set = false;
    fake_nimble_synced = true;
    run(5u);
    CHECK(reachable() && fake_nimble_fields_set);

    CASE("during a refresh advertising is not switched off for a new start");
    run(1000u);
    for (uint8_t i = 0u; i < 2u; i++) {   // the second time less than a second after the first
        attempt(8u + i);
        attempt_fails();
        run(5u);
    }
    run(2000u, false);
    CHECK(radio_on);
    run(5u);
    CHECK(reachable());

    CASE("a display that is told to stop does stop");
    run(1000u);
    refuse_stop = true;
    ble.stopAdvertising();
    refuse_stop = false;
    starts = 0u;
    run(3000u);
    CHECK(!radio_on && starts == 0u);
    return OD_CHECK_REPORT("esp32_adv_retry");
}

int ble_gap_adv_start(uint8_t, const ble_addr_t *, int32_t, const struct ble_gap_adv_params *,
                      ble_gap_event_fn *cb, void *)
{
    on_gap = cb;
    starts++;
    if (!unchecked && host_on) return BLE_HS_EALREADY;
    if (!unchecked && slot_used) return BLE_HS_ENOMEM;
    host_on = !refuse_start && !radio_on && !slot_used;
    if (!host_on) return REFUSED;
    radio_on = true;
    unchecked = false;
    return 0;
}

int ble_gap_adv_stop(void)
{
    const bool was_on = host_on;

    if (refuse_stop) return REFUSED;
    host_on = radio_on = false;
    return was_on ? 0 : BLE_HS_EALREADY;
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
