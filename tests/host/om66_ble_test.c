/* om66_ble_test.c -- replies on a live link when a command holds the loop for a whole panel
 * refresh (targets/onmicro-om6626/src/od_om66_ble.c). */
#include "od_om66_ble.h"
#include "od_om66_target.h"

#include "od_advert.h"
#include "od_check.h"
#include "od_config_read.h"
#include "od_core.h"
#include "od_dispatch.h"
#include "od_sec2.h"
#include "od_txq.h"

#include <string.h>

/* The service declaration is attribute 1; its three attributes follow. */
enum { VALUE = 3, CCCD = 4 };
enum { END = 0x82, OTHER = 0x44 };

const uint8_t ob_att_char_def[2], ob_att_cccd_def[2];
struct drv_calib_repair drv_calib_repair_env;

static omble_event_cb_t stack_event;
static uint32_t now = 1000u;
static uint16_t tx_id;
static bool tx_busy;
static uint8_t sent[8];
static unsigned sent_count, session_resets;

uint32_t ob_event_callback_reg(omble_event_cb_t callback)
{
    stack_event = callback;
    return OB_ERROR_NO_ERR;
}

uint32_t ob_gatts_send_hvx(uint8_t conn, const ob_gatts_hvx_t *hvx)
{
    (void)conn;
    CHECK(!tx_busy && sent_count < sizeof sent);
    sent[sent_count++] = hvx->data[1];
    tx_id = hvx->id;
    tx_busy = true;
    return OB_ERROR_NO_ERR;
}

/* The stack reports a notification as sent from its next event pass. */
static void stack_events(void)
{
    omble_evt_t evt;

    if (tx_busy) {
        tx_busy = false;
        memset(&evt, 0, sizeof evt);
        evt.gatt.tx_complete.id = tx_id;
        stack_event(OB_GATT_EVT_TX_COMPLETE, &evt);
    }
}

static void host_writes(uint16_t handle, uint8_t b0, uint8_t b1)
{
    const uint8_t data[2] = { b0, b1 };
    omble_evt_t evt;

    memset(&evt, 0, sizeof evt);
    evt.gatt.write_req.att_hdl = handle;
    evt.gatt.write_req.data = data;
    evt.gatt.write_req.len = sizeof data;
    stack_event(OB_GATTS_EVT_WRITE_REQ, &evt);
}

static void reply(const od_reply_t *rp, uint8_t cmd)
{
    const uint8_t frame[2] = { 0x00u, cmd };
    od_tx_reservation_t r;

    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_txq_commit(&r, rp, frame, sizeof frame) == OD_TXQ_OK);
}

/* PIPE's END queues the last data ack and its own, and the result once the panel is done. The
 * panel's waits run the stack's events, so another command can arrive meanwhile. */
od_frame_outcome_t od_dispatch_frame(const od_reply_t *rp, od_span_t frame)
{
    if (frame.p[1] == END) {
        reply(rp, 0x81u);
        reply(rp, 0x82u);
        (void)od_txq_process();
        stack_events();
        host_writes(VALUE, 0x00u, OTHER);
        now += 28000u;
        reply(rp, 0x73u);
    } else {
        reply(rp, frame.p[1]);
    }
    return OD_FRAME_ACCEPTED;
}

void od_core_reset(void)
{
    ++session_resets;
    od_txq_reset();
}

int main(void)
{
    const uint8_t mac[6] = { 1u, 2u, 3u, 4u, 5u, 6u };
    const uint8_t want[] = { 0x81u, 0x82u, 0x73u, OTHER };
    omble_evt_t evt;

    CHECK(od_om66_ble_init(mac));
    memset(&evt, 0, sizeof evt);
    stack_event(OB_GAP_EVT_CONNECTED, &evt);
    host_writes(CCCD, 1u, 0u);

    CASE("a command that arrives during a refresh");
    host_writes(VALUE, 0x00u, END);
    for (int i = 0; i < 6; ++i) {
        stack_events();
        od_om66_ble_loop(now++);
    }
    CHECK(session_resets == 0u);
    CHECK(sent_count == sizeof want && memcmp(sent, want, sizeof want) == 0);
    CHECK(od_om66_ble_idle());

    CASE("a reply the link never takes");
    session_resets = 0u;
    host_writes(VALUE, 0x00u, OTHER);
    host_writes(VALUE, 0x00u, OTHER);
    od_om66_ble_loop(now);
    od_om66_ble_loop(now += 1000u);
    CHECK(session_resets == 0u);
    od_om66_ble_loop(now += 2000u);
    CHECK(session_resets == 1u);
    return OD_CHECK_REPORT("om66_ble");
}

bool od_config_read_active(void) { return false; }
od_txq_status_t od_config_read_pump(void) { return OD_TXQ_OK; }
void od_sec2_pump(void) {}
void od_om66_cmd_reset(void) {}
void od_advert_device_state_now(struct od_advert_device_state *out) { memset(out, 0, sizeof *out); }
const uint8_t *od_om66_button_dynamic(void) { return NULL; }
uint16_t od_om66_battery_mv_slow(void) { return 3000u; }
float od_om66_chip_temperature_c(void) { return 20.0f; }
