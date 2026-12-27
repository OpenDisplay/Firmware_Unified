// Which of NimBLE's connect events are a connection, on the real ble/od_ble_nimble.cpp,
// ble_transport_esp32.cpp, link_owner.cpp and advertising controller. fake_nimble/ stands in for
// the stack, with one connection slot as in the sdkconfigs.
#include <mutex>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ble_transport.h"
#include "fake_nimble.h"
#include "link_owner.h"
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

static void run(uint32_t ms)
{
    for (uint32_t t = 0u; t < ms; t += 5u) {
        (void)od_ble_service_advertising(true);
        now_ms += 5u;
    }
}

// A client answers the advertisement. NimBLE reports the link once it has asked the client for its
// version and features, or when it is lost before that.
static void connect(int status)
{
    struct ble_gap_event event = {};

    on_air = false;
    fake_nimble_link = true;
    event.type = BLE_GAP_EVENT_CONNECT;
    event.connect.status = status;
    event.connect.conn_handle = 1u;
    (void)on_gap(&event, nullptr);
}

static void disconnect()
{
    struct ble_gap_event event = {};

    fake_nimble_link = false;
    event.type = BLE_GAP_EVENT_DISCONNECT;
    event.disconnect.conn.conn_handle = 1u;
    (void)on_gap(&event, nullptr);
    linkRelease(linkOwnerId());   // abortToKnownState()
}

static bool serves_client()
{
    return ble.connectedCount() == 1u && linkOwnerId().who == OWNER_BLE && !on_air;
}

static bool waits_for_client()
{
    return ble.connectedCount() == 0u && ble.liveInstanceCount() == 0u && linkOwnerWord() == 0u &&
           on_air;
}

int main()
{
    const uint8_t msd[16] = {};

    CHECK(ble.begin("OD"));
    ble.setManufacturerData(msd, sizeof msd);
    ble.startAdvertising();
    CHECK(waits_for_client());

    CASE("a client connects and leaves");
    connect(0);
    run(20);
    CHECK(serves_client());
    disconnect();
    run(20);
    CHECK(waits_for_client());

    CASE("a client that refuses the feature request (HCI 0x1A) is connected all the same");
    connect(0x1A);
    run(20);
    CHECK(serves_client());
    disconnect();
    run(20);
    CHECK(waits_for_client());

    CASE("a link lost before it was reported is no connection");
    connect(BLE_HS_EAGAIN);
    fake_nimble_link = false;   // NimBLE drops its record after the event and sends no disconnect
    run(20);
    CHECK(waits_for_client());

    CASE("also when advertising starts again before NimBLE has dropped its record");
    connect(BLE_HS_EAGAIN);
    run(20);
    CHECK(!on_air);
    fake_nimble_link = false;
    run(1100);
    CHECK(waits_for_client());

    CASE("missing DISCONNECT is repaired on the host task");
    connect(0);
    run(20);
    fake_nimble_link = false;
    const LinkId stale = linkOwnerId();
    CHECK(ble.disconnect(stale.handle, stale.epoch));
    CHECK(serves_client());
    fake_run_pending();
    CHECK(!ble.instanceLive(stale.handle, stale.epoch));
    linkRelease(stale);
    run(20);
    CHECK(waits_for_client());

    CASE("a delayed reconciliation cannot retire a reused handle");
    connect(0);
    fake_nimble_link = false;
    const LinkId former = linkOwnerId();
    CHECK(ble.disconnect(former.handle, former.epoch));
    disconnect();
    run(20);
    connect(0);
    fake_run_pending();
    run(20);
    CHECK(serves_client());
    disconnect();
    run(20);

    CASE("and the next client gets in");
    connect(0);
    run(20);
    CHECK(serves_client());
    return OD_CHECK_REPORT("esp32_ble_connect");
}

int ble_gap_adv_start(uint8_t, const ble_addr_t *, int32_t, const struct ble_gap_adv_params *,
                      ble_gap_event_fn *cb, void *)
{
    if (fake_nimble_link) return BLE_HS_ENOMEM;
    on_gap = cb;
    on_air = true;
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
