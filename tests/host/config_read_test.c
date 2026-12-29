/* config_read_test.c -- CONFIG_READ as a resumable producer.
 *
 * The property that matters is NO TRUNCATION AND NO DUPLICATION UNDER BACKPRESSURE. The shipped
 * handler emitted every chunk in one call and drained the ring between them, which only worked
 * because it could block the loop task; with a finite queue that stops being true. So the cases
 * here run the producer against a queue that keeps filling up, and reassemble what came out.
 */

#include "od_config_read.h"

#include "od_cmd_test_ctx.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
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

#define SENT_MAX 128u
static struct { uint16_t len; uint8_t data[OD_TX_FRAME_MAX]; } g_sent[SENT_MAX];
static unsigned g_sent_n;
static unsigned g_pop;
static bool     g_radio_stalled;      /* RETRY everything, so the queue fills */
static bool     g_tag_dead;           /* the link dies mid-read */

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag,
                                    const uint8_t *frame, uint16_t len)
{
    (void)origin; (void)tag;
    if (g_radio_stalled) { return OD_RADIO_RETRY; }
    if (g_sent_n < SENT_MAX) {
        g_sent[g_sent_n].len = len;
        memcpy(g_sent[g_sent_n].data, frame, len);
        ++g_sent_n;
    }
    return OD_RADIO_SENT;
}

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    (void)origin; (void)tag;
    return !g_tag_dead;
}

void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{
    (void)rp; (void)len; (void)why;
}

bool sec2c_radio_pop(uint8_t *buf, uint16_t *len)
{
    if (g_pop >= g_sent_n) { return false; }
    memcpy(buf, g_sent[g_pop].data, g_sent[g_pop].len);
    *len = g_sent[g_pop].len;
    ++g_pop;
    return true;
}

/* ------------------------------------------------------------------------- od_sec2_app hooks --- */

static struct od_sec2_link link_limits;

struct od_sec2_link od_sec2_app_link(uint32_t tag)
{
    (void)tag;
    return link_limits;
}

static uint32_t g_now_ms = 1000u;

uint32_t od_sec2_app_now_ms(void) { return g_now_ms; }
void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, UID, 8u); }
uint8_t od_sec2_app_dflags(void) { return OD_SEC2_DFLAG_HAS_PANEL; }
const struct SecurityConfig *od_sec2_app_security(void) { return &g_sec; }

/* --------------------------------------------------------------------------------- helpers --- */

static const od_reply_t BLE = { OD_ORIGIN_BLE, 5u };

/* Big enough that its chunk count EXCEEDS the queue depth, which is the only way the backpressure
 * case actually stalls: at ~96 bytes of payload per chunk, OD_TXQ_SLOTS-1 slots absorb roughly
 * 3.1 KB, so a 1.4 KB read simply completes and proves nothing. OD_CONFIG_MAX_SIZE is 4096. */
static uint8_t g_blob[4096];

static struct sec2c C;

static void clear_sent(void)
{
    memset(g_sent, 0, sizeof g_sent);
    g_sent_n = 0u;
    g_pop = 0u;
}

/* `claimed` boots from a 2.x key (row 4), so od_reply seals over BLE once a session is live. */
static void setup(bool claimed)
{
    unsigned i;

    link_limits = (struct od_sec2_link){247u, 244u, 244u};
    fake_reset();
    sec_init(0);
    od_config_read_cancel();
    od_txq_reset();
    (void)od_sec2_boot(claimed ? &g_sec : NULL);
    sec2c_init(&C, MASTER, UID);
    clear_sent();
    g_radio_stalled = false;
    g_tag_dead = false;
    for (i = 0; i < sizeof g_blob; ++i) {
        g_blob[i] = (uint8_t)(i * 7u + 3u);   /* position-dependent, so a splice is detectable */
    }
}

/* Reassemble the payloads of every captured chunk and compare against the blob. Also checks the
 * header shape of each: chunk numbers ascend by one and only chunk 0 carries the total length. */
/* SEC_AUTH HELLO + FINISH on BLE; the handshake frames are then forgotten. */
static void open_session(void)
{
    CHECK(sec2c_auth(&C, &BLE) == 0);
    clear_sent();
}

