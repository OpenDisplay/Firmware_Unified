/* sec2_test.c -- shared/core/od_sec2 + od_gate + od_reply, driven through od_dispatch_frame().
 *
 * The host side is tests/host/sec2_client.c, which is NOT INDEPENDENT (see its header): same
 * author, same reading of docs/SECURITY_V2.md. The vectors here are therefore self-consistency
 * plus the fixed facts a second reading cannot drift on: the P-256 curve (OpenSSL), RFC 4493
 * CMAC (aes128 suite), the byte layouts copied from the spec's tables.
 *
 * Coverage map (brief): handshake happy path and every failure branch; replay, reflection and
 * reordering; counter exhaustion (OD_SEC2_TEST_CTR_MAX build); tag failures and teardown; rate
 * limiting; whole-value authentication; storage corruption -> LOCKED; SEC_STATUS; SEC_KEY; the
 * BLE claim service with simulated display and storage.
 */

#include "od_dispatch.h"

#include "od_claim_app.h"
#include "od_ble_claim_storage.h"
#include "od_cmd_app.h"
#include "od_config_read.h"
#include "od_core.h"
#include "od_nfc.h"
#include "od_gate.h"
#include "od_pipe.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_sec2_kdf.h"
#include "od_xfer.h"
#include "sec2_client.h"
#include "session_fake.h"

#include <stdio.h>
#include <string.h>

static unsigned g_checks;
static unsigned g_failures;
static const char *g_case = "(none)";

#define CHECK(cond)                                                            \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            ++g_failures;                                                      \
            printf("FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, g_case, #cond); \
        }                                                                      \
    } while (0)

#define CASE(name) (g_case = (name))

/* ------------------------------------------------------------------------------ fake radio --- */

#define SENT_MAX 64u
static struct { od_origin_t origin; uint32_t tag; uint16_t len; uint8_t data[256]; } g_sent[SENT_MAX];
static unsigned g_sent_n;
static unsigned g_pop;
static unsigned g_radio_budget = 1000u;   /* frames the radio accepts before RETRY */
static unsigned g_tx_total;               /* every notification sent, for notification counts */
static bool indeterminate;
static bool g_radio_flaky;                /* RETRY every other send */
static unsigned g_radio_retries;

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag,
                                    const uint8_t *frame, uint16_t len)
{
    if (indeterminate) return OD_RADIO_ERROR;
    if (g_radio_budget == 0u || (g_radio_flaky && (++g_radio_retries % 2u) == 1u)) {
        return OD_RADIO_RETRY;
    }
    --g_radio_budget;
    ++g_tx_total;
    if (g_pop == g_sent_n) {              /* everything captured so far was consumed */
        g_pop = 0u;
        g_sent_n = 0u;
    }
    if (g_sent_n < SENT_MAX) {
        g_sent[g_sent_n].origin = origin;
        g_sent[g_sent_n].tag = tag;
        g_sent[g_sent_n].len = len;
        memcpy(g_sent[g_sent_n].data, frame, len);
    }
    ++g_sent_n;
    return OD_RADIO_SENT;
}

bool sec2c_radio_pop(uint8_t *buf, uint16_t *len)
{
    if (g_pop >= g_sent_n || g_pop >= SENT_MAX) {
        return false;
    }
    memcpy(buf, g_sent[g_pop].data, g_sent[g_pop].len);
    *len = g_sent[g_pop].len;
    ++g_pop;
    return true;
}

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    (void)origin; (void)tag;
    return true;
}

void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{
    (void)rp; (void)len; (void)why;
}

void od_core_frame_done(const od_reply_t *rp, od_frame_outcome_t outcome)
{
    (void)rp; (void)outcome;
}

bool od_cmd_mutates_config(uint16_t cmd) { (void)cmd; return false; }

/* ------------------------------------------------------------------------- od_sec2_app hooks --- */

static struct od_sec2_link limits = {247, 244, 244};
struct od_sec2_link od_sec2_app_link(uint32_t tag) { (void)tag; return limits; }

static uint32_t g_now_ms = 1000u;
static const struct SecurityConfig *g_app_sec;
static struct od_sec2_claim_mode g_cm;
static unsigned g_ev[7];
static bool g_busy;
static uint32_t g_ev_code;
static bool g_scrub_ok = true;
static unsigned g_image_erases;

bool od_claim_app_erase_images(void)
{
    ++g_image_erases;
    return true;
}
static unsigned g_rest_syncs;

uint32_t od_sec2_app_now_ms(void) { return g_now_ms; }
static const uint8_t *current_uid = UID;
void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, current_uid, 8u); }
uint8_t od_sec2_app_dflags(void) { return current_uid != UID ? 3u : OD_SEC2_DFLAG_HAS_PANEL | 0xF0u; }
const struct SecurityConfig *od_sec2_app_security(void) { return g_app_sec; }

void od_sec2_app_claim_mode(struct od_sec2_claim_mode *out) { *out = g_cm; }

void od_sec2_app_claim_event(enum od_sec2_claim_event ev, uint32_t arg)
{
    ++g_ev[ev];
    if (ev == OD_SEC2_EV_CODE) {
        g_ev_code = arg;
        if (g_cm.renders_left > 0u) { --g_cm.renders_left; }
        g_cm.config_locked = true;
    }
}

bool od_sec2_app_scrub(void) { return g_scrub_ok; }
bool od_sec2_app_display_busy(void) { return g_busy; }
void od_sec2_app_rest_sync(void) { ++g_rest_syncs; }

/* Time passing while the loop runs (pumped every 100 ms). A jump of g_now_ms without a pump is a
 * stalled loop, which od_sec2 compensates (OD_SEC2_STALL_MS). */
static void live_advance(uint32_t ms)
{
    while (ms > 0u) {
        const uint32_t step = ms < 100u ? ms : 100u;

        g_now_ms += step;
        ms -= step;
        od_sec2_pump();
    }
}

/* --------------------------------------------------------------------------- the fake hooks --- */

static unsigned g_hook_calls;
static uint16_t g_hook_cmd;
static uint8_t  g_hook_body[256];
static uint16_t g_hook_body_n;
static bool     g_hook_sealed;

static od_cmd_result_t record(uint16_t cmd, const od_cmd_ctx_t *ctx, od_span_t body)
{
    uint8_t ack[3];

    ++g_hook_calls;
    g_hook_cmd = cmd;
    g_hook_body_n = (uint16_t)body.n;
    if (body.n != 0u) { memcpy(g_hook_body, body.p, body.n); }
    g_hook_sealed = ctx->was_protected;
    ack[0] = 0x00u;
    ack[1] = (uint8_t)cmd;
    ack[2] = 0x00u;
    (void)od_reply(ctx->r, &ctx->rp, ack, sizeof ack);
    return OD_CMD_OK;
}

#define HOOK(fn, cmd)                                                    \
    od_cmd_result_t fn(const od_cmd_ctx_t *ctx, od_span_t body)          \
    { return record(cmd, ctx, body); }

HOOK(od_cmd_app_reboot,           CMD_REBOOT)
HOOK(od_cmd_app_firmware_version, CMD_FIRMWARE_VERSION)
HOOK(od_cmd_app_read_msd,         CMD_READ_MSD)
HOOK(od_cmd_app_enter_dfu,        CMD_ENTER_DFU)
HOOK(od_cmd_app_power_off,        CMD_POWER_OFF)
HOOK(od_cmd_app_deep_sleep,       CMD_DEEP_SLEEP)
HOOK(od_cmd_app_config_read,      CMD_CONFIG_READ)
HOOK(od_cmd_app_config_write,     CMD_CONFIG_WRITE)
HOOK(od_cmd_app_config_chunk,     CMD_CONFIG_CHUNK)
HOOK(od_cmd_app_config_clear,     CMD_CONFIG_CLEAR)
HOOK(od_xfer_direct_start,        CMD_DIRECT_WRITE_START)
HOOK(od_xfer_data,                CMD_DIRECT_WRITE_DATA)
HOOK(od_xfer_end,                 CMD_DIRECT_WRITE_END)
HOOK(od_xfer_partial_start,       CMD_PARTIAL_WRITE_START)
HOOK(od_pipe_start,               CMD_PIPE_WRITE_START)
HOOK(od_pipe_end,                 CMD_PIPE_WRITE_END)
HOOK(od_cmd_app_led_activate,     CMD_LED_ACTIVATE)
HOOK(od_cmd_app_led_stop,         CMD_LED_STOP)
HOOK(od_cmd_app_buzzer,           CMD_BUZZER)
HOOK(od_nfc_frame,                CMD_NFC_ENDPOINT)

/* PIPE DATA answers nothing here, like a data frame between SACKs. */
od_cmd_result_t od_pipe_data(const od_cmd_ctx_t *ctx, od_span_t body)
{
    (void)ctx; (void)body;
    ++g_hook_calls;
    g_hook_cmd = CMD_PIPE_WRITE_DATA;
    return OD_CMD_OK;
}

/* --------------------------------------------------------------------------------- helpers --- */

static const od_reply_t BLE = { OD_ORIGIN_BLE, 9u };
static const od_reply_t BLE2 = { OD_ORIGIN_BLE, 10u };
static const od_reply_t LAN = { OD_ORIGIN_LAN_PLAIN, 3u };
static const od_reply_t TLS = { OD_ORIGIN_LAN_TLS, 4u };

static struct sec2c C;

static void clear_capture(void)
{
    g_sent_n = 0u;
    g_pop = 0u;
}

/* A clean device. `claimed` boots it from a 2.x key (row 4): CLAIMED, LEGACY, K_dev = MASTER. */
static void setup(bool claimed)
{
    fake_reset();
    od_txq_reset();
    od_config_read_cancel();
    clear_capture();
    g_now_ms = 1000u;
    g_radio_budget = 1000u;
    memset(&g_cm, 0, sizeof g_cm);
    memset(g_ev, 0, sizeof g_ev);
    g_scrub_ok = true;
    g_rest_syncs = 0u;
    g_hook_calls = 0u;
    sec_init(0u);
    g_app_sec = &g_sec;
    (void)od_sec2_boot(claimed ? &g_sec : NULL);
    clear_capture();
    sec2c_init(&C, MASTER, UID);
}

/* Below line 248 on purpose: py-opendisplay's interop bridge copies lines 14-248 of this file. */
static unsigned g_key_screen;
void od_sec2_app_key_screen_changed(void) { ++g_key_screen; }

/* Send one frame; return how many frames came back, the first in f0/n0. */
static uint8_t f0[256];
static uint16_t n0;
static unsigned send(const od_reply_t *rp, const uint8_t *frame, uint16_t n)
{
    uint8_t frames[8][256];
    uint16_t lens[8];
    unsigned got;

    clear_capture();
    g_hook_calls = 0u;
    got = sec2c_send(rp, frame, n, frames, lens, 8u);
    n0 = 0u;
    if (got != 0u) { memcpy(f0, frames[0], lens[0]); n0 = lens[0]; }
    return got;
}

static unsigned send_sealed(uint16_t cmd, const uint8_t *pl, uint16_t n)
{
    uint8_t f[256];
    return send(&BLE, f, sec2c_seal(&C, cmd, pl, n, f));
}

/* Open f0 with the client's session; true when it is a sealed frame equal to `exp`. */
static bool reply_is(const uint8_t *exp, uint16_t n)
{
    uint8_t p[256];
    uint16_t pn = 0u;

    return sec2c_open(&C, f0, n0, p, &pn) && pn == n && memcmp(p, exp, n) == 0;
}

static bool plain_is(const uint8_t *exp, uint16_t n)
{
    return n0 == n && memcmp(f0, exp, n) == 0;
}

/* ---------------------------------------------------------------------------------- cases --- */

static void test_primitives(void)
{
    uint8_t k[16], exp[16];

    CASE("kdf matches the client's transcription");
    fake_reset();
    g_force_after = -1;
    CHECK(od_sec2_kdf(MASTER, "OD2/k-ext", UID, 8u, k) == OD_HAL_CRYPTO_OK);
    sec2c_kdf(MASTER, "OD2/k-ext", UID, 8u, exp);
    CHECK(memcmp(k, exp, 16u) == 0);
    CHECK(od_sec2_kdf(MASTER, "OD2/v1-compat-too-long", UID, 8u, k) == OD_HAL_CRYPTO_ERROR);

}

static void put_be(uint8_t *p, const char *hex)
{
    unsigned i;
    for (i = 0; i < 32u; ++i) {
        unsigned v;
        (void)sscanf(&hex[2u * i], "%2x", &v);
        p[i] = (uint8_t)v;
    }
}

static void test_point_validation(void)
{
    static const char GX[] = "6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296";
    static const char GY[] = "4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5";
    static const char P[]  = "FFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF";
    uint8_t q[64];
    unsigned i;

    CASE("P-256 public-key validation");
    put_be(q, GX);
    put_be(q + 32, GY);
    CHECK(od_sec2_point_valid(q));
    q[63] ^= 1u;
    CHECK(!od_sec2_point_valid(q));              /* off the curve */
    memset(q, 0, sizeof q);
    CHECK(!od_sec2_point_valid(q));              /* (0, 0) */
    put_be(q, P);
    put_be(q + 32, GY);
    CHECK(!od_sec2_point_valid(q));              /* X == p */
    put_be(q, GX);
    put_be(q + 32, P);
    CHECK(!od_sec2_point_valid(q));              /* Y == p */
    for (i = 0; i < 50u; ++i) {                  /* random OpenSSL keys are all valid */
        void *k = tp256_new(q);
        CHECK(k != NULL && od_sec2_point_valid(q));
        tp256_free(k);
    }
}

static void test_records(void)
{
    struct od_sec2_key_rec k = { OD_SEC2_ORIGIN_CLAIMED, 0x1234u, {0} }, k2;
    struct od_sec2_state_rec s = { OD_SEC2_OS2S_MIGRATED, 2u, 7u }, s2;
    uint8_t r[OD_SEC2_OS2K_LEN], t[OD_SEC2_OS2S_LEN];
    unsigned i;

    CASE("OS2K / OS2S round trip and rejection");
    memcpy(k.key, MASTER, 16u);
    od_sec2_os2k_encode(&k, r);
    CHECK(memcmp(r, "OS2K\x02\x01\x34\x12", 8u) == 0);
    CHECK(od_sec2_os2k_decode(r, &k2) && k2.gen == 0x1234u && memcmp(k2.key, MASTER, 16u) == 0);
    for (i = 0; i < sizeof r; ++i) {
        r[i] ^= 0x40u;
        CHECK(!od_sec2_os2k_decode(r, &k2));      /* any single flipped byte: not valid */
        r[i] ^= 0x40u;
    }
    k.origin = 3u;
    od_sec2_os2k_encode(&k, r);
    CHECK(!od_sec2_os2k_decode(r, &k2));          /* CRC fine, origin out of range */
    od_sec2_os2s_encode(&s, t);
    CHECK(od_sec2_os2s_decode(t, &s2) && s2.key_gen == 7u && s2.short_boots == 2u);
    t[15] ^= 1u;
    CHECK(!od_sec2_os2s_decode(t, &s2));
}

static void put_os2k(uint8_t origin, uint16_t gen, const uint8_t key[16])
{
    struct od_sec2_key_rec k;
    k.origin = origin;
    k.gen = gen;
    memcpy(k.key, key, 16u);
    od_sec2_os2k_encode(&k, g_secret[0].data);
    g_secret[0].len = OD_SEC2_OS2K_LEN;
    g_secret[0].present = true;
}

