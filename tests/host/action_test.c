/* action: od_action over a stored 0xB2 table -- every trigger, the temperature edges, the
 * validator vs the runner, and the uptime wrap. Effects are recorded through the
 * od_action_app seam; the table comes from the fake medium via od_cfg_index, as on target.
 */
#include "od_check.h"
#include "drive_fixture.h"

#include "od_action.h"
#include "od_action_app.h"
#include "od_caps.h"
#include "od_cfg_index.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"
#include "session_fake.h"

#include <limits.h>

/* ------------------------------------------------------------------------- effect seam -- */

static char     g_fx[2048];
static size_t   g_fx_n;
static unsigned g_led, g_slot, g_buzz;
static int8_t   g_temp = 20;
static bool g_queued, g_refreshing, g_slideshow, g_locked, g_irq_due;
static bool g_disconnected, g_host_transfer;
static uint8_t g_rep[16];
static uint16_t g_rep_n;

uint32_t od_sec2_app_now_ms(void) { return 0u; }
void od_sec2_app_uid(uint8_t uid[8]) { memset(uid, 0, 8u); }
uint8_t od_sec2_app_dflags(void) { return 0u; }
const struct SecurityConfig *od_sec2_app_security(void) { return NULL; }
void od_sec2_app_claim_mode(struct od_sec2_claim_mode *out) { memset(out, 0, sizeof *out); }
void od_sec2_app_claim_event(enum od_sec2_claim_event ev, uint32_t arg)
{
    (void)arg;
    g_disconnected |= ev == OD_SEC2_EV_DISCONNECTED;
}
bool od_sec2_app_scrub(void) { return false; }
void od_sec2_app_rest_sync(void) { }

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    (void)origin; (void)tag;
    return !g_disconnected;
}
od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag,
                                   const uint8_t *frame, uint16_t len)
{
    (void)origin; (void)tag;
    g_rep_n = len < sizeof g_rep ? len : (uint16_t)sizeof g_rep;
    memcpy(g_rep, frame, g_rep_n);
    return OD_RADIO_SENT;
}
void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t reason)
{
    (void)rp; (void)len; (void)reason;
}

static void note(const char *s)
{
    const size_t n = strlen(s);
    if (g_fx_n + n + 2u < sizeof g_fx) {
        memcpy(g_fx + g_fx_n, s, n);
        g_fx_n += n;
        g_fx[g_fx_n++] = ' ';
        g_fx[g_fx_n] = '\0';
    }
}

void od_action_app_led(uint8_t colour, uint8_t brightness)
{
    char b[24];
    snprintf(b, sizeof b, "L%02x/%u", colour, (unsigned)brightness);
    note(b);
    g_led++;
}
void od_action_app_led_stop(void) { note("S"); }
void od_action_app_display_slot(uint8_t slot)
{
    if (g_host_transfer) {
        return;
    }
    char b[16];
    snprintf(b, sizeof b, "D%u", (unsigned)slot);
    note(b);
    g_slot++;
}
bool od_action_app_display_busy(void) { return g_queued || g_refreshing; }
uint32_t od_action_app_lock(void)
{
    CHECK(!g_locked);
    g_locked = true;
    return 0u;
}
void od_action_app_unlock(uint32_t key)
{
    (void)key;
    CHECK(g_locked);
    g_locked = false;
    if (g_irq_due) {
        g_irq_due = false;
        od_action_trigger(OD_TRIG_HOST, 5u);
    }
}
void od_action_app_invalidate(bool reset_slideshow)
{
    CHECK(g_locked);
    g_queued = false;
    if (reset_slideshow) {
        g_slideshow = false;
    }
}
void od_action_app_buzzer(uint8_t melody)
{
    char b[16];
    snprintf(b, sizeof b, "B%u", (unsigned)melody);
    note(b);
    g_buzz++;
}
bool od_action_app_has_buzzer(void) { return true; }
int8_t od_action_app_temperature_c(void) { return g_temp; }

static void fx_reset(void)
{
    g_fx_n = 0u;
    g_fx[0] = '\0';
    g_led = g_slot = g_buzz = 0u;
}

/* ------------------------------------------------------------------------ table builder -- */

typedef struct {
    uint8_t b[256u * (OD_ACTION_ENTRY_HDR + OD_ACTION_STEP_LEN)];
    uint32_t n;
} tbl_t;

