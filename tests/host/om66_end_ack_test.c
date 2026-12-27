/* om66_end_ack_test.c -- an upload's END is acknowledged before the refresh holds the loop
 * (targets/onmicro-om6626/src/od_om66_display.c, od_om66_ble.c). */
#include "od_om66_ble.h"
#include "od_om66_target.h"

#include "od_advert.h"
#include "od_check.h"
#include "od_claim_mode.h"
#include "od_config_read.h"
#include "od_core.h"
#include "od_dispatch.h"
#include "od_hal_time.h"
#include "od_sec2.h"
#include "od_txq.h"
#include "od_xfer_app.h"

#include "evt.h"

#include <string.h>

/* The service declaration is attribute 1; its three attributes follow. */
enum { VALUE = 3, CCCD = 4 };

const uint8_t ob_att_char_def[2], ob_att_cccd_def[2];
struct drv_calib_repair drv_calib_repair_env;

static omble_event_cb_t stack_event;
static uint32_t now = 1000u;
static uint16_t tx_id;
static bool tx_busy, link_stuck;
static uint8_t sent[8];
static unsigned sent_count, sent_before_refresh;
static uint32_t waited;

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
void evt_schedule(void)
{
    omble_evt_t evt;

    if (tx_busy && !link_stuck) {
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

/* PIPE's END: the last data ack and its own are queued, then the refresh starts. */
od_frame_outcome_t od_dispatch_frame(const od_reply_t *rp, od_span_t frame)
{
    const uint32_t start = now;

    (void)frame;
    reply(rp, 0x81u);
    reply(rp, 0x82u);
    CHECK(od_xfer_app_before_refresh(rp) == OD_XFER_BARRIER_PROCEED);
    waited = now - start;
    sent_before_refresh = sent_count;
    return OD_FRAME_ACCEPTED;
}

int main(void)
{
    const uint8_t mac[6] = { 1u, 2u, 3u, 4u, 5u, 6u };
    omble_evt_t evt;

    CHECK(od_om66_ble_init(mac));
    memset(&evt, 0, sizeof evt);
    stack_event(OB_GAP_EVT_CONNECTED, &evt);
    host_writes(CCCD, 1u, 0u);

    CASE("both acks leave before the refresh");
    host_writes(VALUE, 0x00u, 0x82u);
    od_om66_ble_loop(now);
    CHECK(sent_before_refresh == 2u && sent[1] == 0x82u);

    CASE("a link that takes nothing holds the refresh up only briefly");
    evt_schedule();
    link_stuck = true;
    host_writes(VALUE, 0x00u, 0x82u);
    od_om66_ble_loop(now);
    CHECK(sent_before_refresh == 3u);
    CHECK(waited <= 300u);
    return OD_CHECK_REPORT("om66_end_ack");
}

/* Unused here, but the sanitizer build keeps the panel's bus table and so links its functions. */
fake_gpio_t fake_gpio;
uint32_t ob_gap_adv_start(uint8_t i, ob_adv_param_t *p, ob_data_t *a, ob_data_t *s)
{
    (void)i; (void)p; (void)a; (void)s;
    return OB_ERROR_NO_ERR;
}
uint32_t ob_gap_disconnect(uint8_t conn, uint8_t reason) { (void)conn; (void)reason; return OB_ERROR_NO_ERR; }
void od_om66_button_poll(void) {}
bool od_epd_busy_timed_out(void) { return false; }
uint8_t od_epd_cfg_busy_idle_level(void) { return 1u; }
void od_epd_busy_timeout_clear(void) {}
void drv_pin_init(const pin_config_t *config, uint32_t count) { (void)config; (void)count; }
void od_hal_delay_us(uint32_t us) { (void)us; }

uint32_t od_hal_uptime_ms(void) { return now; }
void od_om66_sleep_wait_ms(uint32_t ms) { now += ms; }
void od_om66_feed_watchdog(void) {}
void od_om66_buzzer_service(void) {}
void od_om66_led_service(void) {}
void od_claim_mode_tick_count(void) {}
bool od_config_read_active(void) { return false; }
od_txq_status_t od_config_read_pump(void) { return OD_TXQ_OK; }
void od_core_reset(void) {}
void od_sec2_pump(void) {}
void od_om66_cmd_reset(void) {}
void od_advert_device_state_now(struct od_advert_device_state *out) { memset(out, 0, sizeof *out); }
const uint8_t *od_om66_button_dynamic(void) { return NULL; }
uint16_t od_om66_battery_mv_slow(void) { return 3000u; }
float od_om66_chip_temperature_c(void) { return 20.0f; }
