#include "od_advert.h"
#include "od_ble_claim.h"
#include "od_check.h"
#include "od_claim_app.h"
#include "od_cmd_app.h"
#include "od_dispatch.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_tlsr_ble.h"
#include "od_tlsr_ota.h"
#include "od_tlsr_target.h"
#include "sec2_client.h"
#include "session_fake.h"

#include <stdlib.h>
#include <string.h>

static attribute_t *att;
static void (*events[8])(u8, u8 *, int);
static int (*host)(u32, u8 *, int);
static u8 state, opcode, reply[244], status;
static u16 reply_len, power;
static unsigned closes, dispatched, notifications, resets, cancels, ota_resets;
static bool revoke, keep_pumping, stalled;
static bool closing, close_refused; /* the SDK ends a link once, and not while its queue is full */
static bool scripted;               /* a command has this outcome, after a redraw that long */
static od_frame_outcome_t outcome;
static uint32_t redraw_ms;
static uint8_t update_answer[2];    /* how the updater's reply starts; nothing at once if 0 */
static uint32_t now = 1000;
enum { VALUE = 14, CCC = 15, UPDATE = 18 };
enum { LIMIT_MS = 120000 };         /* docs/CONNECTION_POLICY.md R4 */

void bls_att_setAttributeTable(u8 *table) { att = (attribute_t *)table; }
void bls_app_registerEventCallback(int event, void (*cb)(u8, u8 *, int)) { events[event] = cb; }
void blc_gap_registerHostEventHandler(int (*cb)(u32, u8 *, int)) { host = cb; }
void blc_gap_setEventMask(u32 mask) { CHECK(mask & GAP_EVT_MASK_ATT_EXCHANGE_MTU); }
void blc_att_setRxMtuSize(u16 mtu) { CHECK(mtu == 247); }
u8 blc_ll_getCurrentState(void) { return state; }
void bls_pm_setSuspendMask(u16 mask) { power = mask; }
void bls_ll_terminateConnection(u8 reason)
{
    CHECK(reason == HCI_ERR_REMOTE_USER_TERM_CONN);
    if (closing || close_refused) return;
    closing = true;
    ++closes;
}

ble_sts_t blc_gatt_pushHandleValueNotify(u16 conn, u16 handle, u8 *data, u16 len)
{
    CHECK(conn == BLS_CONN_HANDLE && handle == VALUE && len <= sizeof reply);
    if (!status) {
        memcpy(reply, data, len);
        reply_len = len;
        ++notifications;
    }
    return status;
}

static bool protected;
static unsigned unlocks;
bool od_tlsr_flash_unlock(void) { ++unlocks; return !protected; }

/* Only acquiring the hold touches the flash protection. */
static void hold(void)
{
    CHECK(!od_claim_app_teardown_pending() && od_claim_app_update_hold(false) && !unlocks);
    protected = true;
    CHECK(!od_claim_app_update_hold(true) && unlocks == 1);
    protected = false;
    CHECK(od_claim_app_update_hold(true) && unlocks == 2);
}

bool sec2c_radio_pop(uint8_t *out, uint16_t *len)
{
    if (!reply_len) return false;
    memcpy(out, reply, reply_len);
    *len = reply_len;
    reply_len = 0;
    return true;
}

static void write_value(const u8 *data, u16 len)
{
    rf_packet_att_write_t packet = {.l2capLen = len + 3, .opcode = opcode};
    CHECK(len <= sizeof packet.tail);
    memcpy((u8 *)&packet + offsetof(rf_packet_att_write_t, value), data, len);
    att[VALUE].write(&packet);
}

od_frame_outcome_t sec2c_deliver(const od_reply_t *rp, od_span_t frame)
{
    CHECK(rp->tag == od_claim_app_link_id(true));
    write_value(frame.p, frame.n);
    od_tlsr_ble_loop(now);
    if (frame.n == 86) {
        CHECK(reply_len == 85);
        /* Only an actual stall compensates the pending handshake deadline. */
        uint32_t step = keep_pumping ? 1000 : OD_SEC2_HELLO_TO_FINISH_MS + 1;
        for (uint32_t elapsed = 0; elapsed <= OD_SEC2_HELLO_TO_FINISH_MS; elapsed += step) {
            now += step;
            od_tlsr_ble_loop(now);
        }
    }
    return OD_FRAME_AUTH_CONTROL;
}

