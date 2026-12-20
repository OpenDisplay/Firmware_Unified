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
#include "od_flash_app.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_slideshow.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"
#include "session_fake.h"
#if OD_CAP_IMGSTORE
#include "od_app_deadline.h"
#endif

#include <limits.h>

/* ------------------------------------------------------------------------- effect seam -- */

static char     g_fx[2048];
static size_t   g_fx_n;
static unsigned g_led, g_slot, g_slot_attempts, g_buzz;
static int8_t   g_temp = 20;
static bool g_has_nfc_field = true;
static bool g_queued, g_refreshing, g_slideshow, g_locked, g_irq_due;
static bool g_disconnected, g_host_transfer, g_queue_slot;
static uint32_t g_reload_ms;
static uint8_t g_rep[16];
static uint16_t g_rep_n;

uint32_t od_sec2_app_now_ms(void) { return 0u; }
void od_sec2_app_uid(uint8_t uid[8]) { memset(uid, 0, 8u); }
uint8_t od_sec2_app_dflags(void) { return 0u; }
const struct SecurityConfig *od_sec2_app_security(void) { return NULL; }
void od_sec2_app_claim_mode(struct od_sec2_claim_mode *out) { memset(out, 0, sizeof *out); }
bool od_sec2_app_scrub(void) { return false; }
void od_sec2_app_rest_sync(void) { }

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    (void)origin; (void)tag;
    return !g_disconnected;
}

static void disconnect_ble(void)
{
    CHECK(od_hal_radio_tag_is_live(OD_ORIGIN_BLE, 1u));
    g_ecdh_live = true;
    g_disconnected = true;
    od_sec2_disconnect();
    CHECK(!od_hal_radio_tag_is_live(OD_ORIGIN_BLE, 1u) && !g_ecdh_live);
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
bool od_display_from_slot_arm(uint8_t slot)
{
    g_slot_attempts++;
    if (g_host_transfer) {
        return false;
    }
    char b[16];
    snprintf(b, sizeof b, "D%u", (unsigned)slot);
    note(b);
    g_slot++;
    g_queued |= g_queue_slot;
    return g_queue_slot;
}
bool od_action_app_display_slot(uint8_t slot) { return od_display_from_slot_arm(slot); }
#if OD_CAP_SLIDESHOW
static bool g_next_playable;
#if OD_CAP_GROUP_SELECTION
static bool g_two_candidates, g_all_cold, g_backend_awake;

bool od_xfer_active(void) { return g_host_transfer; }
bool od_store_storing(void) { return false; }
const od_store_info_t *od_store_status(void)
{
    static const od_store_info_t info = {.mounted = true, .slot_count = 6u};
    return &info;
}
void od_flash_store_wake(void)
{
    CHECK(!g_backend_awake);
    g_backend_awake = true;
}
void od_flash_store_sleep(void)
{
    CHECK(g_backend_awake);
    g_backend_awake = false;
}
bool od_slideshow_app_scan(od_mut_span_t mask, uint8_t *count)
{
    CHECK(g_backend_awake && mask.n > 0u);
    *count = 6u;
    if (g_next_playable) {
        mask.p[0] |= 1u << 5u;
    }
    if (g_two_candidates) {
        mask.p[0] |= 1u << 4u;
    }
    return true;
}
od_slideshow_result_t od_slideshow_app_queue(uint8_t slot)
{
    CHECK(g_backend_awake);
    if (slot == 4u || g_all_cold) {
        ++g_slot_attempts;
        return OD_SLIDESHOW_SKIP;
    }
    return od_display_from_slot_arm(slot) ? OD_SLIDESHOW_QUEUED : OD_SLIDESHOW_STOP;
}
#else
static uint8_t g_slideshow_effect;

void od_slideshow_note_slot(uint8_t slot) { (void)slot; }
bool od_slideshow_step(uint8_t effect)
{
    g_slideshow_effect = effect;
    return g_next_playable && od_display_from_slot_arm(5u);
}
#endif
#endif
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
bool od_action_app_has_nfc_field(void) { return g_has_nfc_field; }
int8_t od_action_app_temperature_c(void) { return g_temp; }

static void fx_reset(void)
{
    g_fx_n = 0u;
    g_fx[0] = '\0';
    g_led = g_slot = g_slot_attempts = g_buzz = 0u;
}

/* ------------------------------------------------------------------------ table builder -- */

typedef struct {
    uint8_t b[OD_CONFIG_MAX_SIZE];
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
    if (t != NULL) {
        fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, t->b, t->n);
    }
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    (void)od_cfg_index_build();
    od_action_reload(g_reload_ms);
#if OD_CAP_GROUP_SELECTION
    od_slideshow_reset();
#endif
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
    (void)od_action_service(now);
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
    CHECK(od_action_stats()->last_temp_c == 29);
    CHECK(poll_at(now + 1999u, 25) == 0u);
    CHECK(od_action_stats()->last_temp_c == 29);
    CHECK(poll_at(now + 2000u, 25) == 1u);
    CHECK(od_action_stats()->last_temp_c == 25);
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
    CHECK(r0 == 1000u);
    CHECK(od_action_service(t0 + 1u) == 999u);
    CHECK(g_led == 1u);
    CHECK(od_action_service(t0 + 1000u) == OD_ACTION_IDLE);
    CHECK(g_led == 2u);

    CASE("temperature polling keeps running across the wrap");
    t.n = 0u;
    ent(&t, OD_TRIG_TEMP_ENTER, (uint16_t)(20u | (25u << 8)), true, 1u, ST_LED);
    const uint32_t poll_start = UINT32_MAX - 2999u;
    g_reload_ms = poll_start;
    store(&t);
    g_reload_ms = 0u;
    CHECK(poll_at(poll_start, 30) == 0u && od_action_stats()->last_temp_c == 30);
    CHECK(poll_at(poll_start + 2000u, 30) == 0u);
    CHECK(poll_at(poll_start + 2500u, 22) == 0u && od_action_stats()->last_temp_c == 30);
    CHECK(poll_at(999u, 22) == 0u && od_action_stats()->last_temp_c == 30);
    CHECK(poll_at(1000u, 22) == 1u && od_action_stats()->last_temp_c == 22);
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
    disconnect_ble();
    CHECK(od_action_service(2100u) == 0u && g_led == 2u);
    (void)od_action_service(2100u);
    CHECK(g_led == 3u && od_action_stats()->last_trigger == OD_TRIG_HOST);

    CASE("reload clears old work and retains an IRQ delivered after the boundary");
    od_action_trigger(OD_TRIG_BOOT, 0u);
    CHECK(od_action_service(3000u) == 100u);
    od_action_trigger(OD_TRIG_BOOT, 0u);
    g_queued = g_slideshow = g_irq_due = true;
    od_action_reload(3000u);
    CHECK(!g_queued && !g_slideshow && od_action_busy());
    (void)od_action_service(3100u);
    CHECK(g_led == 4u && od_action_stats()->fire_count == 1u);
    CHECK(od_action_stats()->last_trigger == OD_TRIG_HOST && !od_action_busy());

    CASE("start-up reload drops transient work and preserves retained slideshow state");
    od_action_trigger(OD_TRIG_BOOT, 0u);
    CHECK(od_action_service(4000u) == 100u);
    od_action_trigger(OD_TRIG_HOST, 5u);
    g_queued = g_slideshow = true;
    od_action_reload_retained(4000u);
    CHECK(!g_queued && g_slideshow && !od_action_busy());
    (void)od_action_service(4100u);
    CHECK(g_led == 4u && od_action_stats()->fire_count == 0u);

    CASE("claim entry drops transient work and rejects IRQs during claim mode");
    od_action_trigger(OD_TRIG_BOOT, 0u);
    CHECK(od_action_service(5000u) == 100u);
    od_action_trigger(OD_TRIG_BOOT, 0u);
    g_queued = g_irq_due = true;
    od_action_set_claim_mode(true, 5000u);
    CHECK(!g_queued && g_slideshow && !od_action_busy());
    od_action_trigger(OD_TRIG_HOST, 5u);
    od_action_set_claim_mode(false, 5100u);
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
            od_action_reload(5300u);
        } else {
            store(&t);
        }
        fx_reset();
        CHECK(!g_queued && !g_slideshow && !od_action_busy());
        (void)od_action_service(5400u);
        CHECK(g_led == 0u && od_action_stats()->fire_count == 0u);
    }
}

