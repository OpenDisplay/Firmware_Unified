#include "od_rtk_ble.h"

#include "od_rtk_log.h"
#include "od_rtk_ota.h"
#include "od_rtk_target.h"

#include "od_adv_app.h"
#include "od_advert.h"
#include "od_claim_app.h"
#include "od_cmd.h"
#include "od_config_read.h"
#include "od_core.h"
#include "od_dispatch.h"
#include "od_hal_radio.h"
#include "od_hal_time.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_span.h"
#include "od_txq.h"

#include "gap.h"
#include "gap_adv.h"
#include "gap_conn_le.h"
#include "gap_le.h"
#include "gap_msg.h"
#include "gatt.h"
#include "profile_server.h"

#include <string.h>

#define OD_BLE_MTU            247u
#define OD_AUTH_ABUSE_LIMIT   3u
#define OD_EVENT_HOLD_MAX_MS  2000u
#define OD_CONFIG_READ_MAX_MS 1500u
#define OD_MSD_REFRESH_MS     10000u

/* One UART line per frame in, per notification out and per CCCD write: what bring-up needs to
 * see. Each line holds the app task for about 2 ms at 115200 baud. */
#if OD_RTK_BLE_TRACE
#define TRACE(...) od_rtk_log(__VA_ARGS__)
#else
#define TRACE(...) ((void)0)
#endif

/* How long the app task blocks between loop passes: short while anything is queued or held,
 * long enough otherwise to cover only the MSD refresh. */
#define LOOP_BUSY_MS 10u
#define LOOP_IDLE_MS 1000u
/* Unconnected and idle, the next thing to do is the MSD refresh: the app task sleeps until then
 * instead of waking the chip between advertising events. */
#define LOOP_ADV_MS  OD_MSD_REFRESH_MS

/* Advertising cadence, as on telink, in units of 0.625 ms: every 1000 ms while idle, every
 * 30 ms for ADV_BOOST_MS after something a host should see (boot, a disconnect, a config change,
 * an od_adv_app_boost() caller). The upper stack takes a new interval only across an advertising
 * stop and start. */
#define ADV_IDLE_INTERVAL  1600u
#define ADV_BOOST_INTERVAL 48u
#define ADV_BOOST_MS       5000u

/* ---- GATT service 0x2446 ----
 * Attribute indices within this service, as server_send_data() and the callbacks name them. */
#define OD_UUID            0x2446u
#define IDX_OD_VALUE       2u
#define IDX_OD_CCCD        3u

static const T_ATTRIB_APPL s_od_service[] = {
    {
        (ATTRIB_FLAG_VALUE_INCL | ATTRIB_FLAG_LE),
        { LO_WORD(GATT_UUID_PRIMARY_SERVICE), HI_WORD(GATT_UUID_PRIMARY_SERVICE),
          LO_WORD(OD_UUID), HI_WORD(OD_UUID) },
        UUID_16BIT_SIZE,
        NULL,
        GATT_PERM_READ
    },
    {
        ATTRIB_FLAG_VALUE_INCL,
        { LO_WORD(GATT_UUID_CHARACTERISTIC), HI_WORD(GATT_UUID_CHARACTERISTIC),
          (GATT_CHAR_PROP_WRITE | GATT_CHAR_PROP_WRITE_NO_RSP | GATT_CHAR_PROP_NOTIFY) },
        1,
        NULL,
        GATT_PERM_READ
    },
    {
        ATTRIB_FLAG_VALUE_APPL,
        { LO_WORD(OD_UUID), HI_WORD(OD_UUID) },
        0,
        NULL,
        GATT_PERM_WRITE
    },
    {
        (ATTRIB_FLAG_VALUE_INCL | ATTRIB_FLAG_CCCD_APPL),
        { LO_WORD(GATT_UUID_CHAR_CLIENT_CONFIG), HI_WORD(GATT_UUID_CHAR_CLIENT_CONFIG),
          LO_WORD(GATT_CLIENT_CHAR_CONFIG_DEFAULT), HI_WORD(GATT_CLIENT_CHAR_CONFIG_DEFAULT) },
        2,
        NULL,
        (GATT_PERM_READ | GATT_PERM_WRITE)
    },
};