od_frame_outcome_t __real_od_dispatch_frame(const od_reply_t *, od_span_t);
od_frame_outcome_t __wrap_od_dispatch_frame(const od_reply_t *rp, od_span_t frame)
{
    ++dispatched;
    if (scripted) {
        now += redraw_ms;
        return outcome;
    }
    if (!revoke) return __real_od_dispatch_frame(rp, frame);
    CHECK(frame.n == 101 && frame.p[100] == 42);
    od_claim_app_revoke();
    return OD_FRAME_AUTH_CONTROL;
}

static void exchange(u16 mtu)
{
    gap_gatt_mtuSizeExchangeEvt_t evt = {BLS_CONN_HANDLE, 512, mtu};
    host(0x100 | GAP_EVT_ATT_EXCHANGE_MTU, (u8 *)&evt, sizeof evt);
}

static enum od_tlsr_ota_state ota;
static unsigned updater_writes;

static od_reply_t connect_peer(void)
{
    state = BLS_LINK_STATE_CONN;
    closing = false;
    events[BLT_EV_FLAG_CONNECT](0, NULL, 0);
    od_reply_t rp = {OD_ORIGIN_BLE, od_claim_app_link_id(true)};
    CHECK(rp.tag && !od_sec2_app_link(rp.tag).notify);
    att[CCC].value[0] = 1;
    CHECK(od_sec2_app_link(rp.tag).mtu == 23);
    return rp;
}

/* ---- a host that stays connected and silent ---- */

static void host_leaves(void)
{
    state = 0;
    events[BLT_EV_FLAG_TERMINATE](0, NULL, 0);
}

/* The last link ends and the next one starts in the same pass of the SDK's loop. */
static void next_host(void)
{
    host_leaves();
    (void)connect_peer();
    closes = 0;
}

static void pass_after(uint32_t ms)
{
    now += ms;
    od_tlsr_ble_loop(now);
}

static void command_after(uint32_t ms, od_frame_outcome_t result)
{
    const u8 frame[] = {0, CMD_SEC_STATUS};

    outcome = result;
    now += ms;
    write_value(frame, sizeof frame);
    od_tlsr_ble_loop(now);
}

/* What a poll leaves when the SDK's queue is full. */
static void reply_that_waits(void)
{
    const od_reply_t rp = {OD_ORIGIN_BLE, od_claim_app_link_id(true)};
    const u8 frame[] = {0, CMD_SEC_STATUS};
    od_tx_reservation_t r;

    status = LL_ERR_TX_FIFO_NOT_ENOUGH;
    CHECK(od_txq_reserve(1, &r) == OD_TXQ_OK);
    CHECK(od_txq_commit(&r, &rp, frame, sizeof frame) == OD_TXQ_OK);
    od_txq_release(&r);
}

static void update_write_after(uint32_t ms, u16 len, uint8_t reply_op, uint8_t result)
{
    rf_packet_att_write_t packet = {.l2capLen = 3 + len, .opcode = 0x12};

    update_answer[0] = reply_op;
    update_answer[1] = result;
    now += ms;
    att[UPDATE].write(&packet);
    od_tlsr_ble_loop(now);
}

static void check_closes_in(uint32_t ms)
{
    pass_after(ms - 1);
    CHECK(!closes);
    pass_after(1);
    CHECK(closes == 1);
}