#define MINUTE_MS 60000u

static void test_timer_selection(void)
{
    tbl_t t = { .n = 0u };

    CASE("TIMER selects the first enabled entry with steps and posts its arg");
    ent(&t, OD_TRIG_TIMER, 0u, true, 0u, NULL);
    ent(&t, OD_TRIG_TIMER, 0u, false, 1u, ST_LED);
    const uint32_t selected = t.n;
    ent(&t, OD_TRIG_TIMER, 2u, true, 1u, ST_LED);
    ent(&t, OD_TRIG_TIMER, 0u, true, 1u, ST_SLOT);
    g_reload_ms = 700u;
    store(&t);
    (void)od_action_service(700u + MINUTE_MS);
    CHECK(od_action_stats()->active == (OD_CAP_IMGSTORE ? 4u : 3u));
    CHECK(od_action_service(700u + 2u * MINUTE_MS - 13u) == 13u);
    CHECK(g_led == 0u && !od_action_busy());
    CHECK(od_action_service(700u + 2u * MINUTE_MS) == 2u * MINUTE_MS);
    CHECK(g_led == 1u && g_slot == 0u && od_action_stats()->last_trigger == OD_TRIG_TIMER);

    CASE("a zero period in the selected entry disables TIMER");
    t.b[selected + 2u] = 0u;
    t.b[selected + OD_ACTION_ENTRY_HDR + OD_ACTION_STEP_LEN + 2u] = 1u;
    store(&t);
    (void)od_action_service(10u * MINUTE_MS);
    CHECK(od_action_stats()->fire_count == 0u && !od_action_busy());

    CASE("maximum period uses unsigned elapsed time across wrap");
    t.b[selected + 2u] = 0xFFu;
    t.b[selected + 3u] = 0xFFu;
    const uint32_t start = UINT32_MAX - 500u;
    const uint32_t period = UINT16_MAX * MINUTE_MS;
    g_reload_ms = start;
    store(&t);
    (void)od_action_service(start);
    CHECK(od_action_service(start + period / 4u) == 2000u && g_led == 0u);
    CHECK(od_action_service(start + period - 1u) == 1u && g_led == 0u);
    CHECK(od_action_service(start + period) == period && g_led == 1u);

    CASE("a retained start-up reload starts a fresh TIMER period");
    g_reload_ms = start + period + 900u;
    od_action_reload_retained(g_reload_ms);
    CHECK(od_action_service(g_reload_ms + period - 1u) == 1u && g_led == 1u);
    CHECK(od_action_service(g_reload_ms + period) == period && g_led == 2u);
    g_reload_ms = 0u;
}