/* ---- updater service (od_rtk_ota.h) ----
 * Its own 128-bit service so a tool cannot mistake it for telink's: service
 * 6f64f100-1e1e-4c4b-8b5a-7454534c5200, characteristic ...f101-..., little-endian below. */
#define IDX_OTA_VALUE      2u
#define IDX_OTA_CCCD       3u

static const uint8_t s_uuid_ota_svc[16] = { 0x00, 0x52, 0x4c, 0x53, 0x54, 0x74, 0x5a, 0x8b,
                                            0x4b, 0x4c, 0x1e, 0x1e, 0x00, 0xf1, 0x64, 0x6f };

static const T_ATTRIB_APPL s_ota_service[] = {
    {
        (ATTRIB_FLAG_VOID | ATTRIB_FLAG_LE),
        { LO_WORD(GATT_UUID_PRIMARY_SERVICE), HI_WORD(GATT_UUID_PRIMARY_SERVICE) },
        UUID_128BIT_SIZE,
        (void *)s_uuid_ota_svc,
        GATT_PERM_READ
    },
    {
        ATTRIB_FLAG_VALUE_INCL,
        { LO_WORD(GATT_UUID_CHARACTERISTIC), HI_WORD(GATT_UUID_CHARACTERISTIC),
          (GATT_CHAR_PROP_WRITE | GATT_CHAR_PROP_NOTIFY) },
        1,
        NULL,
        GATT_PERM_READ
    },
    {
        (ATTRIB_FLAG_VALUE_APPL | ATTRIB_FLAG_UUID_128BIT),
        { 0x00, 0x52, 0x4c, 0x53, 0x54, 0x74, 0x5a, 0x8b,
          0x4b, 0x4c, 0x1e, 0x1e, 0x01, 0xf1, 0x64, 0x6f },
        0,
        NULL,
        GATT_PERM_WRITE
    },
    {
        (ATTRIB_FLAG_VALUE_INCL | ATTRIB_FLAG_CCCD_APPL),
        { LO_WORD(GATT_UUID_CHAR_CLIENT_CONFIG), HI_WORD(GATT_UUID_CHAR_CLIENT_CONFIG),
          LO_WORD(GATT_CLIENT_CHAR_CONFIG_DEFAULT), HI_WORD(GATT_CLIENT_CHAR_CONFIG_DEFAULT) },
        2,
        NULL,
        (GATT_PERM_READ | GATT_PERM_WRITE)
    },
};

/* ---- link state ----
 * Written by stack callbacks, which run inside gap_handle_msg() in the app task, never in an
 * interrupt; the loop reads them after the message has been handled. */

/* OD_RXQ_SLOTS is the profile's depth; od_pipe.h asserts it holds a PIPE window plus END. */
#define RXQ_SLOTS OD_RXQ_SLOTS

static struct {
    bool     connected;
    bool     closed_pending;  /* a link ended; the loop owes it a teardown */
    bool     notify;          /* the client enabled notifications on 0x2446 */
    uint8_t  conn_id;
    uint32_t epoch;           /* od_reply_t tag of the current link; 0 = none */
    uint16_t mtu;
    uint8_t  abuse;
    uint8_t  rx_head, rx_count;
    uint32_t rx_epoch;  /* teardown empties the whole ring before another link can enqueue */
    uint16_t rx_len[RXQ_SLOTS];
    uint8_t  rx[RXQ_SLOTS][OD_BLE_MTU];
    uint32_t rx_dropped;
    bool     hold_active;
    uint32_t hold_started;
    bool     read_active;
    uint32_t read_started;
    bool     ota_notify;      /* the client enabled notifications on the updater */
    uint8_t  ota_reply[OD_RTK_OTA_REPLY_MAX];
    uint8_t  ota_reply_len;
} s;

static T_SERVER_ID s_srv_id = 0xFFu;
static T_SERVER_ID s_ota_srv_id = 0xFFu;
static uint8_t s_adv_state = GAP_ADV_STATE_IDLE;
static bool s_stack_ready;
static uint8_t s_name[OD_ADVERT_NAME_LEN];
static uint8_t s_adv[OD_ADVERT_LEGACY_PDU_MAX];
static uint8_t s_msd[OD_ADVERT_MSD_LEN];
static uint8_t s_msd_counter;
static uint32_t s_msd_at;
static volatile bool s_refresh_req;
static volatile bool s_boost_req;
static uint32_t s_boost_until;
static uint16_t s_adv_interval;
static bool s_adv_restart;   /* advertising was stopped to take a new interval */

