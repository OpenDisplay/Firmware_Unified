/* Security boot and reset pattern history. */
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

static struct {
    /* boot history */
    uint8_t  k;              /* short_boots as read at boot, 0 once no picture waits for it */
    bool     counted;
    bool     arm_due;        /* write k+1 at T_ARM */
    bool     armed;          /* the write of 0 is still owed */
    bool     stored;         /* the store holds this boot's k+1 */
    bool     reset_locked;   /* no SEC2 state cache while reset is unresolved */
    bool     history;        /* this boot maintains the count at all */
    uint32_t clear_at;       /* the next try to write that 0 */
#if OD_CAP_UPDATE_WINDOW
    enum { WINDOW_SHUT = 0, WINDOW_WAIT, WINDOW_OPEN } window;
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

/* A reset can advance the generation before it stalls. Update only the
 * count in a freshly validated record, never the uninitialized SEC2 cache. */
static bool reset_count_put(uint8_t v)
{
    uint8_t rec[OD_SEC2_OS2S_LEN];
    struct od_sec2_state_rec st;

#if OD_CAP_BLE_CLAIM
    if (!od_hal_secret_idle()) return false;
    enum od_secret_status status = od_hal_secret_lookup(OD_HAL_SECRET_STATE, rec, sizeof rec);
    if (status == OD_SECRET_MISSING) {
        memset(&st, 0, sizeof st);
    } else if (status != OD_SECRET_OK || !od_sec2_os2s_decode(rec, &st)) {
        return false;
    }
#else
    if (!od_hal_secret_read(OD_HAL_SECRET_STATE, rec, sizeof rec) ||
        !od_sec2_os2s_decode(rec, &st)) return false;
#endif
    if (st.short_boots == v) return true;
    st.short_boots = v;
    od_sec2_os2s_encode(&st, rec);
    return od_hal_secret_write(OD_HAL_SECRET_STATE, rec, sizeof rec);
}

static bool count_put(uint8_t v)
{
    struct od_sec2_state_rec st;
    bool valid;

    if (c.reset_locked) return reset_count_put(v);
    /* Not valid: the last write failed, so the store may still hold an older count. */
#if OD_CAP_BLE_CLAIM
    if (v == 0u) {
        enum od_secret_status status = od_sec2_history_refresh();
        if (status != OD_SECRET_OK) return status == OD_SECRET_MISSING;
    }
#endif
    od_sec2_os2s_get(&st, &valid);
    if (!valid || st.short_boots != v) {
#if OD_CAP_UPDATE_WINDOW
        /* The write that ends the boot count also counts the update window, before it opens. */
        const uint8_t next = (uint8_t)(st.flags + OD_SEC2_OS2S_WINDOW_ONE);
        const bool open = v == 0u && c.window == WINDOW_WAIT &&
                          (next & (OD_SEC2_OS2S_WINDOW_FULL | OD_SEC2_OS2S_PURGE)) == 0u;
        if (open) st.flags = next;
#endif
        const bool ok = od_sec2_os2s_put(st.flags, v);

#if OD_CAP_UPDATE_WINDOW
        if (open && ok) c.window = WINDOW_OPEN;
#endif
        OD_SEC2_TRACE("boot history: short_boots %u -> %u at %u ms (%s)", (unsigned)st.short_boots,
                      (unsigned)v, (unsigned)now_ms(), ok ? "ok" : "WRITE FAILED");
        return ok;
    }
    return true;
}

/* The on-period ends now (sleep, power-off, planned reboot): an armed count is not a short one.
 * After a failed write it stays armed, and od_claim_mode_tick_count() writes again. */
static void count_disarm(void)
{
    if (c.armed) {
        c.armed = !count_put(0u);
    }
    c.arm_due = false;
}

#if OD_CAP_UPDATE_WINDOW
bool od_claim_mode_update_open(uint32_t minutes)
{
    return c.window == WINDOW_OPEN && od_sec2_state() == OD_SEC2_UNCLAIMED &&
           now_ms() < minutes * 60000u;
}

void od_claim_mode_update_close(void) { c.window = WINDOW_SHUT; }
#endif

void od_claim_mode_status(struct od_sec2_claim_mode *out) { memset(out, 0, sizeof *out); }
void od_claim_mode_event(enum od_sec2_claim_event ev, uint32_t arg) { (void)ev; (void)arg; }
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
    return OD_PATTERN_COUNTING;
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
    const bool pattern_off = reset_pattern_off_by_config(sec, config_present);