static void ent(tbl_t *t, uint8_t trig, uint16_t arg, bool enabled, uint8_t steps,
                const uint8_t (*st)[4])
{
    uint8_t *e = &t->b[t->n];
    e[0] = (uint8_t)(OD_ACTION_ENTRY_HDR + steps * OD_ACTION_STEP_LEN);
    e[1] = trig;
    e[2] = (uint8_t)arg;
    e[3] = (uint8_t)(arg >> 8);
    e[4] = enabled ? 1u : 0u;
    e[5] = steps;
    for (uint8_t i = 0; i < steps; i++) {
        memcpy(&e[6u + 4u * i], st[i], 4u);
    }
    t->n += e[0];
}

static void store(const tbl_t *t)
{
    fx_cfg_t c;
    const struct DisplayConfig d = fx_display(0u, 16u, 4u, 0u);

    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, t->b, t->n);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    (void)od_cfg_index_build();
    od_action_reload();
    fx_reset();
}

/* Service until idle (bounded); returns the clock reached. */
static uint32_t run(uint32_t now, unsigned max_ticks)
{
    for (unsigned i = 0; i < max_ticks; i++) {
        const uint32_t next = od_action_service(now);
        if (next == OD_ACTION_IDLE) {
            break;
        }
        now += next > 3000u ? 3000u : next;
    }
    return now;
}

static const uint8_t ST_LED[1][4] = { { OD_EFF_LED, 0x21, 8, 0 } };
static const uint8_t ST_SLOT[1][4] = { { OD_EFF_DISPLAY_SLOT, 3, 0, 0 } };

/* -------------------------------------------------------------------------------- tests -- */

#if OD_CAP_IMGSTORE   /* these tables name DISPLAY_SLOT steps */
static void test_each_trigger(void)
{
    tbl_t t = { .n = 0u };
    static const uint8_t st_boot[2][4] = { { OD_EFF_LED, 0x11, 4, 10 }, { OD_EFF_LED_STOP, 0, 0, 0 } };
    static const uint8_t st_nfc[1][4] = { { OD_EFF_BUZZER, 2, 0, 0 } };
    static const uint8_t st_host[1][4] = { { OD_EFF_DISPLAY_SLOT, 7, 0, 0 } };
    static const uint8_t st_long[1][4] = { { OD_EFF_DISPLAY_SLOT, 9, 0, 0 } };

    ent(&t, OD_TRIG_BOOT, 0u, true, 2u, st_boot);
    ent(&t, OD_TRIG_BUTTON_PRESS, 0u, true, 1u, ST_LED);
    ent(&t, OD_TRIG_NFC_FIELD, 0u, true, 1u, st_nfc);
    ent(&t, OD_TRIG_HOST, 0x1234u, true, 1u, st_host);
    ent(&t, OD_TRIG_BUTTON_LONG, 200u, true, 1u, st_long);
    store(&t);

    CASE("reload counts five entries; BUTTON_LONG is inactive (no target emits it)");
    CHECK(od_action_stats()->entries == 5u && od_action_stats()->active == 4u);
    CHECK(od_action_stats()->rejected == 0u && od_action_stats()->inactive == 1u);

    CASE("BOOT: both steps, the delay honoured between them");
    od_action_trigger(OD_TRIG_BOOT, 0u);
    CHECK(od_action_service(1000u) == 100u);     /* LED, then wait 10 cs */
    CHECK(strcmp(g_fx, "L11/4 ") == 0);
    CHECK(od_action_service(1050u) == 50u);      /* not yet */
    CHECK(od_action_service(1100u) == OD_ACTION_IDLE);
    CHECK(strcmp(g_fx, "L11/4 S ") == 0);
    CHECK(od_action_stats()->last_trigger == OD_TRIG_BOOT && od_action_stats()->fire_count == 1u);

    CASE("BUTTON_PRESS arg 0 on the entry matches any pin");
    fx_reset();
    od_action_trigger(OD_TRIG_BUTTON_PRESS, 1u << 2);
    (void)run(2000u, 10u);
    CHECK(g_led == 1u);

    CASE("NFC_FIELD");
    fx_reset();
    od_action_trigger(OD_TRIG_NFC_FIELD, 0u);
    (void)run(3000u, 10u);
    CHECK(strcmp(g_fx, "B2 ") == 0);

    CASE("HOST: only the matching id");
    fx_reset();
    od_action_trigger(OD_TRIG_HOST, 0x1235u);
    (void)run(4000u, 10u);
    CHECK(g_slot == 0u);
    od_action_trigger(OD_TRIG_HOST, 0x1234u);
    (void)run(5000u, 10u);
    CHECK(strcmp(g_fx, "D7 ") == 0);

    CASE("BUTTON_LONG: arg is a hold time, matched by equality");
    fx_reset();
    od_action_trigger(OD_TRIG_BUTTON_LONG, 250u);   /* held longer than the entry asks */
    (void)run(6000u, 10u);
    /* No target fires BUTTON_LONG yet, so this is the contract question, not a live bug:
     * a hold time compared with == only fires for a press of exactly 2.00 s. Pinned. */
    CHECK(g_slot == 0u);

    CASE("only the newest event held during a sequence runs afterward");
    fx_reset();
    od_action_trigger(OD_TRIG_BOOT, 0u);
    CHECK(od_action_service(7000u) == 100u);
    od_action_trigger(OD_TRIG_HOST, 0x1234u);
    od_action_trigger(OD_TRIG_NFC_FIELD, 0u);
    CHECK(od_action_service(7010u) == 90u && g_buzz == 0u && g_slot == 0u);
    CHECK(od_action_busy());
    CHECK(od_action_service(7100u) == 0u && g_buzz == 0u);
    CHECK(od_action_service(7100u) == OD_ACTION_IDLE);
    CHECK(g_buzz == 1u && g_slot == 0u && !od_action_busy());

    CASE("trigger NONE and an unknown trigger do nothing");
    fx_reset();
    od_action_trigger(OD_TRIG_NONE, 0u);
    od_action_trigger(0x55u, 0u);
    (void)run(10000u, 10u);
    CHECK(g_fx_n == 0u);
}

