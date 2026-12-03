/* Fault injection around the production BG22 command and transport sources. */

#include "fake_silabs.h"
#include "od_ble_claim.h"
#include "od_claim_app.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_config.h"
#include "od_config_read.h"
#include "od_diag.h"
#include "od_drive_rect.h"
#include "od_hal_time.h"
#include "od_nfc.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_sec2_wire.h"
#include "od_txq.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "od_link_policy.h"
#include "opendisplay_ble.h"
#include "opendisplay_display.h"
#include "opendisplay_pipe.h"
#include "sec2_client.h"
#include "session_fake.h"
#include "sl_bt_api.h"

#include <stdio.h>
#include <string.h>

bool sl_bt_can_process_event(uint32_t len);

static unsigned g_checks;
static unsigned g_failures;
static const char *g_case = "(none)";

static void exchange_mtu(uint8_t connection, uint16_t mtu);

#define CHECK(cond)                                                            \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            ++g_failures;                                                      \
            printf("FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, g_case, #cond); \
        }                                                                      \
    } while (0)
#define CASE(name) (g_case = (name))

uint32_t od_sec2_app_now_ms(void) { return fake_silabs_now_ms; }
void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, UID, 8u); }
uint8_t od_sec2_app_dflags(void) { return OD_SEC2_DFLAG_HAS_PANEL; }
const struct SecurityConfig *od_sec2_app_security(void) { return &g_sec; }

/* The SEC2 client reads its handshake replies from the vendor-notify capture. */
static unsigned g_pop;
bool sec2c_radio_pop(uint8_t *buf, uint16_t *len)
{
    if (g_pop >= fake_silabs_sent_n || g_pop >= FAKE_SILABS_SENT_MAX) {
        return false;
    }
    memcpy(buf, fake_silabs_sent[g_pop].data, fake_silabs_sent[g_pop].len);
    *len = fake_silabs_sent[g_pop].len;
    ++g_pop;
    return true;
}

static struct sec2c C;

static void open_connection(uint8_t connection)
{
    sl_bt_msg_t evt;
    memset(&evt, 0, sizeof evt);
    evt.header = sl_bt_evt_connection_opened_id;
    evt.data.evt_connection_opened.connection = connection;
    opendisplay_pipe_handle_gatt_event(&evt);
}

static void set_notifications(bool enabled)
{
    sl_bt_msg_t evt;
    memset(&evt, 0, sizeof evt);
    evt.header = sl_bt_evt_gatt_server_characteristic_status_id;
    evt.data.evt_gatt_server_characteristic_status.characteristic =
        opendisplay_pipe_characteristic();
    evt.data.evt_gatt_server_characteristic_status.status_flags =
        sl_bt_gatt_server_client_config;
    evt.data.evt_gatt_server_characteristic_status.client_config_flags =
        enabled ? sl_bt_gatt_server_notification : 0u;
    opendisplay_pipe_handle_gatt_event(&evt);
}

static void setup(void)
{
    fake_reset();
    fake_silabs_reset();
    fake_silabs_bgapi_reset();
    sec_init(0u);
    (void)od_sec2_boot(NULL);
    /* Boot-contract results are static and survive a characteristic reset, so restate them here
     * rather than leaving cases to undo each other's degradation. Deliberately NO MTU exchange:
     * every large-frame case below therefore runs on a connection that never negotiated, which is
     * the state an application-side MTU mirror would get wrong. */
    opendisplay_pipe_set_tx_report_available(true);
    opendisplay_pipe_set_characteristic(0x1234u);
    open_connection(7u);
    set_notifications(true);
    /* Initialisation deliberately resets/aborts once; cases count only subsequent actions. */
    fake_silabs_aborts = 0u;
    fake_silabs_resets = 0u;
}

/* Claim the device (a 2.x key migrated at boot) and run SEC_AUTH on the pipe's connection, so
 * every later reply on that tag is sealed. */
static void authenticate(void)
{
    const od_reply_t rp = { OD_ORIGIN_BLE, opendisplay_pipe_connection_tag() };

    exchange_mtu(7u, 89u);
    (void)od_sec2_boot(&g_sec);
    sec2c_init(&C, MASTER, UID);
    fake_silabs_sent_n = 0u;
    g_pop = 0u;
    CHECK(sec2c_auth(&C, &rp) == 0);
    CHECK(od_sec2_session_live(&rp));
    fake_silabs_sent_n = 0u;
    g_pop = 0u;
}

static void change_key(void) { g_sec.encryption_key[0] ^= 0x01u; }

/* The one reply queued is a sealed 4-byte refusal [FF][cmd][err][00] (SECURITY_V2 9.5). */
static void check_sealed_refusal(uint8_t cmd)
{
    uint8_t plain[OD_TX_FRAME_MAX];
    uint16_t plain_n = 0u;

    CHECK(fake_silabs_sent_n == 1u);
    CHECK(fake_silabs_sent[0].data[0] == OD_SEC2_SEALED_STATUS);
    CHECK(sec2c_open(&C, fake_silabs_sent[0].data, fake_silabs_sent[0].len, plain, &plain_n));
    CHECK(plain_n == 4u);
    CHECK(plain[0] == RESP_NACK);
    CHECK(plain[1] == cmd);
}