static void check_reassembly(uint32_t blob_len)
{
    static uint8_t got[sizeof g_blob];
    uint32_t got_n = 0u;
    unsigned i;

    for (i = 0; i < g_sent_n; ++i) {
        const uint8_t *f = g_sent[i].data;
        uint16_t hdr;

        CHECK(f[0] == RESP_ACK);
        CHECK(f[1] == RESP_CONFIG_READ);
        CHECK((uint16_t)(f[2] | ((uint16_t)f[3] << 8)) == (uint16_t)i);
        if (i == 0u) {
            CHECK((uint32_t)(f[4] | ((uint32_t)f[5] << 8)) == blob_len);
            hdr = 6u;
        } else {
            hdr = 4u;
        }
        CHECK(g_sent[i].len <= MAX_RESPONSE_DATA_SIZE);
        if (got_n + (uint32_t)(g_sent[i].len - hdr) <= sizeof got) {
            memcpy(got + got_n, f + hdr, (size_t)(g_sent[i].len - hdr));
            got_n += (uint32_t)(g_sent[i].len - hdr);
        }
    }
    CHECK(got_n == blob_len);
    CHECK(memcmp(got, g_blob, blob_len) == 0);
}

/* ----------------------------------------------------------------------------------- cases --- */

static void test_full_read_unimpeded(void)
{
    od_tx_reservation_t r;
    const uint32_t len = 900u;
    unsigned passes = 0u;

    CASE("a read with capacity available completes and reassembles exactly");
    setup(false);
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r, g_blob, len) == OD_TXQ_OK);
    while (od_config_read_active() && passes < 200u) {
        (void)od_txq_process();               /* the loop drains between passes */
        CHECK(od_config_read_pump() == OD_TXQ_OK);
        ++passes;
    }
    (void)od_txq_process();
    CHECK(!od_config_read_active());
    check_reassembly(len);

    CASE("chunk 0 carries the total length and later chunks do not");
    /* 900 bytes: chunk 0 takes 94, the rest take 96 -> 1 + ceil(806/96) = 10 chunks. */
    CHECK(g_sent_n == 10u);
    CHECK(g_sent[0].len == MAX_RESPONSE_DATA_SIZE);
    CHECK(g_sent[1].len == MAX_RESPONSE_DATA_SIZE);
}

static void test_backpressure_never_truncates(void)
{
    od_tx_reservation_t r;
    const uint32_t len = 4000u;
    unsigned passes = 0u;

    CASE("a stalled radio fills the queue; the producer waits and loses nothing");
    setup(false);
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r, g_blob, len) == OD_TXQ_OK);

    /* Stall the radio until the queue is completely full and pump() can only return FULL. */
    g_radio_stalled = true;
    while (od_config_read_active() && od_config_read_pump() == OD_TXQ_OK) { }
    CHECK(od_config_read_active());            /* still pending, not failed and not truncated */
    CHECK(od_config_read_pump() == OD_TXQ_FULL);
    CHECK(od_config_read_pump() == OD_TXQ_FULL);   /* repeatedly FULL is not an error */
    CHECK(od_config_read_active());

    /* Now let it drain, alternating one drain pass with one produce pass -- the shape a real loop
     * has, and the one where an off-by-one drops or repeats a chunk. */
    g_radio_stalled = false;
    while ((od_config_read_active() || od_txq_depth() > 0u) && passes < 2000u) {
        (void)od_txq_process();
        (void)od_config_read_pump();
        ++passes;
    }
    CHECK(!od_config_read_active());
    CHECK(od_txq_depth() == 0u);
    check_reassembly(len);
    CHECK(od_txq_reserved() == 0u);             /* no capacity leaked across all that */
}