static void test_button_mask(void)
{
    tbl_t t = { .n = 0u };

    CASE("BUTTON-MASK: entry arg is a BinaryInputs pin bitmask; a press on pin 1 matches mask 0x03");
    ent(&t, OD_TRIG_BUTTON_PRESS, 0x0003u, true, 1u, ST_LED);
    store(&t);
    /* opendisplay_ble.c fires (1u << button_id); the entry arg is a mask. */
    od_action_trigger(OD_TRIG_BUTTON_PRESS, 1u << 1);
    (void)run(1000u, 10u);
    CHECK(g_led == 1u);

    CASE("the exact mask value still matches");
    od_action_trigger(OD_TRIG_BUTTON_PRESS, 0x0003u);
    (void)run(2000u, 10u);
    CHECK(g_led == 2u);

    CASE("a pin outside the mask does not match");
    od_action_trigger(OD_TRIG_BUTTON_PRESS, 1u << 2);
    (void)run(3000u, 10u);
    CHECK(g_led == 2u);
}

static void test_enable_live(void)
{
    tbl_t t = { .n = 0u };
    static const uint8_t st[3][4] = { { OD_EFF_LED, 1, 1, 10 }, { OD_EFF_LED, 2, 2, 10 },
                                      { OD_EFF_LED, 3, 3, 0 } };

    CASE("a disabled entry never fires");
    ent(&t, OD_TRIG_HOST, 0u, false, 1u, ST_LED);
    store(&t);
    od_action_trigger(OD_TRIG_HOST, 0u);
    (void)run(1000u, 10u);
    CHECK(g_led == 0u);

    CASE("clearing the enable bit mid-sequence stops it at the next step");
    t.n = 0u;
    ent(&t, OD_TRIG_HOST, 0u, true, 3u, st);
    store(&t);
    od_action_trigger(OD_TRIG_HOST, 0u);
    CHECK(od_action_service(1000u) == 100u);
    t.b[4] = 0u;
    {
        fx_cfg_t c;
        const struct DisplayConfig d = fx_display(0u, 16u, 4u, 0u);
        fx_cfg_begin(&c, 1u);
        fx_cfg_legacy_head(&c, &d);
        fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, t.b, t.n);
        fx_cfg_finish(&c);
        fx_cfg_store(&c);
        (void)od_cfg_index_build();       /* config write, no reload */
    }
    CHECK(od_action_service(1100u) == OD_ACTION_IDLE);
    CHECK(g_led == 1u);
}