static void test_config_persist_before_queue(void)
{
    const uint8_t config[] = { 0x55u };
    od_tx_reservation_t r;
    od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 0u },
                                        &r, 0u, false);

    CASE("config success persists before queue, then reloads with the session kept");
    setup();
    authenticate();
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    CHECK(od_cmd_app_config_write(&ctx, od_span_make(config, sizeof config)) == OD_CMD_OK);
    od_txq_release(&r);
    CHECK(fake_silabs_store_attempts == 1u);
    CHECK(fake_silabs_store_saves == 1u);
    CHECK(fake_silabs_save_saw_queue_empty);
    CHECK(fake_silabs_store_len == sizeof config);
    CHECK(memcmp(fake_silabs_store_blob, config, sizeof config) == 0);
    CHECK(fake_silabs_store_reloads == 1u);
    CHECK(fake_silabs_reload_saw_queued);
    CHECK(fake_silabs_reload_saw_authenticated);
    /* The key is not in the config record (SECURITY_V2 9.6), so a config write ends no session. */
    CHECK(od_sec2_session_live(NULL));
    CHECK(od_txq_depth() == 1u);
    CHECK(od_txq_process() == 1u);
    CHECK(fake_silabs_sent_n == 1u);
    {
        /* The success ACK left sealed, and carries the 4-byte ACK. */
        uint8_t plain[256];
        uint16_t plain_n = 0u;

        CHECK(fake_silabs_sent[0].data[0] == OD_SEC2_SEALED_STATUS);
        CHECK(sec2c_open(&C, fake_silabs_sent[0].data, fake_silabs_sent[0].len, plain, &plain_n));
        CHECK(plain_n == 4u);
        CHECK(plain[0] == RESP_ACK && plain[1] == RESP_CONFIG_WRITE);
    }

    CASE("config success that changes the 0x27 key bytes keeps the SEC2 session (9.6)");
    /* The v1 image retires its session when 0x27 changes (v3/reconnect-fix). SEC2 keys live in
     * the secret store, not in the config record, so the same write leaves the session live and
     * the ACK still leaves sealed. */
    setup();
    authenticate();
    fake_silabs_reload_hook = change_key;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    CHECK(od_cmd_app_config_write(&ctx, od_span_make(config, sizeof config)) == OD_CMD_OK);
    od_txq_release(&r);
    fake_silabs_reload_hook = NULL;
    CHECK(fake_silabs_reload_saw_authenticated);
    CHECK(od_sec2_session_live(NULL));
    CHECK(od_txq_process() == 1u);
    CHECK(fake_silabs_sent_n == 1u);
    CHECK(fake_silabs_sent[0].data[0] == OD_SEC2_SEALED_STATUS);

    CASE("config persistence failure cannot emit success, reload, or alter old storage");
    setup();
    authenticate();
    fake_silabs_store_blob[0] = 0xa5u;
    fake_silabs_store_len = 1u;
    fake_silabs_store_ok = false;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    CHECK(od_cmd_app_config_write(&ctx, od_span_make(config, sizeof config)) == OD_CMD_NACK);
    od_txq_release(&r);
    CHECK(fake_silabs_store_attempts == 1u);
    CHECK(fake_silabs_store_saves == 0u);
    CHECK(fake_silabs_store_len == 1u);
    CHECK(fake_silabs_store_blob[0] == 0xa5u);
    CHECK(fake_silabs_store_reloads == 0u);
    CHECK(od_sec2_session_live(NULL));
    CHECK(od_txq_process() == 1u);
    check_sealed_refusal(RESP_CONFIG_WRITE);

    CASE("the same refusal on an unclaimed device is plaintext");
    setup();
    fake_silabs_store_ok = false;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    CHECK(od_cmd_app_config_write(&ctx, od_span_make(config, sizeof config)) == OD_CMD_NACK);
    od_txq_release(&r);
    CHECK(od_txq_process() == 1u);
    CHECK(fake_silabs_sent_n == 1u);
    CHECK(fake_silabs_sent[0].len == 4u);
    CHECK(fake_silabs_sent[0].data[0] == RESP_NACK);
    CHECK(fake_silabs_sent[0].data[1] == RESP_CONFIG_WRITE);

    CASE("CONFIG_CLEAR uses the same persist/queue/reload ordering and keeps the session");
    setup();
    authenticate();
    fake_silabs_store_blob[0] = 0x5au;
    fake_silabs_store_len = 1u;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    CHECK(od_cmd_app_config_clear(&ctx, od_span_make(NULL, 0u)) == OD_CMD_OK);
    od_txq_release(&r);
    CHECK(fake_silabs_store_clears == 1u);
    CHECK(fake_silabs_store_len == 0u);
    CHECK(fake_silabs_reload_saw_queued);
    CHECK(fake_silabs_reload_saw_authenticated);
    CHECK(od_sec2_session_live(NULL));

    CASE("CONFIG_CLEAR persistence failure preserves both stored config and the live session");
    setup();
    authenticate();
    fake_silabs_store_blob[0] = 0x5au;
    fake_silabs_store_len = 1u;
    fake_silabs_store_ok = false;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    CHECK(od_cmd_app_config_clear(&ctx, od_span_make(NULL, 0u)) == OD_CMD_NACK);
    od_txq_release(&r);
    CHECK(fake_silabs_store_clears == 0u);
    CHECK(fake_silabs_store_len == 1u);
    CHECK(fake_silabs_store_blob[0] == 0x5au);
    CHECK(fake_silabs_store_reloads == 0u);
    CHECK(od_sec2_session_live(NULL));
    CHECK(od_txq_process() == 1u);
    check_sealed_refusal(RESP_CONFIG_CLEAR);
}

static void test_nfc_exact_limit(void)
{
    const uint8_t read[] = { NFC_SUB_READ };
    od_tx_reservation_t r;
    od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 0u },
                                        &r, 0u, false);

    CASE("an NFC record of exactly 218 bytes produces the 224-byte plaintext frame");
    setup();
    fake_silabs_nfc_read_len = 218u;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    CHECK(od_nfc_frame(&ctx, od_span_make(read, sizeof read)) == OD_CMD_OK);
    od_txq_release(&r);
    CHECK(od_txq_process() == 1u);
    CHECK(fake_silabs_sent_n == 1u);
    CHECK(fake_silabs_sent[0].len == (OD_NFC_READ_MAX + 6u));
    CHECK(fake_silabs_sent[0].data[0] == RESP_ACK);
    CHECK(fake_silabs_sent[0].data[1] == RESP_NFC_ENDPOINT);

    CASE("219-byte NFC data is refused instead of truncated to a successful reply");
    setup();
    fake_silabs_nfc_read_len = 219u;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    CHECK(od_nfc_frame(&ctx, od_span_make(read, sizeof read)) == OD_CMD_NACK);
    od_txq_release(&r);
    CHECK(od_txq_process() == 1u);
    CHECK(fake_silabs_sent_n == 1u);
    CHECK(fake_silabs_sent[0].len == 4u);
    CHECK(fake_silabs_sent[0].data[0] == RESP_NACK);
    CHECK(fake_silabs_sent[0].data[3] == NFC_ERR_READ_FAILED);
}

/* ------------------------------------------------------- frozen 0x0083 reference behaviour --- */

#define REF_TARGET_MASK REF_BG22

/* Declared where its only production caller declares it (opendisplay_pipe.c:45); BG22 exports no
 * header for it. */
void od_cmd_silabs_reset(void);

