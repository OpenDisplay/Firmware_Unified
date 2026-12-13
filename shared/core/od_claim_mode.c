/* od_claim_mode.c -- the security boot, the boot history and the claim-mode session.
 * See od_claim_mode.h for the rules; SECURITY_V2 sections 7 and 10.1, FACTORY_RESET.md 3 and 5. */
#include "od_claim_mode.h"

#include <string.h>

#include "od_adv_app.h"
#include "od_cfg_policy.h"
#include "od_claim_app.h"
#include "od_config_store.h"
#include "od_factory_reset.h"
#include "od_hal_reset.h"
#include "od_hal_secret.h"
#include "od_log.h"
#include "od_sec2_app.h"
#include "od_sec2_trace.h"

OD_STATIC_ASSERT(OD_CM_MAX_RENDERS >= 1u && OD_CM_MAX_RENDERS < 0xFFu, "render cap");
OD_STATIC_ASSERT(OD_CM_MAX_RESTARTS < 0xFFu, "restart cap");

/* OS2C, in retained RAM: "OS2C" | ver 1 | kind | renders | restarts | config_locked | entry |
 * 0 0 | crc32 = 16 bytes. Lost on power loss, which is what ends a session on a power cut.
 * `entry` = 1 marks the reset that a button hold made to enter kind HOLD: the boot that reads it
 * is the session's first, not a restart.
 * The same 16 bytes hold the quarantine instead, when no session is running: kind = OS2C_QUAR,
 * bytes 10..11 = seconds left (LE16), the rest 0. */
#define OS2C_VER  0x01u
#define OS2C_QUAR 0xF0u

/* OS2B, in od_hal_secret: "OS2B" | ver 1 | n | 8 x (pin, flags) | crc32 = 26 bytes. The buttons
 * of the config as of the last counted boot (SECURITY_V2 7.11). */
#define OS2B_VER 0x01u
#define OS2B_LEN 26u
#define OS2B_MAX 8u
OD_STATIC_ASSERT(OD_CM_HOLD_BUTTONS <= OS2B_MAX, "OS2B holds 8 buttons");

static struct {
    /* boot history */
    uint8_t  k;              /* short_boots as read at boot */
    bool     counted;
    bool     arm_due;        /* write k+1 at T_ARM */
    bool     armed;          /* k+1 written, the T_CLEAR write still owed */
    bool     history;        /* this boot maintains the count at all */

    /* session */
    bool     active;
    bool     claimed;
    bool     config_locked;
    bool     setup_due;
    bool     code_due;
    bool     ending;
    enum od_claim_kind kind;
    enum od_claim_end  end;
    uint8_t  renders;
    uint8_t  restarts;
    uint32_t code;
    uint32_t deadline;
    uint32_t code_at;
    uint32_t end_at;
    uint32_t boost_until;    /* ENTER + OD_CM_BOOST_MS */
    uint32_t boost_next;     /* next re-arm */

    /* quarantine */
    bool     quar;
    uint32_t quar_until;

    /* the button hold */
    bool     entry;          /* this session's OS2C is the hold's own reset, not a restart yet */
    bool     accept;         /* the accept window is open */
#if OD_CM_HOLD_BUTTONS > 0
    uint8_t  completed;      /* one-based index of the button that completed the pattern */
    bool     carry;          /* a button that woke the device may still be in its hold */
    bool     sampled;
    uint8_t  nb;             /* buttons in btn[] */
    uint32_t accept_until;
    uint32_t blank_until;
    uint32_t carry_until;
    uint32_t sample_at;
    uint32_t link;           /* BLE connection that owns the entry samples */
    struct od_hold_button btn[OD_CM_HOLD_BUTTONS];   /* snapshot buttons still in the config */
    struct od_hold_pin    pin[OD_CM_HOLD_BUTTONS];
#endif
} c;

static uint32_t now_ms(void)
{
    return od_sec2_app_now_ms();
}

static bool before(uint32_t a, uint32_t b)   /* a is before b, wrap-safe */
{
    return (int32_t)(a - b) < 0;
}

bool od_claim_cause_counted(uint32_t cause)
{
    const uint32_t ok = OD_HAL_RESET_POWER_ON | OD_HAL_RESET_PIN | OD_HAL_RESET_POWER_ON_OR_BROWNOUT;

    return cause != 0u && (cause & ~ok) == 0u;
}

/* ------------------------------------------------------------------------- OS2C --- */

static void put_crc(uint8_t *r, uint32_t n)
{
    const uint32_t crc = od_config_store_crc32(r, n);

    r[n] = (uint8_t)(crc & 0xFFu);
    r[n + 1u] = (uint8_t)((crc >> 8) & 0xFFu);
    r[n + 2u] = (uint8_t)((crc >> 16) & 0xFFu);
    r[n + 3u] = (uint8_t)(crc >> 24);
}

static bool crc_ok(const uint8_t *r, uint32_t n)
{
    const uint32_t crc = (uint32_t)r[n] | ((uint32_t)r[n + 1u] << 8) |
                         ((uint32_t)r[n + 2u] << 16) | ((uint32_t)r[n + 3u] << 24);

    return crc == od_config_store_crc32(r, n);
}