#if OD_CAP_IMGSTORE
static void test_bg22_deadlines(void)
{
    const uint32_t start = UINT32_MAX - 1499u;
    const uint32_t period = UINT16_MAX * MINUTE_MS;
    const uint32_t max_arm = 131071999u;
    const uint8_t delayed_slot[][4] = {
        { OD_EFF_NONE, 0u, 0u, 255u }, { OD_EFF_DISPLAY_SLOT, 3u, 0u, 0u },
    };
    tbl_t t = { .n = 0u };
    g_reload_ms = start;

    CASE("BG22 idles with no action table");
    store(NULL);
    CHECK(od_cfg_find(OD_PKT_ACTION_TABLE, 0u) == NULL);
    (void)od_action_service(start);
    CHECK(od_app_sleep_delay(start, false, max_arm) == OD_ACTION_IDLE);

    CASE("BG22 idles with only a disabled temperature entry");
    ent(&t, OD_TRIG_TEMP_ENTER, (uint16_t)(20u | (25u << 8)), false, 1u, ST_LED);
    store(&t);
    (void)od_action_service(start);
    CHECK(od_app_sleep_delay(start, false, max_arm) == OD_ACTION_IDLE);

    CASE("BG22 idles with only a zero-step temperature entry");
    t.n = 0u;
    ent(&t, OD_TRIG_TEMP_ENTER, (uint16_t)(20u | (25u << 8)), true, 0u, NULL);
    store(&t);
    (void)od_action_service(start);
    CHECK(od_app_sleep_delay(start, false, max_arm) == OD_ACTION_IDLE);

    CASE("BG22 idles with a host-only table and processes a draw from its final step");
    t.n = 0u;
    ent(&t, OD_TRIG_HOST, 4u, true, 2u, delayed_slot);
    store(&t);
    g_queue_slot = true;
    (void)od_action_service(start);
    CHECK(od_app_sleep_delay(start, false, max_arm) == OD_ACTION_IDLE);
    od_action_trigger(OD_TRIG_HOST, 4u);
    CHECK(od_app_sleep_delay(start, false, max_arm) == 0u);
    CHECK(od_action_service(start) == 2550u);
    CHECK(od_action_next_delay(start) == 2550u);
    CHECK(od_app_sleep_delay(start + 1499u, false, max_arm) == 1051u);
    CHECK(od_action_service(start + 2549u) == 1u && !g_queued);
    (void)od_action_service(start + 2550u);
    CHECK(g_queued && od_action_next_delay(start + 2550u) == OD_ACTION_IDLE);
    CHECK(od_app_sleep_delay(start + 2550u, g_queued, max_arm) == 0u);
    od_action_trigger(OD_TRIG_HOST, 4u);
    CHECK(od_action_next_delay(start + 2550u) == OD_ACTION_IDLE);
    g_queued = false;
    CHECK(od_app_sleep_delay(start + 2550u, false, max_arm) == 0u);

    CASE("BG22 caps a TIMER-only arm and schedules the maximum period across wrap");
    t.n = 0u;
    ent(&t, OD_TRIG_TIMER, UINT16_MAX, true, 1u, ST_LED);
    store(&t);
    (void)od_action_service(start);
    CHECK(od_action_next_delay(start) == period);
    CHECK(od_app_sleep_delay(start, false, max_arm) == max_arm);
    const uint32_t near = start + period - 9u;
    (void)od_action_service(near);
    CHECK(od_app_sleep_delay(near, false, max_arm) == 9u);
    CHECK(od_app_sleep_delay(near + 9u, false, max_arm) == 0u);
    (void)od_action_service(near + 9u);
    CHECK(g_led == 1u);
    od_action_set_claim_mode(true, near + 9u);
    CHECK(od_app_sleep_delay(near + 9u, false, max_arm) == OD_ACTION_IDLE);
    od_action_set_claim_mode(false, near + 9u);

    CASE("BG22 picks the earliest poll, step or TIMER across wrap");
    ent(&t, OD_TRIG_HOST, 4u, true, 2u, delayed_slot);
    ent(&t, OD_TRIG_TEMP_ENTER, (uint16_t)(20u | (25u << 8)), true, 1u, ST_LED);
    store(&t);
    g_temp = INT8_MIN;
    od_action_trigger(OD_TRIG_HOST, 4u);
    (void)od_action_service(start);
    CHECK(od_app_sleep_delay(start, false, max_arm) == 2000u);
    CHECK(od_app_sleep_delay(start + 1499u, false, max_arm) == 501u);
    CHECK(poll_at(start + 2000u, 22) == 0u && od_action_stats()->last_temp_c == 22);
    CHECK(od_app_sleep_delay(start + 2000u, false, max_arm) == 550u);
    (void)od_action_service(start + 2550u);
    g_queued = false;
    (void)od_action_service(near);
    CHECK(od_app_sleep_delay(near, false, max_arm) == 9u);

    g_reload_ms = near;
    store(NULL);
    CHECK(od_app_sleep_delay(near, false, max_arm) == OD_ACTION_IDLE);
    g_reload_ms = 0u;
    g_queue_slot = false;
    g_temp = 20;
}
#endif

static void test_timer_malformed(void)
{
    static const struct {
        uint8_t len;
        uint8_t steps;
        bool found;
    } cases[] = {
        { 0u, 1u, false }, { 5u, 1u, false }, { 250u, 1u, false },
        { 6u, 1u, true }, { 42u, 9u, true },
    };
    CASE("TIMER selection and dispatch use the same malformed-entry bounds as ACTION_INFO");
    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; i++) {
        tbl_t t = { .n = cases[i].len < OD_ACTION_ENTRY_HDR ||
                         cases[i].len == 250u ? OD_ACTION_ENTRY_HDR : cases[i].len };
        t.b[0] = cases[i].len;
        t.b[1] = OD_TRIG_TIMER;
        t.b[4] = 1u;
        t.b[5] = cases[i].steps;
        ent(&t, OD_TRIG_TIMER, 1u, true, 1u, ST_LED);
        store(&t);
        (void)od_action_service(MINUTE_MS);
        CHECK(od_action_stats()->rejected == 1u);
        CHECK(od_action_stats()->active == (unsigned)cases[i].found);
        CHECK(g_led == (unsigned)cases[i].found);
    }

    CASE("an incomplete trailing header cannot contribute a TIMER entry");
    tbl_t t = { .n = OD_ACTION_ENTRY_HDR - 1u,
                .b = { 10u, OD_TRIG_TIMER, 1u, 0u, 1u } };
    store(&t);
    (void)od_action_service(MINUTE_MS);
    CHECK(od_action_stats()->entries == 0u && od_action_stats()->rejected == 0u && g_led == 0u);
}