static void put_os2s(uint16_t key_gen)
{
    struct od_sec2_state_rec s = { 0u, 0u, 0u };
    s.key_gen = key_gen;
    od_sec2_os2s_encode(&s, g_secret[1].data);
    g_secret[1].len = OD_SEC2_OS2S_LEN;
    g_secret[1].present = true;
}

static void test_boot(void)
{
    struct od_sec2_key_rec k;
    struct od_sec2_state_rec st;
    struct SecurityConfig ev;

    CASE("boot row 8: nothing stored");
    fake_reset();
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
    CHECK(!od_sec2_needs_session());
    CHECK(!od_sec2_dfu_needs_unlock());            /* unclaimed: open to anyone (6.1) */
    g_cm.active = true;
    CHECK(od_sec2_dfu_needs_unlock());             /* claim mode: shut */
    g_cm.active = false;

    CASE("boot row 4: a 2.x key migrates, OS2S first");
    fake_reset();
    sec_init(0u);
    g_secret_fail_after = 1;                      /* OS2S lands, the cut comes before OS2K */
    CHECK(od_sec2_boot(&g_sec) == OD_SEC2_CLAIMED);
    CHECK(g_secret[1].present && !g_secret[0].present);
    CHECK(od_sec2_boot(&g_sec) == OD_SEC2_CLAIMED);   /* re-runs row 4, not row 1 */
    g_secret_fail_after = -1;
    CHECK(od_sec2_boot(&g_sec) == OD_SEC2_CLAIMED);
    CHECK(od_sec2_os2k_decode(g_secret[0].data, &k) && k.origin == OD_SEC2_ORIGIN_LEGACY &&
          k.gen == 1u && memcmp(k.key, MASTER, 16u) == 0);
    CHECK(od_sec2_os2s_decode(g_secret[1].data, &st) && st.key_gen == 1u);

    CASE("boot row 2: a valid OS2K wins over the 0x27 bytes");
    {
        uint8_t other[16];
        memset(other, 0x77, sizeof other);
        fake_reset();
        put_os2k(OD_SEC2_ORIGIN_CLAIMED, 3u, other);
        put_os2s(3u);
        sec_init(0u);
        CHECK(od_sec2_boot(&g_sec) == OD_SEC2_CLAIMED);
        CHECK(od_sec2_k_v1(k.key) && memcmp(k.key, MASTER, 16u) != 0);
    }

    CASE("boot row 2 repairs a missing OS2S");
    fake_reset();
    put_os2k(OD_SEC2_ORIGIN_CLAIMED, 5u, MASTER);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    CHECK(od_sec2_os2s_decode(g_secret[1].data, &st) && st.key_gen == 5u);

    CASE("boot row 1: an older key came back -> LOCKED");
    fake_reset();
    put_os2k(OD_SEC2_ORIGIN_CLAIMED, 2u, MASTER);
    put_os2s(3u);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_LOCKED);
    CHECK(od_sec2_needs_session());
    CHECK(od_sec2_dfu_needs_unlock());             /* LOCKED: SMP shut whatever 0x27 says */

    CASE("boot row 3: storage corruption with claim evidence -> LOCKED");
    fake_reset();
    put_os2k(OD_SEC2_ORIGIN_CLAIMED, 1u, MASTER);
    g_secret[0].data[10] ^= 1u;                   /* CRC now fails */
    memset(&ev, 0, sizeof ev);
    ev.reserved[0] = OD_SEC27_AT_REST_SEC2;
    CHECK(od_sec2_boot(&ev) == OD_SEC2_LOCKED);

    CASE("boot row 5: first boot with legacy secrets records their origin");
    fake_reset();
    CHECK(od_sec2_boot_ex(NULL, true) == OD_SEC2_UNCLAIMED);
    CHECK(od_sec2_legacy_secrets());
    CHECK(od_sec2_os2s_decode(g_secret[1].data, &st));
    CHECK(st.flags == (OD_SEC2_OS2S_LEGACY_SECRETS | OD_SEC2_OS2S_MIGRATED));

    CASE("boot row 6: legacy secrets remain unclaimed across restart");
    CHECK(od_sec2_boot_ex(NULL, true) == OD_SEC2_UNCLAIMED);
    CHECK(od_sec2_legacy_secrets());

    CASE("boot row 8: removing the secrets clears only their flag");
    CHECK(od_sec2_boot_ex(NULL, false) == OD_SEC2_UNCLAIMED);
    CHECK(!od_sec2_legacy_secrets());
    CHECK(od_sec2_os2s_decode(g_secret[1].data, &st));
    CHECK(st.flags == OD_SEC2_OS2S_MIGRATED);

    CASE("boot row 7: secrets without legacy origin require the missing owner");
    CHECK(od_sec2_boot_ex(NULL, true) == OD_SEC2_LOCKED);
    CHECK(!od_sec2_legacy_secrets());

    CASE("corrupt OS2K without evidence and without a 2.x key -> UNCLAIMED");
    fake_reset();
    put_os2k(OD_SEC2_ORIGIN_CLAIMED, 1u, MASTER);
    g_secret[0].data[0] = 'X';
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);

    CASE("a zero 2.x key is no key");
    fake_reset();
    sec_init(0u);
    memset(g_sec.encryption_key, 0, 16u);
    CHECK(od_sec2_boot(&g_sec) == OD_SEC2_UNCLAIMED);
}

static void test_owner_evidence(void)
{
    struct od_sec2_records records = { .key_status = OD_SECRET_MISSING, .state_status = OD_SECRET_MISSING };
    struct od_sec2_evidence result;
    struct od_sec2_state_rec state = { .key_gen = 8 };
    struct od_sec2_key_rec key = { .origin = OD_SEC2_ORIGIN_CLAIMED, .gen = 8, .key = {1} };
    const struct od_sec2_key_rec expected = key;

    CASE("runtime lookup leaves boot migration and active credentials alone");
    fake_reset();
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
    sec_init(0u);
    result = od_sec2_evaluate(&records, &g_sec, false, NULL);
    CHECK(result.known && result.state == OD_SEC2_CLAIMED && !result.durable);
    result = od_sec2_evaluate(&records, NULL, true, NULL);
    CHECK(result.known && result.state == OD_SEC2_UNCLAIMED && !result.durable);
    CHECK(!g_secret[0].present && !g_secret[1].present);

    CASE("runtime claim requires claimed origin and the expected generation");
    records.key_status = OD_SECRET_OK;
    od_sec2_os2k_encode(&key, records.key);
    result = od_sec2_evaluate(&records, NULL, false, &expected);
    CHECK(result.known && result.state == OD_SEC2_CLAIMED && result.durable);
    CHECK(!g_secret[1].present && od_sec2_state() == OD_SEC2_UNCLAIMED);
    CHECK(!od_sec2_evaluate(&records, NULL, false, NULL).durable);
    key.origin = OD_SEC2_ORIGIN_LEGACY;
    od_sec2_os2k_encode(&key, records.key);
    CHECK(!od_sec2_evaluate(&records, NULL, false, &expected).durable);
    key.origin = OD_SEC2_ORIGIN_CLAIMED;
    key.gen--;
    od_sec2_os2k_encode(&key, records.key);
    CHECK(!od_sec2_evaluate(&records, NULL, false, &expected).durable);
    records.state_status = OD_SECRET_OK;
    od_sec2_os2s_encode(&state, records.state);
    result = od_sec2_evaluate(&records, NULL, false, &expected);
    CHECK(result.known && result.state == OD_SEC2_LOCKED && !result.durable);

    CASE("a restart retires a pending writer token without reviving a receipt");
    uint8_t encoded[OD_SEC2_OS2K_LEN];
    CHECK(od_sec2_owner_begin(23, MASTER, encoded));
    CHECK(od_sec2_owner_pending());
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
    CHECK(!od_sec2_owner_pending());
    CHECK(!od_sec2_owner_settle(23, &records, NULL, false).known);

    CASE("the next claimed key cannot wrap below the state tombstone");
    put_os2s(UINT16_MAX);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
    CHECK(!od_sec2_owner_begin(24, MASTER, encoded) && !od_sec2_owner_pending());

    CASE("an incomplete read cannot select a boot row");
    records.state_status = OD_SECRET_IO;
    CHECK(!od_sec2_evaluate(&records, NULL, false, &expected).known);
    records.state_status = OD_SECRET_MISSING;
    records.key_status = OD_SECRET_UNCERTAIN;
    CHECK(!od_sec2_evaluate(&records, NULL, false, &expected).known);
    records.key_status = OD_SECRET_MALFORMED;
    result = od_sec2_evaluate(&records, NULL, false, &expected);
    CHECK(result.known && result.state == OD_SEC2_UNCLAIMED && !result.durable);
}

#if OD_STORE_SLIDESHOW
#include "sec2_slideshow_test.inc"
#endif

#ifndef SEC2_CTR_SUITE
#if OD_CAP_BLE_CLAIM
static bool idle = true, io_failure, state_io, scan_failure, erase_io;
static enum od_secret_status key_readback, marker_error;
static unsigned marker_reads;
static uint16_t state_readback;
static bool hide_purge, purge_fails;
static unsigned puts_count, revocations, purge_calls;
static uint64_t storage_time;
static uint32_t link_instance = 7;

uint64_t od_claim_app_now_ms(void) { return storage_time; }
uint32_t od_claim_app_link_id(bool verify) { CHECK(verify); return link_instance; }
bool od_hal_secret_idle(void) { return idle; }
bool od_claim_app_storage_purge(void) { ++purge_calls; return !purge_fails; }
void od_nfc_reset(void) { }
void od_xfer_reset(void) { }

void od_claim_app_revoke(void)
{
    ++revocations;
    if (!od_sec2_owner_pending()) od_sec2_disconnect();
    od_core_revoke_producers();
}

enum od_secret_status od_hal_secret_lookup(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
    CHECK(idle);
    if (id == OD_HAL_SECRET_MARKER) {
        ++marker_reads;
        if (marker_error != OD_SECRET_OK) return marker_error;
    }
    if (io_failure || (state_io && id == OD_HAL_SECRET_STATE)) return OD_SECRET_IO;
    if (id == OD_HAL_SECRET_KEY && erase_io && g_secret_key_erase_attempted) return OD_SECRET_IO;
    if (!g_secret[id].present) return OD_SECRET_MISSING;
    if (id == OD_HAL_SECRET_STATE && (state_readback || hide_purge)) {
        struct od_sec2_state_rec state = {.key_gen = state_readback};
        od_sec2_os2s_encode(&state, buf);
        return OD_SECRET_OK;
    }
    if (id == OD_HAL_SECRET_KEY && key_readback != OD_SECRET_OK) return key_readback;
    return od_hal_secret_read(id, buf, len) ? OD_SECRET_OK : OD_SECRET_MALFORMED;
}

enum od_secret_status od_hal_secret_put(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
    CHECK(idle);
    idle = false;
    ++puts_count;
    CHECK(id == OD_HAL_SECRET_KEY);
    return od_hal_secret_write(id, buf, len) ? OD_SECRET_OK : OD_SECRET_UNCERTAIN;
}

#include "od_claim_mode.h"
#include "od_factory_reset.h"
#include "od_cfg_policy.h"
#include "od_config.h"
#include "od_hal_nvs.h"
#include "od_hal_reset.h"

static uint32_t reset_cause = OD_HAL_RESET_OTHER;
uint32_t od_hal_reset_cause(void) { return reset_cause; }