static bool retained_put(uint8_t kind, const uint8_t body[6])
{
    uint8_t r[OD_HAL_RETAINED_LEN];

    memcpy(r, "OS2C", 4u);
    r[4] = OS2C_VER;
    r[5] = kind;
    memcpy(&r[6], body, 6u);
    put_crc(r, 12u);
    return od_hal_retained_write(r);
}

/* The retained record, if it is a valid one: its kind byte, and bytes 6..11 in `body`. */
static bool retained_get(uint8_t *kind, uint8_t body[6])
{
    uint8_t r[OD_HAL_RETAINED_LEN];

    if (!od_hal_retained_read(r) || memcmp(r, "OS2C", 4u) != 0 || r[4] != OS2C_VER ||
        !crc_ok(r, 12u)) {
        return false;
    }
    *kind = r[5];
    memcpy(body, &r[6], 6u);
    return true;
}

static bool os2c_put(void)
{
    const uint8_t b[6] = { c.renders, c.restarts, (uint8_t)(c.config_locked ? 1u : 0u),
                           (uint8_t)(c.entry ? 1u : 0u), 0u, 0u };

    return retained_put((uint8_t)c.kind, b);
}

static bool os2c_get(void)
{
    uint8_t kind;
    uint8_t b[6];

    if (!retained_get(&kind, b) ||
        (kind != (uint8_t)OD_CLAIM_KIND_FRESH && kind != (uint8_t)OD_CLAIM_KIND_GESTURE &&
         kind != (uint8_t)OD_CLAIM_KIND_HOLD) ||
        b[0] > OD_CM_MAX_RENDERS || b[2] > 1u || b[3] > 1u || b[4] != 0u || b[5] != 0u) {
        return false;
    }
    c.kind = (enum od_claim_kind)kind;
    c.renders = b[0];
    c.restarts = b[1];
    c.config_locked = b[2] != 0u;
    c.entry = b[3] != 0u;
    return true;
}

/* ------------------------------------------------------------------- quarantine --- */

/* Section 7.12. Retained RAM only: a power cycle ends it. */
static void quar_put(void)
{
    const uint32_t left = before(now_ms(), c.quar_until) ? c.quar_until - now_ms() : 0u;
    const uint32_t sec = (left + 999u) / 1000u;
    const uint8_t b[6] = { 0u, 0u, 0u, 0u, (uint8_t)(sec & 0xFFu), (uint8_t)(sec >> 8) };

    (void)retained_put(OS2C_QUAR, b);
}

/* Milliseconds of quarantine the retained record carries, 0 when it is not one. */
static uint32_t quar_get(void)
{
    uint8_t kind;
    uint8_t b[6];
    uint32_t sec;

    if (!retained_get(&kind, b) || kind != OS2C_QUAR) {
        return 0u;
    }
    sec = (uint32_t)b[4] | ((uint32_t)b[5] << 8);
    return (sec > OD_CM_QUARANTINE_MS / 1000u ? OD_CM_QUARANTINE_MS / 1000u : sec) * 1000u;
}

static void quar_start(void)
{
    c.quar = true;
    c.quar_until = now_ms() + OD_CM_QUARANTINE_MS;
    quar_put();
}

/* ---------------------------------------------------------------------- the count --- */

static void count_put(uint8_t v)
{
    struct od_sec2_state_rec st;
    bool valid;

    od_sec2_os2s_get(&st, &valid);
    if (st.short_boots != v) {
        const bool ok = od_sec2_os2s_put(st.flags, v);

        OD_SEC2_TRACE("boot history: short_boots %u -> %u at %u ms (%s)", (unsigned)st.short_boots,
                      (unsigned)v, (unsigned)now_ms(), ok ? "ok" : "WRITE FAILED");
        (void)ok;
    }
}

/* The on-period ends now (sleep, power-off, planned reboot): an armed count is not a short one. */
static void count_disarm(void)
{
    if (c.armed) {
        count_put(0u);
        c.armed = false;
    }
    c.arm_due = false;
}

static void clear_fresh(void)
{
    struct od_sec2_state_rec st;
    bool valid;

    od_sec2_os2s_get(&st, &valid);
    if ((st.flags & OD_SEC2_OS2S_FRESH) != 0u) {
        (void)od_sec2_os2s_put((uint8_t)(st.flags & ~OD_SEC2_OS2S_FRESH), st.short_boots);
    }
}

/* ---------------------------------------------------------------- the button hold --- */

#if OD_CM_HOLD_BUTTONS > 0

/* The stored snapshot, 0 buttons when there is none. */
static uint8_t os2b_get(struct od_hold_button *b)
{
    uint8_t r[OS2B_LEN];
    uint8_t i;
    uint8_t n;

    if (!od_hal_secret_read(OD_HAL_SECRET_BUTTONS, r, OS2B_LEN) || memcmp(r, "OS2B", 4u) != 0 ||
        r[4] != OS2B_VER || r[5] > OS2B_MAX || !crc_ok(r, OS2B_LEN - 4u)) {
        return 0u;
    }
    n = r[5] > OD_CM_HOLD_BUTTONS ? (uint8_t)OD_CM_HOLD_BUTTONS : r[5];
    for (i = 0u; i < n; ++i) {
        b[i].pin = r[6u + 2u * i];
        b[i].flags = r[7u + 2u * i];
    }
    return n;
}