static void test_load_failure(void)
{
    od_tx_reservation_t r;

    CASE("a load failure is a completed read with one 4-byte error frame");
    setup(false);
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r, NULL, 0u) == OD_TXQ_OK);
    CHECK(!od_config_read_active());            /* NOT pending -- nothing to resume */
    (void)od_txq_process();
    CHECK(g_sent_n == 1u);
    CHECK(g_sent[0].len == 4u);
    CHECK(g_sent[0].data[0] == RESP_NACK);
    CHECK(g_sent[0].data[1] == RESP_CONFIG_READ);

    CASE("and it is SEALED with a live session -- a client in a session discards plaintext");
    /* SECURITY_V2 9.5 client rule 5: inside a session every unsealed frame that is not a plaintext-
     * set answer is dropped, so a plaintext refusal would surface as a timeout. */
    setup(true);
    {
        od_tx_reservation_t r2;
        uint8_t plain[OD_TX_FRAME_MAX];
        uint16_t plain_len = 0u;

        open_session();
        CHECK(od_txq_reserve(1u, &r2) == OD_TXQ_OK);
        CHECK(od_config_read_start(&BLE, &r2, NULL, 0u) == OD_TXQ_OK);
        (void)od_txq_process();
        CHECK(g_sent_n == 1u);
        CHECK(g_sent[0].data[0] == OD_SEC2_SEALED_STATUS);
        CHECK(sec2c_open(&C, g_sent[0].data, g_sent[0].len, plain, &plain_len));
        CHECK(plain_len == 4u);
        CHECK(plain[0] == RESP_NACK);
        CHECK(plain[1] == RESP_CONFIG_READ);
    }
}

static void test_second_read_is_refused(void)
{
    od_tx_reservation_t r1, r2;

    CASE("starting a second read while one is active is an invariant failure");
    /* The dispatcher is supposed to have deferred it. Restarting would break the chunk count
     * already promised to the host in chunk 0, and could splice two configs into one read-back. */
    setup(false);
    CHECK(od_txq_reserve(1u, &r1) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r1, g_blob, 900u) == OD_TXQ_OK);
    CHECK(od_config_read_active());
    CHECK(od_txq_reserve(1u, &r2) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r2, g_blob, 900u) == OD_TXQ_INVARIANT);
    CHECK(od_config_read_active());             /* the FIRST read is untouched */
    od_txq_release(&r2);
}

static void test_cancel_releases_capacity(void)
{
    od_tx_reservation_t r;

    CASE("cancel ends the read and leaks no reservation");
    setup(false);
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r, g_blob, 4000u) == OD_TXQ_OK);
    CHECK(od_config_read_active());
    od_config_read_cancel();
    CHECK(!od_config_read_active());
    /* Everything the producer held is back, so a full-size reserve succeeds. */
    (void)od_txq_process();
    {
        od_tx_reservation_t big;
        CHECK(od_txq_reserve((uint8_t)(OD_TXQ_SLOTS - 1u), &big) == OD_TXQ_OK);
        od_txq_release(&big);
    }
    CHECK(od_txq_reserved() == 0u);

    CASE("cancel is idempotent and safe when idle");
    od_config_read_cancel();
    od_config_read_cancel();
    CHECK(!od_config_read_active());
}

static void test_chunks_are_sealed_when_a_session_is_live(void)
{
    od_tx_reservation_t r;
    uint8_t plain[OD_TX_FRAME_MAX];
    uint16_t plain_len = 0u;
    unsigned passes = 0u;

    CASE("config data is application payload, so a live session seals every chunk");
    setup(true);
    open_session();
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r, g_blob, 300u) == OD_TXQ_OK);
    while (od_config_read_active() && passes < 100u) {
        (void)od_txq_process();
        (void)od_config_read_pump();
        ++passes;
    }
    (void)od_txq_process();
    CHECK(g_sent_n > 0u);
    /* [E5][ctr:4][C][T:12]: the whole chunk, opcode and chunk number included, is ciphertext. */
    CHECK(g_sent[0].len == MAX_RESPONSE_DATA_SIZE + OD_SEC2_D2H_OVERHEAD);
    CHECK(g_sent[0].data[0] == OD_SEC2_SEALED_STATUS);
    CHECK(!(g_sent[0].data[2] == 0x00u && g_sent[0].data[3] == 0x00u &&
            g_sent[0].data[4] == (uint8_t)(300u & 0xFFu)));

    CASE("and the sealed chunk opens to chunk 0 of the read");
    CHECK(sec2c_open(&C, g_sent[0].data, g_sent[0].len, plain, &plain_len));
    CHECK(plain_len == MAX_RESPONSE_DATA_SIZE);
    CHECK(plain[0] == RESP_ACK);
    CHECK(plain[1] == RESP_CONFIG_READ);
    CHECK(plain[2] == 0x00u && plain[3] == 0x00u);
}