static void test_timer_hold(void)
{
    tbl_t t = { .n = 0u };
    const uint8_t boot[][4] = { { OD_EFF_NONE, 0, 0, 10 }, { OD_EFF_LED_STOP, 0, 0, 0 } };
    ent(&t, OD_TRIG_TIMER, 1u, true, 1u, ST_LED);
    ent(&t, OD_TRIG_BOOT, 0u, true, 2u, boot);
    ent(&t, OD_TRIG_HOST, 5u, true, 1u, ST_LED);
    store(&t);

    CASE("an acknowledged FIRE starts before a TIMER due in the same service pass");
    const uint8_t id = 5u;
    CHECK(cmd(od_cmd_app_action_fire, &id, 1u) == OD_CMD_OK);
    CHECK(g_rep_n == 3u && g_rep[0] == RESP_ACK && g_rep[2] == id);
    CHECK(od_action_service(MINUTE_MS) == 0u);
    CHECK(od_action_stats()->last_trigger == OD_TRIG_HOST && g_led == 1u);
    CHECK(od_action_service(MINUTE_MS) == MINUTE_MS);
    CHECK(od_action_stats()->last_trigger == OD_TRIG_TIMER && g_led == 2u);

    CASE("TIMER is the earliest deadline during a sequence and waits its turn");
    store(&t);
    od_action_trigger(OD_TRIG_BOOT, 0u);
    CHECK(od_action_service(MINUTE_MS - 20u) == 20u);
    CHECK(od_action_service(MINUTE_MS) == 80u && g_led == 0u);
    CHECK(od_action_service(MINUTE_MS + 80u) == 0u);
    CHECK(od_action_service(MINUTE_MS + 80u) == MINUTE_MS && g_led == 1u);

    CASE("TIMER holds during a queued display and a refresh, coalescing missed periods");
    store(&t);
    g_queued = true;
    (void)od_action_service(3u * MINUTE_MS);
    CHECK(od_action_busy() && od_action_stats()->fire_count == 0u);
    g_queued = false;
    g_refreshing = true;
    (void)od_action_service(5u * MINUTE_MS);
    CHECK(od_action_busy() && od_action_stats()->fire_count == 0u);
    g_refreshing = false;
    CHECK(od_action_service(5u * MINUTE_MS) == MINUTE_MS && g_led == 1u);
    CHECK(od_action_service(5u * MINUTE_MS + 1u) == 2000u && g_led == 1u);

    CASE("a newer event replaces the held TIMER and leaves a fresh period");
    g_queued = true;
    (void)od_action_service(6u * MINUTE_MS);
    od_action_trigger(OD_TRIG_HOST, 5u);
    g_queued = false;
    (void)od_action_service(8u * MINUTE_MS);
    CHECK(od_action_stats()->last_trigger == OD_TRIG_HOST && g_led == 2u);
    (void)od_action_service(9u * MINUTE_MS - 1u);
    CHECK(g_led == 2u);
    (void)od_action_service(9u * MINUTE_MS);
    CHECK(g_led == 3u && od_action_stats()->last_trigger == OD_TRIG_TIMER);

    CASE("an IRQ between TIMER publication and dispatch wins and leaves a deadline");
    g_irq_due = true;
    CHECK(od_action_service(10u * MINUTE_MS) == MINUTE_MS);
    CHECK(od_action_stats()->last_trigger == OD_TRIG_HOST && g_led == 4u);
}