static uint8_t config_record[OD_CONFIG_STORE_MAX_RECORD];
static uint32_t config_length;
static bool config_io;
int od_hal_nvs_init(void) { return OD_HAL_NVS_OK; }
int od_hal_nvs_size(uint32_t *len)
{
    *len = config_length;
    return config_length ? OD_HAL_NVS_OK : OD_HAL_NVS_ENOENT;
}
int od_hal_nvs_read(uint32_t offset, void *buf, uint32_t len)
{
    if (config_io || offset > config_length || len > config_length - offset) return OD_HAL_NVS_EIO;
    memcpy(buf, config_record + offset, len);
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_write(const void *record, uint32_t len)
{
    if (len > sizeof config_record) return OD_HAL_NVS_EIO;
    memcpy(config_record, record, len);
    config_length = len;
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_erase(void) { config_length = 0; return OD_HAL_NVS_OK; }

static void legacy_config(bool burned, unsigned copies)
{
    static uint8_t workspace[OD_CONFIG_STORE_MAX_RECORD];
    static struct od_config parsed;
    uint8_t *blob = od_config_store_payload(workspace);
    memset(workspace, 0, sizeof workspace);
    blob[2] = 1;
    unsigned end = 3;
    for (unsigned i = 0; i < copies; ++i) {
        blob[end + 1] = 0x27;
        if (i == copies - 1) memcpy(blob + end + 2, &g_sec, sizeof g_sec);
        end += 2 + sizeof g_sec;
    }
    if (burned) {
        for (unsigned id = OD_CFG_TLV_BURNED_2E; id <= OD_CFG_TLV_BURNED_31; ++id) {
            blob[end + 1] = id;
            end += 2 + od_config_tlv_body_size(id);
        }
    }
    uint16_t crc = od_config_tlv_crc16(od_span_make(blob, end));
    blob[end] = (uint8_t)crc;
    blob[end + 1] = (uint8_t)(crc >> 8);
    CHECK(od_config_parse(&parsed, od_span_make(blob, end + 2), NULL) == OD_CFG_TLV_OK);
    CHECK(parsed.loaded && parsed.security_loaded);
    CHECK(od_config_store_save(workspace, sizeof workspace, blob, end + 2) == OD_CONFIG_STORE_OK);
}

static void test_legacy_storage(void)
{
    CASE("burned packets permit saved owner login on boot and after an idle recheck");
    setup(true);
    legacy_config(true, 1);
    od_security_boot(&g_sec, true, false, NULL);
    CHECK(od_sec2_key_is(MASTER) && sec2c_auth(&C, &BLE) == 0);
    state_io = true;
    od_security_boot(&g_sec, true, false, NULL);
    CHECK(od_sec2_boot_uncertain());
    state_io = false;
    struct od_bc_controller c = {.recheck = true};
    od_bc_storage_pump(&c);
    CHECK(!c.unresolved && od_sec2_key_is(MASTER));
    sec2c_init(&C, MASTER, UID);
    CHECK(sec2c_auth(&C, &BLE) == 0);

    CASE("migration cannot publish a marker on missing or unreadable readback");
    for (unsigned i = 0; i < 2; ++i) {
        setup(false);
        legacy_config(false, 1);
        key_readback = i ? OD_SECRET_IO : OD_SECRET_MISSING;
        od_security_boot(NULL, true, false, NULL);
        CHECK(g_secret[0].present && od_sec2_boot_uncertain() == (i != 0));
        const struct SecurityConfig *sec = NULL;
        bool secrets;
        CHECK(od_cfg_policy_scan_secrets(false, &secrets, &sec));
        CHECK(sec && !sec->reserved[0]);
        key_readback = OD_SECRET_OK;
        c = (struct od_bc_controller){.recheck = true};
        od_bc_storage_pump(&c);
        CHECK(!c.unresolved && od_sec2_key_is(MASTER));
        od_sec2_owner_repair();
        CHECK(g_rest_syncs == 1);
    }

    CASE("failed migration preserves legacy login and the original 0x27 across reboot");
    for (unsigned path = 0; path < 3; ++path) {
        setup(false);
        legacy_config(path == 1, 1);
        g_secret_fail_after = 1;
        if (path == 0) {
            od_security_boot(&g_sec, true, false, NULL);
        } else if (path == 1) {
            state_io = true;
            od_security_boot(&g_sec, true, false, NULL);
            CHECK(od_sec2_boot_uncertain());
            state_io = false;
            c = (struct od_bc_controller){.recheck = true};
            od_bc_storage_pump(&c);
            CHECK(!c.unresolved);
        } else {
            uint8_t encoded[OD_SEC2_OS2K_LEN];
            CHECK(od_sec2_owner_begin(12, MASTER, encoded));
            c = (struct od_bc_controller){.recheck = true, .unresolved_writer = 12};
            od_bc_storage_pump(&c);
            CHECK(!c.unresolved && !od_sec2_owner_pending());
        }
        CHECK(!g_secret[0].present && od_sec2_key_is(MASTER));
        od_sec2_owner_repair();
        CHECK(!g_rest_syncs);
        od_cfg_policy_rest_sync();
        CHECK(od_cfg_policy_clear_store() == OD_CONFIG_STORE_IO);
        const struct SecurityConfig *sec = NULL;
        bool secrets;
        CHECK(od_cfg_policy_scan_secrets(false, &secrets, &sec));
        CHECK(sec && sec->reserved[0] == 0 && sec->encryption_enabled);
        CHECK(sec2c_auth(&C, &BLE) == 0);
        g_secret_fail_after = -1;
        od_security_boot(NULL, true, false, NULL);
        CHECK(od_sec2_key_is(MASTER) && g_secret[0].present);
        CHECK(od_cfg_policy_scan_secrets(false, &secrets, &sec));
        CHECK(sec && sec->reserved[0] == OD_SEC27_AT_REST_SEC2);
        sec2c_init(&C, MASTER, UID);
        CHECK(sec2c_auth(&C, &BLE) == 0);
    }
    config_length = 0;
}

static void legacy_owner(unsigned path, uint16_t floor)
{
    setup(false);
    legacy_config(false, 5);
    g_app_sec = NULL;
    if (path == 2) {
        uint8_t encoded[OD_SEC2_OS2K_LEN];
        CHECK(od_sec2_owner_begin(12, MASTER, encoded));
    }
    if (floor) {
        put_os2s(floor);
        g_secret_fail_after = 0;
    }
    if (path != 2) {
        state_io = path == 1;
        od_security_boot(NULL, true, false, NULL);
        CHECK(od_sec2_boot_uncertain() == state_io);
        state_io = false;
    }
    if (path) {
        struct od_bc_controller c = {.recheck = true, .unresolved_writer = path == 2 ? 12 : 0};
        od_bc_storage_pump(&c);
        CHECK(!c.unresolved && !od_sec2_owner_pending());
    }
    CHECK(od_sec2_key_is(MASTER) && g_secret[0].present == !floor);
    od_cfg_policy_rest_sync();
    CHECK(sec2c_auth(&C, &BLE) == 0);
}

#endif

static unsigned rotate_confirm(uint8_t next[16])
{
    uint8_t p[17] = { OD_SEC2_KEY_ROTATE }, r[256], ctx[24], kconf[16];
    uint16_t rn;
    CHECK(send_sealed(CMD_SEC_KEY, p, 1u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 19u);
    memcpy(next, r + 3, 16);
    memcpy(ctx, UID, 8u);
    memcpy(ctx + 8, C.sid, 16u);
    sec2c_kdf(next, "OD2/k-conf", UID, 8u, kconf);
    p[0] = OD_SEC2_KEY_ROTATE_CONFIRM;
    sec2c_kdf(kconf, "OD2/rotate-c", ctx, sizeof ctx, p + 1);
    return send_sealed(CMD_SEC_KEY, p, sizeof p);
}

#if !OD_CAP_BLE_CLAIM
static void test_publication(void)
{
    const uint8_t release[] = {OD_SEC2_KEY_UNCLAIM, 0xa5, 0x5a};
    uint8_t next[16];
    CASE("boolean key reads confirm owners but cannot confirm erasure");
    for (unsigned i = 0; i < 8; ++i) {
        const bool unclaim = i & 1, applied = i & 2, delayed = i & 4;
        setup(true);
        CHECK(sec2c_auth(&C, &BLE) == 0);
        g_secret_key_uncertain = applied;
        g_secret_key_erase_failed = !applied && unclaim;
        if (!applied && !unclaim) g_secret_fail_after = 0;
        g_secret_key_read_failed = delayed;
        unsigned replies = unclaim ? send_sealed(CMD_SEC_KEY, release, sizeof release)
                                   : rotate_confirm(next);
        const bool unknown = delayed || (applied && unclaim);
        CHECK(replies == !unknown);
        CHECK(od_sec2_boot_uncertain() == unknown);
        CHECK(od_sec2_session_live(&BLE) == (!applied && !delayed));
        od_sec2_disconnect();
        g_secret_key_read_failed = false;
        g_secret_fail_after = -1;
        sec2c_init(&C, applied && !unclaim ? next : MASTER, UID);
        if (applied && unclaim) {
            CHECK(sec2c_auth(&C, &BLE) != 0);
            CHECK(od_sec2_boot_uncertain() && od_sec2_state() == OD_SEC2_LOCKED);
        } else {
            CHECK(sec2c_auth(&C, &BLE) == 0);
            CHECK(!od_sec2_boot_uncertain());
        }
    }
}
#else
static void legacy_rotate(uint8_t next[16], bool success)
{
    uint8_t r[256];
    uint16_t rn;
    unsigned replies = rotate_confirm(next);
    if (!success && g_secret_key_uncertain) {
        CHECK(!replies && od_sec2_boot_uncertain());
        return;
    }
    CHECK(replies == 1u && sec2c_open(&C, f0, n0, r, &rn));
    if (success) {
        CHECK(rn == 3 && r[0] == RESP_ACK && !od_sec2_session_live(NULL));
        od_cfg_policy_rest_sync();
    } else {
        CHECK(rn == 4 && r[3] == OD_SEC_ERR_STORAGE_ERROR && od_sec2_session_live(&BLE));
    }
}

static void expect_retained_boot(void)
{
    struct od_security_boot_report report;
    struct od_sec2_state_rec state;
    od_security_boot(NULL, true, false, &report);
    CHECK(report.state == OD_SEC2_CLAIMED && !report.purged && !purge_calls);
    CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && !(state.flags & OD_SEC2_OS2S_PURGE));
    od_security_boot(NULL, true, false, &report);
    CHECK(!report.purged && !purge_calls);
    sec2c_init(&C, MASTER, UID);
    CHECK(od_sec2_key_is(MASTER) && sec2c_auth(&C, &BLE) == 0);
#if OD_STORE_SLIDESHOW
    expect_preference(&ordered);
    CHECK(!g_slideshow_resets && od_slideshow_sources_clear());
#endif
}

static void prepare_owner_release(uint16_t generation)
{
    setup(false);
    legacy_config(false, 1);
    g_app_sec = NULL;
    put_os2k(OD_SEC2_ORIGIN_CLAIMED, generation, MASTER);
    put_os2s(generation);
    od_security_boot(NULL, true, false, NULL);
    CHECK(sec2c_auth(&C, &BLE) == 0);
    CHECK(od_cfg_policy_scrub());
}

static void release_owner(uint16_t generation)
{
    const uint8_t release[] = {OD_SEC2_KEY_UNCLAIM, 0xa5, 0x5a};
    prepare_owner_release(generation);
    CHECK(send_sealed(CMD_SEC_KEY, release, sizeof release) == 1);
    CHECK(od_sec2_state() == OD_SEC2_UNCLAIMED);
}

/* Power is lost right after the key is erased: the next boot must still know what is owed. */
static void test_release_cut(void)
{
    const uint8_t release[] = {OD_SEC2_KEY_UNCLAIM, 0xa5, 0x5a};
    struct od_security_boot_report report;
    CASE("a release cut short after the key keeps the erasure owed");
    prepare_owner_release(41);
    purge_calls = 0;
    g_secret_fail_after = 1; /* the note lands, the tombstone does not */
    CHECK(send_sealed(CMD_SEC_KEY, release, sizeof release) == 1);
    g_secret_fail_after = -1;
    CHECK(!g_secret[0].present);
    od_security_boot(NULL, true, false, &report);
    CHECK(report.state == OD_SEC2_UNCLAIMED && report.purged && purge_calls == 1);

    prepare_owner_release(41);
    g_secret_fail_after = 0; /* no note, no release */
    CHECK(send_sealed(CMD_SEC_KEY, release, sizeof release) == 1);
    g_secret_fail_after = -1;
    CHECK(g_secret[0].present && od_sec2_state() == OD_SEC2_CLAIMED);
}

static void test_reclaim_purge(void)
{
    const uint16_t generations[] = {41, UINT16_MAX - 2, UINT16_MAX};
    const uint8_t release[] = {OD_SEC2_KEY_UNCLAIM, 0xa5, 0x5a};
    uint8_t next[16];
    memcpy(next, MASTER, sizeof next);
    next[0] ^= 1;
#if OD_PURGE_REWRITES_STORAGE
    const uint8_t status[] = {0, CMD_SEC_STATUS};
    const uint8_t start[16] = {0, CMD_BLE_CLAIM_V2, OD_BLE_CLAIM_KIND_START, 0x80, 1};
    CASE("purge intent survives a lost tombstone without locking a surviving owner");
    for (unsigned cut = 0; cut < 3; ++cut) {
        struct od_security_boot_report report;
        struct od_sec2_state_rec state;
        uint8_t reply[256];
        uint16_t len;
        prepare_owner_release(41);
        purge_calls = 0;
        g_secret_fail_after = cut == 0 ? 0 : 1;
        state_readback = cut == 1 ? 41 : 0;  /* same generation, missing PURGE */
        CHECK(send_sealed(CMD_SEC_KEY, release, sizeof release) == 1);
        CHECK(sec2c_open(&C, f0, n0, reply, &len));
        g_secret_fail_after = -1;
        state_readback = 0;
        CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.key_gen == 41);
        CHECK(!!(state.flags & OD_SEC2_OS2S_PURGE) == (cut != 0));
        CHECK(od_sec2_restart_due() == (cut == 2));
        od_security_boot(NULL, true, false, &report);
        if (cut < 2) {
            CHECK(len == 4 && reply[3] == OD_SEC_ERR_STORAGE_ERROR);
            CHECK(!purge_calls && od_sec2_key_is(MASTER));
            sec2c_init(&C, MASTER, UID);
            CHECK(sec2c_auth(&C, &BLE) == 0);
        } else {
            CHECK(len == 3 && reply[0] == RESP_ACK);
            CHECK(purge_calls == 1 && report.purged && report.state == OD_SEC2_UNCLAIMED);
        }
    }
    CASE("boot history preserves purge when erase lands but reports failure");
    prepare_owner_release(41);
    g_secret_key_uncertain = true;
    CHECK(send_sealed(CMD_SEC_KEY, release, sizeof release) == 1);
    g_secret_key_uncertain = false;
    CHECK(!g_secret[0].present);
    struct od_sec2_state_rec history;
    od_sec2_os2s_get(&history, NULL);
    CHECK(od_sec2_os2s_put(history.flags, 1));
    purge_calls = 0;
    od_security_boot(NULL, true, false, NULL);
    CHECK(purge_calls == 1 && od_sec2_state() == OD_SEC2_UNCLAIMED);

    CASE("erase-and-restore purge must finish before reclaim");
    for (unsigned i = 0; i < sizeof generations / sizeof generations[0]; ++i) {
        for (unsigned cut = 0; cut < 5; ++cut) {
            struct od_security_boot_report report;
            struct od_sec2_records records;
            release_owner(generations[i]);
            CHECK(send(&BLE, status, sizeof status) == 1 && f0[18] == OD_BLE_CLAIM_REASON_BUSY);
            CHECK(send(&BLE, start, sizeof start) == 1 && f0[4] == OD_BLE_CLAIM_REASON_BUSY);
            CHECK(!od_sec2_owner_begin(42, next, records.key));
            purge_calls = 0;
            if (cut == 4) {
                /* Upgrade with a new owner already published before the purge. */
                put_os2k(OD_SEC2_ORIGIN_CLAIMED, (uint16_t)(generations[i] + 2), next);
            } else {
                purge_fails = true;
                od_security_boot(NULL, true, false, &report);
                CHECK(purge_calls == 1 && !report.purged && !od_sec2_owner_begin(42, next, records.key));
                CHECK(!od_sec2_restart_due());   /* a purge that fails must not restart for ever */
                purge_fails = false;
                g_secret_fail_after = 0;
                od_security_boot(NULL, true, false, &report);
                CHECK(purge_calls == 2 && !od_sec2_owner_begin(42, next, records.key));
                g_secret_fail_after = -1;

                /* After erase, either record may be restored first. */
                if (!(cut & 1)) config_length = 0;
                if (!(cut & 2)) g_secret[OD_HAL_SECRET_STATE].present = false;
                od_security_boot(NULL, config_length != 0, false, &report);
                CHECK(report.purged == !!(cut & 2));
                CHECK(od_sec2_owner_begin(42, next, records.key));
                CHECK(od_hal_secret_write(OD_HAL_SECRET_KEY, records.key, sizeof records.key));
                CHECK(od_sec2_owner_read(&records));
                CHECK(od_sec2_owner_settle(42, &records, NULL, false).durable);
                purge_calls = 0;
            }
            od_security_boot(NULL, config_length != 0, false, &report);
            CHECK(!purge_calls && !report.purged && od_sec2_key_is(next));
            sec2c_init(&C, next, UID);
            CHECK(sec2c_auth(&C, &BLE) == 0);
        }
    }
#else
    CASE("a completed release still purges after a new owner claims before reboot");
    for (unsigned i = 0; i < sizeof generations / sizeof generations[0]; ++i) {
        for (unsigned repaired = 0; repaired < 2; ++repaired) {
            struct od_security_boot_report report;
            struct od_sec2_records records;
            struct od_sec2_state_rec state;
            release_owner(generations[i]);
            CHECK(od_sec2_owner_begin(42, next, records.key));
            CHECK(od_hal_secret_write(OD_HAL_SECRET_KEY, records.key, sizeof records.key));
            CHECK(od_sec2_owner_read(&records));
            CHECK(od_sec2_owner_settle(42, &records, NULL, false).durable);
            if (repaired) od_sec2_owner_repair();
            purge_calls = 0;
            purge_fails = true;
            od_security_boot(NULL, true, false, &report);
            CHECK(purge_calls == 1 && !report.purged && od_sec2_key_is(next));
            CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && (state.flags & OD_SEC2_OS2S_PURGE));
            purge_fails = false;
            od_security_boot(NULL, true, false, &report);
            CHECK(purge_calls == 2 && report.purged && report.state == OD_SEC2_CLAIMED);
            od_security_boot(NULL, true, false, &report);
            CHECK(purge_calls == 2 && !report.purged);
            sec2c_init(&C, next, UID);
            CHECK(od_sec2_key_is(next) && sec2c_auth(&C, &BLE) == 0);
        }
    }
#endif

    CASE("pending purge allows wrap and favors a surviving owner after interruption");
    for (unsigned unclaim = 0; unclaim < 2; ++unclaim) {
        for (unsigned cut = 0; cut < 2; ++cut) {
            struct od_security_boot_report report;
            struct od_sec2_state_rec state;
            setup(false);
            legacy_config(false, 1);
            g_app_sec = NULL;
            put_os2k(OD_SEC2_ORIGIN_CLAIMED, UINT16_MAX, MASTER);
            put_os2s(UINT16_MAX);
            od_security_boot(NULL, true, false, NULL);
            CHECK(od_sec2_os2s_put(OD_SEC2_OS2S_PURGE, 0));
            CHECK(sec2c_auth(&C, &BLE) == 0);
            purge_calls = 0;
            if (unclaim) {
                g_scrub_ok = !cut;
                if (!cut) CHECK(od_cfg_policy_scrub());
                CHECK(send_sealed(CMD_SEC_KEY, release, sizeof release) == 1);
                CHECK((od_sec2_state() == OD_SEC2_UNCLAIMED) == !cut);
                g_scrub_ok = true;
            } else {
                if (cut) g_secret_fail_after = 1;
                legacy_rotate(next, !cut);
            }
            CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.key_gen == 0 &&
                  (state.flags & OD_SEC2_OS2S_PURGE));
            g_secret_fail_after = cut ? 0 : -1;
            od_security_boot(NULL, true, false, &report);
#if OD_PURGE_REWRITES_STORAGE
            CHECK(report.purged == (!cut && unclaim) && purge_calls == (!cut && unclaim));
#else
            CHECK(report.purged == !cut && purge_calls == !cut);
#endif
            if (cut) {
                CHECK(od_sec2_key_is(MASTER));
                g_secret_fail_after = -1;
                od_security_boot(NULL, true, false, &report);
                CHECK(!purge_calls && od_sec2_key_is(MASTER));
            } else if (!unclaim) {
                CHECK(od_sec2_key_is(next));
            }
        }
    }
    config_length = 0;
}

