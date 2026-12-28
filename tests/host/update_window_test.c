/* update_window_test.c -- the update window (od_claim_mode.h, SECURITY_V3 6.1): when an unclaimed
 * display takes ENTER_DFU, over the real boot sequence, key records and gate. Built twice: with
 * BG22's profile, and for Telink with its command and updater files over the simulated flash. */
#include "od_claim_mode.h"
#include "od_gate.h"
#include "od_hal_reset.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_sec2_wire.h"
#include "session_fake.h"

#include <stdio.h>
#include <string.h>

static unsigned g_checks, g_failures;
static const char *g_case = "";
#define CASE(name) (g_case = (name))
#define CHECK(c)                                                                \
    do {                                                                        \
        ++g_checks;                                                             \
        if (!(c)) {                                                             \
            ++g_failures;                                                       \
            printf("FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, g_case, #c);     \
        }                                                                       \
    } while (0)

#define SECOND 1000u
#define MINUTE (60u * SECOND)
#define DAY    (24u * 60u * MINUTE)

static uint32_t g_now, g_cause;
static bool g_purge_fails;
static uint8_t g_sent[OD_TX_FRAME_MAX];
static uint16_t g_sent_n;
static const od_reply_t BLE = { OD_ORIGIN_BLE, 3u };

od_radio_result_t od_hal_radio_send(od_origin_t o, uint32_t tag, const uint8_t *f, uint16_t n)
{
    (void)o; (void)tag;
    memcpy(g_sent, f, n);
    g_sent_n = n;
    return OD_RADIO_SENT;
}
bool od_hal_radio_tag_is_live(od_origin_t o, uint32_t tag) { (void)o; (void)tag; return true; }
void od_txq_app_dropped(const od_reply_t *rp, uint16_t n, od_radio_result_t why)
{
    (void)rp; (void)n; (void)why;
}
bool od_claim_app_storage_purge(void) { return !g_purge_fails; }
uint32_t od_hal_reset_cause(void) { return g_cause; }
uint32_t od_sec2_app_now_ms(void) { return g_now; }
void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, UID, 8u); }
uint8_t od_sec2_app_dflags(void) { return 0u; }
const struct SecurityConfig *od_sec2_app_security(void) { return NULL; }

#if OD_TEST_TLSR
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_tlsr_ota.h"
static void enter_dfu(od_tx_reservation_t *r)
{
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(BLE, r, 0u, false);
    CHECK(od_cmd_app_enter_dfu(&ctx, od_span_none()) == OD_CMD_OK);
}
#endif

static void boot(uint32_t cause)
{
    g_now = 5u;
    g_cause = cause;
    od_txq_reset();
    od_security_boot(NULL, false, false, NULL);
}

static void run_until(uint32_t until)
{
    const uint32_t step = until - g_now > DAY ? MINUTE : 50u;

    while (g_now < until) {
        g_now += until - g_now < step ? until - g_now : step;
        od_claim_mode_tick();
    }
}

/* ENTER_DFU in plaintext: 0 = it ran, else the code of the refusal. */
static uint8_t ask(void)
{
    uint8_t scratch[OD_SEC2_PLAIN_MAX];
    od_tx_reservation_t r;
    od_gate_result_t g;

    g_sent_n = 0u;
    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    g = od_gate_admit(&r, &BLE, CMD_ENTER_DFU, od_span_none(), scratch, sizeof scratch);
#if OD_TEST_TLSR
    if (g.outcome == OD_FRAME_ACCEPTED) enter_dfu(&r);
#endif
    od_txq_release(&r);
    (void)od_txq_process();
    if (g.outcome == OD_FRAME_ACCEPTED) return 0u;
    CHECK(g_sent_n == 3u && g_sent[1] == (uint8_t)CMD_ENTER_DFU);
    return g_sent[2];
}

static void put_state(uint8_t flags)
{
    const struct od_sec2_state_rec st = { .flags = flags };
    uint8_t rec[OD_SEC2_OS2S_LEN];
    od_sec2_os2s_encode(&st, rec);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, rec, sizeof rec));
}