#if OD_CAP_IMGSTORE
static void test_timer_slot(void)
{
    tbl_t t = { .n = 0u };
    ent(&t, OD_TRIG_TIMER, 1u, true, 1u, ST_SLOT);
    ent(&t, OD_TRIG_TIMER, 0u, true, 1u, ST_LED);
    store(&t);

    CASE("a timer starts during a host transfer and spends a full period");
    g_queue_slot = true;
    g_host_transfer = true;
    CHECK(od_action_service(MINUTE_MS) == MINUTE_MS);
    CHECK(!od_action_busy() && g_slot_attempts == 1u && g_slot == 0u && g_led == 0u);
    CHECK(od_action_stats()->last_trigger == OD_TRIG_TIMER && od_action_stats()->fire_count == 1u);
    g_host_transfer = false;
    CHECK(od_action_service(2u * MINUTE_MS - 1u) == 1u && g_slot == 0u);

    CASE("an accepted TIMER draw suspends the period until its completion, including after disconnect");
    (void)od_action_service(2u * MINUTE_MS);
    CHECK(g_slot == 1u && g_queued && od_action_busy());
    g_disconnected = false;
    disconnect_ble();
    CHECK(g_queued);
    g_queued = false;
    g_refreshing = true;
    (void)od_action_service(4u * MINUTE_MS);
    CHECK(g_slot == 1u && od_action_stats()->fire_count == 2u);
    g_refreshing = false;
    const uint32_t done = 4u * MINUTE_MS + 540u;
    od_action_slot_done(done);
    CHECK(od_action_service(done + MINUTE_MS - 1u) == 1u && g_slot == 1u);
    (void)od_action_service(done + MINUTE_MS);
    CHECK(g_slot == 2u && g_queued);

    CASE("a config reload cancels a TIMER draw and establishes a new period");
    g_reload_ms = done + MINUTE_MS + 350u;
    store(&t);
    CHECK(!g_queued && !od_action_busy());
    od_action_slot_done(g_reload_ms + 100u);
    CHECK(od_action_service(g_reload_ms + MINUTE_MS - 1u) == 1u && g_slot == 0u);
    (void)od_action_service(g_reload_ms + MINUTE_MS);
    CHECK(g_slot == 1u && g_queued);

    CASE("failed or replaced requests use the same completion path");
    for (unsigned i = 1u; i <= 2u; i++) {
        const uint32_t end = g_reload_ms + (i + 1u) * MINUTE_MS + i * 40u;
        g_queued = false;
        od_action_slot_done(end);
        CHECK(od_action_service(end + MINUTE_MS - 1u) == 1u && g_slot == i);
        (void)od_action_service(end + MINUTE_MS);
        CHECK(g_slot == i + 1u && g_queued);
    }

    CASE("claim entry drops the pending TIMER draw and starts a fresh period");
    const uint32_t claim = g_reload_ms + 4u * MINUTE_MS + 500u;
    CHECK(g_queued);
    od_action_set_claim_mode(true, claim);
    CHECK(!g_queued && !od_action_busy());
    CHECK(od_action_service(claim + 100u) == OD_ACTION_IDLE && g_slot == 3u);
    od_action_set_claim_mode(false, claim + 200u);
    CHECK(od_action_service(claim + MINUTE_MS - 1u) == 1u && g_slot == 3u);
    (void)od_action_service(claim + MINUTE_MS);
    CHECK(g_slot == 4u && g_queued);

    g_reload_ms = 0u;
    g_queue_slot = false;
}

static void test_timer_slot_steps(void)
{
    static const uint8_t led_then_draw[][4] = {
        { OD_EFF_LED, 0x21, 8, 0 }, { OD_EFF_DISPLAY_SLOT, 3, 0, 0 },
    };
    static const uint8_t draw_then_led[][4] = {
        { OD_EFF_DISPLAY_SLOT, 3, 0, 10 }, { OD_EFF_LED, 0x21, 8, 0 },
    };
    tbl_t t = { .n = 0u };
    const uint32_t done = 3u * MINUTE_MS;
    g_queue_slot = true;

    CASE("TIMER LED followed by a draw starts its next period at draw completion");
    ent(&t, OD_TRIG_TIMER, 1u, true, 2u, led_then_draw);
    store(&t);
    CHECK(od_action_service(MINUTE_MS) == 0u && strcmp(g_fx, "L21/8 ") == 0);
    (void)od_action_service(MINUTE_MS);
    CHECK(g_queued && strcmp(g_fx, "L21/8 D3 ") == 0);
    (void)od_action_service(done);
    CHECK(od_action_stats()->fire_count == 1u);
    g_queued = false;
    od_action_slot_done(done);
    CHECK(od_action_service(done + MINUTE_MS - 1u) == 1u && g_led == 1u);
    CHECK(od_action_service(done + MINUTE_MS) == 0u && g_led == 2u);

    CASE("TIMER delayed LED can run while its draw is pending and leaves the draw deadline");
    t.n = 0u;
    ent(&t, OD_TRIG_TIMER, 1u, true, 2u, draw_then_led);
    store(&t);
    CHECK(od_action_service(MINUTE_MS) == 100u && g_queued && strcmp(g_fx, "D3 ") == 0);
    CHECK(od_action_service(MINUTE_MS + 99u) == 1u && g_led == 0u);
    CHECK(od_action_service(MINUTE_MS + 100u) == OD_ACTION_IDLE);
    CHECK(g_queued && strcmp(g_fx, "D3 L21/8 ") == 0);
    (void)od_action_service(done);
    CHECK(od_action_stats()->fire_count == 1u);
    g_queued = false;
    od_action_slot_done(done);
    CHECK(od_action_service(done + MINUTE_MS - 1u) == 1u && g_slot == 1u);
    CHECK(od_action_service(done + MINUTE_MS) == 100u && g_slot == 2u);
    g_queue_slot = false;
}