static const uint8_t s_scan_rsp[] = { 3, GAP_ADTYPE_16BIT_COMPLETE,
                                      LO_WORD(OD_UUID), HI_WORD(OD_UUID) };

/* ---- GATT callbacks ---- */

static T_APP_RESULT od_read_cb(uint8_t conn_id, T_SERVER_ID service_id, uint16_t attrib_index,
                               uint16_t offset, uint16_t *p_length, uint8_t **pp_value)
{
    (void)conn_id; (void)service_id; (void)attrib_index; (void)offset;
    (void)p_length; (void)pp_value;
    return APP_RESULT_ATTR_NOT_FOUND;
}

static T_APP_RESULT od_write_cb(uint8_t conn_id, T_SERVER_ID service_id, uint16_t attrib_index,
                                T_WRITE_TYPE write_type, uint16_t length, uint8_t *p_value,
                                P_FUN_WRITE_IND_POST_PROC *p_write_ind_post_proc)
{
    uint8_t slot;

    (void)service_id;
    (void)write_type;
    if (p_write_ind_post_proc != NULL) {
        *p_write_ind_post_proc = NULL;
    }
    TRACE("od: rx %u idx %u\n", (unsigned)length, (unsigned)attrib_index);
    if (attrib_index != IDX_OD_VALUE) {
        return APP_RESULT_ATTR_NOT_FOUND;
    }
    if (!s.connected || conn_id != s.conn_id || length < 2u || length > OD_BLE_MTU) {
        TRACE("od: rx dropped (link %u/%u)\n", (unsigned)conn_id, (unsigned)s.conn_id);
        return APP_RESULT_SUCCESS;
    }
    if (s.rx_count == RXQ_SLOTS) {
        s.rx_dropped++;
        TRACE("od: rx dropped (ring full)\n");
        return APP_RESULT_SUCCESS;
    }
    if (!s.rx_count) s.rx_epoch = s.epoch;
    slot = (uint8_t)((s.rx_head + s.rx_count) % RXQ_SLOTS);
    memcpy(s.rx[slot], p_value, length);
    s.rx_len[slot] = length;
    s.rx_count++;
    return APP_RESULT_SUCCESS;
}

static void od_cccd_cb(uint8_t conn_id, T_SERVER_ID service_id, uint16_t index, uint16_t cccbits)
{
    (void)service_id;
    TRACE("od: cccd %04X idx %u\n", (unsigned)cccbits, (unsigned)index);
    if (index == IDX_OD_CCCD && s.connected && conn_id == s.conn_id) {
        s.notify = (cccbits & GATT_CLIENT_CHAR_CONFIG_NOTIFY) != 0u;
    }
}

static const T_FUN_GATT_SERVICE_CBS s_od_cbs = { od_read_cb, od_write_cb, od_cccd_cb };

static const struct od_bc_controller *s_claim_reservation;

/* The updater programs flash synchronously, here, so a write is acknowledged at the ATT layer
 * only once it is in flash. A reply goes out from the loop (flush_ota_reply()). */
static T_APP_RESULT ota_write_cb(uint8_t conn_id, T_SERVER_ID service_id, uint16_t attrib_index,
                                 T_WRITE_TYPE write_type, uint16_t length, uint8_t *p_value,
                                 P_FUN_WRITE_IND_POST_PROC *p_write_ind_post_proc)
{
    uint8_t n;

    (void)service_id;
    (void)write_type;
    if (p_write_ind_post_proc != NULL) {
        *p_write_ind_post_proc = NULL;
    }
    if (attrib_index != IDX_OTA_VALUE) {
        return APP_RESULT_ATTR_NOT_FOUND;
    }
    if (!s.connected || conn_id != s.conn_id || s_claim_reservation != NULL) {
        return APP_RESULT_SUCCESS;
    }
    n = od_rtk_ota_write(p_value, length, s.ota_reply);
    if (n != 0u) {
        s.ota_reply_len = n;
    }
    return APP_RESULT_SUCCESS;
}