static void test_key_readback(void)
{
    const uint8_t release[] = {OD_SEC2_KEY_UNCLAIM, 0xa5, 0x5a};
    uint8_t next[16];
    CASE("failed key operations settle against storage before continuing a session");
    for (unsigned i = 0; i < 12; ++i) {
        const bool unclaim = i & 1, applied = i & 2;
        const bool delayed = i >= 4, cold_boot = i >= 8;
        const uint8_t sub = unclaim ? OD_SEC2_KEY_UNCLAIM : OD_SEC2_KEY_ROTATE_CONFIRM;
        const uint8_t ack[] = {RESP_ACK, CMD_SEC_KEY, sub};
        const uint8_t nack[] = {RESP_NACK, CMD_SEC_KEY, sub, OD_SEC_ERR_STORAGE_ERROR};
        setup(false);
        legacy_config(false, 1);
        g_app_sec = NULL;
        put_os2k(OD_SEC2_ORIGIN_CLAIMED, 41, MASTER);
        put_os2s(41);
        od_security_boot(NULL, false, false, NULL);
        CHECK(sec2c_auth(&C, &BLE) == 0);
        if (unclaim) CHECK(od_cfg_policy_scrub());
        else {
            g_app_sec = &g_sec;
            g_sec.flags |= OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN;
        }
        g_key_screen = 0;
        g_secret_key_uncertain = applied;
        g_secret_key_erase_failed = !applied && unclaim;
        if (!applied && !unclaim) g_secret_fail_after = 0;
        erase_io = delayed && unclaim;
        io_failure = delayed && !unclaim;
        unsigned replies = unclaim ? send_sealed(CMD_SEC_KEY, release, sizeof release)
                                   : rotate_confirm(next);
        CHECK(replies == !delayed);
        CHECK(od_sec2_session_live(&BLE) == (!applied && !delayed));
        CHECK(od_sec2_boot_uncertain() == delayed);
        if (delayed) {
            CHECK(od_sec2_state() == OD_SEC2_LOCKED && !od_sec2_os2s_put(0, 1));
        } else {
            CHECK(applied ? reply_is(ack, sizeof ack) : reply_is(nack, sizeof nack));
        }
        od_sec2_disconnect();
        g_secret_key_uncertain = g_secret_key_erase_failed = erase_io = io_failure = false;
        g_secret_fail_after = -1;
        if (!cold_boot) {
            if (delayed && unclaim) {
                struct od_sec2_records records = {.key_status = OD_SECRET_MALFORMED,
                                                   .state_status = OD_SECRET_MISSING};
                CHECK(!od_sec2_owner_refresh(&records, NULL, false));
                records.key_status = OD_SECRET_OK; /* wrong magic */
                CHECK(!od_sec2_owner_refresh(&records, NULL, false));
                CHECK(od_sec2_boot_uncertain() && od_sec2_state() == OD_SEC2_LOCKED);
                if (applied) {
                    g_secret_fail_after = 0;
                    struct od_bc_controller retry = {.recheck = true};
                    od_bc_storage_pump(&retry);
                    CHECK(od_sec2_boot_uncertain() && od_sec2_state() == OD_SEC2_LOCKED);
                    CHECK(!od_sec2_os2s_put(0, 1));
                    g_secret_fail_after = -1;
                }
            }
            if (delayed) {
                struct od_bc_controller c = {.recheck = true};
                od_bc_storage_pump(&c);
                od_sec2_owner_repair();
            }
            CHECK(!od_sec2_boot_uncertain());
            struct od_sec2_state_rec state;
            CHECK(od_sec2_os2s_decode(g_secret[1].data, &state));
            CHECK(g_key_screen == (applied && !unclaim));
            CHECK(state.key_gen == (applied ? 42 : 41));
            CHECK(!!(state.flags & OD_SEC2_OS2S_PURGE) == unclaim);
#if OD_PURGE_REWRITES_STORAGE
            CHECK(od_sec2_restart_due() == (applied && unclaim));
#endif
            CHECK(od_sec2_state() == (applied && unclaim ? OD_SEC2_UNCLAIMED : OD_SEC2_CLAIMED));
        }
        struct od_security_boot_report report;
        od_security_boot(NULL, false, false, &report);
#if OD_PURGE_REWRITES_STORAGE
        if (!cold_boot) CHECK(report.purged == (applied && unclaim));
#else
        if (!cold_boot) CHECK(report.purged == unclaim); /* it can purge around an owner */
#endif
        if (applied && unclaim) {
            CHECK(report.state == OD_SEC2_UNCLAIMED && !g_secret[0].present);
        } else {
            sec2c_init(&C, applied ? next : MASTER, UID);
            CHECK(sec2c_auth(&C, &BLE) == 0);
        }
    }
}

static void test_legacy_duplicates(void)
{
    uint8_t next[16];
    struct od_sec2_state_rec state;
    struct od_sec2_key_rec key;
    CASE("rotation retires every legacy singleton across boot, recheck and detached settlement");
    for (unsigned path = 0; path < 3; ++path) {
        legacy_owner(path, 0);
        legacy_rotate(next, true);
        uint8_t kv1[16];
        CHECK(od_sec2_k_v1(kv1) && memcmp(kv1, MASTER, 16) != 0);
        for (unsigned i = 0; i < 5; ++i) {
            const uint8_t *body = od_config_store_payload(config_record) + 5 + 66 * i;
            CHECK(body[21] == OD_SEC27_AT_REST_SEC2 && memcmp(body + 1, kv1, 16) == 0);
        }
        if (path == 0) g_secret[0].present = false;
        else g_secret[0].data[27] ^= 1;
        od_security_boot(NULL, true, false, NULL);
        CHECK(od_sec2_state() == OD_SEC2_LOCKED && !od_sec2_boot_uncertain());
        CHECK(!od_sec2_key_is(MASTER));
    }

    CASE("rotation survives an incomplete floor migration and a lost secondary write");
    for (unsigned path = 0; path < 3; ++path) {
        for (unsigned wrap = 0; wrap < 2; ++wrap) {
            const uint16_t floor = wrap ? UINT16_MAX : 41;
            const uint16_t gen = wrap ? 0 : 42;
            legacy_owner(path, floor);
            bool valid;
            od_sec2_os2s_get(&state, &valid);
            CHECK(valid && state.key_gen == floor);
            g_secret_fail_after = wrap ? 2 : 1;
            legacy_rotate(next, true);
            CHECK(od_sec2_os2k_decode(g_secret[0].data, &key) && key.gen == gen);
            CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.key_gen == (wrap ? 0 : 41));
            g_secret_fail_after = -1;
            od_security_boot(NULL, true, false, NULL);
            sec2c_init(&C, next, UID);
            CHECK(od_sec2_key_is(next) && sec2c_auth(&C, &BLE) == 0);
        }
    }

    CASE("wrap cannot acknowledge a cached floor, failed floor or failed key");
    for (unsigned cut = 0; cut < 3; ++cut) {
        legacy_owner(0, UINT16_MAX);
        g_secret_fail_after = cut;
        if (cut == 2) state_readback = UINT16_MAX;
        legacy_rotate(next, false);
        CHECK(!g_secret[0].present && od_sec2_key_is(MASTER));
        state_readback = 0;
        g_secret_fail_after = -1;
        if (cut == 1) {
            CHECK(od_sec2_os2s_put(0, 1));
            CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.key_gen == 0);
        }
        od_security_boot(NULL, true, false, NULL);
        sec2c_init(&C, MASTER, UID);
        CHECK(od_sec2_key_is(MASTER) && sec2c_auth(&C, &BLE) == 0);
    }

    CASE("published wrap survives a reported failure, history persistence and reboot");
    for (unsigned release = 0; release < 2; ++release) {
        enum { IMMEDIATE, RECHECK, COLD_BOOT, RETAINED, SCRUB_FAILED };
        for (unsigned path = IMMEDIATE; path <= (release ? SCRUB_FAILED : RECHECK); ++path) {
            const bool delayed = path != IMMEDIATE;
            struct od_security_boot_report report;
            if (release) {
                setup(false);
                legacy_config(false, 5);
                g_app_sec = NULL;
                put_os2k(OD_SEC2_ORIGIN_CLAIMED, UINT16_MAX, MASTER);
                put_os2s(UINT16_MAX);
                od_security_boot(NULL, false, false, NULL);
                CHECK(sec2c_auth(&C, &BLE) == 0);
            } else {
                legacy_owner(0, UINT16_MAX);
                g_secret_fail_after = -1;
            }
            purge_calls = 0;
            g_secret_key_uncertain = true;
            if (release) {
                uint8_t p[] = { OD_SEC2_KEY_UNCLAIM, 0xa5, 0x5a }, r[256];
                uint16_t rn;
#if OD_STORE_SLIDESHOW
                CHECK(od_slideshow_sources_set(&ordered) == 0);
                g_slideshow_resets = 0;
#endif
                hide_purge = true;
                CHECK(send_sealed(CMD_SEC_KEY, p, sizeof p) == 1);
                CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 4 && r[3] == OD_SEC_ERR_STORAGE_ERROR);
                CHECK(g_secret[0].present && od_sec2_session_live(&BLE));
                hide_purge = false;
                if (path == SCRUB_FAILED) {
                    g_scrub_ok = false;
                    CHECK(send_sealed(CMD_SEC_KEY, p, sizeof p) == 1);
                    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 4 && r[3] == OD_SEC_ERR_STORAGE_ERROR);
                    CHECK(g_secret[0].present && od_sec2_session_live(&BLE));
                    g_scrub_ok = true;
                    g_secret_key_uncertain = false;
                    key_readback = OD_SECRET_MALFORMED;
                    od_security_boot(NULL, true, false, &report);
                    CHECK(report.state == OD_SEC2_LOCKED && !report.purged && !purge_calls);
                    key_readback = OD_SECRET_OK;
                    expect_retained_boot();
                    continue;
                }
                CHECK(od_cfg_policy_scrub());
                erase_io = delayed;
                CHECK(send_sealed(CMD_SEC_KEY, p, sizeof p) == !delayed);
                if (!delayed) CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 3 && r[0] == RESP_ACK);
                CHECK(!g_secret[0].present);
            } else {
                if (delayed) key_readback = OD_SECRET_IO;
                legacy_rotate(next, !delayed);
            }
            g_secret_key_uncertain = false;
            erase_io = false;
            CHECK(!od_sec2_session_live(NULL) && !od_sec2_key_is(MASTER));
            CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.key_gen == 0);
            CHECK(!!(state.flags & OD_SEC2_OS2S_PURGE) == release);
            if (delayed) {
                CHECK(od_sec2_state() == OD_SEC2_LOCKED && !od_sec2_os2s_put(0, 1));
#if OD_STORE_SLIDESHOW
                if (release) CHECK(g_slideshow_len && !g_slideshow_resets);
#endif
                if (path == COLD_BOOT) {
                    erase_io = true;
                    od_security_boot(NULL, true, false, &report);
                    CHECK(od_sec2_boot_uncertain() && !report.purged && !purge_calls);
                    CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && (state.flags & OD_SEC2_OS2S_PURGE));
                    erase_io = false;
                    od_security_boot(NULL, true, false, &report);
                    CHECK(report.purged && purge_calls == 1 && report.state == OD_SEC2_UNCLAIMED);
#if OD_STORE_SLIDESHOW
                    CHECK(!g_slideshow_len && !g_slideshow_resets);
#endif
                    continue;
                }
                if (path == RETAINED) put_os2k(OD_SEC2_ORIGIN_CLAIMED, UINT16_MAX, MASTER);
                key_readback = OD_SECRET_OK;
                struct od_bc_controller c = {.recheck = true};
                od_bc_storage_pump(&c);
                CHECK(!od_sec2_boot_uncertain());
                if (path == RETAINED) {
                    CHECK(od_sec2_key_is(MASTER));
                    expect_retained_boot();
                    continue;
                }
                if (!release) od_cfg_policy_rest_sync();
            }
#if OD_PURGE_REWRITES_STORAGE
            CHECK(od_sec2_restart_due() == release);
#endif
#if OD_STORE_SLIDESHOW
            if (release) CHECK(!g_slideshow_len && g_slideshow_resets == 1);
#endif
            od_sec2_os2s_get(&state, NULL);
            CHECK(od_sec2_os2s_put(state.flags, 1));
            CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.key_gen == 0 && state.short_boots == 1);
            CHECK(!!(state.flags & OD_SEC2_OS2S_PURGE) == release);
            od_security_boot(NULL, !release, false, &report);
            CHECK(report.purged == release && purge_calls == release);
            CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && !(state.flags & OD_SEC2_OS2S_PURGE));
            if (release) {
                CHECK(od_sec2_state() == OD_SEC2_UNCLAIMED);
            } else {
                sec2c_init(&C, next, UID);
                CHECK(od_sec2_key_is(next) && sec2c_auth(&C, &BLE) == 0);
            }
        }
    }

    CASE("a failed wrapped legacy scrub cannot expose the retained owner to purge");
    legacy_owner(0, UINT16_MAX);
    g_secret_fail_after = -1;
    g_scrub_ok = false;
    purge_calls = 0;
    const uint8_t unclaim[] = { OD_SEC2_KEY_UNCLAIM, 0xa5, 0x5a };
    CHECK(send_sealed(CMD_SEC_KEY, unclaim, sizeof unclaim) == 1);
    CHECK(od_sec2_session_live(&BLE) && !g_secret[0].present);
    g_scrub_ok = true;
    for (unsigned pass = 0; pass < 3; ++pass) {
        g_secret_fail_after = pass ? -1 : 0;
        od_security_boot(NULL, true, false, NULL);
        CHECK(!purge_calls && od_sec2_key_is(MASTER));
    }

    CASE("authenticated release advances the surviving floor before a new boot");
    for (unsigned wrap = 0; wrap < 2; ++wrap) {
        legacy_owner(1, wrap ? UINT16_MAX : 41);
        uint8_t release[] = { OD_SEC2_KEY_UNCLAIM, 0xa5, 0x5a };
        if (wrap) {
            CHECK(send_sealed(CMD_SEC_KEY, release, sizeof release) == 1);
            CHECK(od_sec2_key_is(MASTER) && od_sec2_session_live(&BLE));
        }
        g_secret_fail_after = -1;
        CHECK(send_sealed(CMD_SEC_KEY, release, sizeof release) == 1);
        CHECK(od_sec2_state() == OD_SEC2_UNCLAIMED);
        CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.key_gen == (wrap ? 0 : 42));
        CHECK(od_cfg_policy_scrub());
        od_security_boot(NULL, false, false, NULL);
        CHECK(od_sec2_state() == OD_SEC2_UNCLAIMED);
    }

    CASE("a cached generation-one write cannot publish below the durable floor");
    setup(false);
    legacy_config(false, 1);
    put_os2s(41);
    state_readback = 41;
    od_security_boot(NULL, true, false, NULL);
    CHECK(!g_secret[0].present && od_sec2_key_is(MASTER) && !od_sec2_boot_uncertain());
    state_readback = 0;
    CHECK(od_sec2_os2s_put(0, 1));
    CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.key_gen == 41);
    config_length = 0;
}