    memset(&rep, 0, sizeof rep);
    memset(&c, 0, sizeof c);
    c.clear_at = OD_CM_T_CLEAR_MS;

    /* 1. the reset pin (FACTORY_RESET.md 3.1 step 3) */
    pin = od_fr_pin_check(sec);

    /* 2. the boot history */
    rep.cause = od_hal_reset_cause();
    c.counted = od_claim_cause_counted(rep.cause);
    c.k = read_k();
    rep.short_boots = c.k;
    rep.pattern = pattern_of(c.k, c.counted, !pattern_off);
    OD_SEC2_TRACE("boot: cause=0x%03x counted=%u short_boots(k)=%u pattern=%u "
                  "(0 NONE 1 COUNTING 2 CLAIM 3 FACTORY_RESET) reset_pin=%u",
                  (unsigned)rep.cause, (unsigned)c.counted, (unsigned)c.k, (unsigned)rep.pattern,
                  (unsigned)pin);

    /* 3. a factory reset: pending, or triggered by the pin or the pattern */
    fr = od_fr_resume();
    if (fr == OD_FR_MALFORMED) {
        rep.pattern = pattern_of(c.k, c.counted, true);   /* LOCKED overrides NO_RESET_PATTERN */
    }
    if ((fr == OD_FR_NONE || fr == OD_FR_MALFORMED) &&
        (pin == OD_FR_PIN_COMMIT || rep.pattern == OD_PATTERN_FACTORY_RESET)) {
        od_log_warn("factory reset: %s", pin == OD_FR_PIN_COMMIT ? "reset pin" : "power-cycle pattern");
        fr = od_fr_start();
    }
    if (fr == OD_FR_REBOOT) {
        if (out != NULL) {
            *out = rep;
        }
        od_hal_reset_reboot();
        return;   /* host tests only: the reboot returns */
    }

    /* 4. the boot decision */
    if (fr == OD_FR_LOCKED || fr == OD_FR_MALFORMED) {
        od_sec2_boot_locked();
        rep.reset_locked = true;
    } else {
        (void)od_cfg_policy_zero_stale_key();
#if OD_CAP_BLE_CLAIM
        (void)od_sec2_boot_checked(sec, NULL);
#else
        bool has_secrets = od_cfg_policy_stored_has_secrets();
        (void)od_sec2_boot_ex(sec, has_secrets);
#endif
        if (od_sec2_state() == OD_SEC2_CLAIMED) {
            od_cfg_policy_rest_sync();   /* 10.1 row 2 repair, idempotent */
        }
    }
    rep.state = od_sec2_state();