static void test_sealed_chunk_limits(void)
{
    static const struct { uint16_t mtu, notify, expected; } cases[] = {
        {89u, 244u, 86u}, {104u, 244u, 101u}, {119u, 244u, 116u},
        {120u, 244u, 117u}, {104u, 97u, 97u}, {247u, 85u, 85u}
    };

    CASE("each sealed chunk fits both the ATT MTU and the notification limit");
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        od_tx_reservation_t r;
        setup(true);
        link_limits.mtu = cases[i].mtu;
        link_limits.notify = cases[i].notify;
        open_session();
        CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
        CHECK(od_config_read_start(&BLE, &r, g_blob, 300u) == OD_TXQ_OK);
        for (unsigned pass = 0; od_config_read_active() && pass < SENT_MAX; ++pass) {
            (void)od_txq_process();
            CHECK(od_config_read_pump() == OD_TXQ_OK);
        }
        (void)od_txq_process();
        CHECK(!od_config_read_active());
        CHECK(g_sent[0].len == cases[i].expected);
        for (unsigned j = 0; j < g_sent_n; ++j) {
            uint8_t plain[OD_TX_FRAME_MAX];
            uint16_t len = 0u;
            CHECK(g_sent[j].len <= cases[i].expected);
            CHECK(sec2c_open(&C, g_sent[j].data, g_sent[j].len, plain, &len));
            memcpy(g_sent[j].data, plain, len);
            g_sent[j].len = len;
        }
        check_reassembly(300u);
    }
}

static void test_small_notification_limit(void)
{
    od_tx_reservation_t r;

    CASE("an unclaimed device uses all 20 notification bytes at the default MTU");
    setup(false);
    link_limits.mtu = 23u;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r, g_blob, 14u) == OD_TXQ_OK);
    (void)od_txq_process();
    CHECK(g_sent_n == 1u && g_sent[0].len == 20u);
    check_reassembly(14u);

    CASE("no room for sealed data ends the read and releases the reservation");
    setup(true);
    open_session();
    link_limits.notify = OD_SEC2_D2H_OVERHEAD + 6u;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r, g_blob, 14u) == OD_TXQ_TOO_LARGE);
    CHECK(!od_config_read_active());
    CHECK(od_txq_depth() == 0u && od_txq_reserved() == 0u);
}

static void test_a_seal_failure_ends_the_read(void)
{
    od_tx_reservation_t r;
    unsigned passes = 0u;
    unsigned nacks = 0u;
    unsigned i;

    /* THE MECHANISM THAT ACTUALLY BIT, and it is not the dead-tag one. A session that expires
     * mid-read leaves the producer emitting into od_reply on a claimed device with no
     * session: it substitutes a plaintext hard NACK and reports SEAL_FAILED. Treated as retryable,
     * that is an unbounded NACK flood -- one per loop pass, forever -- while od_dispatch defers
     * every config read and write behind the read that will never finish.
     *
     * A dead tag cannot show this: od_reply returns GONE without ever queueing a frame. */
    CASE("a session that dies mid-read ends the read instead of flooding NACKs");
    setup(true);
    open_session();
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r, g_blob, 4096u) == OD_TXQ_OK);
    (void)od_txq_process();
    CHECK(g_sent_n == 1u);                       /* chunk 0 went out sealed */
    CHECK(od_config_read_active());

    od_sec2_teardown();                          /* the session ends mid-read */
    CHECK(od_config_read_pump() == OD_TXQ_SEAL_FAILED);
    CHECK(!od_config_read_active());             /* terminal, not pending */

    CASE("and the host gets exactly ONE hard NACK, not one per pass");
    for (passes = 0u; passes < 50u; ++passes) {
        (void)od_txq_process();
        (void)od_config_read_pump();             /* idle: must stay silent */
    }
    (void)od_txq_process();
    for (i = 0u; i < g_sent_n; ++i) {
        if (g_sent[i].len >= 2u && g_sent[i].data[0] == RESP_NACK &&
            g_sent[i].data[1] == RESP_CONFIG_READ) {
            ++nacks;
        }
    }
    CHECK(nacks == 1u);

    CASE("and nothing is left reserved");
    CHECK(od_txq_reserved() == 0u);
}