static void test_validator_vs_runner(void)
{
    tbl_t t = { .n = 0u };
    static uint8_t st9[9][4];

    CASE("ACT-REJECTED-RUNS: a 9-step entry is rejected at reload but still runs on trigger");
    for (unsigned i = 0; i < 9u; i++) {
        st9[i][0] = OD_EFF_LED;
        st9[i][1] = (uint8_t)i;
        st9[i][2] = 1u;
        st9[i][3] = 255u;                 /* 2.55 s each: past the 8-step bound by inspection */
    }
    ent(&t, OD_TRIG_HOST, 0u, true, 9u, (const uint8_t (*)[4])st9);
    store(&t);
    CHECK(od_action_stats()->rejected == 1u && od_action_stats()->active == 0u);
    od_action_trigger(OD_TRIG_HOST, 0u);
    (void)run(1000u, 40u);
    /* find_entry() walks with the same entry_at() as reload, so an entry reload rejects
     * (past OD_ACTION_MAX_STEPS, or step_count disagreeing with entry_len) never runs. */
    CHECK(g_led == 0u);

    CASE("ACT-REJECTED-RUNS: step_count larger than entry_len does not run into the next entry");
    t.n = 0u;
    ent(&t, OD_TRIG_HOST, 0u, true, 1u, ST_LED);
    t.b[5] = 2u;                          /* claims two steps, holds one */
    ent(&t, OD_TRIG_NFC_FIELD, 0x0403u, true, 1u, ST_SLOT);
    store(&t);
    CHECK(od_action_stats()->rejected == 1u);
    od_action_trigger(OD_TRIG_HOST, 0u);
    (void)run(1000u, 10u);
    /* Run, its step 2 would be the next entry's header [0a 04 03 04] read as a step. */
    CHECK(g_led == 0u);

    CASE("ACT-RELOAD-STOPS: one malformed entry drops that entry, not the ones after it");
    /* od_action.h: "a fault found here drops one entry, never the table". The entry after
     * the rejected one is counted and runs: the stats describe what the device does. */
    fx_reset();
    od_action_trigger(OD_TRIG_NFC_FIELD, 0x0403u);
    (void)run(5000u, 10u);
    CHECK(g_slot == 1u);
    CHECK(od_action_stats()->entries == 1u && od_action_stats()->active == 1u);

    CASE("an entry_len running past the packet ends the walk: nothing after it is found");
    t.n = 0u;
    ent(&t, OD_TRIG_HOST, 0u, true, 1u, ST_LED);
    t.b[0] = 200u;                        /* past the 0xB2 body */
    store(&t);
    CHECK(od_action_stats()->rejected == 1u && od_action_stats()->entries == 0u);
    od_action_trigger(OD_TRIG_HOST, 0u);
    (void)run(6000u, 10u);
    CHECK(g_led == 0u);

    CASE("zero or undersized entry_len stops a walk even if more bytes follow");
    for (uint8_t len = 0u; len <= 5u; len += 5u) {
        t.n = 0u;
        ent(&t, OD_TRIG_HOST, 0u, true, 0u, NULL);
        t.b[0] = len;
        ent(&t, OD_TRIG_HOST, 0u, true, 1u, ST_LED);
        store(&t);
        od_action_trigger(OD_TRIG_HOST, 0u);
        (void)od_action_service(6100u);
        CHECK(od_action_stats()->rejected == 1u && od_action_stats()->entries == 0u);
        CHECK(g_led == 0u);
    }

    CASE("fewer than six trailing bytes are ignored, not rejected");
    t.n = 0u;
    ent(&t, OD_TRIG_HOST, 0u, true, 1u, ST_LED);
    t.b[t.n++] = 0u;
    t.b[t.n++] = 0u;
    store(&t);
    CHECK(od_action_stats()->entries == 1u && od_action_stats()->rejected == 0u);

    CASE("an unknown effect keeps the entry, inactive");
    t.n = 0u;
    {
        static const uint8_t st[1][4] = { { 0x40, 0, 0, 0 } };
        ent(&t, OD_TRIG_HOST, 0u, true, 1u, st);
    }
    store(&t);
    CHECK(od_action_stats()->entries == 1u && od_action_stats()->inactive == 1u);
    CHECK(od_action_stats()->rejected == 0u);

    CASE("an all-zero-delay entry yields between steps");
    t.n = 0u;
    {
        static const uint8_t st[3][4] = { { OD_EFF_LED, 1, 1, 0 }, { OD_EFF_LED, 2, 1, 0 },
                                          { OD_EFF_LED, 3, 1, 0 } };
        ent(&t, OD_TRIG_HOST, 0u, true, 3u, st);
    }
    store(&t);
    od_action_trigger(OD_TRIG_HOST, 0u);
    CHECK(od_action_service(100u) == 0u && g_led == 1u);
    CHECK(od_action_service(100u) == 0u && g_led == 2u);
    CHECK(od_action_service(100u) == OD_ACTION_IDLE && g_led == 3u);
}

