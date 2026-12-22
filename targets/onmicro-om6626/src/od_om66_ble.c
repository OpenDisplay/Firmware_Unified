/* BLE on the OM6626 ROM stack (omble). Stack use after FreeInk's ble_epd.c and
 * thelok1s/OpenDisplay-OM6626B's ble.c (GPL-3.0); the structure follows od_tlsr_ble.c.
 *
 * Stack events arrive through ble_event() from evt_schedule() on the main thread, never from an
 * interrupt; the loop reads the state they leave after evt_schedule() returns. */
#include "od_om66_sdk.h"

#include "od_om66_ble.h"
#ifdef OD_OM66_OTA
#include "ota/service.h"
#endif
#include "od_hal_time.h"
#include "od_om66_layout.h"
#include "od_om66_target.h"

#include "od_adv_app.h"
#include "od_advert.h"
#include "od_cmd.h"
#include "od_config_read.h"
#include "od_core.h"
#include "od_dispatch.h"
#include "od_hal_radio.h"
#include "od_log.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_span.h"
#include "od_txq.h"

#include "evt.h"
#include "nvds.h"
#include "ob_config.h"
#include "omble.h"

#include <stdint.h>
#include <string.h>

#define OD_BLE_MTU            247u
#define OD_MSD_REFRESH_MS     10000u
#define OD_AUTH_ABUSE_LIMIT   3u
#define OD_EVENT_HOLD_MAX_MS  2000u
#define OD_CONFIG_READ_MAX_MS 1500u
#define OD_BLE_IDLE_TIMEOUT_MS 120000u /* docs/CONNECTION_POLICY.md R4 */
#define NO_CONN               0xFFu
/* OD_RXQ_SLOTS is the profile's depth; od_pipe.h asserts it holds a PIPE window plus END. */
#define RXQ_SLOTS             OD_RXQ_SLOTS

/* Advertising: 1000 ms idle; 20-30 ms for 3 s after boot, a disconnect or od_adv_app_boost(),
 * as on Telink, Nordic and BG22. Units of 0.625 ms. */
#define ADV_IDLE_MIN        1600u
#define ADV_IDLE_MAX        1626u
#define ADV_BOOST_MIN       32u
#define ADV_BOOST_MAX       48u
#define ADV_BOOST_MS        3000u

/* ---- the OpenDisplay service: one characteristic, write / write without response / notify ---- */

static const uint8_t uuid_od[2] = { 0x46, 0x24 };

enum { ATT_CHAR, ATT_VALUE, ATT_CCCD };

static const ob_gatt_item_t s_atts[] = {
    [ATT_CHAR]  = { ob_att_char_def, OB_UUID_16BIT, OB_ATT_PROP_READ, 0, 0 },
    [ATT_VALUE] = { uuid_od, OB_UUID_16BIT,
                    OB_ATT_PROP_WRITE | OB_ATT_PROP_WRITE_CMD | OB_ATT_PROP_NTF, 0, 0 },
    [ATT_CCCD]  = { ob_att_cccd_def, OB_UUID_16BIT, OB_ATT_PROP_READ | OB_ATT_PROP_WRITE, 0, 0 },
};

static const ob_gatt_serv_t s_service = {
    uuid_od, OB_UUID_16BIT, sizeof s_atts / sizeof s_atts[0], s_atts
};

/* ---- state, written by ble_event() and the loop ---- */