static void put_owner(uint16_t key_gen)
{
    const struct od_sec2_key_rec k = { .origin = OD_SEC2_ORIGIN_CLAIMED, .gen = key_gen, .key = { 1u } };
    uint8_t rec[OD_SEC2_OS2K_LEN];
    od_sec2_os2k_encode(&k, rec);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_KEY, rec, sizeof rec));
}

static void new_display(void)
{
    fake_reset();
    g_secret_fail_after = -1;
}

static void opened(void)
{
    new_display();
    boot(OD_HAL_RESET_POWER_ON);
    run_until(20u * SECOND);
    CHECK(ask() == 0u);
}

static void test_time(void)
{
    CASE("open from 10 s to 10 min after power-on, then CLAIM_FIRST for good");
    new_display();
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(ask() == OD_GATE_CLAIM_FIRST);
    run_until(OD_CM_T_CLEAR_MS - 50u);
    CHECK(ask() == OD_GATE_CLAIM_FIRST);
    run_until(OD_CM_T_CLEAR_MS);
    CHECK(ask() == 0u);
    run_until(10u * MINUTE - 1u);
    CHECK(ask() == 0u);
    run_until(10u * MINUTE);
    CHECK(ask() == OD_GATE_CLAIM_FIRST);
    CHECK(od_sec2_dfu_needs_unlock());

    CASE("a clock that starts again after 49.7 days does not open it");
    run_until(20u * MINUTE);
    run_until(UINT32_MAX);
    g_now = 0u;
    run_until(5u * MINUTE);
    CHECK(ask() == OD_GATE_CLAIM_FIRST);
}

static void test_causes(void)
{
    static const uint32_t cause[] = {
        OD_HAL_RESET_PIN, OD_HAL_RESET_BROWNOUT, OD_HAL_RESET_POWER_ON_OR_BROWNOUT,
        OD_HAL_RESET_SOFTWARE, OD_HAL_RESET_WATCHDOG, OD_HAL_RESET_LOCKUP, OD_HAL_RESET_SLEEP_WAKE,
        OD_HAL_RESET_DEBUG, OD_HAL_RESET_OTHER, OD_HAL_RESET_POWER_ON | OD_HAL_RESET_PIN,
        OD_HAL_RESET_POWER_ON | OD_HAL_RESET_SOFTWARE, 0u
    };
    unsigned i;

    CASE("no other start opens it, also not a restart inside the window");
    for (i = 0u; i < sizeof cause / sizeof cause[0]; ++i) {
        opened();
        boot(cause[i]);
        run_until(MINUTE);
        CHECK(ask() == OD_GATE_CLAIM_FIRST);
    }
}