static void os2b_put(const struct od_hold_button *b, uint8_t n)
{
    uint8_t r[OS2B_LEN];
    uint8_t i;

    if (n == 0u) {
        (void)od_hal_secret_erase(OD_HAL_SECRET_BUTTONS);
        return;
    }
    memset(r, 0, sizeof r);
    memcpy(r, "OS2B", 4u);
    r[4] = OS2B_VER;
    r[5] = n;
    for (i = 0u; i < n; ++i) {
        r[6u + 2u * i] = b[i].pin;
        r[7u + 2u * i] = b[i].flags;
    }
    put_crc(r, OS2B_LEN - 4u);
    (void)od_hal_secret_write(OD_HAL_SECRET_BUTTONS, r, OS2B_LEN);
}

static bool btn_in(const struct od_hold_button *set, uint8_t n, const struct od_hold_button *b)
{
    uint8_t i;

    for (i = 0u; i < n; ++i) {
        if (set[i].pin == b->pin && set[i].flags == b->flags) {
            return true;
        }
    }
    return false;
}

/* The config's buttons, at most OD_CM_HOLD_BUTTONS. */
static uint8_t live_buttons(struct od_hold_button *live)
{
    uint8_t n;

    memset(live, 0, OD_CM_HOLD_BUTTONS * sizeof *live);
    n = od_claim_app_buttons(live, (uint8_t)OD_CM_HOLD_BUTTONS);
    return n > OD_CM_HOLD_BUTTONS ? (uint8_t)OD_CM_HOLD_BUTTONS : n;
}

static bool btn_pressed(uint8_t i)
{
    const int lvl = od_claim_app_pin_read(c.btn[i].pin);

    return lvl >= 0 && (lvl == 0) == ((c.btn[i].flags & OD_HOLD_BTN_ACTIVE_LOW) != 0u);
}

static void hold_cancel(void)
{
    __atomic_store_n(&c.completed, 0u, __ATOMIC_RELAXED);
    c.link = 0u;
}

/* Drop every button the config in use no longer has, and start each pattern over. With `wake`,
 * a button that is down now is taken as held from now. */
static void hold_reset(bool wake)
{
    struct od_hold_button live[OD_CM_HOLD_BUTTONS];
    const uint8_t n = live_buttons(live);
    uint8_t i;
    uint8_t k = 0u;

    for (i = 0u; i < c.nb; ++i) {
        if (btn_in(live, n, &c.btn[i])) {
            c.btn[k++] = c.btn[i];
        }
    }
    c.nb = k;
    __atomic_store_n(&c.completed, 0u, __ATOMIC_RELAXED);
    c.carry = false;
    for (i = 0u; i < c.nb; ++i) {
        const bool down = wake && btn_pressed(i);

        od_hold_pin_init(&c.pin[i], down);
        c.carry = c.carry || down;
    }
    c.sampled = false;
}

/* The snapshot: on a counted boot it becomes the config's buttons (written only when it
 * changed); on any other boot the stored one is used. Either way only buttons the config still
 * has count, so a button added over the radio is not usable until someone cycles the power. */
static void hold_boot(uint32_t cause)
{
    struct od_hold_button live[OD_CM_HOLD_BUTTONS];
    struct od_hold_button snap[OD_CM_HOLD_BUTTONS];
    const uint8_t n = live_buttons(live);
    uint8_t ns;
    uint8_t i;
    bool same;

    memset(snap, 0, sizeof snap);
    ns = os2b_get(snap);
    if (c.counted) {
        same = n == ns;
        for (i = 0u; same && i < n; ++i) {
            same = live[i].pin == snap[i].pin && live[i].flags == snap[i].flags;
        }
        if (!same) {
            os2b_put(live, n);
        }
        memcpy(c.btn, live, sizeof c.btn);
        c.nb = n;
    } else {
        memcpy(c.btn, snap, sizeof c.btn);
        c.nb = ns;
    }
    if ((cause & OD_HAL_RESET_SLEEP_WAKE) != 0u && c.nb != 0u) {
        /* The target sets its buttons up after this call, and the wake read needs them now. */
        for (i = 0u; i < c.nb; ++i) {
            (void)od_claim_app_pin_input(c.btn[i].pin,
                                         (c.btn[i].flags & OD_HOLD_BTN_PULL_UP) != 0u,
                                         (c.btn[i].flags & OD_HOLD_BTN_PULL_DOWN) != 0u);
        }
        od_claim_app_wait_ms(5u);
    }
    hold_reset((cause & OD_HAL_RESET_SLEEP_WAKE) != 0u);
    c.carry_until = now_ms() + OD_HOLD_MAX_MS + OD_HOLD_POST_MS + 1000u;
}

static bool hold_armed(void)
{
    return c.nb != 0u && od_sec2_state() == OD_SEC2_UNCLAIMED;
}