static struct {
    uint16_t first_handle;     /* the service declaration; attribute i is first_handle + 1 + i */
    uint8_t  conn;             /* NO_CONN while advertising */
    uint32_t epoch;            /* od_reply_t tag of the current link; 0 = none */
    bool     notify_on;        /* the host enabled notifications on this link */
    bool     tx_in_flight;     /* one notification at a time, until OB_GATT_EVT_TX_COMPLETE */
    uint16_t tx_id;
    uint16_t mtu;              /* negotiated ATT MTU of this link */
    bool     adv_on;
    bool     reboot_flag;      /* rebooted or reconfigured since a host last connected */
    bool     boost_req;
    bool     boosting;
    uint32_t boost_start;
    uint32_t msd_at;
    uint8_t  msd_counter;
    uint8_t  msd[OD_ADVERT_MSD_LEN];
    uint8_t  mac[6];
    bool     closed_pending;   /* a link ended; the loop owes it a teardown */
    uint8_t  abuse;
    uint8_t  rx_head, rx_count;
    uint16_t rx_len[RXQ_SLOTS];
    uint8_t  rx[RXQ_SLOTS][OD_BLE_MTU];
    uint32_t rx_dropped;
    bool     hold_active;
    uint32_t hold_started;
    bool     read_active;
    uint32_t read_started;
    uint32_t active_at;        /* the link's last accepted command, or the end of a refresh */
} s = { .conn = NO_CONN, .reboot_flag = true };

static uint8_t s_adv[OD_ADVERT_LEGACY_PDU_MAX];
static ob_data_t s_adv_data = { s_adv, 0 };
static uint8_t s_scan[] = { 3, 0x03, 0x46, 0x24 }; /* complete list of 16-bit UUIDs: 0x2446 */
static ob_data_t s_scan_data = { s_scan, sizeof s_scan };

static uint16_t value_handle(void)
{
    return (uint16_t)(s.first_handle + 1u + ATT_VALUE);
}

/* ---- advertising ---- */

static void hex6(uint8_t *out, const uint8_t mac[6])
{
    static const char hex[] = "0123456789ABCDEF";
    unsigned k;
    /* the low three bytes of the address (stored least significant first), most significant
     * first, as every OpenDisplay target names itself */
    for (k = 0u; k < 3u; ++k) {
        out[2u * k] = (uint8_t)hex[mac[2u - k] >> 4];
        out[2u * k + 1u] = (uint8_t)hex[mac[2u - k] & 0x0Fu];
    }
}

static void build_adv(void)
{
    struct od_advert_inputs in;
    struct od_advert_device_state st;
    size_t n = 0u;

    memset(&in, 0, sizeof in);
    in.dynamic = od_om66_button_dynamic();
    in.battery_10mv = od_advert_battery_10mv_from_mv(od_om66_battery_mv_slow());
    in.chip_temperature_c = od_om66_chip_temperature_c();
    in.loop_counter = s.msd_counter;
    in.reboot_flag = s.reboot_flag;
    od_advert_device_state_now(&st);
    od_advert_apply_device_state(&in, &st);
    od_advert_build(&in, s.msd);
    s.msd_counter = od_advert_advance_counter(s.msd_counter);

    s_adv[n++] = 2u;
    s_adv[n++] = 0x01u; /* flags */
    s_adv[n++] = 0x06u; /* LE general discoverable, BR/EDR not supported */
    s_adv[n++] = (uint8_t)(1u + OD_ADVERT_NAME_LEN);
    s_adv[n++] = 0x09u; /* complete local name */
    s_adv[n++] = 'O';
    s_adv[n++] = 'D';
    hex6(&s_adv[n], s.mac);
    n += OD_ADVERT_NAME_LEN - 2u;
    s_adv[n++] = (uint8_t)(1u + OD_ADVERT_MSD_LEN);
    s_adv[n++] = 0xFFu; /* manufacturer specific data */
    memcpy(&s_adv[n], s.msd, OD_ADVERT_MSD_LEN);
    n += OD_ADVERT_MSD_LEN;
    s_adv_data.len = (uint16_t)n;
}

/* The stack has no call that swaps advertising data or the interval in place, so a change is a
 * stop and a start. */