static void silent_hosts(void)
{
    static const od_frame_outcome_t uses[] = {OD_FRAME_ACCEPTED, OD_FRAME_HANDLER_NACK};
    static const od_frame_outcome_t others[] = {
        OD_FRAME_DISCOVERY, OD_FRAME_UNKNOWN_OPCODE, OD_FRAME_REJECTED_FRAME, OD_FRAME_AUTH_CONTROL,
        OD_FRAME_AUTH_ESTABLISHED, OD_FRAME_AUTH_REQUIRED, OD_FRAME_DEFERRED,
    };
    static const uint8_t steps[][2] = {
        {0x84, OD_TLSR_OTA_OK}, {0x86, OD_TLSR_OTA_OK}, {0x81, OD_TLSR_OTA_E_SUPPLY},
        {0x83, OD_TLSR_OTA_E_OFFSET}, {0x84, OD_TLSR_OTA_E_STATE},
    };
    static const uint8_t no_steps[][2] = {
        {0x85, OD_TLSR_OTA_IDLE}, {0x85, OD_TLSR_OTA_VERIFIED}, {0x81, OD_TLSR_OTA_E_LOCKED},
        {0xFE, OD_TLSR_OTA_E_OPCODE},
    };
    static struct od_bc_controller claim;

    scripted = true;

    CASE("a host that sends nothing has two minutes from connecting, however long the tag is on");
    now = 86400000;
    next_host();
    check_closes_in(LIMIT_MS);
    next_host();
    check_closes_in(LIMIT_MS);

    CASE("nobody connected: nothing to close");
    host_leaves();
    closing = false;
    closes = 0;
    pass_after(LIMIT_MS);
    pass_after(LIMIT_MS);
    CHECK(!closes);

    CASE("a command starts the two minutes again, also one that is answered with an error");
    for (unsigned i = 0; i < sizeof uses / sizeof *uses; ++i) {
        next_host();
        for (unsigned n = 0; n < 5; ++n) command_after(LIMIT_MS - 1, uses[i]);
        CHECK(!closes);
        check_closes_in(LIMIT_MS);
    }

    CASE("a poll, a sign-in, and a command that is refused or has to wait do not");
    for (unsigned i = 0; i < sizeof others / sizeof *others; ++i) {
        next_host();
        command_after(LIMIT_MS / 2, others[i]);
        check_closes_in(LIMIT_MS / 2);
    }

    CASE("a command that arrives in the last moment is served first");
    next_host();
    command_after(LIMIT_MS, OD_FRAME_ACCEPTED);
    CHECK(!closes);
    check_closes_in(LIMIT_MS);
    next_host();
    command_after(LIMIT_MS, OD_FRAME_DISCOVERY);
    CHECK(closes == 1);

    CASE("the same when a reply has to go out before it");
    next_host();
    pass_after(LIMIT_MS - 1);
    reply_that_waits();
    command_after(1, OD_FRAME_ACCEPTED);
    CHECK(!closes);
    status = BLE_SUCCESS;
    pass_after(1000);
    check_closes_in(LIMIT_MS);

    CASE("a reply that never goes out keeps the link for two seconds, with or without a command");
    for (unsigned i = 0; i < 2; ++i) {
        next_host();
        pass_after(LIMIT_MS - 1);
        reply_that_waits();
        if (i) command_after(1, OD_FRAME_ACCEPTED);
        else pass_after(1);
        check_closes_in(2000);
        status = BLE_SUCCESS;
    }

    CASE("the time of a redraw does not count, however long it takes");
    next_host();
    redraw_ms = 2 * LIMIT_MS;
    command_after(LIMIT_MS - 1, OD_FRAME_ACCEPTED);
    redraw_ms = 0;
    CHECK(!closes);
    check_closes_in(LIMIT_MS);

    CASE("the same for a redraw that no command asked for");
    next_host();
    now += 2 * LIMIT_MS;
    od_tlsr_ble_stamp_activity(); /* tlsr_claim_panel_test.c: when the panel is off */
    pass_after(0);
    CHECK(!closes);
    check_closes_in(LIMIT_MS);

    CASE("an update keeps the link, one that stalls does not");
    next_host();
    update_write_after(1000, 5, 0x81, OD_TLSR_OTA_E_LOCKED); /* the blocks after it still count */
    for (unsigned n = 0; n < 600; ++n) update_write_after(1000, 244, 0, 0);
    CHECK(!closes);
    check_closes_in(LIMIT_MS);

    CASE("an install, an abort and a step that is refused with its reason count too");
    for (unsigned i = 0; i < sizeof steps / sizeof *steps; ++i) {
        next_host();
        update_write_after(LIMIT_MS - 1, 1, steps[i][0], steps[i][1]);
        check_closes_in(LIMIT_MS);
    }

    CASE("a status query, an unknown write, one that the lock refuses and an empty one do not");
    for (unsigned i = 0; i < sizeof no_steps / sizeof *no_steps; ++i) {
        next_host();
        update_write_after(LIMIT_MS / 2, 1, no_steps[i][0], no_steps[i][1]);
        check_closes_in(LIMIT_MS / 2);
    }
    next_host();
    update_write_after(LIMIT_MS / 2, 0, 0, 0);
    check_closes_in(LIMIT_MS / 2);

    CASE("a claim keeps the link while it waits for its code, and two minutes after it");
    next_host();
    od_claim_app_reserve(&claim);
    pass_after(LIMIT_MS);
    pass_after(LIMIT_MS);
    od_claim_app_reserve(NULL);
    CHECK(!closes);
    check_closes_in(LIMIT_MS);

    CASE("the millisecond clock starts again at 0 after 49.7 days");
    now = UINT32_MAX - LIMIT_MS / 2;
    next_host();
    check_closes_in(LIMIT_MS);
    now = UINT32_MAX - LIMIT_MS / 2;
    next_host();
    command_after(LIMIT_MS - 1, OD_FRAME_ACCEPTED);
    check_closes_in(LIMIT_MS);

    CASE("the SDK refuses to end the link while its queue is full: the loop asks again");
    next_host();
    close_refused = true;
    pass_after(LIMIT_MS);
    close_refused = false;
    pass_after(1);
    CHECK(closes == 1);
}