/* Poll once at `now` with temperature `c`; returns how many sequences started. */
static unsigned poll_at(uint32_t now, int8_t c)
{
    const uint8_t before = od_action_stats()->fire_count;
    g_temp = c;
    (void)run(now, 4u);
    return (uint8_t)(od_action_stats()->fire_count - before);
}

static void test_temperature(void)
{
    tbl_t t = { .n = 0u };
    unsigned fires = 0u;
    uint32_t now = 10000u;

    CASE("TEMP_ENTER: boot inside the window is a baseline, not an edge");
    ent(&t, OD_TRIG_TEMP_ENTER, (uint16_t)((uint8_t)20 | ((uint16_t)(uint8_t)25 << 8)), true,
        1u, ST_LED);
    store(&t);
    CHECK(od_action_stats()->active == 1u);
    CHECK(poll_at(now, 22) == 0u);
    now += 2000u;
    CHECK(poll_at(now, 26) == 0u);       /* inside the 3 C exit band: still in */
    now += 2000u;
    CHECK(poll_at(now, 29) == 0u);       /* out: past hi + 3 */
    now += 2000u;
    CHECK(poll_at(now, 25) == 1u);       /* in: the edge, inclusive at hi */
    now += 2000u;
    CHECK(poll_at(now, 24) == 0u);       /* still in */

    CASE("hysteresis: +-1 C of sensor noise at the edge does not re-fire");
    {
        static const int8_t noise[] = { 26, 25, 26, 25, 26, 25, 26, 25 };
        for (unsigned i = 0; i < sizeof noise; i++) {
            now += 2000u;
            fires += poll_at(now, noise[i]);
        }
    }
    /* Exit needs t > hi + OD_ACTION_TEMP_HYST_C (3 C), so the dither at 25/26 never leaves. */
    CHECK(fires == 0u);

    CASE("polls closer than 2 s apart do not sample");
    now += 2000u;
    (void)poll_at(now, 29);
    CHECK(poll_at(now + 500u, 25) == 0u);
    CHECK(poll_at(now + 2000u, 25) == 1u);
    now += 2000u;

    CASE("negative window: arg bytes are signed");
    t.n = 0u;
    ent(&t, OD_TRIG_TEMP_ENTER, (uint16_t)((uint8_t)(int8_t)-10 | ((uint16_t)(uint8_t)(int8_t)-1 << 8)),
        true, 1u, ST_LED);
    store(&t);
    CHECK(poll_at(now, 5) == 0u);
    now += 2000u;
    CHECK(poll_at(now, -5) == 1u);
    now += 2000u;

    CASE("TEMP-SHARED-EDGE: two windows, one ENTER when moving into the second");
    t.n = 0u;
    ent(&t, OD_TRIG_TEMP_ENTER, (uint16_t)(0u | (10u << 8)), true, 1u, ST_LED);
    ent(&t, OD_TRIG_TEMP_ENTER, (uint16_t)(20u | (30u << 8)), true, 1u, ST_SLOT);
    store(&t);
    CHECK(poll_at(now, 15) == 0u);       /* baseline, outside both */
    fires = 0u;
    for (unsigned i = 0; i < 5u; i++) {  /* move into the second window and stay there */
        now += 2000u;
        fires += poll_at(now, 25);
    }
    /* TEMP-SHARED-EDGE: each temperature entry keeps its own edge state, so a second window
     * fires once on entry, not on every 2 s poll as a level. */
    CHECK(fires == 1u);
    CHECK(g_slot == 1u);

    CASE("no sensor: temperature entries report inactive");
    g_temp = INT8_MIN;
    store(&t);
    CHECK(od_action_stats()->inactive == 2u && od_action_stats()->active == 0u);
    g_temp = 20;
}