static od_cmd_result_t ref_submit_as(const uint8_t *body, uint16_t n, od_origin_t origin,
                                      uint32_t tag)
{
    od_tx_reservation_t r;

    fake_silabs_sent_n = 0u;
    if (od_txq_reserve(1u, &r) != OD_TXQ_OK) {
        return OD_CMD_UNKNOWN;
    }
    {
        od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ origin, tag }, &r,
                                            (uint16_t)(2u + n), false);
        const od_cmd_result_t rc = od_nfc_frame(&ctx, od_span_make(body, n));

        od_txq_release(&r);
        (void)od_txq_process();
        return rc;
    }
}

static void ref_setup(void) { setup(); }
static void ref_knob_read_ok(bool ok)      { fake_silabs_nfc_read_ok = ok; }
static void ref_knob_read_len(uint16_t n)  { fake_silabs_nfc_read_len = n; }
static void ref_knob_write_ok(bool ok)     { fake_silabs_nfc_write_ok = ok; }
/* The assembler is the shared machine's now, so the teardown that clears it is od_nfc_reset() --
 * which od_core_reset() calls. od_cmd_silabs_reset() is down to the config assembler. */
static void ref_reset_transport(void)      { od_cmd_silabs_reset(); od_nfc_reset(); }
static unsigned ref_reply_count(void)      { return fake_silabs_sent_n; }
static uint16_t ref_reply_len(unsigned i)  { return fake_silabs_sent[i].len; }
static const uint8_t *ref_reply_data(unsigned i) { return fake_silabs_sent[i].data; }
static unsigned ref_sink_calls(void)       { return fake_silabs_nfc_write_calls; }
static uint16_t ref_sink_len(void)         { return fake_silabs_nfc_write_len; }
static uint8_t  ref_sink_rec_type(void)    { return fake_silabs_nfc_write_rec_type; }
static const uint8_t *ref_sink_data(void)  { return fake_silabs_nfc_write_data; }

/* See the Nordic driver: a spent reservation is the reachable reply failure. */
static od_cmd_result_t ref_submit_unqueueable(const uint8_t *body, uint16_t n,
                                               od_origin_t origin, uint32_t tag)
{
    od_tx_reservation_t spent = { 0u, 0u };
    od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ origin, tag }, &spent,
                                        (uint16_t)(2u + n), false);
    const od_cmd_result_t rc = od_nfc_frame(&ctx, od_span_make(body, n));

    (void)od_txq_process();
    return rc;
}

/* A foreign owner is a different connection tag on the same link; a foreign origin is a different
 * link. The production tag comes from the pipe, so neither foreign value is it. */
static od_cmd_result_t ref_submit(const uint8_t *body, uint16_t n, bool foreign_tag,
                                  bool foreign_origin, bool reply_fails)
{
    const uint32_t tag = opendisplay_pipe_connection_tag();
    const od_origin_t origin = foreign_origin ? OD_ORIGIN_LAN_PLAIN : OD_ORIGIN_BLE;
    const uint32_t use_tag = foreign_tag ? tag + 1u : tag;

    fake_silabs_sent_n = 0u;
    if (reply_fails) {
        return ref_submit_unqueueable(body, n, origin, use_tag);
    }
    return ref_submit_as(body, n, origin, use_tag);
}

static void ref_authenticate(void) { authenticate(); fake_silabs_sent_n = 0u; }
static bool ref_open_reply(const uint8_t *f, uint16_t n, uint8_t *out, uint16_t *out_n)
{
    return sec2c_open(&C, f, n, out, out_n);
}

#include "nfc_reference_cases.inc"
#include "nfc_reference_runner.inc"

static void arm_direct_end(od_cmd_ctx_t *ctx, od_tx_reservation_t *r)
{
    static const uint8_t image[4096];
    od_tx_reservation_t setup_reservation;

    CHECK(od_txq_reserve(1u, &setup_reservation) == OD_TXQ_OK);
    *ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                          opendisplay_pipe_connection_tag() },
                           &setup_reservation, 2u, false);
    CHECK(od_xfer_direct_start(ctx, od_span_none()) == OD_CMD_OK);
    od_txq_release(&setup_reservation);
    od_txq_reset();
    CHECK(od_txq_reserve(2u, &setup_reservation) == OD_TXQ_OK);
    *ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                          opendisplay_pipe_connection_tag() },
                           &setup_reservation, 2u, false);
    CHECK(od_xfer_data(ctx, od_span_make(image, sizeof image)) == OD_CMD_OK);
    od_txq_release(&setup_reservation);
    od_txq_reset();
    CHECK(od_txq_reserve(2u, r) == OD_TXQ_OK);
    *ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                          opendisplay_pipe_connection_tag() },
                           r, 2u, false);
}

static void run_direct_end(od_cmd_ctx_t *ctx, od_tx_reservation_t *r,
                           od_cmd_result_t expected)
{
    const uint8_t full[] = { 0u };
    CHECK(od_xfer_end(ctx, od_span_make(full, sizeof full)) == expected);
    od_txq_release(r);
    (void)od_txq_process();
}

static void replace_connection_on_run(void)
{
    fake_silabs_run_hook = NULL;
    open_connection(8u);
}