int main(void)
{
    fake_reset();
    sec_init(0);
    CHECK(od_sec2_boot(&g_sec) == OD_SEC2_CLAIMED);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    od_tlsr_ble_init(UID);
    hold();
    od_reply_t rp = connect_peer();
    const u16 sizes[] = {88, 89, 103, 104, 247};
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; ++i) {
        exchange(sizes[i]);
        struct od_sec2_link link = od_sec2_app_link(rp.tag);
        CHECK(link.mtu == sizes[i]);
        CHECK(link.write == sizes[i] - 3 && link.notify == sizes[i] - 3);
    }
    /* A claim waits for a running update, and drops an image that is staged only. */
    for (ota = OD_TLSR_OTA_IDLE; ota <= OD_TLSR_OTA_FAILED; ++ota) {
        const enum od_tlsr_ota_state was = ota;
        const bool runs = was != OD_TLSR_OTA_IDLE && was != OD_TLSR_OTA_VERIFIED && was != OD_TLSR_OTA_FAILED;

        CHECK(od_claim_app_teardown_pending() == runs && ota == was);
        CHECK(od_claim_app_update_hold(true) == !runs && ota == (runs ? was : OD_TLSR_OTA_IDLE));
        ota = was;
        CHECK(od_claim_app_update_hold(false) && ota == was);
    }
    ota = OD_TLSR_OTA_IDLE;
    gap_gatt_mtuSizeExchangeEvt_t other = {1, 89, 89};
    host(GAP_EVT_ATT_EXCHANGE_MTU, (u8 *)&other, sizeof other);
    CHECK(od_sec2_app_link(rp.tag).mtu == 247);
    exchange(89);
    opcode = 0x52;
    struct sec2c client;
    sec2c_init(&client, MASTER, UID);
    CHECK(sec2c_auth(&client, &rp) == 0);
    CHECK(od_sec2_session_live(&rp) && notifications == 2);
    u8 frame[101] = {0, CMD_BLE_CLAIM_V2, OD_BLE_CLAIM_KIND_SUBMIT_1, 0x80};
    frame[100] = 42;
    write_value(frame, sizeof frame);
    events[BLT_EV_FLAG_TERMINATE](0, NULL, 0);
    od_reply_t next = connect_peer();
    CHECK(next.tag != rp.tag && !od_sec2_app_link(rp.tag).write);
    CHECK(!od_sec2_session_live(&rp) && od_tlsr_ble_idle());
    exchange(104);
    od_tx_reservation_t pending;
    CHECK(od_txq_reserve(2, &pending) == OD_TXQ_OK);
    CHECK(od_txq_commit(&pending, &next, frame, 97) == OD_TXQ_OK);
    CHECK(od_txq_commit(&pending, &next, frame, 97) == OD_TXQ_OK);
    od_txq_release(&pending);

    /* The controller can drop the link before the terminate callback runs. */
    state = 0;
    CHECK(!od_claim_app_link_id(true) && !od_sec2_app_link(next.tag).notify);
    CHECK(!od_hal_radio_tag_is_live(OD_ORIGIN_BLE, next.tag));
    CHECK(!od_hal_radio_tag_is_live(OD_ORIGIN_BLE, 0));
    CHECK(od_hal_radio_send(OD_ORIGIN_BLE, next.tag, frame, 97) == OD_RADIO_GONE);
    CHECK(od_txq_process() == 0 && od_txq_depth() == 0);
    od_tlsr_ble_close(next.tag);
    for (unsigned i = 0; i < 3; ++i) od_core_frame_done(&next, OD_FRAME_AUTH_REQUIRED);
    CHECK(!closes);
    state = BLS_LINK_STATE_CONN;
    att[CCC].value[0] = 0;
    CHECK(od_hal_radio_tag_is_live(OD_ORIGIN_BLE, next.tag));
    CHECK(od_hal_radio_send(OD_ORIGIN_BLE, next.tag, frame, 97) == OD_RADIO_ERROR);
    att[CCC].value[0] = 1;
    CHECK(od_hal_radio_send(OD_ORIGIN_BLE, rp.tag, frame, 97) == OD_RADIO_GONE);
    const u8 oversized[102] = {0};
    CHECK(od_hal_radio_send(OD_ORIGIN_BLE, next.tag, oversized, 102) == OD_RADIO_ERROR);
    status = GATT_ERR_DATA_PENDING_DUE_TO_SERVICE_DISCOVERY_BUSY;
    CHECK(od_hal_radio_send(OD_ORIGIN_BLE, next.tag, frame, 97) == OD_RADIO_RETRY);
    status = BLE_SUCCESS;
    CHECK(od_hal_radio_send(OD_ORIGIN_BLE, next.tag, frame, 97) == OD_RADIO_SENT);
    CHECK(od_claim_app_released(next.tag) && reply_len == 97 && notifications == 3);

    opcode = 0x12;
    const u8 query[] = {0, CMD_SEC_STATUS};
    status = LL_ERR_TX_FIFO_NOT_ENOUGH;
    write_value(query, sizeof query);
    write_value(frame, sizeof frame);
    write_value(query, sizeof query);
    od_tlsr_ble_loop(now);
    CHECK(dispatched == 3 && od_txq_depth() == 1 && !od_tlsr_ble_idle());
    CHECK(power == SUSPEND_DISABLE);
    status = BLE_SUCCESS;
    revoke = true;
    od_tlsr_ble_loop(now);
    CHECK(dispatched == 4 && notifications == 4 && od_tlsr_ble_idle());
    CHECK(resets == 2 && cancels == 2 && ota_resets == 2 && !closes);
    revoke = false;
    keep_pumping = true;
    CHECK(sec2c_auth(&client, &next) == OD_SEC_ERR_EXPIRED);
    const u8 start[16] = {0, CMD_BLE_CLAIM_V2, OD_BLE_CLAIM_KIND_START, 0x80, 1};
    write_value(start, sizeof start);
    od_tlsr_ble_loop(now);
    CHECK(reply_len == 7 && reply[4] == OD_BLE_CLAIM_REASON_UNSUPPORTED);
    const u8 hello[86] = {0, CMD_SEC_AUTH, OD_SEC2_AUTH_HELLO, 0x80};
    exchange(88);
    write_value(hello, sizeof hello);
    od_tlsr_ble_loop(now);
    CHECK(reply_len == 4 && reply[3] == OD_SEC_ERR_UNSUPPORTED);
    exchange(89);
    write_value(hello, sizeof hello - 1);
    od_tlsr_ble_loop(now);
    CHECK(reply_len == 4 && reply[3] == OD_SEC_ERR_MALFORMED);
    /* A stalled reply under a claim reservation clears the producers and keeps the session the
     * claim installs, and the frame that waits behind the reply. Without a reservation the hold
     * watchdog tears the session down. */
    keep_pumping = false;
    reply_len = 0;
    sec2c_init(&client, MASTER, UID);
    CHECK(sec2c_auth(&client, &next) == 0 && od_sec2_session_live(&next));
    static struct od_bc_controller claim;
    const unsigned before = resets;
    rf_packet_att_write_t begin = {.l2capLen = 3 + 5, .opcode = 0x12};
    att[18].write(&begin);
    od_claim_app_reserve(&claim);
    att[18].write(&begin);
    CHECK(updater_writes == 1); /* the updater takes nothing during a claim */
    status = LL_ERR_TX_FIFO_NOT_ENOUGH;
    write_value(query, sizeof query);
    write_value(query, sizeof query);
    od_tlsr_ble_loop(now);
    CHECK(od_txq_depth() == 1);
    now += 2000;
    od_tlsr_ble_loop(now);
    CHECK(od_txq_depth() == 0 && resets == before + 1 && od_sec2_session_live(&next));
    status = BLE_SUCCESS;
    const unsigned sent = notifications;
    od_tlsr_ble_loop(now);
    CHECK(notifications == sent + 1 && od_tlsr_ble_idle());
    od_claim_app_reserve(NULL);
    status = LL_ERR_TX_FIFO_NOT_ENOUGH;
    write_value(query, sizeof query);
    od_tlsr_ble_loop(now);
    CHECK(od_txq_depth() == 1);
    now += 2000;
    od_tlsr_ble_loop(now);
    CHECK(od_txq_depth() == 0 && resets == before + 2 && !od_sec2_session_live(&next));
    status = BLE_SUCCESS;
    CHECK(!closes);
    const unsigned cancelled = cancels;
    stalled = true;
    od_tlsr_ble_loop(now);
    CHECK(cancels == cancelled + 1 && resets == before + 3 && !closes);
    att[CCC].value[0] = 0;
    write_value(hello, sizeof hello);
    od_tlsr_ble_loop(now);
    CHECK(closes == 1);
    silent_hosts();
    return OD_CHECK_REPORT("tlsr_ble");
}