static void test_timer_slide_period(void)
{
    static const uint8_t slides[][4] = {
        { OD_EFF_DISPLAY_SLOT, 3, 0, 0 }, { OD_EFF_DISPLAY_SLOT, 4, 0, 0 },
    };
    static const uint8_t mixed[][4] = {
        { OD_EFF_DISPLAY_SLOT, 3, 0, 10 }, { OD_EFF_LED, 0x21, 8, 3 },
#if OD_CAP_SLIDESHOW
        { OD_ACTION_EFF_DISPLAY_NEXT, 0, 0, 0 },
#else
        { OD_EFF_DISPLAY_SLOT, 5, 0, 0 },
#endif
    };
    tbl_t t = { .n = 0u };
    const uint32_t done = 3u * MINUTE_MS + 500u;
    g_queue_slot = true;

    CASE("successive TIMER slides wait for completion and a full period");
    ent(&t, OD_TRIG_TIMER, 1u, true, 2u, slides);
    store(&t);
    CHECK(od_action_service(MINUTE_MS) == OD_ACTION_IDLE && g_queued);
    CHECK(od_action_next_delay(MINUTE_MS) == OD_ACTION_IDLE && od_action_busy());
    CHECK(od_action_service(done - 1u) == OD_ACTION_IDLE && g_slot_attempts == 1u);
    g_queued = false;
    od_action_slot_done(done);
    CHECK(od_app_sleep_delay(done, false, UINT32_MAX) == MINUTE_MS);
    CHECK(od_action_service(done + 1u) == MINUTE_MS - 1u && g_slot_attempts == 1u);
    CHECK(od_action_next_delay(done + MINUTE_MS - 1u) == 1u);
    CHECK(od_action_service(done + MINUTE_MS) == OD_ACTION_IDLE && g_queued);
    CHECK(strcmp(g_fx, "D3 D4 ") == 0 && od_action_stats()->fire_count == 1u);
    g_queued = false;
    od_action_slot_done(done + MINUTE_MS + 1u);
    CHECK(od_action_next_delay(done + MINUTE_MS + 1u) == MINUTE_MS && !od_action_busy());

    CASE("intervening LED follows its step delay while the TIMER draw is pending");
    t.n = 0u;
    ent(&t, OD_TRIG_TIMER, 1u, true, 3u, mixed);
    ent(&t, OD_TRIG_BUTTON_PRESS, 1u, true, 1u, ST_SLOT);
    ent(&t, OD_TRIG_HOST, 1u, true, 1u, ST_LED);
    store(&t);
#if OD_CAP_SLIDESHOW
    g_next_playable = true;
#endif
    CHECK(od_action_service(MINUTE_MS) == 100u && g_queued);
    CHECK(od_action_next_delay(MINUTE_MS + 99u) == 1u);
    CHECK(od_action_service(MINUTE_MS + 100u) == OD_ACTION_IDLE && g_led == 1u);
    CHECK(od_action_service(done - 1u) == OD_ACTION_IDLE && g_slot_attempts == 1u);
    g_queued = false;
    od_action_slot_done(done);
    CHECK(od_action_waiting_for_slide(done));
    od_action_trigger(OD_TRIG_BUTTON_PRESS, 1u);
    od_action_trigger(OD_TRIG_HOST, 1u);
    CHECK(od_action_service(done + MINUTE_MS - 1u) == 1u && g_slot_attempts == 1u);
    CHECK(od_action_waiting_for_slide(done + MINUTE_MS - 1u));
    CHECK(!od_action_waiting_for_slide(done + MINUTE_MS));
    CHECK(od_action_service(done + MINUTE_MS) == OD_ACTION_IDLE && g_queued);
    CHECK(strcmp(g_fx, "D3 L21/8 D5 ") == 0 && od_action_stats()->fire_count == 1u);
    g_queued = false;
    od_action_slot_done(done + MINUTE_MS + 1u);
    (void)od_action_service(done + MINUTE_MS + 1u);
    CHECK(od_action_stats()->last_trigger == OD_TRIG_HOST && g_led == 2u && g_slot == 2u);
#if OD_CAP_SLIDESHOW
    g_next_playable = false;
#endif

    CASE("a skipped TIMER slide starts a full period even across uptime wrap");
    t.n = 0u;
    ent(&t, OD_TRIG_TIMER, 1u, true, 2u, slides);
    g_reload_ms = UINT32_MAX - 2u * MINUTE_MS + 1u;
    store(&t);
    const uint32_t first = g_reload_ms + MINUTE_MS;
    g_host_transfer = true;
    CHECK(od_action_service(first) == MINUTE_MS && !g_queued && g_slot_attempts == 1u);
    g_host_transfer = false;
    CHECK(od_action_next_delay(first + 1u) == MINUTE_MS - 1u);
    CHECK(od_action_service(UINT32_MAX) == 1u && g_slot_attempts == 1u);
    CHECK(od_action_service(0u) == OD_ACTION_IDLE && g_queued && g_slot_attempts == 2u);
    CHECK(strcmp(g_fx, "D4 ") == 0 && od_action_stats()->fire_count == 1u);
    g_reload_ms = 0u;

    CASE("claim entry and config reload cancel an in-progress slide sequence");
    store(&t);
    (void)od_action_service(MINUTE_MS);
    g_queued = false;
    od_action_slot_done(MINUTE_MS + 1u);
    CHECK(od_action_waiting_for_slide(MINUTE_MS + 1u));
    od_action_set_claim_mode(true, MINUTE_MS + 2u);
    CHECK(!od_action_busy() && !od_action_waiting_for_slide(MINUTE_MS + 2u));
    od_action_set_claim_mode(false, MINUTE_MS + 3u);
    (void)od_action_service(2u * MINUTE_MS + 1u);
    CHECK(strcmp(g_fx, "D3 D3 ") == 0);
    g_queued = false;
    od_action_slot_done(2u * MINUTE_MS + 2u);
    CHECK(od_action_waiting_for_slide(2u * MINUTE_MS + 2u));
    od_action_reload(2u * MINUTE_MS + 3u);
    CHECK(!od_action_busy() && od_action_next_delay(2u * MINUTE_MS + 3u) == MINUTE_MS);
    (void)od_action_service(3u * MINUTE_MS + 3u);
    CHECK(strcmp(g_fx, "D3 D3 D3 ") == 0);
    g_queue_slot = false;
}
#endif