static void test_recovery_rows(void)
{
    CASE("boot and idle evaluation apply the same legacy restrictions");
    for (unsigned row = 0; row < 6; ++row) {
        for (unsigned retry = 0; retry < 2; ++retry) {
            fake_reset();
            g_app_sec = NULL;
            put_os2k(OD_SEC2_ORIGIN_CLAIMED, 42, MASTER);
            g_secret[0].data[8] ^= 1;
            if (row == 1 || row == 2 || row == 3) {
                struct od_sec2_state_rec state = {.key_gen = 41,
                    .flags = row == 3 ? OD_SEC2_OS2S_LEGACY_SECRETS : 0};
                put_os2s(41);
                od_sec2_os2s_encode(&state, g_secret[1].data);
                if (row == 1) g_secret[1].data[15] ^= 1;
            }
            if (row >= 4) {
                sec_init(0u);
                if (row == 4) g_sec.reserved[0] = OD_SEC27_AT_REST_SEC2;
                g_app_sec = &g_sec;
            }
            idle = !retry;
            (void)od_sec2_boot_ex(g_app_sec, true);
            if (retry) {
                CHECK(od_sec2_boot_uncertain());
                idle = true;
                struct od_sec2_records records;
                CHECK(od_sec2_owner_read(&records));
                CHECK(od_sec2_owner_refresh(&records, g_app_sec, true));
                CHECK(!od_sec2_boot_uncertain());
            }
            if (row == 2 || row == 4) {
                CHECK(od_sec2_state() == OD_SEC2_LOCKED);
            } else if (row == 5) {
                struct od_sec2_key_rec key;
                CHECK(od_sec2_key_is(MASTER));
                CHECK(od_sec2_os2k_decode(g_secret[0].data, &key) && key.origin == OD_SEC2_ORIGIN_LEGACY);
            } else {
                struct od_sec2_state_rec state;
                CHECK(od_sec2_legacy_secrets());
                CHECK(od_sec2_os2s_decode(g_secret[1].data, &state));
                CHECK(state.key_gen == (row == 3 ? 41 : 0));
                CHECK(state.flags & OD_SEC2_OS2S_LEGACY_SECRETS);
            }
        }
    }
    CASE("a failed scan blocks even with an otherwise empty store");
    fake_reset();
    g_app_sec = NULL;
    scan_failure = true;
    CHECK(od_sec2_boot_checked(NULL, NULL) == OD_SEC2_LOCKED);
    struct od_bc_controller c = {.recheck = true};
    od_bc_storage_pump(&c);
    CHECK(c.unresolved && od_sec2_boot_uncertain());
    scan_failure = false;
    c.recheck = true;
    od_bc_storage_pump(&c);
    CHECK(!c.unresolved && od_sec2_state() == OD_SEC2_UNCLAIMED);
    g_secret_fail_after = 0;
    CHECK(od_sec2_boot_ex(NULL, true) == OD_SEC2_UNCLAIMED && od_sec2_legacy_secrets());
}

static void test_undecided_power_cycles(void)
{
    struct od_security_boot_report report;
    struct od_sec2_state_rec state;

    CASE("damaged settings keep a display locked until five cycles, even without usable history");
    setup(false);
    g_app_sec = NULL;
    reset_cause = OD_HAL_RESET_POWER_ON;
    for (unsigned i = 0; i < 4; ++i) {
        legacy_config(false, 1);
        config_record[OD_CONFIG_STORE_HEADER_SIZE] ^= 1;
        put_os2s(41);
        if (i == 1) g_secret[1].present = false;
        if (i == 2) g_secret[1].data[15] ^= 1;
        if (i == 3) g_secret[1].len--;
        for (unsigned cycle = 0; cycle < 4; ++cycle) {
            g_now_ms = 0;
            od_security_boot(NULL, false, false, &report);
            CHECK(report.state == OD_SEC2_LOCKED && od_sec2_boot_uncertain() && config_length);
            g_now_ms = OD_CM_T_ARM_MS;
            od_claim_mode_tick();
            CHECK(od_sec2_os2s_decode(g_secret[1].data, &state));
            CHECK(state.short_boots == cycle + 1 && state.key_gen == (i ? 0 : 41) && !state.flags);
        }
        od_security_boot(NULL, false, false, &report);
        CHECK(report.pattern == OD_PATTERN_FACTORY_RESET && !config_length);
    }
    reset_cause = OD_HAL_RESET_SOFTWARE;
    od_security_boot(NULL, false, false, &report);
    CHECK(report.state == OD_SEC2_UNCLAIMED && !od_sec2_boot_uncertain());

    CASE("an on-period of 10 s ends the count while the owner is undecided");
    legacy_config(false, 1);
    config_record[OD_CONFIG_STORE_HEADER_SIZE] ^= 1;
    reset_cause = OD_HAL_RESET_POWER_ON;
    g_now_ms = 0;
    od_security_boot(NULL, false, false, &report);
    CHECK(od_sec2_boot_uncertain());
    for (unsigned i = 0; i < 2; ++i) {
        g_now_ms = i ? OD_CM_T_CLEAR_MS : OD_CM_T_ARM_MS;
        od_claim_mode_tick();
        CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.short_boots == !i);
    }

    CASE("incomplete storage lookups cannot initialize history");
    legacy_config(false, 1);
    config_record[OD_CONFIG_STORE_HEADER_SIZE] ^= 1;
    for (unsigned i = 0; i < 4; ++i) {
        put_os2s(41);
        g_secret[1].present = state_io = i == 0;
        config_io = i == 1;
        scan_failure = i == 2;
        erase_io = i == 3;
        g_now_ms = 0;
        od_security_boot(NULL, false, false, &report);
        CHECK(od_sec2_boot_uncertain());
        g_secret_writes = 0;
        g_now_ms = OD_CM_T_ARM_MS;
        od_claim_mode_tick();
        CHECK(!g_secret_writes);
        state_io = config_io = scan_failure = erase_io = false;
    }

    CASE("an unknown legacy packet leaves absent history untouched for compatible firmware");
    uint8_t blob[] = {0, 0, 1, 0, 0x7f, 0, 0};
    uint8_t work[OD_CONFIG_STORE_HEADER_SIZE + sizeof blob];
    CHECK(od_config_store_save(work, sizeof work, blob, sizeof blob) == OD_CONFIG_STORE_OK);
    g_now_ms = 0;
    od_security_boot(NULL, true, false, &report);
    CHECK(report.state == OD_SEC2_LOCKED && od_sec2_boot_uncertain());
    g_now_ms = OD_CM_T_ARM_MS;
    od_claim_mode_tick();
    CHECK(!g_secret[1].present);

    CASE("five power cycles erase a display that cannot read its key, unless its settings forbid it");
    for (unsigned forbidden = 0; forbidden < 2; ++forbidden) {
        setup(true);
        if (forbidden) g_sec.flags |= OD_SECURITY_FLAG_NO_RESET_PATTERN;
        legacy_config(false, 1);
        key_readback = OD_SECRET_IO;
        for (unsigned cycle = 0; cycle < 5; ++cycle) {
            CHECK(g_secret[0].present);
            g_now_ms = 0;
            od_security_boot(&g_sec, true, false, &report);
            CHECK(cycle == 4 || (report.state == OD_SEC2_LOCKED && od_sec2_boot_uncertain()));
            g_now_ms = OD_CM_T_ARM_MS;
            od_claim_mode_tick();
        }
        CHECK(g_secret[0].present == forbidden);
        key_readback = OD_SECRET_OK;
    }

    CASE("a key from firmware 2.x that cannot be read back: this start counts too");
    setup(false);
    legacy_config(false, 1);
    key_readback = OD_SECRET_IO;
    g_now_ms = 0;
    od_security_boot(&g_sec, true, false, &report);
    CHECK(od_sec2_boot_uncertain() && g_secret[0].present);
    g_now_ms = OD_CM_T_ARM_MS;
    od_claim_mode_tick();
    CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.short_boots == 1);
    key_readback = OD_SECRET_OK;
    od_claim_mode_test_reset();
    reset_cause = OD_HAL_RESET_OTHER;
    config_length = 0;
}

static void test_reset_marker(void)
{
    struct od_security_boot_report report;
    struct od_sec2_records records;
    const struct od_fr_marker marker = { .stage = OD_FR_STAGE_ERASE_REST };
    uint8_t encoded[OD_FR_OS2R_LEN];

    CASE("a long boot with a marker I/O error interrupts the reset pattern");
    setup(false);
    put_os2s(41);
    reset_cause = OD_HAL_RESET_POWER_ON;
    for (int i = 0; i < 3; ++i) {
        g_now_ms = 0;
        od_security_boot(NULL, false, false, &report);
        g_now_ms = OD_CM_T_ARM_MS;
        od_claim_mode_tick();
    }
    struct od_sec2_state_rec state;
    CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.short_boots == 3);
    state.flags = OD_SEC2_OS2S_MIGRATED;
    od_sec2_os2s_encode(&state, g_secret[1].data);
    marker_error = OD_SECRET_IO;
    state_io = true;
    g_now_ms = 0;
    od_security_boot(NULL, false, false, &report);
    CHECK(report.reset_locked && report.short_boots == 3);
    marker_error = OD_SECRET_OK;
    state_io = false;
    g_now_ms = 30000;
    od_claim_mode_tick();
    CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && !state.short_boots);
    CHECK(state.key_gen == 41 && state.flags == OD_SEC2_OS2S_MIGRATED);
    g_now_ms = 0;
    od_security_boot(NULL, false, false, &report);
    g_now_ms = OD_CM_T_ARM_MS;
    od_claim_mode_tick();
    g_now_ms = 0;
    od_security_boot(NULL, false, false, &report);
    CHECK(report.pattern == OD_PATTERN_COUNTING && report.short_boots == 1);
    reset_cause = OD_HAL_RESET_OTHER;

    CASE("a corrupt marker allows fresh history only on confirmed OS2S absence");
    setup(false);
    g_sec.flags = OD_SECURITY_FLAG_NO_RESET_PATTERN;
    memset(encoded, 0, sizeof encoded);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, encoded, sizeof encoded));
    reset_cause = OD_HAL_RESET_POWER_ON;
    for (unsigned i = 0; i <= OD_FR_PATTERN_SHORT_BOOTS; ++i) {
        state_io = i == 0;
        g_now_ms = 0;
        od_security_boot(&g_sec, true, false, &report);
        CHECK(report.reset_locked && report.state == OD_SEC2_LOCKED);
        g_now_ms = OD_CM_T_ARM_MS;
        od_claim_mode_tick();
        if (state_io) {
            CHECK(!g_secret[OD_HAL_SECRET_STATE].present);
        } else {
            CHECK(od_sec2_os2s_decode(g_secret[OD_HAL_SECRET_STATE].data, &state));
            CHECK(state.short_boots == i && !state.flags && !state.key_gen);
        }
    }
    od_security_boot(&g_sec, true, false, &report);
    CHECK(report.pattern == OD_PATTERN_FACTORY_RESET && !g_secret[OD_HAL_SECRET_MARKER].present);
    reset_cause = OD_HAL_RESET_OTHER;

    CASE("a failed reset lookup fences ownership even after storage recovers");
    setup(false);
    od_fr_marker_encode(&marker, encoded);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, encoded, sizeof encoded));
    const enum od_secret_status failures[] = {OD_SECRET_IO, OD_SECRET_UNCERTAIN, OD_SECRET_MALFORMED};
    for (unsigned i = 0; i < sizeof failures / sizeof failures[0]; ++i) {
        marker_reads = 0;
        marker_error = failures[i];
        od_security_boot(NULL, false, false, &report);
        marker_error = OD_SECRET_OK;
        CHECK(marker_reads == 1 && report.reset_locked && report.state == OD_SEC2_LOCKED);
        CHECK(od_sec2_owner_read(&records));
        CHECK(!od_sec2_owner_refresh(&records, NULL, false));
        CHECK(!od_sec2_owner_begin(5, MASTER, records.key));
        CHECK(g_secret[OD_HAL_SECRET_MARKER].present);
    }

    CASE("resume reads once and finishes before admitting the next owner");
    marker_reads = 0;
    od_security_boot(NULL, false, false, &report);
    CHECK(marker_reads == 1 && !g_secret[OD_HAL_SECRET_MARKER].present);
    od_security_boot(NULL, false, false, &report);
    CHECK(report.state == OD_SEC2_UNCLAIMED);
    CHECK(od_sec2_owner_begin(5, MASTER, records.key));
    CHECK(od_hal_secret_write(OD_HAL_SECRET_KEY, records.key, sizeof records.key));
    CHECK(od_sec2_owner_read(&records));
    CHECK(od_sec2_owner_settle(5, &records, NULL, false).durable);
    od_sec2_owner_repair();
    od_security_boot(NULL, false, false, &report);
    CHECK(report.state == OD_SEC2_CLAIMED && od_sec2_key_is(MASTER));
    config_length = 0;
}

static void test_owner_readback(void)
{
    CASE("installation requires exact durable evidence before secondary writes");
    for (unsigned i = 0; i < 6; ++i) {
        struct od_sec2_records records = {.key_status = OD_SECRET_OK, .state_status = OD_SECRET_IO};
        struct od_sec2_key_rec key;
        uint16_t floor = i == 0 ? 65534 : 41;
        fake_reset();
        put_os2s(floor);
        CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
        idle = false;
        CHECK(!od_sec2_owner_begin(12, MASTER, records.key));
        idle = true;
        CHECK(od_sec2_owner_begin(12, MASTER, records.key));
        CHECK(od_sec2_os2k_decode(records.key, &key) && key.gen == floor + 1);
        CHECK(!od_sec2_owner_settle(12, &records, NULL, false).known);
        CHECK(od_sec2_owner_pending() && !od_sec2_key_is(MASTER));
        CHECK(od_sec2_state() == OD_SEC2_LOCKED && od_sec2_needs_session());
        if (i == 1) key.key[15] ^= 1;
        if (i == 2) key.origin = OD_SEC2_ORIGIN_LEGACY;
        if (i == 3) key.gen++;
        if (i == 4) key.gen = 40;
        od_sec2_os2k_encode(&key, records.key);
        if (i == 5) records.key[27] ^= 1;
        records.state_status = OD_SECRET_OK;
        memcpy(records.state, g_secret[1].data, sizeof records.state);
        g_rest_syncs = 0;
        idle = false;
        CHECK(!od_sec2_owner_settle(12, &records, NULL, false).known);
        idle = true;
        struct od_sec2_evidence result = od_sec2_owner_settle(12, &records, NULL, false);
        CHECK(result.known && result.durable == (i == 0));
        CHECK(!od_sec2_owner_pending() && !g_rest_syncs && !g_secret_writes);
        if (i < 4) {
            CHECK(od_sec2_key_is(key.key));
            CHECK(!od_sec2_os2s_put(0, 1));
            idle = false;
            od_sec2_owner_repair();
            CHECK(!g_rest_syncs && !g_secret_writes);
            idle = true;
            g_secret_fail_after = 0;
            od_sec2_owner_repair();
            od_sec2_owner_repair();
            CHECK(g_rest_syncs == 1 && od_sec2_key_is(key.key));
            g_secret_fail_after = -1;
            CHECK(od_sec2_owner_refresh(&records, NULL, false));
            od_sec2_owner_repair();
            CHECK(g_rest_syncs == 2 && g_secret_writes == 1 && !g_secret[0].present);
        } else {
            CHECK(od_sec2_state() == (i == 4 ? OD_SEC2_LOCKED : OD_SEC2_UNCLAIMED));
        }
    }
}