static void test_wrap(void)
{
    tbl_t t = { .n = 0u };
    static const uint8_t st[2][4] = { { OD_EFF_LED, 1, 1, 100 }, { OD_EFF_LED, 2, 1, 0 } };

    CASE("uptime wrap at 2^32 ms: a 1 s delay spanning the wrap");
    ent(&t, OD_TRIG_HOST, 0u, true, 2u, st);
    store(&t);
    od_action_trigger(OD_TRIG_HOST, 0u);
    const uint32_t t0 = 0xFFFFFF00u;
    const uint32_t r0 = od_action_service(t0);
    /* next_ms wrapped to 0x2E8; `next > now` is false, so the return reads 0 ("call me now")
     * instead of 1000. The following call recovers via the signed compare, so the cost is one
     * spurious wake per wrap (every 49.7 days on BG22, whose uptime is the 64-bit sleeptimer
     * cast down). Pinned. */
    CHECK(r0 == 0u);
    CHECK(od_action_service(t0 + 1u) == 999u);
    CHECK(g_led == 1u);
    CHECK(od_action_service(t0 + 1000u) == OD_ACTION_IDLE);
    CHECK(g_led == 2u);

    CASE("temperature polling keeps running across the wrap");
    t.n = 0u;
    ent(&t, OD_TRIG_TEMP_ENTER, (uint16_t)(20u | (25u << 8)), true, 1u, ST_LED);
    store(&t);
    CHECK(poll_at(0xFFFFF000u, 30) == 0u);
    CHECK(poll_at(0xFFFFF000u + 2000u, 30) == 0u);
    CHECK(poll_at(0xFFFFF000u + 4000u, 22) == 1u);   /* now = 0x0000_0BA0 */
}
#endif

/* ------------------------------------------------------------ CMD_ACTION_INFO / _FIRE -- */

static od_cmd_result_t cmd(od_cmd_result_t (*fn)(const od_cmd_ctx_t *, od_span_t),
                           const uint8_t *b, size_t n)
{
    od_tx_reservation_t res;
    const od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, &res,
                                             (uint16_t)(n + 2u), false);
    g_rep_n = 0u;
    g_disconnected = false;
    CHECK(od_txq_reserve(1u, &res) == OD_TXQ_OK);
    const od_cmd_result_t result = fn(&ctx, od_span_make(b, n));
    od_txq_release(&res);
    (void)od_txq_process();
    return result;
}

static void test_cmd_handlers(void)
{
    tbl_t t = { .n = 0u };
    static const uint8_t st_host[1][4] = { { OD_EFF_LED, 0x30, 2, 0 } };

    ent(&t, OD_TRIG_HOST, 5u, true, 1u, st_host);
    ent(&t, OD_TRIG_BUTTON_PRESS, 0u, true, 1u, ST_SLOT);
    {   /* malformed: entry_len 6 claims no steps, step_count says 1 -- rejected, walk goes on */
        static const uint8_t bad[6] = { 6u, OD_TRIG_BOOT, 0u, 0u, 1u, 1u };
        memcpy(&t.b[t.n], bad, sizeof bad);
        t.n += sizeof bad;
    }
    store(&t);

    CASE("ACTION_INFO: 10 bytes, [ACK][0x4C] + ActionInfoResponse incl. `tables`");
    {
        CHECK(cmd(od_cmd_app_action_info, NULL, 0u) == OD_CMD_OK);
        const uint8_t want[10] = { RESP_ACK, (uint8_t)CMD_ACTION_INFO, 2u,
                                   OD_CAP_IMGSTORE ? 2u : 1u, OD_CAP_IMGSTORE ? 0u : 1u,
                                   1u, 0u, 0u, (uint8_t)od_action_stats()->last_temp_c, 1u };
        CHECK(g_rep_n == sizeof want && memcmp(g_rep, want, sizeof want) == 0);
    }

    CASE("ACTION_FIRE echoes host_id and only records the trigger");
    {
        const uint8_t id = 5u;
        CHECK(cmd(od_cmd_app_action_fire, &id, 1u) == OD_CMD_OK);
        const uint8_t want[3] = { RESP_ACK, (uint8_t)CMD_ACTION_FIRE, 5u };
        CHECK(g_rep_n == 3u && memcmp(g_rep, want, 3u) == 0);
        CHECK(g_led == 0u && od_action_stats()->fire_count == 0u);
        (void)run(10000u, 10u);
        CHECK(strcmp(g_fx, "L30/2 ") == 0);
        CHECK(od_action_stats()->last_trigger == OD_TRIG_HOST &&
              od_action_stats()->fire_count == 1u);
    }

    CASE("ACTION_FIRE with no body fires host_id 0, which matches no entry with arg 5");
    {
        fx_reset();
        CHECK(cmd(od_cmd_app_action_fire, NULL, 0u) == OD_CMD_OK);
        CHECK(g_rep_n == 3u && g_rep[2] == 0u);
        (void)run(20000u, 10u);
        CHECK(g_led == 0u && od_action_stats()->fire_count == 1u);
    }
}