uint32_t od_hal_uptime_ms(void) { return now; }
uint32_t od_sec2_app_now_ms(void) { return now; }
void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, UID, 8); }
uint8_t od_sec2_app_dflags(void) { return 0; }
const struct SecurityConfig *od_sec2_app_security(void) { return &g_sec; }
void od_sec2_app_claim_mode(struct od_sec2_claim_mode *out) { memset(out, 0, sizeof *out); }
void od_sec2_app_claim_event(enum od_sec2_claim_event ev, uint32_t arg) { (void)ev; (void)arg; }
bool od_sec2_app_scrub(void) { return true; }
void od_sec2_app_rest_sync(void) {}
void od_advert_device_state_now(struct od_advert_device_state *out) { memset(out, 0, sizeof *out); }
uint8_t od_tlsr_hal_unplanned(void) { return 0; }
float od_tlsr_chip_temperature_c(void) { return 20; }
uint16_t od_tlsr_battery_mv(void) { return 3000; }
bool od_tlsr_reboot_flag(void) { return false; }
void od_tlsr_cmd_reset(void) { ++resets; }
void od_tlsr_ota_service(uint32_t ms) { (void)ms; }
void od_tlsr_ota_link_closed(void) { ++ota_resets; }
enum od_tlsr_ota_state od_tlsr_ota_state(void) { return ota; }
void od_tlsr_ota_reset(void) { ota = OD_TLSR_OTA_IDLE; }
uint8_t od_tlsr_ota_write(const uint8_t *p, uint16_t n, uint8_t out[OD_TLSR_OTA_REPLY_MAX])
{
    (void)p; (void)n;
    ++updater_writes;
    if (!update_answer[0]) return 0;
    memcpy(out, update_answer, sizeof update_answer);
    return out[0] == 0x85 ? OD_TLSR_OTA_REPLY_MAX : 6;
}
void od_nfc_reset(void) {}
bool od_tlsr_upload_stalled(void) { return stalled; }
void od_xfer_reset(void) { ++cancels; stalled = false; }
bool od_cmd_mutates_config(uint16_t cmd) { (void)cmd; return false; }
#define UNUSED_HOOK(fn) od_cmd_result_t fn(const od_cmd_ctx_t *ctx, od_span_t body) \
    { (void)ctx; (void)body; abort(); }
UNUSED_HOOK(od_cmd_app_reboot)
UNUSED_HOOK(od_cmd_app_firmware_version)
UNUSED_HOOK(od_cmd_app_read_msd)
UNUSED_HOOK(od_cmd_app_enter_dfu)
UNUSED_HOOK(od_cmd_app_power_off)
UNUSED_HOOK(od_cmd_app_deep_sleep)
UNUSED_HOOK(od_cmd_app_config_read)
UNUSED_HOOK(od_cmd_app_config_write)
UNUSED_HOOK(od_cmd_app_config_chunk)
UNUSED_HOOK(od_cmd_app_config_clear)
UNUSED_HOOK(od_xfer_direct_start)
UNUSED_HOOK(od_xfer_data)
UNUSED_HOOK(od_xfer_end)
UNUSED_HOOK(od_xfer_partial_start)
UNUSED_HOOK(od_pipe_start)
UNUSED_HOOK(od_pipe_data)
UNUSED_HOOK(od_pipe_end)
UNUSED_HOOK(od_cmd_app_led_activate)
UNUSED_HOOK(od_cmd_app_led_stop)
UNUSED_HOOK(od_cmd_app_buzzer)
UNUSED_HOOK(od_nfc_frame)