static void ota_cccd_cb(uint8_t conn_id, T_SERVER_ID service_id, uint16_t index, uint16_t cccbits)
{
    (void)service_id;
    if (index == IDX_OTA_CCCD && s.connected && conn_id == s.conn_id) {
        s.ota_notify = (cccbits & GATT_CLIENT_CHAR_CONFIG_NOTIFY) != 0u;
    }
}

static const T_FUN_GATT_SERVICE_CBS s_ota_cbs = { od_read_cb, ota_write_cb, ota_cccd_cb };

void od_rtk_ota_app_notify(const uint8_t *reply, uint8_t len)
{
    if (len <= sizeof s.ota_reply) {
        memcpy(s.ota_reply, reply, len);
        s.ota_reply_len = len;
    }
}

static void flush_ota_reply(void)
{
    if (s.ota_reply_len == 0u) {
        return;
    }
    if (!s.connected || !s.ota_notify) {
        s.ota_reply_len = 0u;
        return;
    }
    if (server_send_data(s.conn_id, s_ota_srv_id, IDX_OTA_VALUE, s.ota_reply, s.ota_reply_len,
                         GATT_PDU_TYPE_NOTIFICATION)) {
        s.ota_reply_len = 0u;
    }
}

/* Notification credits come back here; the loop that follows retries the queue. */
static T_APP_RESULT profile_cb(T_SERVER_ID service_id, void *p_data)
{
    (void)service_id;
    (void)p_data;
    return APP_RESULT_SUCCESS;
}

static T_APP_RESULT gap_cb(uint8_t cb_type, void *p_cb_data)
{
    const T_LE_CB_DATA *d = (const T_LE_CB_DATA *)p_cb_data;

    if (cb_type == GAP_MSG_LE_ADV_READ_TX_POWER && d != NULL &&
        d->p_le_adv_read_tx_power_rsp != NULL && d->p_le_adv_read_tx_power_rsp->cause == 0u) {
        od_rtk_log("od: adv tx gain index 0x%02X (controller default)\n",
                   (unsigned)d->p_le_adv_read_tx_power_rsp->tx_power_level);
    }
    return APP_RESULT_SUCCESS;
}

/* ---- teardown ----
 * What a closed link leaves behind: the rx ring, core and command state. The hold watchdog runs
 * it on a live link too, which keeps the link but drops dispatch state. A claim keeps its session
 * and the frames that wait behind a stuck reply: one may be its FINISH. */
static void teardown(void)
{
    if (!s.connected || s_claim_reservation == NULL) {
        od_core_reset();
        s.rx_head = 0u;
        s.rx_count = 0u;
    } else {
        od_core_revoke_producers();
    }
    od_rtk_cmd_reset();
    if (!s.connected) {
        od_rtk_ota_link_closed();
        s.ota_reply_len = 0u;
    }
    s.abuse = 0u;
    s.hold_active = false;
    s.read_active = false;
}

/* ---- od_hal_radio ---- */

uint32_t od_claim_app_link_id(bool verify)
{
    (void)verify;
    return s.connected ? s.epoch : 0u;
}

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    return origin == OD_ORIGIN_BLE && tag != 0u && tag == od_claim_app_link_id(true);
}

static uint16_t value_limit(void)
{
    return s.notify ? (uint16_t)(s.mtu - 3u) : 0u;
}

static od_radio_result_t radio_send(od_origin_t origin, uint32_t tag, const uint8_t *frame,
                                    uint16_t len)
{
    if (frame == NULL || len == 0u || origin != OD_ORIGIN_BLE) {
        return OD_RADIO_ERROR;
    }
    if (!od_hal_radio_tag_is_live(origin, tag)) {
        return OD_RADIO_GONE;
    }
    if (len > value_limit()) {
        return OD_RADIO_ERROR;
    }
    /* false means no credit (or the link is going); the queue offers the same frame again
     * after PROFILE_EVT_SEND_DATA_COMPLETE returns one, or drops it at teardown. */
    if (server_send_data(s.conn_id, s_srv_id, IDX_OD_VALUE, (uint8_t *)frame, len,
                         GATT_PDU_TYPE_NOTIFICATION)) {
        return OD_RADIO_SENT;
    }
    return OD_RADIO_RETRY;
}

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag, const uint8_t *frame,
                                    uint16_t len)
{
    const od_radio_result_t rc = radio_send(origin, tag, frame, len);

    TRACE("od: tx %u rc %d\n", (unsigned)len, (int)rc);
    return rc;
}