#if OD_CM_HOLD_NEEDS_LINK
static bool carrying(void)
{
    return c.carry && before(now_ms(), c.carry_until);
}
#endif

static void accept_open(void)
{
    const uint32_t t = now_ms();

    c.accept = true;
    c.accept_until = t + OD_CM_ACCEPT_MS;
    c.blank_until = t + OD_CM_HOLD_BLANK_MS;
    if (before(c.deadline, c.accept_until)) {
        c.deadline = c.accept_until;
    }
    od_claim_app_signal(OD_CLAIM_SIG_NONE, 0u);   /* an indicator would blank every sample */
    hold_reset(false);
    OD_SEC2_TRACE("claim verified: waiting %u ms for the accept hold on %u button(s)",
                  (unsigned)OD_CM_ACCEPT_MS, (unsigned)c.nb);
}

/* The hold that enters claim mode completed: kind HOLD starts with a software reset, like a
 * session continuing, so the whole device starts from a known state. Without the retained
 * record there would be no session after the reset, so then there is no reset either. */
static void hold_enter(void)
{
    c.kind = OD_CLAIM_KIND_HOLD;
    c.renders = 0u;
    c.restarts = 0u;
    c.config_locked = true;
    c.entry = true;
    if (!os2c_put()) {
        c.entry = false;
        c.kind = OD_CLAIM_KIND_NONE;
        return;
    }
    count_disarm();
    od_log_info("claim mode: button hold, restarting into kind HOLD");
    od_hal_reset_reboot();
}

static bool hold_allowed(void)
{
    return c.nb != 0u && !c.ending && (c.active ? c.accept : hold_armed());
}

bool od_claim_mode_hold_wanted(void)
{
#if OD_CM_HOLD_NEEDS_LINK
    return hold_allowed() && (c.active || carrying() || od_claim_app_link_id(false) != 0u);
#else
    return hold_allowed();
#endif
}

static void hold_commit(uint8_t completed)
{
    if (completed == 0u || completed > c.nb) {
        return;
    }
    const uint8_t i = (uint8_t)(completed - 1u);

    if (c.accept) {
        c.accept = false;
        OD_SEC2_TRACE("accept hold completed");
        (void)od_sec2_claim_accept();
    } else {
        struct od_hold_button live[OD_CM_HOLD_BUTTONS];
        const uint8_t n = live_buttons(live);

        if (!btn_in(live, n, &c.btn[i])) {
            return;
        }
#if OD_CM_HOLD_NEEDS_LINK
        if (od_claim_app_link_id(true) != c.link) {
            return;
        }
#endif
        hold_enter();
    }
}

static uint8_t hold_sample(uint32_t t)
{
    bool blank = false;
    uint8_t completed = 0u;
    uint8_t i;

    if (c.sampled && (uint32_t)(t - c.sample_at) < OD_FR_SAMPLE_MS) {
        return 0u;
    }
    if (c.accept) {
        if (od_claim_app_hold_blank() ||
            (c.sampled && (uint32_t)(t - c.sample_at) > OD_CM_HOLD_GAP_MS)) {
            c.blank_until = t + OD_CM_HOLD_BLANK_MS;
        }
        blank = before(t, c.blank_until);
    }
    c.sampled = true;
    c.sample_at = t;
    for (i = 0u; i < c.nb; ++i) {
        if (od_hold_pin_step(&c.pin[i], btn_pressed(i), blank, t) == OD_HOLD_DONE &&
            completed == 0u) {
            completed = (uint8_t)(i + 1u);
        }
    }
    return completed;
}

static void hold_tick(uint32_t t, bool waiting)
{
    if (waiting && c.active) {
        return;
    }
    if (!hold_allowed()) {
        hold_cancel();
        return;
    }
#if OD_CM_HOLD_NEEDS_LINK
    if (!c.active) {
        const uint32_t link = waiting ? c.link : od_claim_app_link_id(false);

        if (link != c.link) {
            if (c.link != 0u || (link != 0u && !carrying())) {
                hold_reset(false);
            }
            c.link = link;
        }
        if (link == 0u && (waiting || !carrying())) {
            return;
        }
    }
#endif
    if (__atomic_load_n(&c.completed, __ATOMIC_RELAXED) == 0u) {
        __atomic_store_n(&c.completed, hold_sample(t), __ATOMIC_RELAXED);
    }
#if OD_CM_HOLD_NEEDS_LINK
    if (!c.active && c.link == 0u) {
        __atomic_store_n(&c.completed, 0u, __ATOMIC_RELAXED);
        return;
    }
#endif
    if (!waiting) {
        /* A reboot request can clear the completion from another task. */
        const uint8_t completed = __atomic_exchange_n(&c.completed, 0u, __ATOMIC_RELAXED);

        hold_commit(completed);
    }
}

#else /* no buttons on this target */

static void hold_boot(uint32_t cause) { (void)cause; }
static bool hold_armed(void) { return false; }
static void accept_open(void) { }
static void hold_tick(uint32_t t, bool waiting) { (void)t; (void)waiting; }
static void hold_cancel(void) { }
bool od_claim_mode_hold_wanted(void) { return false; }

#endif

/* -------------------------------------------------------------------- the session --- */

