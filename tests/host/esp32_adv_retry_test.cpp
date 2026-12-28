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
static const unsigned ALWAYS = ~0u;

static uint32_t now_ms = 300u;
static ble_gap_event_fn *on_gap;
static bool host_on, radio_on;      // whether NimBLE and the radio take advertising for on
static bool slot_used;              // a connection, or an attempt at one, holds the only slot
static bool unchecked;              // NimBLE passes its next start on without its own checks
static unsigned refuse_starts, refuse_stops;   // how many of the next ones the radio refuses
static bool no_answer;              // to the next start, which makes NimBLE restart itself
static unsigned starts, stops;

// NimBLE ignores a client that connects while it takes advertising for off.
static bool reachable(void) { return host_on && radio_on; }

static bool refused(unsigned *left)
{
    if (*left == 0u) return false;
    --*left;
    return true;
}

// One pass of loop() every 5 ms, with its five steps.
static void run(uint32_t ms, bool start_allowed = true)
{
    for (uint32_t t = 0u; t < ms; t += 5u) {
        for (unsigned step = 0u; step < 5u && od_ble_service_advertising(start_allowed); ++step) {}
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
    CASE("the first start after boot is refused");
    CHECK(ble.begin("OD"));
    publish(1u);
    refuse_starts = 1u;
    ble.startAdvertising();
    CHECK(reachable());

    // One error is repaired in the same pass, because a draw can block the loop right after it.
    CASE("two connection attempts within a second fail while the data changes");
    for (uint8_t value = 2u; value < 4u; value++) {
        attempt(value);
        attempt_fails();
        run(5u);
        CHECK(reachable());
    }

    CASE("new data, and the radio refuses the start: this takes all five steps");
    refuse_starts = 1u;
    publish(4u);
    run(5u);
    CHECK(reachable());

    CASE("the data changes during the attempt after a failed one");
    unchecked = true;
    attempt(5u);
    event(BLE_GAP_EVENT_CONNECT);
    run(2000u);
    slot_used = false;
    event(BLE_GAP_EVENT_DISCONNECT);
    run(5u);
    CHECK(reachable());

    CASE("a radio that keeps refusing is asked once a second");
    refuse_starts = ALWAYS;
    publish(6u);
    starts = 0u;
    run(10000u);
    CHECK(!reachable() && starts >= 10u && starts <= 12u);
    refuse_starts = 0u;
    run(1000u);
    CHECK(reachable());

    CASE("so is one that keeps refusing to stop, right after another error");
    attempt(7u);
    attempt_fails();
    run(5u);
    refuse_stops = ALWAYS;
    publish(8u);
    stops = 0u;
    run(10000u);
    CHECK(reachable() && stops >= 10u && stops <= 12u);
    CHECK(!od_ble_advertising_active());   // or the loop sleeps past the next try
    refuse_stops = 0u;
    fake_nimble_fields_set = false;
    run(1000u);
    CHECK(reachable() && fake_nimble_fields_set && od_ble_advertising_active());

    CASE("a refused stop");
    refuse_stops = 1u;
    fake_nimble_fields_set = false;
    publish(9u);
    run(5u);
    CHECK(reachable() && fake_nimble_fields_set);

    CASE("refused data");
    fake_nimble_fields_rc = REFUSED;
    publish(10u);
    run(5u);
    fake_nimble_fields_rc = 0;
    run(1000u);
    CHECK(reachable());

    CASE("NimBLE restarts itself: no call until it is back, then the data and the start");
    host_on = radio_on = fake_nimble_fields_set = fake_nimble_synced = false;
    event(BLE_GAP_EVENT_ADV_COMPLETE);
    starts = stops = 0u;
    run(5000u);
    CHECK(starts == 0u && stops == 0u && !fake_nimble_fields_set);
    fake_nimble_synced = true;
    run(5u);
    CHECK(reachable() && fake_nimble_fields_set);

    CASE("so it is after a start without an answer");
    host_on = radio_on = false;
    event(BLE_GAP_EVENT_ADV_COMPLETE);
    no_answer = true;
    starts = stops = 0u;
    run(5000u);
    CHECK(starts == 1u && stops == 0u);
    fake_nimble_synced = true;
    run(5u);
    CHECK(reachable());

    CASE("NimBLE restarts itself between two passes, because a draw blocks the loop");
    host_on = radio_on = fake_nimble_fields_set = fake_nimble_synced = false;
    event(BLE_GAP_EVENT_ADV_COMPLETE);
    ble_hs_cfg.reset_cb(1);
    fake_nimble_synced = true;
    ble_hs_cfg.sync_cb();
    run(5u);
    CHECK(reachable() && fake_nimble_fields_set);

    CASE("during a refresh advertising is not switched off for a new start");
    attempt(11u);
    attempt_fails();
    fake_nimble_fields_rc = REFUSED;
    publish(12u);
    run(2000u, false);
    CHECK(radio_on);
    fake_nimble_fields_rc = 0;
    run(5u);
    CHECK(reachable());

    CASE("a display is told to stop after two refused stops and refused data");
    refuse_stops = 2u;
    fake_nimble_fields_rc = REFUSED;
    publish(13u);
    run(5u);
    fake_nimble_fields_rc = 0;
    ble.stopAdvertising();
    CHECK(!radio_on);

    CASE("a display that is told to stop does stop");
    ble.startAdvertising();
    run(1000u);
    CHECK(reachable());
    refuse_stops = 8u;
    ble.stopAdvertising();
    refuse_stops = 0u;
    starts = 0u;
    run(3000u);
    CHECK(!radio_on && starts == 0u);

    CASE("so it does after a failed attempt, right away or after a pass with a refused stop");
    for (uint8_t passes = 0u; passes < 2u; passes++) {
        ble.startAdvertising();
        run(1000u);
        attempt(14u + passes);
        attempt_fails();
        refuse_stops = passes;
        run(5u * passes);
        CHECK(radio_on && refuse_stops == 0u);
        ble.stopAdvertising();
        CHECK(!radio_on);
    }
    return OD_CHECK_REPORT("esp32_adv_retry");
}

int ble_gap_adv_start(uint8_t, const ble_addr_t *, int32_t, const struct ble_gap_adv_params *,
                      ble_gap_event_fn *cb, void *)
{
    on_gap = cb;
    starts++;
    if (no_answer) no_answer = fake_nimble_synced = false;
    if (!fake_nimble_synced) return REFUSED;
    if (!unchecked && host_on) return BLE_HS_EALREADY;
    if (!unchecked && slot_used) return BLE_HS_ENOMEM;
    host_on = !refused(&refuse_starts) && !radio_on && !slot_used;
    if (!host_on) return REFUSED;
    radio_on = true;
    unchecked = false;
    return 0;
}

int ble_gap_adv_stop(void)
{
    const bool was_on = host_on;

    stops++;
    if (!fake_nimble_synced || refused(&refuse_stops)) return REFUSED;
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