static void test_direct_end_barrier(void)
{
    od_tx_reservation_t r;
    od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 0u },
                                        &r, 0u, false);

    CASE("stack acceptance alone is insufficient; refresh waits for zero pending packets");
    setup();
    arm_direct_end(&ctx, &r);
    fake_silabs_resource_script[0] =
        (struct fake_silabs_resource_result){ SL_STATUS_OK, 0u, 1u, 3u };
    fake_silabs_resource_script[1] =
        (struct fake_silabs_resource_result){ SL_STATUS_OK, 0u, 0u, 0u };
    fake_silabs_resource_script_n = 2u;
    run_direct_end(&ctx, &r, OD_CMD_OK);
    CHECK(fake_silabs_resource_calls == 2u);
    CHECK(fake_silabs_run_calls == 1u);
    CHECK(fake_silabs_refreshes == 1u);
    CHECK(fake_silabs_aborts == 0u);
    CHECK(fake_silabs_sent_n == 2u);
    CHECK(fake_silabs_sent[0].data[1] == RESP_DIRECT_WRITE_END_ACK);
    CHECK(fake_silabs_sent[1].data[1] == RESP_DIRECT_WRITE_REFRESH_SUCCESS);

    CASE("resource-report API failure prevents refresh and closes the issuing connection");
    setup();
    arm_direct_end(&ctx, &r);
    fake_silabs_resource_script[0] =
        (struct fake_silabs_resource_result){ SL_STATUS_FAIL, 0u, 1u, 3u };
    fake_silabs_resource_script_n = 1u;
    run_direct_end(&ctx, &r, OD_CMD_NACK);
    CHECK(fake_silabs_refreshes == 0u);
    CHECK(fake_silabs_aborts == 1u);
    CHECK(fake_silabs_close_calls == 1u);
    CHECK(fake_silabs_closed_connection == 7u);
    CHECK(fake_silabs_sent_n == 1u);
    CHECK(fake_silabs_sent[0].data[0] == RESP_ACK);
    CHECK(fake_silabs_sent[0].data[1] == RESP_DIRECT_WRITE_END_ACK);
    CHECK(!od_xfer_active());
    CHECK(od_txq_depth() == 0u);

    CASE("resource-report overflow/corruption flags fail closed before refresh");
    setup();
    arm_direct_end(&ctx, &r);
    fake_silabs_resource_script[0] = (struct fake_silabs_resource_result){
        SL_STATUS_OK, SL_BT_RESOURCE_CONNECTION_TX_FLAGS_ERROR_PACKET_OVERFLOW |
                      SL_BT_RESOURCE_CONNECTION_TX_FLAGS_ERROR_CORRUPT,
        1u, 3u };
    fake_silabs_resource_script_n = 1u;
    run_direct_end(&ctx, &r, OD_CMD_NACK);
    CHECK(fake_silabs_refreshes == 0u);
    CHECK(fake_silabs_aborts == 1u);
    CHECK(fake_silabs_close_calls == 1u);

    CASE("a permanently pending packet reaches the shared two-second deadline and fails closed");
    setup();
    arm_direct_end(&ctx, &r);
    fake_silabs_run_advance_ms = 1000u;
    fake_silabs_resource_script[0] =
        (struct fake_silabs_resource_result){ SL_STATUS_OK, 0u, 1u, 3u };
    fake_silabs_resource_script_n = 1u;
    run_direct_end(&ctx, &r, OD_CMD_NACK);
    CHECK(fake_silabs_run_calls == 2u);
    CHECK(fake_silabs_refreshes == 0u);
    CHECK(fake_silabs_aborts == 1u);
    CHECK(fake_silabs_close_calls == 1u);

    CASE("connection-instance replacement prevents refresh and never closes the replacement");
    setup();
    arm_direct_end(&ctx, &r);
    fake_silabs_resource_script[0] =
        (struct fake_silabs_resource_result){ SL_STATUS_OK, 0u, 1u, 3u };
    fake_silabs_resource_script_n = 1u;
    fake_silabs_run_hook = replace_connection_on_run;
    run_direct_end(&ctx, &r, OD_CMD_NACK);
    CHECK(fake_silabs_refreshes == 0u);
    CHECK(fake_silabs_aborts == 1u);
    CHECK(opendisplay_pipe_connection() == 8u);
    CHECK(fake_silabs_close_calls == 0u);
}

static void queue_marker(void)
{
    const uint8_t marker[] = { RESP_ACK, 0x42u };
    od_tx_reservation_t r;
    od_reply_t rp = { OD_ORIGIN_BLE, opendisplay_pipe_connection_tag() };
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_reply(&r, &rp, marker, sizeof marker) == OD_TXQ_OK);
    od_txq_release(&r);
}

static void test_transport_deadlines(void)
{
    static uint8_t blob[1000];
    od_tx_reservation_t r;
    od_reply_t rp;

    CASE("a RETRY head is retained byte-identically, then the two-second outer hold resets it");
    setup();
    authenticate();
    queue_marker();
    fake_silabs_notify_status = SL_STATUS_NO_MORE_RESOURCE;
    opendisplay_pipe_process();
    CHECK(od_txq_depth() == 1u);
    CHECK(!sl_bt_can_process_event(8u));
    fake_silabs_now_ms += 1999u;
    opendisplay_pipe_process();
    CHECK(od_txq_depth() == 1u);
    fake_silabs_now_ms += 1u;
    opendisplay_pipe_process();
    CHECK(fake_silabs_sent_n >= 2u);
    for (unsigned i = 1u; i < fake_silabs_sent_n; ++i) {
        CHECK(fake_silabs_sent[i].len == fake_silabs_sent[0].len);
        CHECK(memcmp(fake_silabs_sent[i].data, fake_silabs_sent[0].data,
                     fake_silabs_sent[0].len) == 0);
    }
    CHECK(od_txq_depth() == 0u);
    CHECK(!od_sec2_session_live(NULL));
    CHECK(fake_silabs_aborts == 1u);
    CHECK(sl_bt_can_process_event(8u));

    CASE("CONFIG_READ's 1500 ms producer deadline fires before the 2000 ms outer hold");
    setup();
    authenticate();
    memset(blob, 0x3cu, sizeof blob);
    rp.origin = OD_ORIGIN_BLE;
    rp.tag = opendisplay_pipe_connection_tag();
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&rp, &r, blob, sizeof blob) == OD_TXQ_OK);
    fake_silabs_notify_status = SL_STATUS_NO_MORE_RESOURCE;
    opendisplay_pipe_process();
    CHECK(od_config_read_active());
    fake_silabs_now_ms += 1499u;
    opendisplay_pipe_process();
    CHECK(od_config_read_active());
    fake_silabs_now_ms += 1u;
    opendisplay_pipe_process();
    CHECK(!od_config_read_active());
    CHECK(od_txq_depth() == 0u);
    CHECK(!od_sec2_session_live(NULL));
    CHECK(fake_silabs_aborts == 1u);
}