    /* 3b. A LOCKED device ignores the config's NO_RESET_PATTERN: its stored config may be what
     * locked it, and the pattern is its one way out without a reset pin. Known only now. */
    if (pattern_off && rep.state == OD_SEC2_LOCKED && !rep.reset_locked && !od_sec2_boot_uncertain()) {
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
                od_sec2_boot_locked();
                rep.reset_locked = true;
            }
        }
    }

    /* 4a. An upgrade can inherit a pending purge alongside a new owner.
     * Only in-place compaction is safe while that owner is present. */
    od_sec2_os2s_get(&st, &st_valid);
    if (rep.state != OD_SEC2_LOCKED && st_valid && (st.flags & OD_SEC2_OS2S_PURGE) != 0u
#if OD_PURGE_REWRITES_STORAGE
        && rep.state == OD_SEC2_UNCLAIMED
#endif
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

    /* A corrupt marker needs a fresh physical reset. Other reset failures
     * interrupt the pattern until the stored marker can be resolved. */
    if (rep.reset_locked) {
        c.reset_locked = true;
        c.arm_due = fr == OD_FR_MALFORMED && c.counted && OD_FR_PATTERN_SHORT_BOOTS != 0u;
        c.armed = c.arm_due || !count_put(0u);
        if (out != NULL) *out = rep;
        return;
    }

    c.history = OD_FR_PATTERN_SHORT_BOOTS != 0u && (!pattern_off || rep.state == OD_SEC2_LOCKED);
    if (!c.counted || !c.history) {
        if (c.k != 0u) {
            c.armed = !count_put(0u);
        }
    } else {
        c.arm_due = true;
#if OD_CAP_UPDATE_WINDOW
        if (rep.cause == OD_HAL_RESET_POWER_ON && rep.state == OD_SEC2_UNCLAIMED) {
            c.window = WINDOW_WAIT;
        }
#endif
    }

    (void)factory_provisioned;
    rep.kind = OD_CLAIM_KIND_NONE;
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
    return false;
}

bool od_claim_mode_defer_boot_screen(void)
{
    /* A counted boot with a count running may be one step of a pattern: its refresh waits until
     * the on-period is no longer short and the store took the 0. */
    return c.k != 0u && (c.arm_due || c.armed);
}

uint32_t od_claim_mode_next_delay_ms(void)
{
    if (!c.arm_due && !c.armed) return UINT32_MAX;
    uint32_t due = c.arm_due ? OD_CM_T_ARM_MS : c.clear_at;
    if (c.k && before(OD_CM_T_GIVE_UP_MS, due)) due = OD_CM_T_GIVE_UP_MS;
    const uint32_t t = now_ms();
    return before(t, due) ? due - t : 0u;
}

void od_claim_mode_tick_count(void)
{
    const uint32_t t = now_ms();

    if (c.arm_due && !before(t, OD_CM_T_ARM_MS)) {
        c.arm_due = false;
        c.armed = true;   /* Even a late first tick owes a clear of any inherited history. */
        if (before(t, OD_CM_T_CLEAR_MS)) {
            c.stored = count_put((uint8_t)(c.k < 0xFEu ? c.k + 1u : 0xFFu));
            od_claim_app_signal(OD_CLAIM_SIG_PATTERN_COUNT, (uint8_t)(c.k + 1u));
        } else {
            c.stored = true;   /* The inherited count still needs the same protection. */
        }
    }
    if (c.armed && !before(t, c.clear_at)) {
        /* A refused 0 is tried again, each time a little later. */
        count_disarm();
        c.clear_at = t + t / 16u;
    }
    /* When the store refuses even the arm write, defer only until T_CLEAR. */
    if (!before(t, c.stored ? OD_CM_T_GIVE_UP_MS : OD_CM_T_CLEAR_MS)) {
        c.k = 0u;
#if OD_CAP_UPDATE_WINDOW
        c.window = WINDOW_SHUT;     /* also: not open again when the uptime wraps */
#endif
    }
}

bool od_claim_mode_before_picture(void)
{
    if (od_claim_mode_defer_boot_screen()) {
        c.armed = true;   /* before T_ARM the older count goes too */
        count_disarm();
    }
    return !od_claim_mode_defer_boot_screen();
}

void od_claim_mode_tick(void) { od_claim_mode_tick_count(); }
void od_claim_mode_tick_wait(void) { od_claim_mode_tick_count(); }
bool od_claim_mode_before_reboot(void) { count_disarm(); return true; }
bool od_claim_mode_before_sleep(void) { count_disarm(); return true; }
void od_claim_mode_test_reset(void) { memset(&c, 0, sizeof c); }