static void adv_restart(bool fast, uint16_t properties)
{
    ob_adv_param_t p;

    if (s.conn != NO_CONN) {
        return;
    }
    if (s.adv_on) {
        (void)ob_gap_adv_stop(0);
        s.adv_on = false;
    }
    build_adv();
    memset(&p, 0, sizeof p);
    p.own_addr_type = OB_ADV_ADDR_TYPE_PUBLIC;
    p.prim_phy = OB_ADV_PHY_1M;
    p.secd_phy = OB_ADV_PHY_1M;
    p.tx_pwr = 0;
    p.filter_policy = OB_ADV_FILTER_NONE;
    p.prim_ch_map = OB_ADV_CH_ALL;
    p.prim_intv_min = fast ? ADV_BOOST_MIN : ADV_IDLE_MIN;
    p.prim_intv_max = fast ? ADV_BOOST_MAX : ADV_IDLE_MAX;
    p.adv_properties = properties;
    p.local_addr = s.mac;
    s.adv_on = ob_gap_adv_start(0, &p, &s_adv_data, &s_scan_data) == OB_ERROR_NO_ERR;
}

void od_om66_ble_copy_msd(uint8_t out[16])
{
    memcpy(out, s.msd, sizeof s.msd);
}

/* A live config change is a reboot as far as a host is concerned, as on BG22 and Nordic: the
 * flag tells a scanner that kept the config to read it again. */
void od_om66_ble_flag_reboot(void)
{
    s.reboot_flag = true;
    od_om66_ble_refresh_adv();
}

void od_om66_ble_refresh_adv(void)
{
    s.msd_at = 0u;
    s.boost_req = s.boost_req || s.conn == NO_CONN;
}

/* od_adv_app.h: something happened that a host should learn about soon. */
void od_adv_app_boost(void)
{
    s.boost_req = true;
}

static void adv_cadence(uint32_t now)
{
    if (s.conn != NO_CONN) {
        return;
    }
    if (s.boost_req) {
        s.boost_req = false;
        s.boosting = true;
        s.boost_start = now;
        s.msd_at = now;
        adv_restart(true, OB_ADV_PROP_LEGACY_IND);
    } else if (s.boosting && (uint32_t)(now - s.boost_start) >= ADV_BOOST_MS) {
        s.boosting = false;
        s.msd_at = now;
        adv_restart(false, OB_ADV_PROP_LEGACY_IND);
    } else if (!s.adv_on || (uint32_t)(now - s.msd_at) >= OD_MSD_REFRESH_MS) {
        s.msd_at = now;
        adv_restart(s.boosting, OB_ADV_PROP_LEGACY_IND);
    }
}

/* A link that closed during a refresh stopped the advertising, and the loop is not back to start
 * it again. Not connectable yet: the frame being dispatched and what the old link left behind are
 * still in place, and no command would be answered. */
void od_om66_ble_refresh_tick(void)
{
    if (s.closed_pending && s.conn == NO_CONN && !s.adv_on) {
        adv_restart(false, OB_ADV_PROP_LEGACY_SCAN_IND);
    }
}

void od_om66_ble_refresh_done(void)
{
    s.active_at = od_hal_uptime_ms();
}

/* ---- link teardown ----
 * What a closed link leaves behind: the rx ring, core and command state. Runs from the loop
 * after a disconnect, or from the connect event when the disconnect and the next connect arrived
 * in one evt_schedule() pass -- before the new link's first write is queued, so its frames are
 * never the ones cleared. The hold watchdog runs it on a live link: the SEC2 session goes with
 * od_core_reset. */
static void teardown(void)
{
#ifdef OD_OM66_OTA
    om_ota_reset();
#endif
    od_core_reset();
    od_om66_cmd_reset();
    s.rx_head = 0u;
    s.rx_count = 0u;
    s.abuse = 0u;
    s.hold_active = false;
    s.read_active = false;
}