static void test_history_retry(void)
{
    CASE("a STATE lookup retry clears only history while ownership stays undecided");
    setup(false);
    g_app_sec = NULL;
    reset_cause = OD_HAL_RESET_POWER_ON;
    put_os2s(41);
    struct od_security_boot_report report;
    struct od_sec2_state_rec state = { .key_gen = 41, .flags = OD_SEC2_OS2S_PURGE, .short_boots = 3 };
    od_sec2_os2s_encode(&state, g_secret[1].data);
    state_io = true;
    g_now_ms = 0;
    od_security_boot(NULL, false, false, &report);
    CHECK(report.short_boots == 3 && od_sec2_boot_uncertain());
    g_now_ms = OD_CM_T_CLEAR_MS;
    od_claim_mode_tick();
    CHECK(od_claim_mode_defer_boot_screen());
    state_io = false;
    g_now_ms += od_claim_mode_next_delay_ms();
    od_claim_mode_tick();
    CHECK(!od_claim_mode_defer_boot_screen() && od_sec2_boot_uncertain());
    CHECK(od_sec2_os2s_decode(g_secret[1].data, &state));
    CHECK(!state.short_boots && state.key_gen == 41 && state.flags == OD_SEC2_OS2S_PURGE);
}

static void test_publication(void)
{
    test_legacy_storage();
    test_legacy_duplicates();
    test_key_readback();
    test_release_cut();
    test_reclaim_purge();
    test_recovery_rows();
    test_history_retry();
    test_undecided_power_cycles();
    test_reset_marker();
    test_owner_readback();
    CASE("boot I/O stays blocked until an explicit quiescent pass");
    fake_reset();
    g_app_sec = NULL;
    io_failure = true;
    CHECK(od_sec2_boot(NULL) == OD_SEC2_LOCKED && od_sec2_boot_uncertain());
    struct od_bc_controller boot = {.recheck = true, .recheck_id = 1};
    od_bc_storage_pump(&boot);
    CHECK(boot.unresolved && !boot.recheck && od_sec2_boot_uncertain());
    io_failure = false;
    od_bc_storage_pump(&boot);
    CHECK(od_sec2_boot_uncertain());
    boot.recheck = true;
    ++boot.recheck_id;
    od_bc_storage_pump(&boot);
    CHECK(!boot.unresolved && !od_sec2_boot_uncertain() && od_sec2_state() == OD_SEC2_UNCLAIMED);

    CASE("storage is fenced through host waits, loss and late completion");
    for (unsigned i = 0; i < 7; ++i) {
        struct od_bc_controller c = {0};
        struct od_bc_snapshot s = {.configured = true, .drawable = true};
        struct od_bc_link link = {1, 7};
        fake_reset();
        g_app_sec = NULL;
        CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
        CHECK(od_bc_start(&c, s, link, 0).reason == OD_BC_ELIGIBLE);
        c.challenge.phase = OD_BC_INSTALLING;
        c.challenge.accepted = true;
        c.writer = c.generation;
        link_instance = 7;
        storage_time = 100;
        io_failure = false;
        revocations = puts_count = 0;
        if (i == 1) g_secret_fail_after = 0;
        od_bc_store_owner(&c, MASTER);
        od_bc_store_owner(&c, MASTER);
        CHECK(puts_count == 1 && od_sec2_owner_pending());
        storage_time += 10001;
        od_bc_storage_pump(&c);
        CHECK(c.budget.history[0].outcome == OD_BC_PENDING && revocations == 1);
        if (i == 2) { link_instance++; c.challenge.phase = OD_BC_CLEANUP; }
        if (i == 3) {
            storage_time = 290000;
            c.active = false;
            storage_time = 500000;
        }
        idle = true;
        io_failure = i == 0;
        state_io = i == 5;
        scan_failure = i == 6;   /* a valid key already decides this row */
        od_bc_storage_pump(&c);
        if (io_failure || state_io) {
            CHECK(c.reconciling && c.writer && od_sec2_owner_pending());
            od_bc_storage_pump(&c);
            CHECK(c.unresolved && !c.writer && od_sec2_owner_pending());
            c.active = false;
            c.recheck = true;
            c.recheck_id = 1;
            io_failure = state_io = scan_failure = false;
            od_bc_storage_pump(&c);
            CHECK(!c.unresolved && !c.recheck);
        }
        CHECK(puts_count == 1 && !od_sec2_owner_pending());
        CHECK(od_sec2_key_is(MASTER) == (i != 1));
        CHECK(revocations == 1);
        CHECK(c.budget.history[0].outcome == (i == 1 ? OD_BC_FAILED : OD_BC_DURABLE));
        CHECK(c.challenge.durable == (i == 4 || i == 6));
        scan_failure = false;
    }
}
#endif

#endif

static void test_auth_happy(void)
{
    uint8_t ack[3] = { 0x00u, (uint8_t)CMD_REBOOT, 0x00u };
    uint8_t body[4] = { 1, 2, 3, 4 };
    unsigned frames;

    CASE("saved owner authenticates with whole values");
    setup(true);
    CHECK(sec2c_auth(&C, &BLE) == 0);
    CHECK(od_sec2_session_live(&BLE));
    CHECK(!od_sec2_session_live(&BLE2));
    CHECK(C.timeout_s == 3600u);                  /* 0 means 3600 on 3.0 */
    CHECK((C.dflags & OD_SEC2_DFLAG_KEY_LEGACY) != 0u);
    CHECK((C.dflags & 0xF0u) == 0u);              /* target noise above bit 1 masked off */
    CHECK(!g_ecdh_live);                          /* the ephemeral key is gone */

    CASE("a sealed command runs and its reply is sealed");
    frames = send_sealed(CMD_REBOOT, body, sizeof body);
    CHECK(frames == 1u && g_hook_calls == 1u && g_hook_sealed);
    CHECK(g_hook_body_n == 4u && memcmp(g_hook_body, body, 4u) == 0);
    CHECK(reply_is(ack, sizeof ack));

    CASE("a sealed command with an empty payload");
    frames = send_sealed(CMD_REBOOT, NULL, 0u);
    CHECK(frames == 1u && g_hook_calls == 1u && g_hook_body_n == 0u);

    CASE("HELLO at minimum receive ceiling returns one complete notification");
    {
        uint8_t b[82] = {0}, r[96];
        int n;
        void *k = tp256_new(&b[2]);
        b[0] = 2u;
        b[1] = 85u;
        g_tx_total = 0u;
        n = sec2c_xchg(&C, &BLE, CMD_SEC_AUTH, OD_SEC2_AUTH_HELLO, b, 82u, r, sizeof r);
        CHECK(n == 81);
        CHECK(g_tx_total == 1u);
        tp256_free(k);
    }

    CASE("maximum receive ceiling");
    setup(true);
    C.frag_max = 244u;
    CHECK(sec2c_auth(&C, &BLE) == 0);

    CASE("timeout 1..59 is raised to 60");
    setup(true);
    g_sec.session_timeout_seconds = 5u;
    CHECK(sec2c_auth(&C, &BLE) == 0 && C.timeout_s == 60u);

#if OD_CAP_STORE_INVENTORY
    CASE("session peek reads the live session id and leaves an expired one for the pump");
    {
        uint8_t sid[16], peeked[16];
        uint32_t now, remaining;
        CHECK(od_sec2_session_snapshot(&BLE, sid, &now, &remaining));
        CHECK(od_sec2_session_peek(&BLE, peeked) && memcmp(sid, peeked, 16u) == 0);
        CHECK(!od_sec2_session_peek(&BLE2, peeked));
        g_now_ms += 60000u;
        CHECK(!od_sec2_session_peek(&BLE, peeked));
        CHECK(fake_slot_loaded(0u) && fake_slot_loaded(1u));
        g_now_ms -= 60000u;
        CHECK(od_sec2_session_live(&BLE));
    }
#endif

    CASE("session lifetime: FE once it runs out");
    g_now_ms += 60000u;
    CHECK(send_sealed(CMD_REBOOT, NULL, 0u) == 1u);
    {
        const uint8_t fe[3] = { 0x00u, (uint8_t)CMD_REBOOT, 0xFEu };
        CHECK(plain_is(fe, 3u) && g_hook_calls == 0u);
    }
}

static int hello_with(const uint8_t *qc, uint8_t ver, uint8_t frag_max)
{
    uint8_t b[82], r[96];
    int n;

    b[0] = ver;
    b[1] = frag_max;
    memcpy(&b[2], qc, 64u);
    memset(&b[66], 0x55, 16u);
    n = sec2c_xchg(&C, &BLE, CMD_SEC_AUTH, OD_SEC2_AUTH_HELLO, b, 82u, r, sizeof r);
    return n;
}

static void test_auth_failures(void)
{
    uint8_t qc[64], tag[16];
    void *k;

    CASE("wrong key: AUTH_FAILED, no session");
    setup(true);
    memset(C.k_dev, 0x99, 16u);
    CHECK(sec2c_auth(&C, &BLE) == OD_SEC_ERR_AUTH_FAILED);
    CHECK(!od_sec2_session_live(NULL));
    CHECK(!fake_slot_loaded(0u) && !fake_slot_loaded(1u));

    CASE("unclaimed: NOT_CLAIMED");
    setup(false);
    CHECK(sec2c_auth(&C, &BLE) == OD_SEC_ERR_NOT_CLAIMED);

    CASE("LOCKED: LOCKED");
    fake_reset();
    put_os2k(OD_SEC2_ORIGIN_CLAIMED, 1u, MASTER);
    put_os2s(2u);
    (void)od_sec2_boot(NULL);
    od_txq_reset();
    clear_capture();
    CHECK(sec2c_auth(&C, &BLE) == OD_SEC_ERR_LOCKED);

    CASE("LAN: WRONG_TRANSPORT");
    setup(true);
    CHECK(sec2c_auth(&C, &LAN) == OD_SEC_ERR_WRONG_TRANSPORT);
    CHECK(sec2c_auth(&C, &TLS) == OD_SEC_ERR_WRONG_TRANSPORT);

    CASE("HELLO content: version, frag_max, point");
    setup(true);
    k = tp256_new(qc);
    CHECK(hello_with(qc, 1u, 86u) == -(int)OD_SEC_ERR_MALFORMED);
    CHECK(hello_with(qc, 2u, 84u) == -(int)OD_SEC_ERR_MALFORMED);
    CHECK(hello_with(qc, 2u, 245u) == -(int)OD_SEC_ERR_MALFORMED);
    qc[5] ^= 1u;
    CHECK(hello_with(qc, 2u, 86u) == -(int)OD_SEC_ERR_BAD_POINT);
    CHECK(!g_ecdh_live);
    tp256_free(k);

    CASE("FINISH without HELLO: BAD_STATE");
    setup(true);
    memset(tag, 0, 16u);
    CHECK(sec2c_xchg(&C, &BLE, CMD_SEC_AUTH, OD_SEC2_AUTH_FINISH, tag, 16u, qc, 64u) ==
          -(int)OD_SEC_ERR_BAD_STATE);

    CASE("FINISH from another connection: BAD_STATE");
    setup(true);
    k = tp256_new(qc);
    CHECK(hello_with(qc, 2u, 86u) == 81);
    CHECK(sec2c_xchg(&C, &BLE2, CMD_SEC_AUTH, OD_SEC2_AUTH_FINISH, tag, 16u, qc, 64u) ==
          -(int)OD_SEC_ERR_BAD_STATE);
    tp256_free(k);

    CASE("FINISH after 30 s: EXPIRED");
    setup(true);
    k = tp256_new(qc);
    CHECK(hello_with(qc, 2u, 86u) == 81);
    live_advance(OD_SEC2_HELLO_TO_FINISH_MS + 1u);
    CHECK(sec2c_xchg(&C, &BLE, CMD_SEC_AUTH, OD_SEC2_AUTH_FINISH, tag, 16u, qc, 64u) ==
          -(int)OD_SEC_ERR_EXPIRED);
    CHECK(!fake_slot_loaded(0u));
    tp256_free(k);

    CASE("unknown sub: MALFORMED");
    setup(true);
    CHECK(sec2c_xchg(&C, &BLE, CMD_SEC_AUTH, 0x07u, tag, 16u, qc, 64u) ==
          -(int)OD_SEC_ERR_MALFORMED);

    CASE("every engine failure during HELLO is CRYPTO_ERROR and leaves no key behind");
    {
        int32_t at;
        for (at = 0; at < 14; ++at) {
            setup(true);
            g_force_status = OD_HAL_CRYPTO_ERROR;
            g_force_after = at;
            g_hal_calls = 0u;
            {
                const int rc = sec2c_auth(&C, &BLE);
                CHECK(rc == OD_SEC_ERR_CRYPTO_ERROR || rc == 0);
            }
            CHECK(!g_ecdh_live);
            if (!od_sec2_session_live(NULL)) {
                CHECK(!fake_slot_loaded(0u) && !fake_slot_loaded(1u));
            }
        }
    }

    CASE("a HELLO tears the live session down");
    setup(true);
    CHECK(sec2c_auth(&C, &BLE) == 0);
    k = tp256_new(qc);
    CHECK(hello_with(qc, 2u, 86u) == 81);
    CHECK(!od_sec2_session_live(NULL));
    tp256_free(k);
}

static void test_rate_limit(void)
{
    unsigned i;

    CASE("rate limiter: 10 starts per 60 s");
    setup(true);
    for (i = 0; i < OD_SEC2_RATE_EVENTS; ++i) {
        CHECK(sec2c_auth(&C, &BLE) == 0);
        g_now_ms += 100u;
    }
    CHECK(sec2c_auth(&C, &BLE) == OD_SEC_ERR_RATE_LIMITED);
    g_now_ms += OD_SEC2_RATE_WINDOW_MS;
    CHECK(sec2c_auth(&C, &BLE) == 0);

    CASE("a failed FINISH counts as well");
    setup(true);
    memset(C.k_dev, 0x99, 16u);
    for (i = 0; i < 5u; ++i) {
        CHECK(sec2c_auth(&C, &BLE) == OD_SEC_ERR_AUTH_FAILED);   /* HELLO + bad FINISH: 2 each */
    }
    CHECK(sec2c_auth(&C, &BLE) == OD_SEC_ERR_RATE_LIMITED);
}

static void frag(uint8_t sub, uint8_t fb, const uint8_t *chunk, uint8_t n)
{
    uint8_t f[64];
    f[0] = 0x00u;
    f[1] = (uint8_t)CMD_SEC_AUTH;
    f[2] = sub;
    f[3] = fb;
    if (n != 0u) { memcpy(&f[4], chunk, n); }
    (void)send(&BLE, f, (uint16_t)(4u + n));
}