#if OD_CAP_SLIDESHOW
static void test_timer_next(void)
{
    const uint8_t next[][4] = { { OD_ACTION_EFF_DISPLAY_NEXT, 0u, 0u, 0u } };
    tbl_t t = { .n = 0u };
    ent(&t, OD_TRIG_TIMER, 1u, true, 1u, next);
    store(&t);

    CASE("TIMER NEXT restarts immediately when skipped or refused");
    CHECK(od_action_service(MINUTE_MS) == MINUTE_MS);
    CHECK(od_action_stats()->fire_count == 1u && g_slot_attempts == 0u && !g_queued);
    g_next_playable = true;
    CHECK(od_action_service(2u * MINUTE_MS - 1u) == 1u);
    CHECK(od_action_service(2u * MINUTE_MS) == MINUTE_MS);
    CHECK(od_action_stats()->fire_count == 2u && g_slot_attempts == 1u && !g_queued);

    CASE("TIMER NEXT starts its period at completion when accepted");
    g_queue_slot = true;
    CHECK(od_action_service(3u * MINUTE_MS - 1u) == 1u);
    (void)od_action_service(3u * MINUTE_MS);
    CHECK(od_action_stats()->fire_count == 3u && g_slot_attempts == 2u && g_queued);
    const uint32_t done = 5u * MINUTE_MS + 123u;
    (void)od_action_service(done);
    CHECK(od_action_stats()->fire_count == 3u && g_slot_attempts == 2u);
    g_queued = false;
    od_action_slot_done(done);
    CHECK(od_action_service(done + MINUTE_MS - 1u) == 1u && !g_queued);
    (void)od_action_service(done + MINUTE_MS);
    CHECK(od_action_stats()->fire_count == 4u && g_slot_attempts == 3u && g_queued);
    g_next_playable = g_queue_slot = false;
}
#endif

#if OD_CAP_GROUP_SELECTION
static void test_timer_group_walk(void)
{
    const uint8_t slides[][4] = {
        {OD_ACTION_EFF_DISPLAY_NEXT, 0u, 0u, 0u},
        {OD_ACTION_EFF_DISPLAY_NEXT, 0u, 0u, 0u},
    };
    tbl_t t = {.n = 0u};
    ent(&t, OD_TRIG_TIMER, 1u, true, 2u, slides);
    store(&t);
    g_two_candidates = g_all_cold = g_next_playable = g_queue_slot = true;

    CASE("an all-cold TIMER walk restarts once and waits one full period");
    CHECK(od_action_service(MINUTE_MS) == MINUTE_MS);
    CHECK(g_slot_attempts == 2u && !g_queued && !g_backend_awake);
    CHECK(od_action_stats()->fire_count == 1u);
    CHECK(od_action_waiting_for_slide(MINUTE_MS + 1u));
    CHECK(g_slot_attempts == 2u);
    CHECK(od_action_service(2u * MINUTE_MS - 1u) == 1u && g_slot_attempts == 2u);

    CASE("a TIMER walk with a skipped head starts its next period at draw completion");
    g_all_cold = false;
    CHECK(od_action_service(2u * MINUTE_MS) == OD_ACTION_IDLE);
    CHECK(g_slot_attempts == 4u && g_queued && od_slideshow_cursor() == 5u);
    const uint32_t done = 3u * MINUTE_MS + 13u;
    g_queued = false;
    od_action_slot_done(done);
    CHECK(od_action_service(done + MINUTE_MS - 1u) == 1u && g_slot_attempts == 4u);
    CHECK(od_action_service(done + MINUTE_MS) == OD_ACTION_IDLE && g_queued);
    CHECK(g_slot_attempts == 6u && od_action_stats()->fire_count == 2u);
    g_two_candidates = g_next_playable = g_queue_slot = g_queued = false;
    od_action_slot_done(done + MINUTE_MS + 1u);
}
#endif

static void check_info_counts(uint8_t entries, uint8_t active, uint8_t inactive, uint8_t rejected)
{
    CHECK(cmd(od_cmd_app_action_info, NULL, 0u) == OD_CMD_OK);
    CHECK(g_rep_n == 10u);
    CHECK(g_rep[2] == entries && g_rep[3] == active && g_rep[4] == inactive);
    CHECK(g_rep[5] == rejected);
    CHECK(g_rep[2] == (uint8_t)(g_rep[3] + g_rep[4]));
}

static void check_support(uint8_t trigger, uint8_t effect, bool supported)
{
    tbl_t t = { .n = 0u };
    const uint8_t step[1][4] = { { effect, 0, 0, 0 } };
    ent(&t, trigger, 0u, false, 1u, step);
    ent(&t, OD_TRIG_HOST, 0u, true, 0u, NULL);
    store(&t);
    check_info_counts(2u, (uint8_t)(1u + supported), !supported, 0u);
}

static void test_trigger_sources(void)
{
    CASE("ACTION_INFO counts NFC_FIELD only on builds with a field source");
    g_has_nfc_field = false;
    check_support(OD_TRIG_NFC_FIELD, OD_EFF_LED, false);
    g_has_nfc_field = true;
    check_support(OD_TRIG_NFC_FIELD, OD_EFF_LED, true);
}