static void test_hold_and_invalidate(void)
{
    tbl_t t = { .n = 0u };
    static const uint8_t start[][4] = { { OD_EFF_NONE, 0, 0, 10 }, { OD_EFF_LED, 1, 1, 0 } };
    ent(&t, OD_TRIG_BOOT, 0u, true, 2u, start);
    ent(&t, OD_TRIG_HOST, 5u, true, 1u, ST_LED);
    ent(&t, OD_TRIG_HOST, 6u, true, 1u, ST_SLOT);
    store(&t);

    CASE("a transfer alone allows the event to start even when it prevents queuing a slot");
    g_host_transfer = true;
    od_action_trigger(OD_TRIG_HOST, 6u);
    (void)od_action_service(900u);
    CHECK(od_action_stats()->fire_count == 1u && g_slot == 0u && !od_action_busy());
    g_host_transfer = false;

    CASE("queued display and refresh hold FIRE until display work clears");
    uint8_t id = 5u;
    g_queued = true;
    CHECK(cmd(od_cmd_app_action_fire, &id, 1u) == OD_CMD_OK);
    (void)od_action_service(1000u);
    CHECK(g_led == 0u && od_action_busy());
    g_queued = false;
    g_refreshing = true;
    (void)od_action_service(1100u);
    CHECK(g_led == 0u && od_action_busy());
    g_refreshing = false;
    (void)od_action_service(1200u);
    CHECK(g_led == 1u && !od_action_busy());

    CASE("an acknowledged FIRE held behind a sequence survives SEC2 disconnect");
    od_action_trigger(OD_TRIG_BOOT, 0u);
    CHECK(od_action_service(2000u) == 100u);
    CHECK(cmd(od_cmd_app_action_fire, &id, 1u) == OD_CMD_OK);
    CHECK(g_rep_n == 3u && g_rep[0] == RESP_ACK && g_rep[2] == id);
    od_sec2_disconnect();
    CHECK(g_disconnected);
    CHECK(od_action_service(2100u) == 0u && g_led == 2u);
    (void)od_action_service(2100u);
    CHECK(g_led == 3u && od_action_stats()->last_trigger == OD_TRIG_HOST);

    CASE("reload clears old work and retains an IRQ delivered after the boundary");
    od_action_trigger(OD_TRIG_BOOT, 0u);
    CHECK(od_action_service(3000u) == 100u);
    od_action_trigger(OD_TRIG_BOOT, 0u);
    g_queued = g_slideshow = g_irq_due = true;
    od_action_reload();
    CHECK(!g_queued && !g_slideshow && od_action_busy());
    (void)od_action_service(3100u);
    CHECK(g_led == 4u && od_action_stats()->fire_count == 1u);
    CHECK(od_action_stats()->last_trigger == OD_TRIG_HOST && !od_action_busy());

    CASE("start-up reload drops transient work and preserves retained slideshow state");
    od_action_trigger(OD_TRIG_BOOT, 0u);
    CHECK(od_action_service(4000u) == 100u);
    od_action_trigger(OD_TRIG_HOST, 5u);
    g_queued = g_slideshow = true;
    od_action_reload_retained();
    CHECK(!g_queued && g_slideshow && !od_action_busy());
    (void)od_action_service(4100u);
    CHECK(g_led == 4u && od_action_stats()->fire_count == 0u);

    CASE("claim entry drops transient work and rejects IRQs during claim mode");
    od_action_trigger(OD_TRIG_BOOT, 0u);
    CHECK(od_action_service(5000u) == 100u);
    od_action_trigger(OD_TRIG_BOOT, 0u);
    g_queued = g_irq_due = true;
    od_action_set_claim_mode(true);
    CHECK(!g_queued && g_slideshow && !od_action_busy());
    od_action_trigger(OD_TRIG_HOST, 5u);
    od_action_set_claim_mode(false);
    (void)od_action_service(5100u);
    CHECK(g_led == 4u && !od_action_busy());
    od_action_trigger(OD_TRIG_HOST, 5u);
    (void)od_action_service(5200u);
    CHECK(g_led == 5u);

    CASE("a committed config replacement and clear both invalidate runner and queue state");
    for (unsigned clear = 0u; clear < 2u; clear++) {
        od_action_trigger(OD_TRIG_BOOT, 0u);
        CHECK(od_action_service(5300u) == 100u);
        od_action_trigger(OD_TRIG_HOST, 5u);
        g_queued = g_slideshow = true;
        if (clear) {
            CHECK(od_config_store_clear() == OD_CONFIG_STORE_OK);
            (void)od_cfg_index_build();
            od_action_reload();
        } else {
            store(&t);
        }
        fx_reset();
        CHECK(!g_queued && !g_slideshow && !od_action_busy());
        (void)od_action_service(5400u);
        CHECK(g_led == 0u && od_action_stats()->fire_count == 0u);
    }
}