static void test_whole_auth(void)
{
    uint8_t z[16] = {0};
    const uint8_t mal[] = {0xff, CMD_SEC_AUTH, 1, OD_SEC_ERR_MALFORMED};
    CASE("split and truncated HELLO values cannot accumulate");
    setup(true);
    for (unsigned i = 0; i < 256; ++i) {
        frag(OD_SEC2_AUTH_HELLO, i, z, sizeof z);
        CHECK(plain_is(mal, sizeof mal));
    }
    CASE("ordinary authentication requires both effective limits and negotiated MTU");
    const struct od_sec2_link cases[] = {
        {88, 86, 85}, {89, 85, 85}, {89, 86, 84},
        {247, 244, 0}, {89, 86, 85}, {247, 244, 244}
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        limits = cases[i];
        CHECK(sec2c_auth(&C, &BLE) == (i == 3 ? 1000 : i < 3 ? (int)OD_SEC_ERR_UNSUPPORTED : 0));
    }

    CASE("too short to carry sub and frag");
    {
        uint8_t f[3] = { 0x00u, (uint8_t)CMD_SEC_AUTH, 0x01u };
        const uint8_t m3[4] = { 0xFFu, (uint8_t)CMD_SEC_AUTH, 0x01u, OD_SEC_ERR_MALFORMED };
        (void)send(&BLE, f, 3u);
        CHECK(plain_is(m3, 4u));
        (void)send(&BLE, f, 2u);
        CHECK(n0 == 4u && f0[2] == 0x00u);        /* no sub: reported as 0 (A18.5) */
    }

    CASE("AUTH owns the queue through transport release");
    setup(true);
    {
        const uint8_t finish[20] = {0, CMD_SEC_AUTH, OD_SEC2_AUTH_FINISH, 0x80};
        const uint8_t status[] = {0, CMD_SEC_STATUS};
        CHECK(od_dispatch_frame(&BLE, od_span_make(finish, sizeof finish)) == OD_FRAME_AUTH_CONTROL);
        CHECK(od_dispatch_frame(&BLE, od_span_make(status, sizeof status)) == OD_FRAME_DEFERRED);
        (void)od_txq_process();
        CHECK(od_dispatch_frame(&BLE, od_span_make(status, sizeof status)) == OD_FRAME_DISCOVERY);
        (void)od_txq_process();
    }

    CASE("whole replies under TX back-pressure: every other notification is refused");
    setup(true);
    g_radio_flaky = true;
    CHECK(sec2c_auth(&C, &BLE) == 0);
    CHECK(g_radio_retries >= 4u);
    g_radio_flaky = false;
}

static void test_records_layer(void)
{
    uint8_t f[256], g[256];
    uint16_t n;
    const uint8_t f2[3] = { 0xFFu, (uint8_t)CMD_REBOOT, OD_SEC_NACK_REPLAY };
    const uint8_t f3[3] = { 0xFFu, (uint8_t)CMD_REBOOT, OD_SEC_NACK_INTEGRITY };
    const uint8_t f1[3] = { 0xFFu, (uint8_t)CMD_REBOOT, OD_SEC_NACK_RECORD };
    const uint8_t fe[3] = { 0x00u, (uint8_t)CMD_REBOOT, 0xFEu };
    const uint8_t ok[3] = { 0x00u, (uint8_t)CMD_REBOOT, 0x00u };

    CASE("replay: the same record twice -> F2, sealed, no strike");
    setup(true);
    CHECK(sec2c_auth(&C, &BLE) == 0);
    n = sec2c_seal(&C, CMD_REBOOT, NULL, 0u, f);
    CHECK(send(&BLE, f, n) == 1u && reply_is(ok, 3u));
    CHECK(send(&BLE, f, n) == 1u && reply_is(f2, 3u) && g_hook_calls == 0u);

    CASE("counter 0 and 0xFFFFFFFF -> F2");
    CHECK(send(&BLE, g, sec2c_seal_ctr(&C, CMD_REBOOT, 0u, NULL, 0u, g)) == 1u && reply_is(f2, 3u));
    CHECK(send(&BLE, g, sec2c_seal_ctr(&C, CMD_REBOOT, 0xFFFFFFFFu, NULL, 0u, g)) == 1u &&
          reply_is(f2, 3u));

    CASE("reordering inside the window is accepted once");
    C.tx_ctr = 10u;
    n = sec2c_seal_ctr(&C, CMD_REBOOT, 9u, NULL, 0u, g);
    CHECK(send_sealed(CMD_REBOOT, NULL, 0u) == 1u && reply_is(ok, 3u));     /* ctr 11 */
    CHECK(send(&BLE, g, n) == 1u && reply_is(ok, 3u) && g_hook_calls == 1u); /* 9, late */
    CHECK(send(&BLE, g, n) == 1u && reply_is(f2, 3u));

    CASE("a record shorter than 18 bytes -> F1, no strike");
    {
        uint8_t s[6] = { 0x00u, (uint8_t)CMD_REBOOT, 1, 0, 0, 0 };
        CHECK(send(&BLE, s, sizeof s) == 1u && reply_is(f1, 3u));
    }

    CASE("reflection: the device's own D->H record sent back is rejected");
    setup(true);                                  /* fresh: device ctr 1 is unused H->D */
    CHECK(sec2c_auth(&C, &BLE) == 0);
    C.tx_ctr = 1u;
    n = sec2c_seal(&C, CMD_REBOOT, NULL, 0u, f);
    CHECK(send(&BLE, f, n) == 1u);
    memcpy(g, f0, n0);
    {
        uint8_t r[256];
        r[0] = 0x00u;
        r[1] = (uint8_t)CMD_REBOOT;
        memcpy(&r[2], &g[1], (size_t)(n0 - 1u));  /* ctr, C, T of the device's frame */
        CHECK(send(&BLE, r, (uint16_t)(n0 + 1u)) == 1u && reply_is(f3, 3u));
    }

    CASE("an opcode change is caught by the AAD");
    n = sec2c_seal(&C, CMD_REBOOT, NULL, 0u, f);
    f[1] = (uint8_t)CMD_LED_STOP;
    CHECK(send(&BLE, f, n) == 1u);
    {
        const uint8_t f3l[3] = { 0xFFu, (uint8_t)CMD_LED_STOP, OD_SEC_NACK_INTEGRITY };
        CHECK(reply_is(f3l, 3u));
    }

    CASE("third bad tag: F3, then teardown, then FE");
    n = sec2c_seal(&C, CMD_REBOOT, NULL, 0u, f);
    f[n - 1u] ^= 1u;
    CHECK(send(&BLE, f, n) == 1u && reply_is(f3, 3u));     /* strike 3 (reflection, AAD, this) */
    CHECK(!od_sec2_session_live(NULL));
    CHECK(!fake_slot_loaded(0u) && !fake_slot_loaded(1u));
    CHECK(send_sealed(CMD_REBOOT, NULL, 0u) == 1u && plain_is(fe, 3u));

    CASE("no-ack frames: PIPE DATA replay and bad tag are silent, the strike still counts");
    setup(true);
    CHECK(sec2c_auth(&C, &BLE) == 0);
    {
        uint8_t d[2] = { 0u, 0u };
        n = sec2c_seal(&C, CMD_PIPE_WRITE_DATA, d, 2u, f);
        CHECK(send(&BLE, f, n) == 0u && g_hook_calls == 1u);
        CHECK(send(&BLE, f, n) == 0u && g_hook_calls == 0u);
        f[n - 1u] ^= 1u;
        f[2] = 0x55u;
        CHECK(send(&BLE, f, n) == 0u);
        CHECK(send(&BLE, f, n) == 0u);
        CHECK(send(&BLE, f, n) == 0u);
        CHECK(!od_sec2_session_live(NULL));
    }

    CASE("an engine fault on open answers [FF][cmd][00] sealed and counts nothing");
    setup(true);
    CHECK(sec2c_auth(&C, &BLE) == 0);
    n = sec2c_seal(&C, CMD_REBOOT, NULL, 0u, f);
    g_force_status = OD_HAL_CRYPTO_ERROR;
    g_force_once = true;
    g_force_after = (int32_t)g_hal_calls;         /* the next call: the decrypt */
    CHECK(send(&BLE, f, n) == 1u);
    g_force_status = OD_HAL_CRYPTO_OK;
    {
        const uint8_t e[3] = { 0xFFu, (uint8_t)CMD_REBOOT, 0x00u };
        CHECK(reply_is(e, 3u));
    }
    CHECK(od_sec2_session_live(NULL));

    CASE("a plaintext gated frame on a claimed device: FE");
    setup(true);
    {
        uint8_t p[2] = { 0x00u, (uint8_t)CMD_REBOOT };
        CHECK(send(&BLE, p, 2u) == 1u && plain_is(fe, 3u) && g_hook_calls == 0u);
    }

    CASE("a bad tag does not spend its counter: the genuine record still opens");
    setup(true);
    CHECK(sec2c_auth(&C, &BLE) == 0);
    n = sec2c_seal(&C, CMD_REBOOT, NULL, 0u, f);
    memcpy(g, f, n);
    g[n - 1u] ^= 1u;
    CHECK(send(&BLE, g, n) == 1u && reply_is(f3, 3u) && g_hook_calls == 0u);
    CHECK(send(&BLE, f, n) == 1u && reply_is(ok, 3u) && g_hook_calls == 1u);

    CASE("disconnect drops the session and its keys");
    setup(true);
    CHECK(sec2c_auth(&C, &BLE) == 0);
    od_sec2_disconnect();
    CHECK(!od_sec2_session_live(NULL) && !fake_slot_loaded(0u) && !fake_slot_loaded(1u));
}

static void test_plaintext_set(void)
{
    uint8_t f[256];
    uint16_t n;

    CASE("AUTHENTICATE v1: NOT_CONFIG unclaimed, V2_REQUIRED claimed");
    setup(false);
    {
        uint8_t a[3] = { 0x00u, 0x50u, 0x00u };
        const uint8_t e3[3] = { 0x00u, 0x50u, AUTH_STATUS_NOT_CONFIG };
        const uint8_t e5[3] = { 0x00u, 0x50u, AUTH_STATUS_V2_REQUIRED };
        CHECK(send(&BLE, a, 3u) == 1u && plain_is(e3, 3u));
        setup(true);
        CHECK(send(&BLE, a, 3u) == 1u && plain_is(e5, 3u));
        CHECK(sec2c_auth(&C, &BLE) == 0);
        CHECK(send(&BLE, a, 3u) == 1u && plain_is(e5, 3u) && od_sec2_session_live(NULL));
    }

    CASE("FIRMWARE_VERSION / READ_MSD stay plaintext inside a session");
    {
        uint8_t v[2] = { 0x00u, (uint8_t)CMD_FIRMWARE_VERSION };
        const uint8_t r[3] = { 0x00u, (uint8_t)CMD_FIRMWARE_VERSION, 0x00u };
        CHECK(send(&BLE, v, 2u) == 1u && plain_is(r, 3u));
        v[1] = (uint8_t)CMD_READ_MSD;
        CHECK(send(&BLE, v, 2u) == 1u && n0 == 3u && f0[1] == (uint8_t)CMD_READ_MSD);
    }

    CASE("a sealed plaintext-set opcode is parsed as plaintext (rule 1)");
    n = sec2c_seal(&C, CMD_FIRMWARE_VERSION, NULL, 0u, f);
    CHECK(send(&BLE, f, n) == 1u && f0[0] == 0x00u && g_hook_calls == 1u && !g_hook_sealed);

    CASE("an oversize frame inside a session: the refusal is sealed (9.5 rule 5)");
    {
        uint8_t big[248];
        const uint8_t fe[3] = { 0xFFu, (uint8_t)CMD_DIRECT_WRITE_DATA, 0xFEu };
        const uint8_t fe43[3] = { 0xFFu, (uint8_t)CMD_FIRMWARE_VERSION, 0xFEu };

        memset(big, 0x5A, sizeof big);
        big[0] = 0x00u;
        big[1] = (uint8_t)CMD_DIRECT_WRITE_DATA;
        CHECK(send(&BLE, big, sizeof big) == 1u && f0[0] == OD_SEC2_SEALED_STATUS && reply_is(fe, 3u));
        CHECK(g_hook_calls == 0u && od_sec2_session_live(NULL));
        big[1] = (uint8_t)CMD_FIRMWARE_VERSION;   /* the plaintext set keeps plaintext */
        CHECK(send(&BLE, big, sizeof big) == 1u && plain_is(fe43, 3u));
        big[1] = (uint8_t)CMD_DIRECT_WRITE_DATA;  /* no session on this link: plaintext */
        CHECK(send(&BLE2, big, sizeof big) == 1u && plain_is(fe, 3u));
    }

    CASE("SEC_STATUS bytes on a claimed, legacy device with a session");
    {
        uint8_t s[2] = { 0x00u, (uint8_t)CMD_SEC_STATUS };
        CHECK(send(&BLE, s, 2u) == 1u && n0 == OD_SEC2_STATUS_LEN);
        CHECK(f0[0] == 0x00u && f0[1] == 0x54u && f0[2] == 2u && f0[3] == OD_SEC2_STATE_CLAIMED);
        uint8_t flags = OD_SEC2_SFLAG_SESSION_ACTIVE | OD_SEC2_SFLAG_ROTATION_SUGGESTED;
        uint8_t reason = 0;
#if OD_CAP_BLE_CLAIM_V2
        flags |= OD_SEC2_SFLAG_CLAIM_V2;
        reason = OD_BLE_CLAIM_REASON_CLAIMED;
#endif
        CHECK(f0[4] == flags);
        CHECK(f0[5] == 0u && f0[6] == 0u && memcmp(&f0[7], UID, 8u) == 0);
        CHECK(f0[15] == (3600u & 0xFFu) && f0[16] == (3600u >> 8));
        CHECK(f0[17] == (OD_SEC2_DFLAG_HAS_PANEL | OD_SEC2_DFLAG_KEY_LEGACY) && f0[18] == reason);
        (void)send(&BLE2, s, 2u);                 /* another connection: no session there */
        CHECK((f0[4] & OD_SEC2_SFLAG_SESSION_ACTIVE) == 0u);
    }

    CASE("LAN: plain is FE when claimed, TLS runs the command");
    setup(true);
    {
        uint8_t p[2] = { 0x00u, (uint8_t)CMD_REBOOT };
        const uint8_t fe[3] = { 0x00u, (uint8_t)CMD_REBOOT, 0xFEu };
        const uint8_t ok[3] = { 0x00u, (uint8_t)CMD_REBOOT, 0x00u };
        CHECK(send(&LAN, p, 2u) == 1u && plain_is(fe, 3u));
        CHECK(send(&TLS, p, 2u) == 1u && plain_is(ok, 3u) && g_hook_calls == 1u);
    }

    CASE("unclaimed: everything is open, nothing sealed");
    setup(false);
    {
        uint8_t p[2] = { 0x00u, (uint8_t)CMD_LED_STOP };
        const uint8_t ok[3] = { 0x00u, (uint8_t)CMD_LED_STOP, 0x00u };
        CHECK(send(&BLE, p, 2u) == 1u && plain_is(ok, 3u));
    }

    CASE("unclaimed SEC_KEY: NOT_CLAIMED, plaintext");
    {
        uint8_t p[3] = { 0x00u, (uint8_t)CMD_SEC_KEY, OD_SEC2_KEY_ROTATE };
        CHECK(send(&BLE, p, 3u) == 1u && n0 == 4u && f0[0] == 0xFFu && f0[3] == OD_SEC_ERR_NOT_CLAIMED);
    }

    CASE("LOCKED: FE for gated commands, SEC_STATUS says LOCKED");
    fake_reset();
    put_os2k(OD_SEC2_ORIGIN_CLAIMED, 1u, MASTER);
    put_os2s(9u);
    (void)od_sec2_boot(NULL);
    od_txq_reset();
    {
        uint8_t p[2] = { 0x00u, (uint8_t)CMD_CONFIG_READ };
        uint8_t s[2] = { 0x00u, (uint8_t)CMD_SEC_STATUS };
        CHECK(send(&TLS, p, 2u) == 1u && f0[2] == 0xFEu);
        CHECK(send(&BLE, s, 2u) == 1u && f0[3] == OD_SEC2_STATE_LOCKED);
    }
}