void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{
    (void)rp; (void)len; (void)why;
}

void od_rtk_ble_close(uint32_t tag)
{
    if (od_hal_radio_tag_is_live(OD_ORIGIN_BLE, tag)) {
        (void)le_disconnect(s.conn_id);
    }
}

/* ---- od_claim_app: the link half ---- */

bool od_claim_app_released(uint32_t tag)
{
    (void)tag;
    /* server_send_data() copies the value into a stack buffer before it returns. */
    return true;
}

void od_claim_app_revoke(void)
{
    s.rx_count = 0u;
    od_core_revoke_producers();
    od_rtk_cmd_reset();
}

bool od_claim_app_update_hold(bool acquire)
{
    /* ATT callbacks and admission run serially in the app task. */
    return !acquire || od_rtk_ota_state() == OD_RTK_OTA_IDLE ||
           od_rtk_ota_state() == OD_RTK_OTA_FAILED;
}

bool od_claim_app_teardown_pending(void)
{
    return s.closed_pending || s.ota_reply_len != 0u || !od_claim_app_update_hold(true);
}

void od_claim_app_reserve(const struct od_bc_controller *controller)
{
    s_claim_reservation = controller;
}

bool od_claim_app_reserved(const struct od_bc_controller *controller)
{
    return s_claim_reservation == controller;
}

bool od_rtk_ble_claim_reserved(void)
{
    return s_claim_reservation != NULL;
}

void od_claim_app_rebase(uint32_t instance, uint64_t released)
{
    (void)instance;
    (void)released;
}

/* ---- od_sec2_app: the link half ---- */

struct od_sec2_link od_sec2_app_link(uint32_t tag)
{
    const uint16_t value = value_limit();
    if (!value || !od_hal_radio_tag_is_live(OD_ORIGIN_BLE, tag))
        return (struct od_sec2_link){0};
    return (struct od_sec2_link){s.mtu, value, value};
}

void od_sec2_app_close(uint32_t tag)
{
    od_rtk_ble_close(tag);
}

/* ---- od_core_frame_done: od_frame_policy with BLE scoping (od_cmd.h) ---- */

void od_core_frame_done(const od_reply_t *rp, od_frame_outcome_t outcome)
{
    od_frame_policy_t policy = od_frame_policy(outcome);

    if (rp == NULL || !od_hal_radio_tag_is_live(rp->origin, rp->tag)) {
        return;
    }
    if (policy.reset_abuse) {
        s.abuse = 0u;
    }
    if (policy.increment_abuse && s.abuse < 0xFFu && ++s.abuse >= OD_AUTH_ABUSE_LIMIT) {
        (void)le_disconnect(s.conn_id);
    }
}

/* ---- advertising ---- */

void od_rtk_ble_copy_msd(uint8_t out[16])
{
    memcpy(out, s_msd, sizeof s_msd);
}

void od_rtk_ble_refresh_adv(void)
{
    struct od_advert_inputs in;
    struct od_advert_device_state st;
    unsigned n = 0u;

    memset(&in, 0, sizeof in);
    in.dynamic = NULL;
    in.chip_temperature_c = od_rtk_chip_temperature_c();
    in.battery_10mv = od_advert_battery_10mv_from_mv(od_rtk_battery_mv());
    in.reboot_flag = false;
    in.loop_counter = s_msd_counter;
    od_advert_device_state_now(&st);
    od_advert_apply_device_state(&in, &st);
    od_advert_build(&in, s_msd);
    s_msd_counter = od_advert_advance_counter(s_msd_counter);

    s_adv[n++] = 2;
    s_adv[n++] = GAP_ADTYPE_FLAGS;
    s_adv[n++] = GAP_ADTYPE_FLAGS_GENERAL | GAP_ADTYPE_FLAGS_BREDR_NOT_SUPPORTED;
    s_adv[n++] = (uint8_t)(1u + OD_ADVERT_NAME_LEN);
    s_adv[n++] = GAP_ADTYPE_LOCAL_NAME_COMPLETE;
    memcpy(&s_adv[n], s_name, OD_ADVERT_NAME_LEN);
    n += OD_ADVERT_NAME_LEN;
    s_adv[n++] = (uint8_t)(1u + OD_ADVERT_MSD_LEN);
    s_adv[n++] = GAP_ADTYPE_MANUFACTURER_SPECIFIC;
    memcpy(&s_adv[n], s_msd, OD_ADVERT_MSD_LEN);
    n += OD_ADVERT_MSD_LEN;

    (void)le_adv_set_param(GAP_PARAM_ADV_DATA, (uint16_t)n, s_adv);
    if (s_adv_state == GAP_ADV_STATE_ADVERTISING) {
        (void)le_adv_update_param();
    }
}