static void end_session(enum od_claim_end why)
{
    if (c.ending) {
        return;
    }
    c.ending = true;
    c.end = why;
    c.setup_due = false;
    c.code_due = false;
    c.end_at = now_ms() + OD_CM_END_FLUSH_MS;
    c.accept = false;
    if (why == OD_CLAIM_END_CLAIMED) {
        od_hal_retained_clear();
    } else {
        quar_start();                    /* in place of the session record */
    }
    clear_fresh();                       /* Q15: whatever the reason */
    od_log_info("claim mode ends: reason %u", (unsigned)why);
    OD_SEC2_TRACE("claim mode END reason=%u (1 CLAIMED 2 TIMEOUT 3 CANCEL 4 ATTEMPTS 5 RESTART_CAP) "
                  "renders=%u restarts=%u; reboot in %u ms", (unsigned)why, (unsigned)c.renders,
                  (unsigned)c.restarts, (unsigned)OD_CM_END_FLUSH_MS);
}

static void enter(enum od_claim_kind kind, bool resumed)
{
    c.active = true;
    c.kind = kind;
    c.quar = false;
    if (!resumed) {
        c.renders = 0u;
        c.restarts = 0u;
        c.config_locked = kind == OD_CLAIM_KIND_GESTURE;
    }
    c.deadline = now_ms() + OD_CM_WINDOW_MS;
    c.boost_until = now_ms() + OD_CM_BOOST_MS;
    c.boost_next = now_ms();
    /* HOLD is entered from a connected client that is about to BEGIN, so the panel's first
     * refresh goes to the code. SETUP is still drawn once a code has been shown, to cover it. */
    c.setup_due = kind != OD_CLAIM_KIND_HOLD || c.renders != 0u;
    od_claim_app_signal(OD_CLAIM_SIG_CM_WAITING, 0u);
    od_log_info("claim mode: kind %u%s", (unsigned)kind, resumed ? " (continued)" : "");
    OD_SEC2_TRACE("claim mode ENTER kind=%s%s renders=%u restarts=%u config_locked=%u window=%u ms",
                  kind == OD_CLAIM_KIND_FRESH ? "FRESH" :
                  kind == OD_CLAIM_KIND_HOLD ? "HOLD" : "GESTURE", resumed ? " (CONTINUE)" : "",
                  (unsigned)c.renders, (unsigned)c.restarts, (unsigned)c.config_locked,
                  (unsigned)OD_CM_WINDOW_MS);
}

void od_claim_mode_status(struct od_sec2_claim_mode *out)
{
    memset(out, 0, sizeof *out);
    if (!c.active) {
        out->hold = hold_armed();
        out->quarantined = c.quar;
        return;
    }
    out->active = true;
    out->hold = c.kind == OD_CLAIM_KIND_HOLD;
    out->fresh = c.kind == OD_CLAIM_KIND_FRESH;
    out->config_locked = c.config_locked || c.ending;
    out->renders_left = (uint8_t)(c.renders >= OD_CM_MAX_RENDERS ? 0u : OD_CM_MAX_RENDERS - c.renders);
    if (!c.ending && before(now_ms(), c.deadline)) {
        out->window_s = (uint16_t)((c.deadline - now_ms()) / 1000u);
    }
}

void od_claim_mode_event(enum od_sec2_claim_event ev, uint32_t arg)
{
    if (!c.active || c.ending) {
        return;
    }
    switch (ev) {
    case OD_SEC2_EV_CODE: {
        const uint32_t until = now_ms() + OD_SEC2_NONCE_TO_CONFIRM_MS;

        if (c.renders < 0xFFu) {
            ++c.renders;
        }
        c.config_locked = true;
        c.code = arg;
        c.code_due = true;
        c.setup_due = false;
        c.code_at = now_ms() + OD_CM_CODE_FLUSH_MS;
        if (before(c.deadline, until)) {
            c.deadline = until;          /* a pending claim extends the window to its CONFIRM */
        }
        od_claim_app_signal(OD_CLAIM_SIG_CM_CODE, 0u);
        OD_SEC2_TRACE("claim CODE %03u %03u (render %u of %u), CODE screen due in %u ms",
                      (unsigned)(arg / 1000u), (unsigned)(arg % 1000u), (unsigned)c.renders,
                      (unsigned)OD_CM_MAX_RENDERS, (unsigned)OD_CM_CODE_FLUSH_MS);
        break;
    }
    case OD_SEC2_EV_ACCEPT:
        accept_open();
        break;
    case OD_SEC2_EV_DISCARDED:
        OD_SEC2_TRACE("claim discarded (nonced=%u), renders=%u", (unsigned)arg, (unsigned)c.renders);
        c.accept = false;
        if (c.renders >= OD_CM_MAX_RENDERS) {
            end_session(OD_CLAIM_END_ATTEMPTS);
        } else {
            od_claim_app_signal(OD_CLAIM_SIG_CM_WAITING, 0u);
        }
        break;
    case OD_SEC2_EV_EXHAUSTED:
        OD_SEC2_TRACE("claim attempts exhausted");
        end_session(OD_CLAIM_END_ATTEMPTS);
        break;
    case OD_SEC2_EV_EXIT:
        OD_SEC2_TRACE("claim EXIT (claimed=%u)", (unsigned)c.claimed);
        end_session(c.claimed ? OD_CLAIM_END_CLAIMED : OD_CLAIM_END_CANCEL);
        break;
    case OD_SEC2_EV_CLAIMED:
        OD_SEC2_TRACE("claim CONFIRMED: device CLAIMED (still in claim mode until it ends)");
        c.claimed = true;
        c.accept = false;
        c.code_due = false;
        od_claim_app_signal(OD_CLAIM_SIG_CM_CLAIMED, 0u);
        break;
    case OD_SEC2_EV_DISCONNECTED:
        OD_SEC2_TRACE("claim-mode peer disconnected (claimed=%u)", (unsigned)c.claimed);
        if (c.claimed) {
            end_session(OD_CLAIM_END_CLAIMED);
        }
        break;
    default:
        break;
    }
}