#include "od_sec2_wire.h"

/* SECURITY_V3 6.1 through the dispatcher: ENTER_DFU reaches its hook in plaintext over BLE on an
 * unclaimed device, and only sealed on a claimed one. */
static void test_enter_dfu(void)
{
    const uint8_t d[2] = { 0x00u, (uint8_t)CMD_ENTER_DFU };
    const uint8_t fc[3] = { 0xFFu, (uint8_t)CMD_ENTER_DFU, OD_GATE_CLAIM_FIRST };
    const uint8_t fe[3] = { 0x00u, (uint8_t)CMD_ENTER_DFU, 0xFEu };
    const uint8_t ok[3] = { 0x00u, (uint8_t)CMD_ENTER_DFU, 0x00u };

    CASE("ENTER_DFU, unclaimed: [FF][51][FC] over the LAN, the hook over BLE");
    setup(false);
    CHECK(send(&LAN, d, 2u) == 1u && plain_is(fc, 3u) && g_hook_calls == 0u);
    CHECK(send(&BLE, d, 2u) == 1u && plain_is(ok, 3u) && g_hook_calls == 1u && !g_hook_sealed);

    CASE("ENTER_DFU, claimed: FE without a session, the hook with one");
    setup(true);
    CHECK(od_sec2_dfu_needs_unlock());
    CHECK(send(&BLE, d, 2u) == 1u && plain_is(fe, 3u) && g_hook_calls == 0u);
    CHECK(sec2c_auth(&C, &BLE) == 0);
    CHECK(send_sealed(CMD_ENTER_DFU, NULL, 0u) == 1u && reply_is(ok, 3u));
    CHECK(g_hook_calls == 1u && g_hook_cmd == CMD_ENTER_DFU && g_hook_sealed);
}

static void test_sec_key(void)
{
    uint8_t p[17], r[256], ctx[24], kconf[16], knew[16];
    uint16_t rn;
    struct od_sec2_key_rec k;

    CASE("ROTATE then ROTATE_CONFIRM: new key persisted, session torn down after the reply");
    setup(true);
#if OD_STORE_SLIDESHOW
    CHECK(od_slideshow_sources_set(&ordered) == 0u);
#endif
    g_key_screen = 0u;
    CHECK(sec2c_auth(&C, &BLE) == 0);
    p[0] = OD_SEC2_KEY_ROTATE;
    CHECK(send_sealed(CMD_SEC_KEY, p, 1u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 19u && r[0] == 0x00u && r[1] == 0x57u &&
          r[2] == OD_SEC2_KEY_ROTATE);
    memcpy(knew, &r[3], 16u);
    memcpy(ctx, UID, 8u);
    memcpy(&ctx[8], C.sid, 16u);
    sec2c_kdf(knew, "OD2/k-conf", UID, 8u, kconf);
    p[0] = OD_SEC2_KEY_ROTATE_CONFIRM;
    sec2c_kdf(kconf, "OD2/rotate-c", ctx, 24u, &p[1]);
    CHECK(send_sealed(CMD_SEC_KEY, p, 17u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 3u && r[0] == 0x00u);
    CHECK(!od_sec2_session_live(NULL));
    CHECK(od_sec2_os2k_decode(g_secret[0].data, &k) && k.gen == 2u && memcmp(k.key, knew, 16u) == 0 &&
          k.origin == OD_SEC2_ORIGIN_CLAIMED);
    CHECK(sec2c_auth(&C, &BLE) == OD_SEC_ERR_AUTH_FAILED);   /* the old key no longer works */
    CHECK(g_key_screen == 0u);    /* SHOW_KEY_ON_SCREEN clear: the panel shows no key to refresh */
    memcpy(C.k_dev, knew, 16u);
    g_now_ms += OD_SEC2_RATE_WINDOW_MS;
    CHECK(sec2c_auth(&C, &BLE) == 0);
#if OD_STORE_SLIDESHOW
    expect_preference(&ordered);
#endif

    CASE("ROTATE_CONFIRM with SHOW_KEY_ON_SCREEN set: one boot-screen redraw request (10.7)");
    g_sec.flags |= OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN;
    p[0] = OD_SEC2_KEY_ROTATE;
    CHECK(send_sealed(CMD_SEC_KEY, p, 1u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 19u);
    memcpy(knew, &r[3], 16u);
    memcpy(ctx, UID, 8u);
    memcpy(&ctx[8], C.sid, 16u);
    sec2c_kdf(knew, "OD2/k-conf", UID, 8u, kconf);
    p[0] = OD_SEC2_KEY_ROTATE_CONFIRM;
    sec2c_kdf(kconf, "OD2/rotate-c", ctx, 24u, &p[1]);
#if OD_STORE_SLIDESHOW
    g_secret_fail_after = 1;
#endif
    CHECK(send_sealed(CMD_SEC_KEY, p, 17u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 3u && r[0] == 0x00u);
    CHECK(g_key_screen == 1u);
#if OD_STORE_SLIDESHOW
    CASE("a second rotation survives reboot after OS2K commits and OS2S fails");
    g_secret_fail_after = -1;
    struct od_sec2_state_rec state;
    CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.key_gen == 2u);
    CHECK(od_sec2_os2k_decode(g_secret[0].data, &k) && k.gen == 3u);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    expect_preference(&ordered);
#endif
    memcpy(C.k_dev, knew, 16u);
    g_now_ms += OD_SEC2_RATE_WINDOW_MS;
    CHECK(sec2c_auth(&C, &BLE) == 0);

#if OD_STORE_SLIDESHOW
    CASE("rotation cut before key publication keeps the old claim's preference after reboot");
    p[0] = OD_SEC2_KEY_ROTATE;
    CHECK(send_sealed(CMD_SEC_KEY, p, 1u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 19u);
    memcpy(knew, &r[3], 16u);
    memcpy(&ctx[8], C.sid, 16u);
    sec2c_kdf(knew, "OD2/k-conf", UID, 8u, kconf);
    p[0] = OD_SEC2_KEY_ROTATE_CONFIRM;
    sec2c_kdf(kconf, "OD2/rotate-c", ctx, 24u, &p[1]);
    g_secret_fail_after = 0;
    CHECK(send_sealed(CMD_SEC_KEY, p, 17u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 4u && r[3] == OD_SEC_ERR_STORAGE_ERROR);
    g_secret_fail_after = -1;
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    expect_preference(&ordered);
    CHECK(sec2c_auth(&C, &BLE) == 0);
#endif

    CASE("ROTATE_CONFIRM with a wrong tag: AUTH_FAILED, old key kept");
    p[0] = OD_SEC2_KEY_ROTATE;
    CHECK(send_sealed(CMD_SEC_KEY, p, 1u) == 1u);
    p[0] = OD_SEC2_KEY_ROTATE_CONFIRM;
    memset(&p[1], 0, 16u);
    CHECK(send_sealed(CMD_SEC_KEY, p, 17u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 4u && r[0] == 0xFFu && r[3] == OD_SEC_ERR_AUTH_FAILED);
    CHECK(od_sec2_session_live(NULL));
    CHECK(g_key_screen == 1u);    /* the old key stands: nothing to redraw */
    g_sec.flags &= (uint8_t)~OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN;

    CASE("ROTATE_CONFIRM without ROTATE: BAD_STATE");
    CHECK(send_sealed(CMD_SEC_KEY, p, 17u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 4u && r[3] == OD_SEC_ERR_BAD_STATE);

    CASE("UNCLAIM: scrub refused -> STORAGE_ERROR, still claimed");
    p[0] = OD_SEC2_KEY_UNCLAIM;
    p[1] = 0xA5u;
    p[2] = 0x5Au;
    g_scrub_ok = false;
    CHECK(send_sealed(CMD_SEC_KEY, p, 3u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 4u && r[3] == OD_SEC_ERR_STORAGE_ERROR);
    CHECK(od_sec2_state() == OD_SEC2_CLAIMED);
#if OD_STORE_SLIDESHOW
    expect_preference(&ordered);
#endif

    CASE("UNCLAIM without the guard bytes: MALFORMED");
    p[1] = 0x00u;
    g_scrub_ok = true;
    CHECK(send_sealed(CMD_SEC_KEY, p, 3u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 4u && r[3] == OD_SEC_ERR_MALFORMED);

    CASE("UNCLAIM: OS2K erased, tombstone written, image store untouched");
    const unsigned erases_before_unclaim = g_image_erases;
    p[1] = 0xA5u;
    CHECK(send_sealed(CMD_SEC_KEY, p, 3u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, r, &rn) && rn == 3u && r[0] == 0x00u);
    CHECK(od_sec2_state() == OD_SEC2_UNCLAIMED && !g_secret[0].present);
    {
        struct od_sec2_state_rec st;   /* 10.4a: the next boot purges the medium */
        CHECK(g_secret[1].present && od_sec2_os2s_decode(g_secret[1].data, &st));
        CHECK((st.flags & OD_SEC2_OS2S_PURGE) != 0u);
    }
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
    CHECK(g_image_erases == erases_before_unclaim);
#if OD_STORE_SLIDESHOW
    const od_slideshow_preference_t legacy = { .mode = OD_SLIDESHOW_MODE_LEGACY };
    CHECK(g_slideshow_len == 0u);
    expect_preference(&legacy);
#endif
}

static void test_ident_and_klan(void)
{
    uint8_t a[16], b[16];

    CASE("ident flags and K_lan / K_v1");
    setup(false);
    CHECK(od_sec2_ident_flags() == OD_IDENT_FLAG_SEC_V2);
    CHECK(!od_sec2_k_lan(a) && !od_sec2_k_v1(a));
    setup(true);
    CHECK(od_sec2_ident_flags() == (OD_IDENT_FLAG_SEC_V2 | OD_IDENT_FLAG_CLAIMED));
    CHECK(od_sec2_k_v1(a) && memcmp(a, MASTER, 16u) == 0);   /* migrated: K_v1 is the 2.x key */
    CHECK(od_sec2_k_lan(a));
    sec2c_kdf(MASTER, "OD2/k-lan", UID, 8u, b);
    CHECK(memcmp(a, b, 16u) == 0);
}

#ifndef SEC2_CTR_SUITE
/* Bounded handshake latency: a handshake that meets a display pass is refused with BUSY at once,
 * and the device's own stall never expires a peer's step. */
static void test_busy_and_stall(void)
{
    uint8_t qc[64], tag[16];
    void *k;

    CASE("HELLO during a display pass: BUSY, nothing pending");
    setup(true);
    k = tp256_new(qc);
    g_busy = true;
    CHECK(hello_with(qc, 2u, 86u) == -(int)OD_SEC_ERR_BUSY);
    CHECK(!g_ecdh_live);
    memset(tag, 0, sizeof tag);
    CHECK(sec2c_xchg(&C, &BLE, CMD_SEC_AUTH, OD_SEC2_AUTH_FINISH, tag, 16u, qc, 64u) ==
          -(int)OD_SEC_ERR_BAD_STATE);
    g_busy = false;
    tp256_free(k);
    CHECK(sec2c_auth(&C, &BLE) == 0);
    CHECK(od_sec2_session_live(NULL));

    CASE("BUSY clears with the pass: the retry authenticates");
    setup(true);
    k = tp256_new(qc);
    g_busy = true;
    CHECK(hello_with(qc, 2u, 86u) == -(int)OD_SEC_ERR_BUSY);
    tp256_free(k);
    g_busy = false;
    CHECK(sec2c_auth(&C, &BLE) == 0);

    CASE("BUSY starts count in the rate limiter (section 8.7)");
    setup(true);
    k = tp256_new(qc);
    g_busy = true;
    for (unsigned i = 0; i < OD_SEC2_RATE_EVENTS - 1u; ++i) {
        CHECK(hello_with(qc, 2u, 86u) == -(int)OD_SEC_ERR_BUSY);
        g_now_ms += 100u;
    }
    g_busy = false;
    CHECK(sec2c_auth(&C, &BLE) == 0);                         /* the 10th start */
    CHECK(sec2c_auth(&C, &BLE) == OD_SEC_ERR_RATE_LIMITED);   /* 9 BUSY + 1 HELLO filled it */
    g_busy = true;
    CHECK(hello_with(qc, 2u, 86u) == -(int)OD_SEC_ERR_RATE_LIMITED);   /* full ring beats BUSY */
    g_busy = false;
    g_now_ms += OD_SEC2_RATE_WINDOW_MS;
    CHECK(sec2c_auth(&C, &BLE) == 0);
    tp256_free(k);


    CASE("a stalled loop does not expire the peer's step");
    setup(true);
    k = tp256_new(qc);
    CHECK(hello_with(qc, 2u, 86u) == 81);
    g_now_ms += OD_SEC2_HELLO_TO_FINISH_MS + 5000u;   /* one blocking refresh, no pump */
    CHECK(sec2c_xchg(&C, &BLE, CMD_SEC_AUTH, OD_SEC2_AUTH_FINISH, tag, 16u, qc, 64u) !=
          -(int)OD_SEC_ERR_EXPIRED);
    tp256_free(k);

    CASE("a short gap is not a stall: the step still expires on time");
    setup(true);
    k = tp256_new(qc);
    CHECK(hello_with(qc, 2u, 86u) == 81);
    live_advance(OD_SEC2_HELLO_TO_FINISH_MS - 1000u);
    g_now_ms += OD_SEC2_STALL_MS - 100u;   /* with the next 100 ms step: not over the threshold */
    live_advance(1001u);
    CHECK(sec2c_xchg(&C, &BLE, CMD_SEC_AUTH, OD_SEC2_AUTH_FINISH, tag, 16u, qc, 64u) ==
          -(int)OD_SEC_ERR_EXPIRED);
    tp256_free(k);
}

#if OD_CAP_BLE_CLAIM
#include "sec2_ble_claim_test.inc"
#endif

#if OD_CAP_BLE_CLAIM_V2
#include "ble_claim_dispatch_test.c"
#include "ble_claim_service_test.c"
#endif

int main(int argc, char **argv)
{
#ifdef OD_TEST_EXPECT_CLAIM
    CHECK(OD_CAP_BLE_CLAIM == 1);
    CHECK(OD_CAP_BLE_CLAIM_V2 == OD_TEST_EXPECT_CLAIM);
#endif
#if OD_CAP_BLE_CLAIM_V2
    if (argc == 2) {
        if (!strcmp(argv[1], "dispatch")) test_claim_dispatch();
        else if (!strcmp(argv[1], "service")) test_claim_service();
        else return 2;
        return g_failures != 0;
    }
#else
    (void)argc;
    (void)argv;
#endif
    test_busy_and_stall();
    test_primitives();
    test_point_validation();
    test_records();
    test_boot();
    test_owner_evidence();
    test_publication();
    test_auth_happy();
    test_auth_failures();
    test_rate_limit();
    test_whole_auth();
    test_records_layer();
    test_plaintext_set();
    test_enter_dfu();
    test_sec_key();
#if OD_STORE_SLIDESHOW
    test_slideshow_reboot();
    test_slideshow_rotation_with_unusable_record();
    test_slideshow_unclaimed();
#endif
    test_ident_and_klan();
#if OD_CAP_BLE_CLAIM
    test_ble_claim();
#endif
    printf("sec2: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
#endif /* SEC2_CTR_SUITE */