/* od_adv_app.h: something happened that a host should learn about soon. Publish only; the
 * loop rebuilds the payload. */
void od_adv_app_boost(void)
{
    s_refresh_req = true;
    s_boost_req = true;
}

static uint16_t adv_wanted(uint32_t now)
{
    return (int32_t)(now - s_boost_until) < 0 ? ADV_BOOST_INTERVAL : ADV_IDLE_INTERVAL;
}

static void adv_start(uint32_t now)
{
    const uint16_t interval = adv_wanted(now);

    if (interval != s_adv_interval) {
        s_adv_interval = interval;
        (void)le_adv_set_param(GAP_PARAM_ADV_INTERVAL_MIN, sizeof interval, (void *)&interval);
        (void)le_adv_set_param(GAP_PARAM_ADV_INTERVAL_MAX, sizeof interval, (void *)&interval);
        od_rtk_log("od: adv every %u ms\n", (unsigned)(interval * 5u / 8u));
    }
    s_adv_restart = false;
    (void)le_adv_start();
}

/* Applies a cadence change: stop now, start again from the idle event (on_dev_state). */
static void adv_cadence(uint32_t now)
{
    if (s_boost_req) {
        s_boost_req = false;
        s_boost_until = now + ADV_BOOST_MS;
    }
    if (!s_stack_ready || s.connected || s_adv_restart || adv_wanted(now) == s_adv_interval) {
        return;
    }
    if (s_adv_state == GAP_ADV_STATE_ADVERTISING) {
        s_adv_restart = true;
        (void)le_adv_stop();
    }
}

static void hex6(uint8_t *out, const uint8_t mac[6])
{
    static const char hex[] = "0123456789ABCDEF";
    unsigned k;
    /* the low three bytes of the public address (stored least significant first), printed
     * most significant first */
    for (k = 0u; k < 3u; ++k) {
        out[2u * k] = (uint8_t)hex[mac[2u - k] >> 4];
        out[2u * k + 1u] = (uint8_t)hex[mac[2u - k] & 0x0Fu];
    }
}

/* GAP_INIT_STATE_STACK_READY: the controller has reported the address, so the name can be
 * built and advertising started. */
static void on_stack_ready(void)
{
    uint8_t mac[6];
    char name[OD_ADVERT_NAME_LEN + 1u];

    (void)gap_get_param(GAP_PARAM_BD_ADDR, mac);
    od_rtk_mac_set(mac);
    s_name[0] = 'O';
    s_name[1] = 'D';
    hex6(&s_name[2], mac);
    memcpy(name, s_name, OD_ADVERT_NAME_LEN);
    name[OD_ADVERT_NAME_LEN] = '\0';
    (void)le_set_gap_param(GAP_PARAM_DEVICE_NAME, sizeof name, name);
    od_rtk_log("od: stack ready, %s %02X:%02X:%02X:%02X:%02X:%02X\n", name,
               mac[5], mac[4], mac[3], mac[2], mac[1], mac[0]);

    s_stack_ready = true;
    (void)le_adv_read_tx_power();
    od_rtk_ble_refresh_adv();
    s_boost_until = od_hal_uptime_ms() + ADV_BOOST_MS;
    adv_start(od_hal_uptime_ms());
}

/* ---- GAP messages ---- */

static void on_dev_state(T_GAP_DEV_STATE st)
{
    const bool stopped = s_adv_state != GAP_ADV_STATE_IDLE &&
                         st.gap_adv_state == GAP_ADV_STATE_IDLE;

    if (!s_stack_ready && st.gap_init_state == GAP_INIT_STATE_STACK_READY) {
        on_stack_ready();
    }
    s_adv_state = st.gap_adv_state;
    /* A connection also stops advertising; the disconnect starts it again. */
    if (stopped && s_adv_restart && !s.connected &&
        st.gap_adv_sub_state != GAP_ADV_TO_IDLE_CAUSE_CONN) {
        adv_start(od_hal_uptime_ms());
    }
}