static void test_transport_pressure_policy(void)
{
    static uint8_t blob[2048];
    od_tx_reservation_t r;
    od_reply_t rp;
    unsigned passes = 0u;

    CASE("a 2048-byte read emits exactly 22 ordered chunks through the two-slot arena");
    setup();
    exchange_mtu(7u, 247u);
    memset(blob, 0x6du, sizeof blob);
    rp.origin = OD_ORIGIN_BLE;
    rp.tag = opendisplay_pipe_connection_tag();
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&rp, &r, blob, sizeof blob) == OD_TXQ_OK);
    CHECK(!sl_bt_can_process_event(8u));
    while ((od_config_read_active() || od_txq_depth() != 0u) && passes < 100u) {
        opendisplay_pipe_process();
        if (od_config_read_active()) CHECK(!sl_bt_can_process_event(8u));
        ++passes;
    }
    CHECK(!od_config_read_active());
    CHECK(od_txq_depth() == 0u);
    CHECK(fake_silabs_sent_n == 22u);
    for (unsigned i = 0u; i < fake_silabs_sent_n; ++i) {
        CHECK(fake_silabs_sent[i].data[0] == RESP_ACK);
        CHECK(fake_silabs_sent[i].data[1] == RESP_CONFIG_READ);
        CHECK((uint16_t)(fake_silabs_sent[i].data[2] |
                         ((uint16_t)fake_silabs_sent[i].data[3] << 8)) == i);
    }
    CHECK(sl_bt_can_process_event(8u));

    CASE("write before subscription is a permanent ERROR and cannot retain the event gate");
    setup();
    set_notifications(false);
    queue_marker();
    CHECK(od_txq_depth() == 1u);
    opendisplay_pipe_process();
    CHECK(od_txq_depth() == 0u);
    CHECK(fake_silabs_sent_n == 0u); /* vendor notify was never called without a subscription */
    CHECK(sl_bt_can_process_event(8u));
}

static void exchange_mtu(uint8_t connection, uint16_t mtu)
{
    sl_bt_msg_t evt;
    memset(&evt, 0, sizeof evt);
    evt.header = sl_bt_evt_gatt_mtu_exchanged_id;
    evt.data.evt_gatt_mtu_exchanged.connection = connection;
    evt.data.evt_gatt_mtu_exchanged.mtu = mtu;
    opendisplay_pipe_handle_gatt_event(&evt);
}

/* A successful but smaller boot selection and a smaller per-connection exchange are degraded
 * operating modes. A failure of the boot API itself is handled in opendisplay_ble_on_boot() by
 * entering Gecko AppLoader and therefore never reaches this transport setter. */
static void test_degraded_boot_contracts(void)
{
    od_tx_reservation_t r;
    od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 0u },
                                        &r, 0u, false);

    CASE("no MTU exchange ever happens, and the stack still carries a 224-byte reply");
    /* THE REGRESSION GUARD. The application keeps no MTU mirror, so it cannot refuse on a stale
     * one. A mirror would sit at the ATT default of 23 here -- the exchange event is a gatt-CLIENT
     * class event and this device is only a server -- and every reply above 20 bytes, sealed ones
     * included, would be dropped on a link that carries 253. */
    setup();
    fake_silabs_nfc_read_len = 218u;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    {
        const uint8_t read[] = { NFC_SUB_READ };
        CHECK(od_nfc_frame(&ctx, od_span_make(read, sizeof read)) == OD_CMD_OK);
    }
    od_txq_release(&r);
    CHECK(od_txq_process() == 1u);
    CHECK(fake_silabs_sent_n == 1u);
    CHECK(fake_silabs_sent[0].len == (OD_NFC_READ_MAX + 6u));
    CHECK(fake_silabs_delivered_n == 1u);     /* accepted, not merely offered */
    CHECK(od_txq_depth() == 0u);

    CASE("an over-MTU reply is handed to the stack and dropped on its refusal, never retried");
    /* The stack owns the bound; the application learns the verdict. COMMAND_TOO_LONG must be
     * permanent -- RETRY would hold the BGAPI event gate against an MTU that only a new
     * connection can raise, the same deadlock shape as !s_notify. */
    setup();
    fake_silabs_att_mtu = 30u;          /* value max 27 */
    fake_silabs_nfc_read_len = 100u;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    {
        const uint8_t read[] = { NFC_SUB_READ };
        CHECK(od_nfc_frame(&ctx, od_span_make(read, sizeof read)) == OD_CMD_OK);
    }
    od_txq_release(&r);
    CHECK(od_txq_depth() == 1u);
    CHECK(od_txq_process() == 1u);
    CHECK(fake_silabs_sent_n == 1u);          /* the frame WAS offered, not pre-refused */
    CHECK(fake_silabs_sent[0].len > 27u);
    CHECK(fake_silabs_delivered_n == 0u);     /* and the stack refused it */
    CHECK(od_txq_depth() == 0u);              /* dropped, not retained */
    CHECK(sl_bt_can_process_event(8u));       /* and the event gate is open again */

    CASE("the negotiated-MTU event is diagnostic only and cannot cause a refusal");
    /* A small exchanged value must not become an admission rule: the stack here still carries 253,
     * so the large reply goes out despite the event reporting 30. */
    setup();
    exchange_mtu(7u, 30u);
    fake_silabs_nfc_read_len = 218u;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    {
        const uint8_t read[] = { NFC_SUB_READ };
        CHECK(od_nfc_frame(&ctx, od_span_make(read, sizeof read)) == OD_CMD_OK);
    }
    od_txq_release(&r);
    CHECK(od_txq_process() == 1u);
    CHECK(fake_silabs_sent_n == 1u);
    CHECK(fake_silabs_sent[0].len == (OD_NFC_READ_MAX + 6u));
    CHECK(od_txq_depth() == 0u);

    CASE("without TX completion reporting, END refuses instead of refreshing on an unproven ACK");
    setup();
    opendisplay_pipe_set_tx_report_available(false);
    arm_direct_end(&ctx, &r);
    run_direct_end(&ctx, &r, OD_CMD_NACK);
    CHECK(fake_silabs_refreshes == 0u);
    CHECK(fake_silabs_aborts == 1u);
    CHECK(fake_silabs_resource_calls == 0u);  /* fails closed without polling a dead API */
    CHECK(fake_silabs_close_calls == 1u);
    CHECK(od_txq_depth() == 0u);

    CASE("the defensive missing-report state does not poison unrelated commands");
    /* Boot enable failure enters AppLoader before commands are exposed. This separately pins the
     * transport's fail-closed defense if the capability is invalidated through this seam. */
    setup();
    opendisplay_pipe_set_tx_report_available(false);
    authenticate();
    {
        const uint8_t config[] = { 0x55u };
        CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                         opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
        CHECK(od_cmd_app_config_write(&ctx, od_span_make(config, sizeof config)) == OD_CMD_OK);
        od_txq_release(&r);
        CHECK(fake_silabs_store_saves == 1u);
    }
}