static void test_temperature_limit(void)
{
    tbl_t t = { .n = 0u };

    CASE("16 temperature entries with steps fit, including disabled entries");
    for (unsigned i = 0u; i < 15u; i++) {
        ent(&t, OD_TRIG_TEMP_ENTER, 0x0A00u, i % 2u == 0u, 1u, ST_LED);
    }
    ent(&t, OD_TRIG_TEMP_ENTER, 0u, true, 0u, NULL);
    const uint32_t malformed = t.n;
    ent(&t, OD_TRIG_TEMP_ENTER, 0u, true, 1u, ST_LED);
    t.b[malformed + 5u] = 2u;
    ent(&t, OD_TRIG_TEMP_ENTER, 0x1914u, true, 1u, ST_LED);
    store(&t);
    check_info_counts(17u, 17u, 0u, 1u);

    CASE("17th temperature entry with steps is inactive and its edge does not fire");
    ent(&t, OD_TRIG_TEMP_ENTER, 0x231Eu, true, 1u, ST_LED);
    store(&t);
    check_info_counts(18u, 17u, 1u, 1u);
    g_temp = 15;
    (void)od_action_service(2000u);
    g_temp = 22;
    (void)od_action_service(4000u);
    CHECK(g_led == 1u);
    g_temp = 33;
    (void)od_action_service(6000u);
    CHECK(g_led == 1u);

    CASE("only entries with steps use temperature slots, even after the limit");
    ent(&t, OD_TRIG_TEMP_EXIT, 0u, true, 0u, NULL);
    for (unsigned i = 0u; i < 3u; i++) {
        ent(&t, OD_TRIG_TEMP_EXIT, 0x1914u, i != 1u, 1u, ST_LED);
    }
    store(&t);
    check_info_counts(22u, 18u, 4u, 1u);

    CASE("all temperature entries are inactive without a source");
    g_temp = INT8_MIN;
    store(&t);
    check_info_counts(22u, 0u, 22u, 1u);
    g_temp = 20;

    CASE("only 16 temperature entries are active in a 300-entry table");
    const unsigned entries = 300u;
    t.n = 0u;
    for (unsigned i = 0u; i < entries; i++) {
        ent(&t, OD_TRIG_TEMP_ENTER, 0x1914u, true, 1u, ST_LED);
    }
    store(&t);
    check_info_counts((uint8_t)entries, 16u, (uint8_t)(entries - 16u), 0u);
}

static void test_temperature_wake(void)
{
    CASE("a trailing disabled temperature entry leaves the 2 s wake scheduled");
    tbl_t t = { .n = 0u };
    ent(&t, OD_TRIG_TEMP_ENTER, 0x1914u, true, 1u, ST_LED);
    ent(&t, OD_TRIG_TEMP_ENTER, 0x231Eu, false, 1u, ST_LED);
    g_temp = 15;
    store(&t);
    (void)od_action_service(0u);
    CHECK(od_action_stats()->fire_count == 0u);
    CHECK(od_action_next_delay(0u) == 2000u);

    g_temp = 20;
    (void)od_action_service(2000u);
    CHECK(od_action_stats()->fire_count == 1u && g_led == 1u);
    CHECK(od_action_next_delay(2000u) == 2000u);
}

static void test_support(void)
{
    CASE("ACTION_INFO probes a candidate independent of enable and step count");
    check_support(OD_TRIG_HOST, OD_EFF_LED, true);
    check_support(OD_TRIG_HOST, OD_EFF_DISPLAY_SLOT, OD_CAP_IMGSTORE != 0);
    check_support(OD_TRIG_HOST, OD_ACTION_EFF_DISPLAY_NEXT, OD_CAP_SLIDESHOW != 0);
    check_support(OD_TRIG_HOST, OD_ACTION_EFF_DISPLAY_SHUFFLE, OD_CAP_SLIDESHOW != 0);
    check_support(OD_TRIG_HOST, OD_ACTION_EFF_DISPLAY_PREV, OD_CAP_SLIDESHOW != 0);
    check_support(OD_ACTION_TRIG_TIMER, OD_EFF_LED, true);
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
    const uint8_t steps[][4] = { { 0xFFu, 0, 0, 2 }, { OD_EFF_NONE, 0, 0, 0 } };
    ent(&t, OD_TRIG_HOST, 0u, true, 0u, NULL);
    ent(&t, OD_TRIG_HOST, 5u, true, 2u, steps);
    ent(&t, OD_TRIG_HOST, 5u, true, 1u, ST_LED);
    store(&t);
    od_action_trigger(OD_TRIG_HOST, 5u);
    CHECK(od_action_service(6000u) == 20u);
    CHECK(od_action_stats()->fire_count == 1u && g_led == 0u && g_slot == 0u);
    CHECK(od_action_service(6020u) == OD_ACTION_IDLE);

    CASE("all slideshow effects dispatch with a store and yield normally without one");
    for (uint8_t effect = OD_ACTION_EFF_DISPLAY_NEXT; effect <= OD_ACTION_EFF_DISPLAY_PREV; ++effect) {
        const uint8_t slide[][4] = { { effect, 0xFFu, 0xFFu, 2 }, { OD_EFF_NONE, 0, 0, 0 } };
        t.n = 0u;
        ent(&t, OD_TRIG_HOST, 5u, true, 2u, slide);
        store(&t);
        od_action_trigger(OD_TRIG_HOST, 5u);
        CHECK(od_action_service(7000u) == 20u);
#if OD_CAP_SLIDESHOW && !OD_CAP_GROUP_SELECTION
        CHECK(g_slideshow_effect == effect);
#endif
        CHECK(od_action_service(7020u) == OD_ACTION_IDLE);
    }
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
    test_trigger_sources();
    test_temperature_limit();
    test_temperature_wake();
    test_timer_selection();
#if OD_CAP_IMGSTORE
    test_bg22_deadlines();
#endif
    test_timer_malformed();
    test_timer_hold();
#if OD_CAP_IMGSTORE
    test_timer_slot();
    test_timer_slot_steps();
    test_timer_slide_period();
#endif
#if OD_CAP_SLIDESHOW
    test_timer_next();
#endif
#if OD_CAP_GROUP_SELECTION
    test_timer_group_walk();
#endif
#if OD_ESP32_LOW_BATTERY
    CASE("ESP32 runtime low-battery sleep waits for a held action");
    const tbl_t empty = { .n = 0u };
    store(&empty);
    CHECK(test_esp32_low_battery() == 0);
#endif
    printf("action: %u known bugs\n", fx_xfail_count);
    return OD_CHECK_REPORT_NONEMPTY("action", OD_CAP_IMGSTORE ? 50 : 8);
}