/* --------------------------------------------------------------------- the boot --- */

static enum od_boot_pattern pattern_of(uint8_t k, bool counted, bool reset_pattern_on)
{
    if (!counted || k == 0u) {
        return OD_PATTERN_NONE;
    }
#if OD_FR_PATTERN_SHORT_BOOTS != 0
    if (reset_pattern_on && k >= OD_FR_PATTERN_SHORT_BOOTS) {
        return OD_PATTERN_FACTORY_RESET;
    }
#else
    (void)reset_pattern_on;
#endif
    return k >= OD_CM_GESTURE_SHORT_BOOTS ? OD_PATTERN_CLAIM : OD_PATTERN_COUNTING;
}

/* 0x27 flags bit 6 (od_sec2_wire.h): the owner, or anyone on an unclaimed device, switched the
 * five-cycle reset off in the stored config. Only what was loaded counts; no config, no flag. */
static bool reset_pattern_off_by_config(const struct SecurityConfig *sec, bool config_present)
{
    return config_present && sec != NULL &&
           (sec->flags & OD_SECURITY_FLAG_NO_RESET_PATTERN) != 0u;
}

static uint8_t read_k(void)
{
    uint8_t rec[OD_SEC2_OS2S_LEN];
    struct od_sec2_state_rec st;

    if (od_hal_secret_read(OD_HAL_SECRET_STATE, rec, OD_SEC2_OS2S_LEN) &&
        od_sec2_os2s_decode(rec, &st)) {
        return st.short_boots;
    }
    return 0u;
}