static void test_claim(void)
{
    uint8_t rec[OD_SEC2_OS2K_LEN];
    struct od_sec2_state_rec st;

    CASE("a claim that starts closes it, whether or not it succeeds");
    opened();
    od_claim_mode_update_close();
    CHECK(ask() == OD_GATE_CLAIM_FIRST);
    run_until(MINUTE);
    CHECK(ask() == OD_GATE_CLAIM_FIRST);

    CASE("a claim before it opens keeps it shut");
    new_display();
    boot(OD_HAL_RESET_POWER_ON);
    od_claim_mode_update_close();
    run_until(MINUTE);
    CHECK(ask() == OD_GATE_CLAIM_FIRST);

    CASE("a key on its way into the store refuses as before");
    opened();
    CHECK(od_sec2_owner_begin(1u, MASTER, rec));
    CHECK(ask() == 0xFEu);

    CASE("a display that locks while it is open");
    opened();
    od_sec2_force_locked();
    CHECK(!od_claim_mode_update_open(OD_UPDATE_WINDOW_END_MIN) && ask() == 0xFEu);

    CASE("claimed and locked displays never open it");
    new_display();
    put_state(0u);
    put_owner(0u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(od_sec2_state() == OD_SEC2_CLAIMED);
    run_until(MINUTE);
    CHECK(ask() == 0xFEu && !od_claim_mode_update_open(OD_UPDATE_WINDOW_END_MIN));
    od_sec2_os2s_get(&st, NULL);
    CHECK((st.flags & OD_SEC2_OS2S_WINDOW_ONE) == 0u);  /* and count none */
    new_display();
    boot(OD_HAL_RESET_POWER_ON);
    od_sec2_force_locked();
    run_until(MINUTE);
    CHECK(ask() == 0xFEu);
}

static void test_supply(void)
{
    unsigned i;

    CASE("a supply that gives way again and again gets seven windows, then none");
    new_display();
    for (i = 0u; i < 10u; ++i) {
        boot(OD_HAL_RESET_POWER_ON);
        run_until(5u * MINUTE);
        CHECK(ask() == (i < 7u ? 0u : OD_GATE_CLAIM_FIRST));
    }

    CASE("starts shorter than 10 s use none, and the fifth is still the factory reset");
    for (i = 0u; i < 5u; ++i) {
        boot(OD_HAL_RESET_POWER_ON);
        run_until(5u * SECOND);
        CHECK(ask() == OD_GATE_CLAIM_FIRST || i == 4u);
    }
    boot(OD_HAL_RESET_SOFTWARE);        /* the restart that ends the reset */
    run_until(MINUTE);
    CHECK(ask() == OD_GATE_CLAIM_FIRST);
    for (i = 0u; i < 4u; ++i) {
        boot(OD_HAL_RESET_POWER_ON);
        run_until(5u * SECOND);
    }
    boot(OD_HAL_RESET_SOFTWARE);
    for (i = 0u; i < 8u; ++i) {
        boot(OD_HAL_RESET_POWER_ON);
        run_until(MINUTE);
        CHECK(ask() == (i < 7u ? 0u : OD_GATE_CLAIM_FIRST));
    }
}

static void test_store(void)
{
    CASE("a store that takes no write keeps it shut");
    new_display();
    g_secret_fail_after = 0;
    boot(OD_HAL_RESET_POWER_ON);
    run_until(MINUTE);
    CHECK(ask() == OD_GATE_CLAIM_FIRST);

    CASE("only the write that counts it is refused: shut too");
    new_display();
    g_secret_fail_after = 1;            /* the start's k + 1 */
    boot(OD_HAL_RESET_POWER_ON);
    run_until(MINUTE);
    CHECK(ask() == OD_GATE_CLAIM_FIRST);

    CASE("an erasure still owed after an unclaim keeps it shut");
    new_display();
    put_state(OD_SEC2_OS2S_PURGE);
    g_purge_fails = true;
    boot(OD_HAL_RESET_POWER_ON);
    run_until(MINUTE);
    CHECK(ask() == OD_GATE_CLAIM_FIRST);
    g_purge_fails = false;
    boot(OD_HAL_RESET_POWER_ON);
    run_until(MINUTE);
    CHECK(ask() == 0u);
}

#if OD_TEST_TLSR
#include "fake_tlsr_flash.h"
#include "od_config_store.h"
#include "od_tlsr_layout.h"

static uint8_t g_note[OD_TLSR_OTA_REPLY_MAX];
void od_tlsr_ota_app_notify(const uint8_t *p, uint8_t n) { memcpy(g_note, p, n); }
void od_tlsr_ota_app_before_install(void) { }
void od_tlsr_ota_app_boot_info(uint8_t info[2]) { info[0] = info[1] = 0u; }
void od_tlsr_install(uint32_t len) { (void)len; }

static uint8_t op(uint8_t code, uint32_t arg, const uint8_t *p, uint16_t n)
{
    uint8_t d[5 + 240] = { code, (uint8_t)arg, (uint8_t)(arg >> 8), (uint8_t)(arg >> 16) };
    uint8_t out[OD_TLSR_OTA_REPLY_MAX] = { 0 };
    unsigned i;

    if (n != 0u) memcpy(&d[5], p, n);
    memset(g_note, 0, sizeof g_note);
    if (od_tlsr_ota_write(d, code <= 2u ? (uint16_t)(5u + n) : 1u, out) == 0u) {
        for (i = 0u; i < 80u; ++i) od_tlsr_ota_service(g_now);
        return g_note[1];
    }
    return out[1];
}

static uint32_t image(uint8_t *img, uint32_t raw)
{
    uint32_t i, crc;

    memset(img, 0x11, raw);
    memcpy(&img[8], "KNLT", 4u);
    for (i = 0u; i < 4u; ++i) img[OD_TLSR_HDR_SIZE_OFF + i] = (uint8_t)((raw + 4u) >> (8u * i));
    crc = od_config_store_crc32(img, raw) ^ 0xFFFFFFFFu;
    for (i = 0u; i < 4u; ++i) img[raw + i] = (uint8_t)(crc >> (8u * i));
    return raw + 4u;
}

static void staged(uint32_t begin_at)
{
    static uint8_t img[4804];
    const uint32_t len = image(img, 4800u);
    uint32_t off;

    fake_flash_reset();
    od_tlsr_ota_link_closed();
    od_tlsr_ota_reset();
    opened();
    run_until(begin_at);
    CHECK(op(1u, len, NULL, 0u) == OD_TLSR_OTA_OK);
    for (off = 0u; off < len; off += 200u) {
        (void)op(2u, off, &img[off], (uint16_t)(len - off < 200u ? len - off : 200u));
    }
    CHECK(op(3u, 0u, NULL, 0u) == OD_TLSR_OTA_OK);
    CHECK(od_tlsr_ota_state() == OD_TLSR_OTA_VERIFIED);
}

static void test_telink_updater(void)
{
    CASE("the updater needs ENTER_DFU inside the window too");
    fake_flash_reset();
    od_tlsr_ota_link_closed();
    od_tlsr_ota_reset();
    new_display();
    boot(OD_HAL_RESET_POWER_ON);
    run_until(MINUTE);
    CHECK(op(1u, 4804u, NULL, 0u) == OD_TLSR_OTA_E_LOCKED);

    CASE("an update that was let in is installed, also after minute 10");
    staged(10u * MINUTE - SECOND);
    run_until(15u * MINUTE - 1u);
    CHECK(op(4u, 0u, NULL, 0u) == OD_TLSR_OTA_OK);

    CASE("minute 15 ends it");
    staged(10u * MINUTE - SECOND);
    run_until(15u * MINUTE);
    CHECK(op(4u, 0u, NULL, 0u) == OD_TLSR_OTA_E_LOCKED);
    CHECK(op(1u, 4804u, NULL, 0u) == OD_TLSR_OTA_E_LOCKED);

    CASE("a new link after minute 10 gets nothing");
    staged(10u * MINUTE - SECOND);
    run_until(11u * MINUTE);
    od_tlsr_ota_link_closed();
    CHECK(ask() == OD_GATE_CLAIM_FIRST);
    CHECK(op(4u, 0u, NULL, 0u) == OD_TLSR_OTA_E_LOCKED);

    CASE("a claim that starts ends it at once");
    staged(MINUTE);
    od_claim_mode_update_close();
    CHECK(op(4u, 0u, NULL, 0u) == OD_TLSR_OTA_E_LOCKED);
    CHECK(op(1u, 4804u, NULL, 0u) == OD_TLSR_OTA_E_LOCKED);
}
#endif

int main(void)
{
    test_time();
    test_causes();
    test_claim();
    test_supply();
    test_store();
#if OD_TEST_TLSR
    test_telink_updater();
#endif
    printf("update_window: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