static void test_read_ident(void)
{
    od_tx_reservation_t r;
    od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 0u }, &r, 0u, false);
    const uint8_t *f;

    CASE("READ_IDENT with no loaded config answers display_count 0, not an error");
    setup();
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    CHECK(od_cmd_app_read_ident(&ctx, od_span_make(NULL, 0u)) == OD_CMD_OK);
    od_txq_release(&r);
    CHECK(od_txq_process() == 1u);
    CHECK(fake_silabs_sent_n == 1u);
    f = fake_silabs_sent[0].data;
    CHECK(fake_silabs_sent[0].len == 16u);
    CHECK(f[0] == RESP_ACK && f[1] == RESP_READ_IDENT);
    CHECK(f[2] == 11u && f[3] == OD_IDENT_TARGET_SILABS);
    CHECK(f[4] == 0u);
    /* config-driven firmware; no display, so nothing to migrate; SEC_V2 (unclaimed, normal mode) */
    CHECK(f[5] == (0x01u | OD_IDENT_FLAG_SEC_V2));
    /* The tail: BG22's limits, so a host needs no table. 3120 B config, 128 steps, WINDOW and
     * FILL compiled in. */
    CHECK(f[6] == (3120u & 0xFFu) && f[7] == (3120u >> 8));
    CHECK(f[8] == 128u && f[9] == 0u);
    CHECK(f[10] == (OD_IDENT_ESC_WINDOW | OD_IDENT_ESC_FILL));
    /* The release board, as the BG22 build names it. */
    CHECK(f[11] == 4u && memcmp(&f[12], "bg22", 4u) == 0);

    CASE("READ_IDENT reports each display's ic type, geometry and colour scheme, LE, PLAINTEXT");
    setup();
    authenticate();   /* still plaintext: identity is answered before any key is known */
    fake_silabs_global_config.loaded = true;
    fake_silabs_global_config.display_count = 1u;
    fake_silabs_global_config.displays[0].panel_ic_type = 0x001Eu;
    fake_silabs_global_config.displays[0].pixel_width = 168u;
    fake_silabs_global_config.displays[0].pixel_height = 384u;
    fake_silabs_global_config.displays[0].color_scheme = 3u;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, opendisplay_pipe_connection_tag() },
                          &r, 2u, false);
    CHECK(od_cmd_app_read_ident(&ctx, od_span_make(NULL, 0u)) == OD_CMD_OK);
    od_txq_release(&r);
    CHECK(od_txq_process() == 1u);
    f = fake_silabs_sent[0].data;
    CHECK(fake_silabs_sent[0].len == 23u);
    CHECK(f[4] == 1u);
    CHECK(f[5] == 0x1Eu && f[6] == 0x00u);
    CHECK(f[7] == 168u && f[8] == 0u);
    CHECK(f[9] == 0x80u && f[10] == 0x01u);
    CHECK(f[11] == 3u);
    /* no drive packets stored: needs migration; claimed (authenticate() above) */
    CHECK(f[12] == (0x03u | OD_IDENT_FLAG_SEC_V2 | OD_IDENT_FLAG_CLAIMED));
}

/* ---- config write -> reconnect -> authenticate while the boot-screen pass is pending -------- *
 * The loop below is opendisplay_display_service()'s boot branch, driven by the production
 * policy (od_link_policy.c) and the production transport (opendisplay_pipe.c). The panel pass
 * itself is a counter: on the device it blocks the superloop for a whole refresh, which is
 * exactly why it must never run while a link is open or connectable advertising is on. */
static struct od_panel_defer g_boot_defer;
static unsigned g_panel_passes;
static bool g_connectable;
static bool g_pass_saw_link;
static bool g_pass_saw_connectable;

static void request_boot_screen(void) { od_panel_defer_request(&g_boot_defer); }

static void service_pass(void)
{
    switch (od_panel_defer_poll(&g_boot_defer, opendisplay_pipe_connection() != 0xFFu,
                                od_txq_depth() != 0u || od_xfer_active())) {
    case OD_PANEL_DEFER_PAUSE_ADV:
        g_connectable = false;
        break;
    case OD_PANEL_DEFER_RUN:
        ++g_panel_passes;
        g_pass_saw_link = g_pass_saw_link || opendisplay_pipe_connection() != 0xFFu;
        g_pass_saw_connectable = g_pass_saw_connectable || g_connectable;
        if (od_panel_defer_done(&g_boot_defer)) g_connectable = true;
        break;
    case OD_PANEL_DEFER_IDLE:
    case OD_PANEL_DEFER_WAIT:
        break;
    }
}

static void close_connection(void)
{
    sl_bt_msg_t evt;
    memset(&evt, 0, sizeof evt);
    evt.header = sl_bt_evt_connection_closed_id;
    evt.data.evt_connection_closed.reason = 0x13u;
    opendisplay_pipe_handle_gatt_event(&evt);
    g_connectable = true;   /* opendisplay_ble_on_event() restarts advertising on close */
}

static void gatt_write(const uint8_t *frame, uint8_t len)
{
    sl_bt_msg_t evt;
    memset(&evt, 0, sizeof evt);
    evt.header = sl_bt_evt_gatt_server_attribute_value_id;
    evt.data.evt_gatt_server_attribute_value.attribute = opendisplay_pipe_characteristic();
    evt.data.evt_gatt_server_attribute_value.att_opcode = sl_bt_gatt_write_request;
    evt.data.evt_gatt_server_attribute_value.value.len = len;
    memcpy(evt.data.evt_gatt_server_attribute_value.value.data, frame, len);
    opendisplay_pipe_handle_gatt_event(&evt);
}