static void queue_write(const uint8_t *data, uint16_t len)
{
    uint8_t slot;

    if (len < 2u || len > OD_BLE_MTU) {
        return;
    }
    if (s.rx_count == RXQ_SLOTS) {
        s.rx_dropped++;
        return;
    }
    slot = (uint8_t)((s.rx_head + s.rx_count) % RXQ_SLOTS);
    memcpy(s.rx[slot], data, len);
    s.rx_len[slot] = len;
    s.rx_count++;
}

/* ---- stack events ---- */

static void ble_event(uint16_t evt_id, const omble_evt_t *evt)
{
    switch (evt_id) {
    case OB_GAP_EVT_CONNECTED:
        if (s.closed_pending) {
            s.closed_pending = false;
            teardown();
        }
        s.conn = evt->gap.conn_idx;
        s.reboot_flag = false;
        s.abuse = 0u;
        od_log_info("BLE connected, interval %u x 1.25 ms", (unsigned)evt->gap.connected.conn_params.conn_intv);
        s.adv_on = false;
        s.notify_on = false;
        s.tx_in_flight = false;
        s.mtu = 23u;
        s.active_at = od_hal_uptime_ms();
        if (++s.epoch == 0u) {
            s.epoch = 1u;
        }
        break;

    case OB_GAP_EVT_DISCONNECTED:
        od_log_info("BLE disconnected, reason 0x%02x", (unsigned)evt->gap.disconnected.reason);
#ifdef OD_OM66_OTA
        om_ota_closed();
#endif
        s.conn = NO_CONN;
        s.closed_pending = true;
        s.notify_on = false;
        s.tx_in_flight = false;
        s.boost_req = true;
        break;

    case OB_GATT_EVT_MTU_EXCHANGED:
        if (evt->gatt.conn_idx == s.conn) {
            s.mtu = evt->gatt.mtu_exchanged.mtu;
        }
        break;

    case OB_GATT_EVT_TX_COMPLETE:
        if (evt->gatt.conn_idx == s.conn && evt->gatt.tx_complete.id == s.tx_id) {
            s.tx_in_flight = false;
            /* A slow link that still moves is not stuck: watch_holds() starts over. */
            s.hold_active = false;
            s.read_active = false;
        }
        break;

    case OB_GATTS_EVT_WRITE_REQ: {
        const ob_gatts_evt_write_req_t *w = &evt->gatt.write_req;

        if (evt->gatt.conn_idx != s.conn) {
            break;
        }
#ifdef OD_OM66_OTA
        if (om_ota_write(w->att_hdl, w->data, w->len)) break;
#endif
        if (w->att_hdl == (uint16_t)(s.first_handle + 1u + ATT_CCCD) && w->len >= 1u) {
            s.notify_on = (w->data[0] & 0x01u) != 0u;
        } else if (w->att_hdl == value_handle()) {
#ifdef OD_OM66_OTA
            if (om_ota_active()) break;
#endif
            queue_write(w->data, w->len);
        }
        break;
    }

    default:
        break;
    }
}

/* ---- od_hal_radio ---- */

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    return origin == OD_ORIGIN_BLE && s.conn != NO_CONN && tag == s.epoch;
}

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag, const uint8_t *frame,
                                    uint16_t len)
{
    ob_gatts_hvx_t hvx;
    uint32_t st;

    if (frame == NULL || len == 0u || origin != OD_ORIGIN_BLE) {
        return OD_RADIO_ERROR;
    }
    if (!od_hal_radio_tag_is_live(origin, tag)) {
        return OD_RADIO_GONE;
    }
    if (!s.notify_on) {
        return OD_RADIO_ERROR;
    }
    if (s.tx_in_flight) {
        return OD_RADIO_RETRY;
    }
    hvx.type = OB_HANDLE_VALUE_NTF;
    hvx.att_hdl = value_handle();
    hvx.data = frame;
    hvx.len = len;
    hvx.id = ++s.tx_id;
    st = ob_gatts_send_hvx(s.conn, &hvx);
    if (st == OB_ERROR_NO_ERR) {
        s.tx_in_flight = true;
        return OD_RADIO_SENT;
    }
    if (st == OB_ERROR_INSUFFICIENT_RESOURCES) {
        return OD_RADIO_RETRY;
    }
    if (st == OB_ERROR_NO_CONNECTION) {
        return OD_RADIO_GONE;
    }
    return OD_RADIO_ERROR;
}