static void on_conn_state(uint8_t conn_id, uint8_t state, uint16_t cause)
{
    if (state == GAP_CONN_STATE_CONNECTED) {
        if (s.closed_pending) {
            s.closed_pending = false;
            teardown();
        }
        s.connected = true;
        s.conn_id = conn_id;
        s.notify = false;
        s.ota_notify = false;
        s.mtu = 23u;
        if (++s.epoch == 0u) {
            s.epoch = 1u;
        }
        s.abuse = 0u;
        od_rtk_log("od: connected\n");
    } else if (state == GAP_CONN_STATE_DISCONNECTED) {
        if (s.connected && conn_id == s.conn_id) {
            s.connected = false;
            s.notify = false;
            s.ota_notify = false;
            s.closed_pending = true;
        }
        od_rtk_log("od: disconnected 0x%x\n", cause);
        s_refresh_req = true;
        s_boost_until = od_hal_uptime_ms() + ADV_BOOST_MS;
        adv_start(od_hal_uptime_ms());
    }
}

void od_rtk_ble_handle_gap_msg(T_IO_MSG *msg)
{
    T_LE_GAP_MSG gap;

    memcpy(&gap, &msg->u.param, sizeof msg->u.param);
    switch (msg->subtype) {
    case GAP_MSG_LE_DEV_STATE_CHANGE:
        on_dev_state(gap.msg_data.gap_dev_state_change.new_state);
        break;
    case GAP_MSG_LE_CONN_STATE_CHANGE:
        on_conn_state(gap.msg_data.gap_conn_state_change.conn_id,
                      gap.msg_data.gap_conn_state_change.new_state,
                      gap.msg_data.gap_conn_state_change.disc_cause);
        break;
    case GAP_MSG_LE_CONN_MTU_INFO:
        if (s.connected && gap.msg_data.gap_conn_mtu_info.conn_id == s.conn_id) {
            uint16_t mtu = gap.msg_data.gap_conn_mtu_info.mtu_size;
            s.mtu = mtu >= 23u && mtu <= OD_BLE_MTU ? mtu : 23u;
        }
        break;
    default:
        break;
    }
}

/* ---- init ---- */

void od_rtk_ble_init(void)
{
    uint16_t appearance = GAP_GATT_APPEARANCE_UNKNOWN;
    uint8_t slave_init_mtu_req = false;
    uint8_t adv_evt_type = GAP_ADTYPE_ADV_IND;
    uint8_t adv_direct_type = GAP_REMOTE_ADDR_LE_PUBLIC;
    uint8_t adv_direct_addr[GAP_BD_ADDR_LEN] = { 0 };
    uint8_t adv_chann_map = GAP_ADVCHAN_ALL;
    uint8_t adv_filter_policy = GAP_ADV_FILTER_ANY;
    uint16_t adv_int = ADV_IDLE_INTERVAL;
    /* No SMP: the OpenDisplay session is SEC2 at the application layer. */
    uint8_t pair_mode = GAP_PAIRING_MODE_NO_PAIRING;

    (void)le_set_gap_param(GAP_PARAM_APPEARANCE, sizeof appearance, &appearance);
    (void)le_set_gap_param(GAP_PARAM_SLAVE_INIT_GATT_MTU_REQ, sizeof slave_init_mtu_req,
                           &slave_init_mtu_req);
    (void)gap_set_param(GAP_PARAM_BOND_PAIRING_MODE, sizeof pair_mode, &pair_mode);

    (void)le_adv_set_param(GAP_PARAM_ADV_EVENT_TYPE, sizeof adv_evt_type, &adv_evt_type);
    (void)le_adv_set_param(GAP_PARAM_ADV_DIRECT_ADDR_TYPE, sizeof adv_direct_type, &adv_direct_type);
    (void)le_adv_set_param(GAP_PARAM_ADV_DIRECT_ADDR, sizeof adv_direct_addr, adv_direct_addr);
    (void)le_adv_set_param(GAP_PARAM_ADV_CHANNEL_MAP, sizeof adv_chann_map, &adv_chann_map);
    (void)le_adv_set_param(GAP_PARAM_ADV_FILTER_POLICY, sizeof adv_filter_policy, &adv_filter_policy);
    (void)le_adv_set_param(GAP_PARAM_ADV_INTERVAL_MIN, sizeof adv_int, &adv_int);
    (void)le_adv_set_param(GAP_PARAM_ADV_INTERVAL_MAX, sizeof adv_int, &adv_int);
    (void)le_adv_set_param(GAP_PARAM_SCAN_RSP_DATA, sizeof s_scan_rsp, (void *)s_scan_rsp);
    le_register_app_cb(gap_cb);

    server_init(2);
    if (!server_add_service(&s_srv_id, (uint8_t *)s_od_service, sizeof s_od_service, s_od_cbs)) {
        s_srv_id = 0xFFu;
        od_rtk_log("od: GATT service 0x2446 not added\n");
    }
    if (!server_add_service(&s_ota_srv_id, (uint8_t *)s_ota_service, sizeof s_ota_service,
                            s_ota_cbs)) {
        s_ota_srv_id = 0xFFu;
        od_rtk_log("od: GATT updater service not added\n");
    }
    server_register_app_cb(profile_cb);
}