static void test_reconnect_after_config_write(void)
{
    const uint8_t config[] = { 0x55u };
    const uint8_t fw_version[] = { 0x00u, 0x43u };
    od_tx_reservation_t r;
    unsigned sent;

    CASE("config write -> reconnect -> authenticate while the boot-screen pass is pending");
    setup();
    memset(&g_boot_defer, 0, sizeof g_boot_defer);
    g_panel_passes = 0u;
    g_connectable = true;
    g_pass_saw_link = false;
    g_pass_saw_connectable = false;
    fake_silabs_reload_hook = request_boot_screen;
    authenticate();

    /* The write that brings the first drive data: ACK queued, reload requests the boot screen. */
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    od_cmd_ctx_t ctx = od_test_cmd_ctx(
        (od_reply_t){ OD_ORIGIN_BLE, opendisplay_pipe_connection_tag() }, &r, 2u, false);
    CHECK(od_cmd_app_config_write(&ctx, od_span_make(config, sizeof config)) == OD_CMD_OK);
    od_txq_release(&r);
    service_pass();                       /* ACK still queued: the pass must wait */
    CHECK(g_panel_passes == 0u);
    CHECK(od_txq_process() == 1u);
    CHECK(fake_silabs_sent_n == 1u);

    /* The writer stays on the link and keeps working: nothing starves it, and its session
     * survived the apply (SECURITY_V2 9.6: a config save ends no session). */
    for (unsigned i = 0u; i < 5u; i++) service_pass();
    CHECK(g_panel_passes == 0u);
    CHECK(g_connectable);
    CHECK(od_sec2_session_live(NULL));
    sent = fake_silabs_sent_n;
    gatt_write(fw_version, sizeof fw_version);
    CHECK(fake_silabs_sent_n == sent + 1u);

    /* Writer leaves. The first pass pauses advertising; a client the controller accepted just
     * before the stop has its "opened" event delivered before the second pass. */
    close_connection();
    service_pass();
    CHECK(!g_connectable);
    CHECK(g_panel_passes == 0u);
    open_connection(8u);
    set_notifications(true);
    service_pass();
    CHECK(g_panel_passes == 0u);          /* the race cancelled the run */

    /* The writer's session died with its link; the new client is answered at once: a full
     * SEC2 HELLO/FINISH (not BUSY, not silence), and the plaintext set keeps answering. */
    CHECK(!od_sec2_session_live(NULL));
    {
        const od_reply_t rp8 = { OD_ORIGIN_BLE, opendisplay_pipe_connection_tag() };
        g_pop = fake_silabs_sent_n;
        sec2c_init(&C, MASTER, UID);
        CHECK(sec2c_auth(&C, &rp8) == OD_SEC_ERR_UNSUPPORTED);
        exchange_mtu(7u, 247u);
        CHECK(sec2c_auth(&C, &rp8) == OD_SEC_ERR_UNSUPPORTED);
        exchange_mtu(8u, 88u);
        CHECK(sec2c_auth(&C, &rp8) == OD_SEC_ERR_UNSUPPORTED);
        exchange_mtu(8u, 89u);
        CHECK(sec2c_auth(&C, &rp8) == 0);
        CHECK(od_sec2_session_live(&rp8));
    }
    sent = fake_silabs_sent_n;
    gatt_write(fw_version, sizeof fw_version);
    CHECK(fake_silabs_sent_n == sent + 1u);
    CHECK(fake_silabs_sent[sent].data[0] == RESP_ACK);
    for (unsigned i = 0u; i < 5u; i++) service_pass();
    CHECK(g_panel_passes == 0u);

    /* It leaves too: pause, then the pass runs with no link and advertising off, then resumes. */
    close_connection();
    service_pass();
    CHECK(!g_connectable);
    service_pass();
    CHECK(g_panel_passes == 1u);
    CHECK(!g_pass_saw_link);
    CHECK(!g_pass_saw_connectable);
    CHECK(g_connectable);
    service_pass();
    CHECK(g_panel_passes == 1u);          /* one request, one pass */
}

/* The connection limit of opendisplay_ble.c over what it uses of the rest of that file. */
static uint8_t g_connection;
static uint32_t s_connection_open_ms;
static bool s_connection_timeout_close_requested;
static const struct od_bc_controller *s_claim_reservation;

uint32_t od_claim_app_link_id(bool verify)
{ (void)verify; return opendisplay_pipe_connection_tag(); }
uint64_t od_claim_app_now_ms(void) { return fake_silabs_now_ms; }

#include "silabs_connection_limit.inc"

/* setup(), with what opendisplay_ble_on_event() records when a link opens. */
static void open_limited_link(void)
{
    setup();
    g_connection = opendisplay_pipe_connection();
    s_connection_open_ms = fake_silabs_now_ms;
    s_connection_timeout_close_requested = false;
}

/* One pass of the loop after a pause, with the host's next frame if it sends one. */
static void pass_after(uint32_t ms, const uint8_t *frame, uint8_t len)
{
    fake_silabs_now_ms += ms;
    if (len != 0u) gatt_write(frame, len);
    opendisplay_pipe_process();
    connection_limit(fake_silabs_now_ms);
}

static void test_connection_limit(void)
{
    const uint8_t start[] = { 0x00u, 0x70u };
    const uint8_t data[2u + 128u] = { 0x00u, 0x71u };
    const uint8_t end[] = { 0x00u, 0x72u };
    const uint8_t not_accepted[][2] = {
        { 0x00u, 0x43u }, { 0x00u, 0x44u }, { 0x00u, 0x46u },   /* version, MSD, identity */
        { 0x00u, 0xF0u },                                       /* no such command */
    };

    CASE("an upload that runs when the link is five minutes old is finished");
    open_limited_link();
    pass_after(OD_MAX_CONNECTION_MS - 10000u, start, sizeof start);
    for (unsigned sent = 0u; sent < 4096u; sent += 128u) pass_after(1000u, data, sizeof data);
    CHECK(fake_silabs_close_calls == 0u);
    pass_after(1000u, end, sizeof end);
    CHECK(fake_silabs_close_calls == 0u);
    CHECK(fake_silabs_refreshes == 1u);

    CASE("a host that falls silent loses the link five minutes later, also inside an upload");
    open_limited_link();
    pass_after(1000u, start, sizeof start);
    pass_after(1000u, data, sizeof data);
    CHECK(od_xfer_active());
    pass_after(OD_MAX_CONNECTION_MS - 1u, NULL, 0u);
    CHECK(fake_silabs_close_calls == 0u);
    pass_after(1u, NULL, 0u);
    CHECK(fake_silabs_close_calls == 1u);
    CHECK(fake_silabs_closed_connection == g_connection);

    CASE("a command that is refused starts the five minutes again as well");
    open_limited_link();
    pass_after(OD_MAX_CONNECTION_MS - 1u, end, sizeof end);     /* there is no upload to end */
    CHECK(fake_silabs_sent[0].data[0] == RESP_NACK);
    pass_after(OD_MAX_CONNECTION_MS - 1u, NULL, 0u);
    CHECK(fake_silabs_close_calls == 0u);
    pass_after(1u, NULL, 0u);
    CHECK(fake_silabs_close_calls == 1u);

    CASE("a host whose frames are only polls or unknown commands loses it as well");
    for (unsigned i = 0u; i < sizeof not_accepted / sizeof not_accepted[0]; ++i) {
        open_limited_link();
        for (uint32_t ms = 2000u; ms < OD_MAX_CONNECTION_MS; ms += 2000u) {
            pass_after(2000u, not_accepted[i], sizeof not_accepted[i]);
        }
        CHECK(fake_silabs_close_calls == 0u);
        pass_after(2000u, not_accepted[i], sizeof not_accepted[i]);
        CHECK(fake_silabs_close_calls == 1u);
    }
}