void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{
    (void)rp;
    (void)len;
    (void)why;
}

/* ---- od_core_frame_done: od_frame_policy with BLE scoping (od_cmd.h) ---- */

void od_core_frame_done(const od_reply_t *rp, od_frame_outcome_t outcome)
{
    od_frame_policy_t policy = od_frame_policy(outcome);

    if (rp == NULL || rp->origin != OD_ORIGIN_BLE || s.conn == NO_CONN || rp->tag != s.epoch) {
        return;
    }
    if (policy.reset_abuse) {
        s.abuse = 0u;
        s.active_at = od_hal_uptime_ms();
    }
    if (policy.increment_abuse && s.abuse < 0xFFu && ++s.abuse >= OD_AUTH_ABUSE_LIMIT) {
        (void)ob_gap_disconnect(s.conn, 0x13u);
    }
}

/* Dispatch is admitted only while it can reserve reply capacity and no producer owns the
 * shared buffers. A frame that is not admitted waits in the ring; DEFERRED leaves it there too. */
static void drain_rx(void)
{
    while (s.rx_count != 0u && s.conn != NO_CONN) {
        od_reply_t rp;
        od_frame_outcome_t outcome;

        if (od_config_read_active() || od_txq_depth() != 0u) {
            return;
        }
        rp.origin = OD_ORIGIN_BLE;
        rp.tag = s.epoch;
#ifdef OD_OM66_OTA
        /* A new command (including a replacement HELLO) cancels any unused unlock. */
        if (om_ota_armed()) om_ota_reset();
#endif
        outcome = od_dispatch_frame(&rp, od_span_make(s.rx[s.rx_head], s.rx_len[s.rx_head]));
        od_core_frame_done(&rp, outcome);
        if (outcome == OD_FRAME_DEFERRED) {
            return;
        }
        s.rx_head = (uint8_t)((s.rx_head + 1u) % RXQ_SLOTS);
        s.rx_count--;
        (void)od_txq_process();
    }
}

/* A config read or a reply that stops moving for too long ends the session on this link. */
static void watch_holds(uint32_t now)
{
    if (od_config_read_active()) {
        if (!s.read_active) {
            s.read_active = true;
            s.read_started = now;
        } else if ((uint32_t)(now - s.read_started) >= OD_CONFIG_READ_MAX_MS) {
            teardown();
            return;
        }
    } else {
        s.read_active = false;
    }
    if (!od_config_read_active() && od_txq_depth() == 0u) {
        s.hold_active = false;
    } else if (!s.hold_active) {
        s.hold_active = true;
        s.hold_started = now;
    } else if ((uint32_t)(now - s.hold_started) >= OD_EVENT_HOLD_MAX_MS) {
        teardown();
    }
}

/* A central that stays connected and silent keeps every other host out. An update on the OTA
 * service has its own timeout. */
static void watch_idle(uint32_t now)
{
#ifdef OD_OM66_OTA
    if (om_ota_active()) {
        s.active_at = now;
        return;
    }
#endif
    if (s.rx_count == 0u && (uint32_t)(now - s.active_at) >= OD_BLE_IDLE_TIMEOUT_MS) {
        s.active_at = now;
        (void)ob_gap_disconnect(s.conn, 0x13u);
    }
}

/* ---- init and loop ---- */