void od_security_boot(const struct SecurityConfig *sec, bool config_present,
                      bool factory_provisioned, struct od_security_boot_report *out)
{
    struct od_security_boot_report rep;
    enum od_fr_pin_verdict pin;
    enum od_fr_result fr = OD_FR_NONE;
    struct od_sec2_state_rec st;
    bool st_valid;
    bool has_secrets;
    const bool pattern_off = reset_pattern_off_by_config(sec, config_present);

    memset(&rep, 0, sizeof rep);
    memset(&c, 0, sizeof c);

    /* 1. the reset pin (FACTORY_RESET.md 3.1 step 3) */
    pin = od_fr_pin_check(sec);

    /* 2. the boot history */
    rep.cause = od_hal_reset_cause();
    c.counted = od_claim_cause_counted(rep.cause);
    c.k = read_k();
    rep.short_boots = c.k;
#if OD_STORE_FACTORY_RESET
    struct od_fr_marker marker;
    const bool pending = od_fr_pending(&marker);
    const bool legacy_pending = pending && marker.legacy;
    rep.pattern = legacy_pending ? OD_PATTERN_NONE : pattern_of(c.k, c.counted, !pattern_off);
#else
    rep.pattern = pattern_of(c.k, c.counted, !pattern_off);
#endif
    OD_SEC2_TRACE("boot: cause=0x%03x counted=%u short_boots(k)=%u pattern=%u "
                  "(0 NONE 1 COUNTING 2 CLAIM 3 FACTORY_RESET) reset_pin=%u",
                  (unsigned)rep.cause, (unsigned)c.counted, (unsigned)c.k, (unsigned)rep.pattern,
                  (unsigned)pin);

    /* 3. a factory reset: pending, or triggered by the pin or the pattern */
#if OD_STORE_FACTORY_RESET
    if ((!pending || legacy_pending) &&
        (pin == OD_FR_PIN_COMMIT || (!legacy_pending && rep.pattern == OD_PATTERN_FACTORY_RESET))) {
        od_log_warn("factory reset: %s", pin == OD_FR_PIN_COMMIT ? "reset pin" : "power-cycle pattern");
        fr = od_fr_start();
    }
    if (fr == OD_FR_NONE) {
        fr = od_fr_resume();
    }
#else
    if (od_fr_pending(NULL)) {
        fr = od_fr_resume();
    } else if (pin == OD_FR_PIN_COMMIT || rep.pattern == OD_PATTERN_FACTORY_RESET) {
        od_log_warn("factory reset: %s", pin == OD_FR_PIN_COMMIT ? "reset pin" : "power-cycle pattern");
        fr = od_fr_start();
    }
#endif
    if (fr == OD_FR_REBOOT) {
        if (out != NULL) {
            *out = rep;
        }
        od_hal_reset_reboot();
        return;   /* host tests only: the reboot returns */
    }

    /* 4. the boot decision */
    if (fr == OD_FR_LOCKED) {
#if OD_STORE_FACTORY_RESET
        (void)od_sec2_boot_ex(NULL, false);
#else
        (void)od_sec2_boot_ex(sec, false);
#endif
        od_sec2_force_locked();
        rep.reset_locked = true;
    } else {
        (void)od_cfg_policy_zero_stale_key();
        has_secrets = od_cfg_policy_stored_has_secrets();
        (void)od_sec2_boot_ex(sec, has_secrets);
        if (od_sec2_state() == OD_SEC2_CLAIMED) {
            od_cfg_policy_rest_sync();   /* 10.1 row 2 repair, idempotent */
        }
    }
    rep.state = od_sec2_state();

    /* 3b. A LOCKED device ignores the config's NO_RESET_PATTERN: its stored config may be what
     * locked it, and the pattern is its one way out without a reset pin. Known only now. */
    if (pattern_off && rep.state == OD_SEC2_LOCKED && !rep.reset_locked) {
        rep.pattern = pattern_of(c.k, c.counted, true);
        if (rep.pattern == OD_PATTERN_FACTORY_RESET) {
            od_log_warn("factory reset: power-cycle pattern (LOCKED overrides the config)");
            fr = od_fr_start();
            if (fr == OD_FR_REBOOT) {
                if (out != NULL) {
                    *out = rep;
                }
                od_hal_reset_reboot();
                return;   /* host tests only */
            }
            if (fr == OD_FR_LOCKED) {
                od_sec2_force_locked();
                rep.reset_locked = true;
            }
        }
    }

    /* 4a. SECURITY_V2 10.4a: an UNCLAIM or a factory reset left superseded secrets in the raw
     * medium. Purged before the radio; the flag stays until a purge succeeds. */
    od_sec2_os2s_get(&st, &st_valid);
    if (st_valid && (st.flags & OD_SEC2_OS2S_PURGE) != 0u
#if OD_STORE_FACTORY_RESET
        && !rep.reset_locked
#endif
    ) {
        if (od_claim_app_storage_purge()) {
            (void)od_sec2_os2s_put((uint8_t)(st.flags & ~OD_SEC2_OS2S_PURGE), st.short_boots);
            rep.purged = true;
        } else {
            od_log_error("storage purge failed; retried at the next boot");
        }
    }

    /* the count: every device keeps it (the reset pattern works on claimed and LOCKED ones) */
    /* With the reset pattern off by config, a claimed device has no pattern to count for; an
     * unclaimed one still counts for the claim gesture, a LOCKED one for the reset. */
    c.history = (OD_FR_PATTERN_SHORT_BOOTS != 0u && (!pattern_off || rep.state == OD_SEC2_LOCKED)) ||
                rep.state == OD_SEC2_UNCLAIMED;
#if OD_STORE_FACTORY_RESET
    if (legacy_pending) {
        c.history = false;
        c.k = 0u;
    }
#endif
    if (!c.counted || !c.history) {
        if (c.k != 0u) {
            count_put(0u);
        }
    } else {
        c.arm_due = true;
    }

    /* 5. claim-mode entry (UNCLAIMED only) */
    od_sec2_os2s_get(&st, &st_valid);
    if (rep.state != OD_SEC2_UNCLAIMED || rep.reset_locked) {
        od_hal_retained_clear();
    } else if (rep.cause == OD_HAL_RESET_SOFTWARE && os2c_get()) {
        rep.continued = true;
        if (c.entry) {
            c.entry = false;             /* the hold's own reset: the session starts here */
        } else {
            ++c.restarts;
        }
        enter(c.kind, true);
        if (c.restarts > OD_CM_MAX_RESTARTS) {
            end_session(OD_CLAIM_END_RESTART_CAP);
        } else {
            (void)os2c_put();
        }
    } else {
        /* A quarantine outlives every reset but the ones a person makes at the power switch. */
        const uint32_t quar = c.counted ? 0u : quar_get();

        c.entry = false;
        if (quar == 0u) {
            od_hal_retained_clear();
        }
        if (!st_valid && (!config_present || factory_provisioned)) {
            /* virgin */
            (void)od_sec2_os2s_put((uint8_t)(st.flags | OD_SEC2_OS2S_FRESH | OD_SEC2_OS2S_MIGRATED),
                                   st.short_boots);
            od_sec2_os2s_get(&st, &st_valid);
        }
        if ((st.flags & OD_SEC2_OS2S_FRESH) != 0u) {
            enter(OD_CLAIM_KIND_FRESH, false);
        } else if (rep.pattern == OD_PATTERN_CLAIM) {
            enter(OD_CLAIM_KIND_GESTURE, false);
        }
        if (quar != 0u) {
            if (c.active) {
                od_hal_retained_clear();
            } else {
                c.quar = true;
                c.quar_until = now_ms() + quar;
                od_log_info("quarantine: %u s left", (unsigned)(quar / 1000u));
            }
        }
    }
    hold_boot(rep.cause);
    rep.kind = c.active ? c.kind : OD_CLAIM_KIND_NONE;
    OD_SEC2_TRACE("boot decision: state=%u (0 UNCLAIMED 1 CLAIMED 2 LOCKED) os2s_valid=%u flags=0x%02x "
                  "key_gen=%u fr=%u claim_kind=%u history=%u arm_due=%u",
                  (unsigned)rep.state, (unsigned)st_valid, (unsigned)st.flags, (unsigned)st.key_gen,
                  (unsigned)fr, (unsigned)rep.kind, (unsigned)c.history, (unsigned)c.arm_due);
    if (out != NULL) {
        *out = rep;
    }
}