static void test_link_policy_units(void)
{
    CASE("link policy: only BWR/BWY boot screens send a blank second plane");
    CHECK(od_boot_has_blank_second_plane(OD_COLOR_SCHEME_BWR));
    CHECK(od_boot_has_blank_second_plane(OD_COLOR_SCHEME_BWY));
    CHECK(!od_boot_has_blank_second_plane(OD_COLOR_SCHEME_BWRY));
    CHECK(!od_boot_has_blank_second_plane(OD_COLOR_SCHEME_MONO));
    CHECK(!od_boot_has_blank_second_plane(OD_COLOR_SCHEME_GRAY4));
}

extern bool od_test_drive_has_rect;
extern od_drive_rect_t od_test_drive_rect;

/* RECT on the wire half: the rectangle after old_etag reaches the display half; a RECT that
 * claims no prior, or is cut short, is refused BAD_ARGS before it does. */
static od_cmd_result_t drive_start(const uint8_t *body, uint16_t n)
{
    od_tx_reservation_t r;
    od_cmd_result_t rc;

    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE,
                                                      opendisplay_pipe_connection_tag() },
                                        &r, 2u, false);
    rc = od_cmd_app_drive_write_start(&ctx, od_span_make(body, n));
    od_txq_release(&r);
    return rc;
}

static void test_drive_rect_wire(void)
{
    const uint8_t flags = DRIVE_WRITE_FLAG_ETAG | DRIVE_WRITE_FLAG_RECT;
    const uint8_t rect[] = { 3u, 0u, flags, 0u, 0u, 0x11u, 0x22u, 0x33u, 0x44u,
                             8u, 0u, 2u, 0u, 16u, 0u, 4u, 0u };
    uint8_t body[sizeof rect];

    CASE("drive START RECT reaches the display half; no claim or a short rect is BAD_ARGS");
    setup();
    authenticate();
    od_xfer_app_set_displayed_etag(0x11223344u);
    od_test_drive_has_rect = false;
    CHECK(drive_start(rect, sizeof rect) == OD_CMD_OK);
    CHECK(od_test_drive_has_rect);
    CHECK(od_test_drive_rect.x == 8u && od_test_drive_rect.y == 2u);
    CHECK(od_test_drive_rect.w == 16u && od_test_drive_rect.h == 4u);
    od_xfer_replace_active();

    setup();
    authenticate();
    od_test_drive_has_rect = false;
    od_xfer_app_set_displayed_etag(0x11223344u);
    CHECK(drive_start(rect, sizeof rect - 1u) == OD_CMD_NACK);
    CHECK(!od_test_drive_has_rect);

    memcpy(body, rect, sizeof body);
    body[5] = body[6] = body[7] = body[8] = 0u;          /* ETAG naming no prior */
    setup();
    authenticate();
    od_xfer_app_set_displayed_etag(0u);
    CHECK(drive_start(body, sizeof body) == OD_CMD_NACK);
    CHECK(!od_test_drive_has_rect);

    /* RECT_LIST: refused before the display half, the displayed etag kept for a RECT fallback. */
    {
        uint8_t list[sizeof rect + 9u];

        memcpy(list, rect, sizeof rect);
        list[2] = (uint8_t)(flags | DRIVE_WRITE_FLAG_RECT_LIST);
        list[sizeof rect] = 1u;
        memcpy(&list[sizeof rect + 1u], &rect[9], 8u);
        setup();
        authenticate();
        od_xfer_app_set_displayed_etag(0x11223344u);
        CHECK(drive_start(list, sizeof list) == OD_CMD_NACK);
        CHECK(!od_test_drive_has_rect && od_xfer_app_displayed_etag() == 0x11223344u);
    }
}

extern uint8_t od_test_drive_refuse;
extern uint8_t od_test_drive_refuse_mode;

/* A NACK from the display half after it selected another mode: TEMP_RANGE names the selected mode
 * (a substitution the compressed START was sized against), every other refusal the request. */
static void check_drive_nack(uint8_t err, uint8_t selected, uint8_t want_mode)
{
    const uint8_t body[] = { 4u, 0u, DRIVE_WRITE_FLAG_COMPRESSED, 0u, 0u, 0x80u, 0x5Eu, 0u, 0u };
    uint8_t plain[OD_TX_FRAME_MAX];
    uint16_t plain_n = 0u;

    setup();
    authenticate();
    od_test_drive_refuse = err;
    od_test_drive_refuse_mode = selected;
    CHECK(drive_start(body, sizeof body) == OD_CMD_NACK);
    od_test_drive_refuse = 0u;
    CHECK(od_txq_process() == 1u);
    CHECK(fake_silabs_sent_n == 1u);
    CHECK(sec2c_open(&C, fake_silabs_sent[0].data, fake_silabs_sent[0].len, plain, &plain_n));
    CHECK(plain_n == 4u && plain[0] == RESP_NACK && plain[1] == RESP_DRIVE_WRITE_START);
    CHECK(plain[2] == err && plain[3] == want_mode);
}

static void test_drive_substitute_nack(void)
{
    CASE("drive START: a refused substitution's TEMP_RANGE names mode 0, other NACKs the request");
    check_drive_nack(OD_ERR_DRIVE_TEMP_RANGE, 0u, 0u);
    check_drive_nack(OD_ERR_DRIVE_TEMP_RANGE, 4u, 4u);
    check_drive_nack(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 0u, 4u);
}

int main(void)
{
    test_read_ident();
    test_config_persist_before_queue();
    test_nfc_exact_limit();
    test_drive_rect_wire();
    test_drive_substitute_nack();
    ref_run_table();
    test_direct_end_barrier();
    test_transport_deadlines();
    test_transport_pressure_policy();
    test_degraded_boot_contracts();
    test_reconnect_after_config_write();
    test_connection_limit();
    test_link_policy_units();
    printf("silabs_fault: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