static void check_support(uint8_t trigger, uint8_t effect, bool supported)
{
    tbl_t t = { .n = 0u };
    const uint8_t step[1][4] = { { effect, 0, 0, 0 } };
    ent(&t, trigger, 0u, false, 1u, step);
    ent(&t, OD_TRIG_HOST, 0u, true, 0u, NULL);
    store(&t);
    CHECK(cmd(od_cmd_app_action_info, NULL, 0u) == OD_CMD_OK);
    CHECK(g_rep[2] == 2u && g_rep[3] == 1u + supported && g_rep[4] == !supported);
}

static void test_support(void)
{
    CASE("ACTION_INFO probes a candidate independent of enable and step count");
    check_support(OD_TRIG_HOST, OD_EFF_LED, true);
    check_support(OD_TRIG_HOST, OD_EFF_DISPLAY_SLOT, OD_CAP_IMGSTORE != 0);
    check_support(OD_TRIG_HOST, OD_ACTION_EFF_DISPLAY_NEXT, false);
    check_support(OD_TRIG_HOST, OD_ACTION_EFF_DISPLAY_SHUFFLE, false);
    check_support(OD_TRIG_HOST, OD_ACTION_EFF_DISPLAY_PREV, false);
    check_support(OD_ACTION_TRIG_TIMER, OD_EFF_LED, false);
    check_support(OD_ACTION_TRIG_WAKE, OD_EFF_LED, false);

    CASE("ACTION_INFO entry and support counts each wrap modulo 256");
    for (unsigned inactive = 0u; inactive < 2u; inactive++) {
        tbl_t t = { .n = 0u };
        for (unsigned i = 0u; i < 256u; i++) {
            ent(&t, inactive ? OD_ACTION_TRIG_WAKE : OD_TRIG_HOST, 0u, true, 1u, ST_LED);
        }
        store(&t);
        CHECK(cmd(od_cmd_app_action_info, NULL, 0u) == OD_CMD_OK);
        CHECK(g_rep[2] == 0u && g_rep[3] == 0u && g_rep[4] == 0u && g_rep[5] == 0u);
    }

    CASE("zero steps never shadow a match, an unsupported effect still does");
    tbl_t t = { .n = 0u };
    const uint8_t steps[][4] = { { OD_ACTION_EFF_DISPLAY_NEXT, 0, 0, 2 }, { OD_EFF_NONE, 0, 0, 0 } };
    ent(&t, OD_TRIG_HOST, 0u, true, 0u, NULL);
    ent(&t, OD_TRIG_HOST, 5u, true, 2u, steps);
    ent(&t, OD_TRIG_HOST, 5u, true, 1u, ST_LED);
    store(&t);
    od_action_trigger(OD_TRIG_HOST, 5u);
    CHECK(od_action_service(6000u) == 20u);
    CHECK(od_action_stats()->fire_count == 1u && g_led == 0u && g_slot == 0u);
    CHECK(od_action_service(6020u) == OD_ACTION_IDLE);
}

#if OD_ESP32_LOW_BATTERY
int test_esp32_low_battery(void);
#endif

int main(void)
{
    fake_reset();
#if OD_CAP_IMGSTORE
    test_each_trigger();
    test_button_mask();
    test_enable_live();
    test_validator_vs_runner();
    test_temperature();
    test_wrap();
#endif
    test_cmd_handlers();
    test_hold_and_invalidate();
    test_support();
#if OD_ESP32_LOW_BATTERY
    CASE("ESP32 runtime low-battery sleep waits for a held action");
    CHECK(test_esp32_low_battery() == 0);
#endif
    printf("action: %u known bugs\n", fx_xfail_count);
    return OD_CHECK_REPORT_NONEMPTY("action", OD_CAP_IMGSTORE ? 50 : 8);
}