/* UNCLAIM does not write the config, so the dispatcher lets it in during a read. */
static void test_a_release_ends_the_read(void)
{
    static const uint8_t release[] = { OD_SEC2_KEY_UNCLAIM, 0xa5u, 0x5au };
    od_tx_reservation_t r;
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(BLE, &r, 2u + sizeof release, true);
    unsigned i;

    CASE("a display that is released during a read sends nothing more of it");
    setup(true);
    open_session();
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r, g_blob, 900u) == OD_TXQ_OK);
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_sec2_key_cmd(&ctx, od_span_make(release, sizeof release)) == OD_CMD_OK);
    od_txq_release(&r);
    CHECK(od_sec2_state() == OD_SEC2_UNCLAIMED && od_config_read_active());
    for (i = 0u; i < 20u; ++i) {
        (void)od_txq_process();
        (void)od_config_read_pump();
    }
    CHECK(!od_config_read_active() && od_txq_reserved() == 0u);
    CHECK(g_sent_n == 2u);                       /* chunk 0 and the answer to the release */
    for (i = 0u; i < g_sent_n; ++i) {
        CHECK(g_sent[i].data[0] == OD_SEC2_SEALED_STATUS);
    }
}

/* A chunk that could not be QUEUED must not advance the read. Reserve-then-emit means the usual
 * failure is FULL, which returns before the frame is built -- so the only way to exercise
 * emit_chunk's own failure path is to make the reply itself fail, which a dead link does. Without
 * this case, advancing the offset on a failed reply is invisible: the read simply completes with a
 * hole in it, and the host reassembles a config that passes CRC and is wrong.
 */
static void test_a_terminal_failure_ends_the_read(void)
{
    od_tx_reservation_t r;
    const uint32_t len = 900u;

    /* THE RETRYABLE CASE IS FULL, AND ONLY FULL -- test_backpressure_never_truncates covers it:
     * the producer stays pending, loses nothing, and resumes at the same chunk.
     *
     * Everything else is terminal, and an earlier version of this case asserted the opposite: it
     * killed the tag, checked the read was still active, then "revived" the same tag and watched
     * the read finish. That scenario is not reachable. An owner word is an INSTANCE identity, so a
     * peer that comes back comes back as a different word; the one this read is bound to is gone
     * for good. Pinning the resume made the wedge look like correct behaviour.
     *
     * What the wedge costs: the producer stays active forever, so od_dispatch DEFERS every later
     * config read and write for the life of the boot -- and on a seal failure it also queues a
     * fresh NACK every single pass. */
    CASE("a read whose tag dies is OVER, not pending");
    setup(false);
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r, g_blob, len) == OD_TXQ_OK);
    (void)od_txq_process();
    CHECK(g_sent_n == 1u);                       /* chunk 0 is out */

    g_tag_dead = true;
    CHECK(od_config_read_pump() != OD_TXQ_OK);
    CHECK(!od_config_read_active());             /* terminal: the producer released itself */

    CASE("and it leaves nothing reserved, so the next command is not starved");
    CHECK(od_txq_reserved() == 0u);

    CASE("a later read is accepted normally rather than deferred behind the dead one");
    g_tag_dead = false;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&BLE, &r, g_blob, len) == OD_TXQ_OK);
    CHECK(od_config_read_active());
    od_config_read_cancel();
}

int main(void)
{
    test_full_read_unimpeded();
    test_backpressure_never_truncates();
    test_a_seal_failure_ends_the_read();
    test_a_terminal_failure_ends_the_read();
    test_load_failure();
    test_second_read_is_refused();
    test_cancel_releases_capacity();
    test_chunks_are_sealed_when_a_session_is_live();
    test_a_release_ends_the_read();
    test_sealed_chunk_limits();
    test_small_notification_limit();

    printf("config_read: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