bool od_claim_mode_active(void)
{
    return c.active;
}

bool od_claim_mode_defer_boot_screen(void)
{
    /* A counted boot with a count running may be one step of a pattern: its refresh waits until
     * the on-period is no longer short. */
    return c.counted && c.history && c.k != 0u && (c.arm_due || c.armed);
}

void od_claim_mode_tick_count(void)
{
    const uint32_t t = now_ms();

    if (c.arm_due && !before(t, OD_CM_T_ARM_MS)) {
        c.arm_due = false;
        if (before(t, OD_CM_T_CLEAR_MS)) {
            count_put((uint8_t)(c.k < 0xFEu ? c.k + 1u : 0xFFu));
            c.armed = true;
            od_claim_app_signal(OD_CLAIM_SIG_PATTERN_COUNT, (uint8_t)(c.k + 1u));
        }
    }
    if (c.armed && !before(t, OD_CM_T_CLEAR_MS)) {
        c.armed = false;
        count_put(0u);
    }
}

void od_claim_mode_tick(void)
{
    const uint32_t t = now_ms();

    od_claim_mode_tick_count();
    hold_tick(t, false);
    if (!c.active) {
        if (c.quar && !before(t, c.quar_until)) {
            c.quar = false;
            od_hal_retained_clear();
            od_log_info("quarantine over");
        }
        return;
    }
    if (c.ending) {
        if (!before(t, c.end_at)) {
            OD_SEC2_TRACE("claim mode over: software reset into normal mode");
            c.active = false;
            od_hal_reset_reboot();
        }
        return;
    }
#if OD_CM_HOLD_BUTTONS > 0
    if (c.accept && !before(t, c.accept_until)) {
        OD_SEC2_TRACE("accept window closed without a hold");
        c.accept = false;
        od_sec2_claim_accept_expired();
        return;
    }
#endif
    if (!before(t, c.deadline)) {
        end_session(c.claimed ? OD_CLAIM_END_CLAIMED : OD_CLAIM_END_TIMEOUT);
        return;
    }
    if (before(t, c.boost_until) && !before(t, c.boost_next)) {
        c.boost_next = t + OD_CM_BOOST_REARM_MS;
        od_adv_app_boost();
    }
    if (c.code_due && !before(t, c.code_at)) {
        c.code_due = false;
        OD_SEC2_TRACE("draw CODE screen (code %03u %03u)", (unsigned)(c.code / 1000u),
                      (unsigned)(c.code % 1000u));
        (void)od_claim_app_draw(OD_SETUP_SCREEN_CODE, c.code);
        return;
    }
    /* SETUP waits out a pattern in progress (k >= 2), so the pattern costs no extra refresh. */
    if (c.setup_due && !c.claimed && (c.k < 2u || !before(t, OD_CM_T_CLEAR_MS))) {
        c.setup_due = false;
        OD_SEC2_TRACE("draw SETUP screen");
        (void)od_claim_app_draw(OD_SETUP_SCREEN_SETUP, 0u);
    }
}

void od_claim_mode_tick_wait(void)
{
    od_claim_mode_tick_count();
    hold_tick(now_ms(), true);
}

bool od_claim_mode_before_reboot(void)
{
    hold_cancel();
    count_disarm();
    if (c.active && !c.ending) {
        if (c.claimed) {
            c.ending = true;
            c.end = OD_CLAIM_END_CLAIMED;
            od_hal_retained_clear();
            clear_fresh();
        } else {
            (void)os2c_put();
            OD_SEC2_TRACE("planned reboot in claim mode: OS2C written (renders=%u restarts=%u)",
                          (unsigned)c.renders, (unsigned)c.restarts);
        }
    } else if (!c.active && c.quar) {
        quar_put();                      /* the time already served is not served again */
    }
    return true;
}

bool od_claim_mode_before_sleep(void)
{
    if (c.active) {
        return false;
    }
    hold_cancel();
    count_disarm();
    if (c.quar) {
        quar_put();
    }
    return true;
}

enum od_claim_kind od_claim_mode_kind(void)
{
    return c.active ? c.kind : OD_CLAIM_KIND_NONE;
}

enum od_claim_end od_claim_mode_end_reason(void)
{
    return c.end;
}

uint8_t od_claim_mode_renders_used(void)
{
    return c.renders;
}

uint8_t od_claim_mode_restarts_used(void)
{
    return c.restarts;
}

void od_claim_mode_test_reset(void)
{
    memset(&c, 0, sizeof c);
}