/* The SDK's calibration repair (drv_calib_repair.c) re-reads the chip temperature every 60 s
 * from its sleep checker and compares it with a reference taken inside drv_rf_init(). On the
 * SlideTag that reference reads about 21 C above every later conversion, so the first repair
 * sees a 20 C drop: it recalibrates the top clock and moves the RF PLL to its cold setting, and
 * connections fail from then on while advertising carries on. The reference is taken again here
 * with the read the repair itself uses, and the RF calibration that records the PLL's start
 * temperature is run again on it. */
static void rf_rebase_temperature(void)
{
    const int16_t was = drv_calib_repair_env.rf_repair_temperature;
    const int16_t t = (int16_t)(intptr_t)drv_adc_control(ADC_CONTROL_READ_TEMPERATURE, NULL);

    drv_calib_repair_env.temperature = t;
    drv_calib_repair_env.rc_repair_temperature = t;
    drv_calib_repair_env.rf_repair_temperature = t;
    drv_calib_rf();
    od_log_info("rf: calibration reference %d C (drv_rf_init read %d C)", (int)t, (int)was);
}

bool od_om66_ble_init(const uint8_t mac[6])
{
    struct ob_stack_param param = {
        .max_connection = 1,
        .max_ext_adv_set = 1,
        .max_att_mtu = OD_BLE_MTU,
        .max_gatt_serv_num = OB_LE_HOST_MAX_GATT_SERV_NUM,
        .max_gatt_write_cache = 0,
        .smp_sc_support = false,
    };

    memcpy(s.mac, mac, sizeof s.mac);
    drv_rf_init();
    rf_rebase_temperature();
    evt_init();
    evt_timer_init();
    /* The ROM stack's own settings store writes flash directly, past od_om66_flash's guard,
     * so it gets a region of its own: never the stock NVDS at 0xFC000. */
    if (nvds_init(OD_OM66_NVDS_BASE) != NVDS_OK) {
        return false;
    }
    if (omble_init(&param) != OB_ERROR_NO_ERR ||
        ob_gap_addr_set(OB_ADV_ADDR_TYPE_PUBLIC, s.mac) != OB_ERROR_NO_ERR ||
        ob_gatts_add_service(&s_service, &s.first_handle) != OB_ERROR_NO_ERR ||
#ifdef OD_OM66_OTA
        !om_ota_init() ||
#endif
        ob_event_callback_reg(ble_event) != OB_ERROR_NO_ERR) {
        return false;
    }
    s.boost_req = true;
    return true;
}

void od_om66_ble_loop(uint32_t now_ms)
{
    if (s.closed_pending) {
        s.closed_pending = false;
        teardown();
    }
    adv_cadence(now_ms);
    (void)od_txq_process();
    (void)od_config_read_pump();
    od_sec2_pump();
    (void)od_txq_process();
    /* Before drain_rx: a frame can hold it for a whole refresh, and now_ms is from before that. */
    if (s.conn != NO_CONN) {
        watch_holds(now_ms);
        watch_idle(now_ms);
    }
    drain_rx();
#ifdef OD_OM66_OTA
    om_ota_loop(s.conn, s.epoch, od_hal_uptime_ms());
#endif
}

bool od_om66_ble_idle(void)
{
    return s.rx_count == 0u && !s.closed_pending && !s.tx_in_flight && od_txq_depth() == 0u &&
           !od_config_read_active();
}

bool od_om66_ble_connected(void)
{
    return s.conn != NO_CONN;
}


/* ---- od_sec2_app link seam ---- */

struct od_sec2_link od_sec2_app_link(uint32_t tag)
{
    if (s.conn == NO_CONN || tag != s.epoch || !s.notify_on) {
        return (struct od_sec2_link){ 0u, 0u, 0u };
    }
    return (struct od_sec2_link){ s.mtu, OD_BLE_MTU - 3u, OD_BLE_MTU - 3u };
}

void od_sec2_app_close(uint32_t tag)
{
    if (s.conn != NO_CONN && tag == s.epoch) {
        (void)ob_gap_disconnect(s.conn, 0x13u);
    }
}