/* ---- loop ---- */

/* Dispatch is admitted only while it can reserve reply capacity and no producer owns the
 * shared buffers. A frame that is not admitted waits in the ring; DEFERRED leaves it there
 * too. */
static void drain_rx(void)
{
    while (s.rx_count != 0u && s.connected) {
        od_reply_t rp;
        od_frame_outcome_t outcome;

        if (od_config_read_active() || od_txq_depth() != 0u) {
            return;
        }
        rp.origin = OD_ORIGIN_BLE;
        rp.tag = s.rx_epoch;
        outcome = od_dispatch_frame(&rp, od_span_make(s.rx[s.rx_head], s.rx_len[s.rx_head]));
        TRACE("od: cmd %02X%02X -> %d\n", s.rx[s.rx_head][0], s.rx[s.rx_head][1], (int)outcome);
        od_core_frame_done(&rp, outcome);
        if (!s.rx_count || outcome == OD_FRAME_DEFERRED) {
            return;
        }
        s.rx_head = (uint8_t)((s.rx_head + 1u) % RXQ_SLOTS);
        s.rx_count--;
        (void)od_txq_process();
    }
}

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

uint32_t od_rtk_ble_loop(uint32_t now)
{
    if (s.closed_pending) {
        s.closed_pending = false;
        teardown();
    }

    od_rtk_ota_service(now);
    flush_ota_reply();
    (void)od_txq_process();
    (void)od_config_read_pump();
    od_sec2_pump();
    (void)od_txq_process();
    drain_rx();
    if (s.connected) {
        watch_holds(now);
    }

    adv_cadence(now);
    if (s_stack_ready && (s_refresh_req ||
                          (!s.connected && (uint32_t)(now - s_msd_at) >= OD_MSD_REFRESH_MS))) {
        s_refresh_req = false;
        s_msd_at = now;
        od_rtk_ble_refresh_adv();
    }

    if (s.rx_count != 0u || od_txq_depth() != 0u || od_config_read_active() ||
        s_claim_reservation != NULL || od_rtk_ota_busy() || s.ota_reply_len != 0u) {
        return LOOP_BUSY_MS;
    }
    /* Wake for the end of a boost window. */
    if (s_adv_interval == ADV_BOOST_INTERVAL && (int32_t)(now - s_boost_until) < 0) {
        const uint32_t left = s_boost_until - now;
        return left < LOOP_IDLE_MS ? left + 1u : LOOP_IDLE_MS;
    }
    if (!s.connected && !s.closed_pending && s_stack_ready) {
        const uint32_t since = now - s_msd_at;
        return since < LOOP_ADV_MS ? LOOP_ADV_MS - since + 1u : 1u;
    }
    return LOOP_IDLE_MS;
}

bool od_rtk_ble_idle(void)
{
    return s_stack_ready && !s.connected && !s.closed_pending && s.rx_count == 0u &&
           od_txq_depth() == 0u && !od_config_read_active() && s_claim_reservation == NULL &&
           !od_rtk_ota_busy();
}
