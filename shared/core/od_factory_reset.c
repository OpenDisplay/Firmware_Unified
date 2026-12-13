/* od_factory_reset.c -- FACTORY_RESET.md sections 3.2 and 5. See od_factory_reset.h. */
#include "od_factory_reset.h"
#include "od_slideshow_sources.h"

#include <string.h>

#include "od_cfg_policy.h"
#include "od_claim_app.h"
#include "od_config_store.h"
#include "od_hal_reset.h"
#include "od_hal_secret.h"
#include "od_log.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_sec2_trace.h"
#include "od_store_reset.h"

/* ------------------------------------------------------------------ the pin check --- */

void od_fr_pin_init_ex(struct od_fr_pin *p, uint32_t hold_ms, uint32_t stuck_ms)
{
    memset(p, 0, sizeof *p);
    p->hold_ms = hold_ms;
    p->stuck_ms = stuck_ms;
}

void od_fr_pin_init(struct od_fr_pin *p)
{
    od_fr_pin_init_ex(p, OD_FR_HOLD_MS, OD_FR_STUCK_MS);
}

enum od_fr_pin_verdict od_fr_pin_step(struct od_fr_pin *p, bool asserted, uint32_t now_ms)
{
    if (!p->started) {
        p->started = true;
        if (!asserted) {
            return OD_FR_PIN_NORMAL;          /* the first read: not held, no delay */
        }
        p->t_start = now_ms;                 /* the first asserted sample */
        p->level = false;
        p->run = 1u;
        p->t_run = now_ms;
        return OD_FR_PIN_RUNNING;
    }
    if (asserted != p->level) {
        if (p->run == 0u) {
            p->t_run = now_ms;
        }
        if (p->run < 0xFFu) {
            ++p->run;
        }
    } else {
        p->run = 0u;
    }
    if (!p->level) {
        if (p->run >= OD_FR_DEBOUNCE_N) {
            p->level = true;                 /* debounced asserted; the hold runs from t_start */
            p->run = 0u;
        } else if (p->run == 0u) {
            return OD_FR_PIN_NORMAL;         /* a glitch, released before it settled */
        }
    } else {
        if (p->run >= OD_FR_DEBOUNCE_N) {
            const uint32_t held = (uint32_t)(p->t_run - p->t_start);

            return (held >= p->hold_ms && held < p->stuck_ms) ? OD_FR_PIN_COMMIT
                                                              : OD_FR_PIN_NORMAL;
        }
        if ((uint32_t)(now_ms - p->t_start) >= p->hold_ms) {
            p->threshold = true;
        }
    }
    /* Not while a release is being confirmed: a release that began before stuck_ms commits. */
    if (p->run == 0u && (uint32_t)(now_ms - p->t_start) >= p->stuck_ms) {
        return OD_FR_PIN_STUCK;
    }
    return OD_FR_PIN_RUNNING;
}

enum od_fr_pin_verdict od_fr_pin_check(const struct SecurityConfig *sec)
{
    struct od_fr_pin p;
    enum od_fr_pin_verdict v;
    bool high;
    bool signalled_hold = false;
    bool signalled_release = false;
    uint32_t t = 0u;

    if (sec == NULL || (sec->flags & OD_SECURITY_FLAG_RESET_PIN_ENABLED) == 0u) {
        return OD_FR_PIN_NORMAL;
    }
    high = (sec->flags & OD_SECURITY_FLAG_RESET_PIN_POLARITY) != 0u;
    if (!od_claim_app_pin_input(sec->reset_pin,
                                (sec->flags & OD_SECURITY_FLAG_RESET_PIN_PULLUP) != 0u,
                                (sec->flags & OD_SECURITY_FLAG_RESET_PIN_PULLDOWN) != 0u)) {
        return OD_FR_PIN_NORMAL;
    }
    od_claim_app_wait_ms(1u);
    od_fr_pin_init(&p);
    for (;;) {
        const int raw = od_claim_app_pin_read(sec->reset_pin);
        const bool asserted = raw >= 0 && ((raw != 0) == high);

        v = od_fr_pin_step(&p, asserted, t);
        if (v != OD_FR_PIN_RUNNING) {
            break;
        }
        if (p.level && !signalled_hold) {
            od_claim_app_signal(OD_CLAIM_SIG_FR_HOLDING, 0u);
            signalled_hold = true;
        }
        if (p.threshold && !signalled_release) {
            od_claim_app_signal(OD_CLAIM_SIG_FR_RELEASE_NOW, 0u);
            signalled_release = true;
        }
        od_claim_app_wait_ms(OD_FR_SAMPLE_MS);
        t += OD_FR_SAMPLE_MS;
    }
    if (v == OD_FR_PIN_STUCK) {
        od_log_warn("reset pin stuck: ignored this boot");
        od_claim_app_signal(OD_CLAIM_SIG_FR_STUCK, 0u);
    } else if (signalled_hold && v == OD_FR_PIN_NORMAL) {
        od_claim_app_signal(OD_CLAIM_SIG_NONE, 0u);
    }
    return v;
}

/* ------------------------------------------------------------- the button hold --- */

enum { HOLD_PRE = 0, HOLD_ARMED, HOLD_HELD, HOLD_POST, HOLD_STUCK };

static void hold_restart(struct od_hold_pin *p)
{
    p->state = HOLD_PRE;
    p->rel_valid = false;
}

static void hold_begin(struct od_hold_pin *p, uint32_t now_ms)
{
    od_fr_pin_init_ex(&p->fr, OD_HOLD_MIN_MS, OD_HOLD_MAX_MS);
    (void)od_fr_pin_step(&p->fr, true, now_ms);
    p->state = HOLD_HELD;
}

void od_hold_pin_init(struct od_hold_pin *p, bool held_now)
{
    memset(p, 0, sizeof *p);
    p->state = held_now ? HOLD_ARMED : HOLD_PRE;
}

enum od_hold_verdict od_hold_pin_step(struct od_hold_pin *p, bool asserted, bool blank,
                                      uint32_t now_ms)
{
    if (p->state == HOLD_STUCK) {
        return OD_HOLD_STUCK;
    }
    if (blank) {
        hold_restart(p);
        return OD_HOLD_RUNNING;
    }
    switch (p->state) {
    case HOLD_PRE:
        if (asserted) {
            p->rel_valid = false;
        } else if (!p->rel_valid) {
            p->rel_valid = true;
            p->t_rel = now_ms;
        } else if ((uint32_t)(now_ms - p->t_rel) >= OD_HOLD_PRE_MS) {
            p->state = HOLD_ARMED;
        }
        break;
    case HOLD_ARMED:
        if (asserted) {
            hold_begin(p, now_ms);
        }
        break;
    case HOLD_HELD:
        switch (od_fr_pin_step(&p->fr, asserted, now_ms)) {
        case OD_FR_PIN_COMMIT:
            p->state = HOLD_POST;
            p->t_rel = p->fr.t_run;          /* the first released sample */
            break;
        case OD_FR_PIN_STUCK:
            p->state = HOLD_STUCK;
            return OD_HOLD_STUCK;
        case OD_FR_PIN_NORMAL:               /* too short, or a glitch */
            hold_restart(p);
            if (!asserted) {
                p->rel_valid = true;
                p->t_rel = now_ms;
            }
            break;
        default:
            break;
        }
        break;
    default:                                 /* HOLD_POST */
        if (asserted) {
            hold_restart(p);
        } else if ((uint32_t)(now_ms - p->t_rel) >= OD_HOLD_POST_MS) {
            hold_restart(p);
            return OD_HOLD_DONE;
        }
        break;
    }
    return OD_HOLD_RUNNING;
}

/* --------------------------------------------------------------------- the marker --- */

enum {
    IMAGE_ERASED = OD_FR_MAX_ERASE_FAILS + 1u,
    IMAGE_WARNING_ATTEMPTED,
    IMAGE_PROGRESS_TAG = 0xFFu,
    MARKER_VERSION_LEGACY = 2u,
#if OD_STORE_FACTORY_RESET
    MARKER_VERSION_QUALIFIED = 3u,
    STAGE_STORE_RESET = 5u
#endif
};
OD_STATIC_ASSERT(OD_FR_MAX_ERASE_FAILS <= 3u, "OS2R config erase counter has two bits");

static uint32_t crc32_of(const uint8_t *p, uint32_t n)
{
    return od_config_store_crc32(p, n);
}

void od_fr_marker_encode(const struct od_fr_marker *m, uint8_t out[OD_FR_OS2R_LEN])
{
    uint32_t c;

    out[0] = 'O';
    out[1] = 'S';
    out[2] = '2';
    out[3] = 'R';
#if OD_STORE_FACTORY_RESET
    out[4] = m->legacy ? MARKER_VERSION_LEGACY : MARKER_VERSION_QUALIFIED;
#else
    out[4] = MARKER_VERSION_LEGACY;
#endif
    out[5] = m->stage;
    out[6] = m->draw_attempts;
    out[7] = m->erase_attempts;
    if (m->stage == OD_FR_STAGE_ERASE_REST && m->image_progress != 0u) {
        /* Stage 3 no longer uses the draw count. A legacy reader still tries the config
         * erase and, on failure, increments the tag to zero before retrying. */
        out[6] = (uint8_t)((m->image_progress << 2) | (m->erase_attempts & 3u));
        out[7] = IMAGE_PROGRESS_TAG;
    }
    c = crc32_of(out, 8u);
    out[8] = (uint8_t)(c & 0xFFu);
    out[9] = (uint8_t)((c >> 8) & 0xFFu);
    out[10] = (uint8_t)((c >> 16) & 0xFFu);
    out[11] = (uint8_t)(c >> 24);
}

bool od_fr_marker_decode(const uint8_t in[OD_FR_OS2R_LEN], struct od_fr_marker *m)
{
    const uint32_t c = (uint32_t)in[8] | ((uint32_t)in[9] << 8) | ((uint32_t)in[10] << 16) |
                       ((uint32_t)in[11] << 24);

#if OD_STORE_FACTORY_RESET
    uint8_t last_stage = OD_FR_STAGE_KEY_FAILED;
    if (in[0] != 'O' || in[1] != 'S' || in[2] != '2' || in[3] != 'R' || c != crc32_of(in, 8u)) {
        return false;
    }
    if (in[4] == MARKER_VERSION_QUALIFIED) {
        last_stage = STAGE_STORE_RESET;
    } else if (in[4] != MARKER_VERSION_LEGACY) {
        return false;
    }
    if (in[5] < OD_FR_STAGE_SCRUB || in[5] > last_stage) {
        return false;
    }
    m->legacy = in[4] == MARKER_VERSION_LEGACY;
#else
    if (in[0] != 'O' || in[1] != 'S' || in[2] != '2' || in[3] != 'R' || in[4] != MARKER_VERSION_LEGACY ||
        c != crc32_of(in, 8u) || in[5] < OD_FR_STAGE_SCRUB || in[5] > OD_FR_STAGE_KEY_FAILED) {
        return false;
    }
#endif
    m->stage = in[5];
    m->draw_attempts = in[6];
    m->erase_attempts = in[7];
    m->image_progress = 0u;
    if (m->stage == OD_FR_STAGE_ERASE_REST && in[7] == IMAGE_PROGRESS_TAG) {
        m->image_progress = in[6] >> 2;
        if (m->image_progress == 0u || m->image_progress > IMAGE_WARNING_ATTEMPTED) {
            return false;
        }
        m->draw_attempts = 0u;
        m->erase_attempts = in[6] & 3u;
    }
    return true;
}

static bool marker_put(const struct od_fr_marker *m)
{
    uint8_t rec[OD_FR_OS2R_LEN];

    od_fr_marker_encode(m, rec);
    return od_hal_secret_write(OD_HAL_SECRET_MARKER, rec, OD_FR_OS2R_LEN);
}

bool od_fr_pending(struct od_fr_marker *out)
{
    uint8_t rec[OD_FR_OS2R_LEN];
    struct od_fr_marker m;

    if (!od_hal_secret_read(OD_HAL_SECRET_MARKER, rec, OD_FR_OS2R_LEN) ||
        !od_fr_marker_decode(rec, &m)) {
        return false;
    }
    if (out != NULL) {
        *out = m;
    }
    return true;
}

/* -------------------------------------------------------------------- the stages --- */

static bool os2s_read(struct od_sec2_state_rec *st)
{
    uint8_t rec[OD_SEC2_OS2S_LEN];

    if (od_hal_secret_read(OD_HAL_SECRET_STATE, rec, OD_SEC2_OS2S_LEN) &&
        od_sec2_os2s_decode(rec, st)) {
        return true;
    }
    memset(st, 0, sizeof *st);
    return false;
}

static bool os2s_write(const struct od_sec2_state_rec *st)
{
    uint8_t rec[OD_SEC2_OS2S_LEN];

    od_sec2_os2s_encode(st, rec);
    return od_hal_secret_write(OD_HAL_SECRET_STATE, rec, OD_SEC2_OS2S_LEN);
}

/* R2: the key_gen tombstone first (so a returning OS2K is caught by 10.1 row 1 even if R6 is
 * never reached), then the key. */
static bool erase_key(void)
{
    uint8_t rec[OD_SEC2_OS2K_LEN];
    struct od_sec2_key_rec k;
    struct od_sec2_state_rec st;

    if (od_hal_secret_read(OD_HAL_SECRET_KEY, rec, OD_SEC2_OS2K_LEN) &&
        od_sec2_os2k_decode(rec, &k)) {
        (void)os2s_read(&st);
        if (st.key_gen <= k.gen) {
            st.key_gen = (uint16_t)(k.gen + 1u);
            if (!os2s_write(&st)) {
                memset(rec, 0, sizeof rec);
                memset(&k, 0, sizeof k);
                return false;
            }
        }
    }
    memset(rec, 0, sizeof rec);
    memset(&k, 0, sizeof k);
    od_hal_retained_clear();
    od_sec2_teardown();
    return od_hal_secret_erase(OD_HAL_SECRET_KEY);
}

#if OD_STORE_FACTORY_RESET
static enum od_fr_result run(struct od_fr_marker m, bool physical)
#else
static enum od_fr_result run(struct od_fr_marker m)
#endif
{
    struct od_sec2_state_rec st;

    OD_SEC2_TRACE("factory reset: run from stage %u (1 SCRUB 2 DRAW 3 ERASE_REST 4 KEY_FAILED) "
                  "draws=%u erase_fails=%u", (unsigned)m.stage, (unsigned)m.draw_attempts,
                  (unsigned)m.erase_attempts);

#if OD_STORE_FACTORY_RESET
    if (m.legacy) {
        bool incomplete;
        (void)od_store_reset_finish(false, false, &incomplete);
        od_log_warn("factory reset: legacy marker requires a fresh reset-pin hold");
        od_claim_app_signal(OD_CLAIM_SIG_FR_LOCKED, 0u);
        return OD_FR_LOCKED;
    }
#endif
    od_claim_app_signal(OD_CLAIM_SIG_FR_ERASING, 0u);
    if (m.stage == OD_FR_STAGE_KEY_FAILED) {
        od_claim_app_signal(OD_CLAIM_SIG_FR_LOCKED, 0u);
        return OD_FR_LOCKED;
    }
#if OD_STORE_FACTORY_RESET
    bool incomplete;
    if (od_store_reset_finish(physical && m.stage == STAGE_STORE_RESET, true, &incomplete) !=
        OD_STORE_RECORD_OK) {
        od_log_error("factory reset: store outcomes unavailable");
        od_claim_app_signal(OD_CLAIM_SIG_FR_LOCKED, 0u);
        return OD_FR_LOCKED;
    }
    if (m.stage == STAGE_STORE_RESET) {
        m.stage = OD_FR_STAGE_SCRUB;
        if (!marker_put(&m)) {
            return OD_FR_REBOOT;
        }
    }
#endif
    if (m.stage == OD_FR_STAGE_SCRUB) {
#if OD_STORE_FACTORY_RESET
        /* Keep SCRUB resumable and the credentials intact if config cannot be sanitized. */
        if (!od_cfg_policy_scrub()) {
            od_log_error("factory reset: config secret scrub failed");
            od_claim_app_signal(OD_CLAIM_SIG_FR_LOCKED, 0u);
            return OD_FR_LOCKED;
        }
#else
        /* R1b. A scrub that fails drops the whole record instead: no secret may outlive R2. */
        if (!od_cfg_policy_scrub() && od_config_store_clear() != OD_CONFIG_STORE_OK) {
            ++m.erase_attempts;
            if (m.erase_attempts >= OD_FR_MAX_ERASE_FAILS) {
                m.stage = OD_FR_STAGE_KEY_FAILED;
            }
            (void)marker_put(&m);
            return m.stage == OD_FR_STAGE_KEY_FAILED ? OD_FR_LOCKED : OD_FR_REBOOT;
        }
#endif
        OD_SEC2_TRACE("factory reset R1b: secrets scrubbed");
        OD_SEC2_TRACE_PAUSE("factory reset R1b");
        /* R2 */
        if (!erase_key()) {
            ++m.erase_attempts;
            if (m.erase_attempts >= OD_FR_MAX_ERASE_FAILS) {
                m.stage = OD_FR_STAGE_KEY_FAILED;
                (void)marker_put(&m);
                od_log_error("factory reset: key erase failed 3 times, LOCKED");
                od_claim_app_signal(OD_CLAIM_SIG_FR_LOCKED, 0u);
                return OD_FR_LOCKED;
            }
            (void)marker_put(&m);
            return OD_FR_REBOOT;
        }
        OD_SEC2_TRACE("factory reset R2: key record erased");
        OD_SEC2_TRACE_PAUSE("factory reset R2");
        m.stage = OD_FR_STAGE_DRAW;
    }
    if (m.stage == OD_FR_STAGE_DRAW) {
        /* R3: count the attempt before drawing, so a brown-out during the refresh counts. */
        if (m.draw_attempts < 0xFFu) {
            ++m.draw_attempts;
        }
        if (!marker_put(&m)) {
            return OD_FR_REBOOT;
        }
        OD_SEC2_TRACE("factory reset R3: marker stage 2, draw attempt %u", (unsigned)m.draw_attempts);
        if (m.draw_attempts <= OD_FR_MAX_DRAWS) {
            const bool drawn = od_claim_app_draw(OD_SETUP_SCREEN_RESET, 0u);

            OD_SEC2_TRACE("factory reset R3: draw RESET screen -> %s", drawn ? "drawn" : "not drawn");
            OD_SEC2_TRACE_PAUSE("factory reset R3 drawn");
            (void)drawn;
        }
        /* R4 */
        m.stage = OD_FR_STAGE_ERASE_REST;
        m.erase_attempts = 0u;
        if (!marker_put(&m)) {
            return OD_FR_REBOOT;
        }
    }
    OD_SEC2_TRACE("factory reset R4: marker stage 3");
#if OD_STORE_FACTORY_RESET
    if (incomplete && m.image_progress != IMAGE_WARNING_ATTEMPTED) {
        m.image_progress = IMAGE_WARNING_ATTEMPTED;
        if (!marker_put(&m)) {
            return OD_FR_REBOOT;
        }
        (void)od_claim_app_draw(OD_SETUP_SCREEN_RESET, 1u);
    }
#else
    if (m.image_progress < OD_FR_MAX_ERASE_FAILS) {
        ++m.image_progress;
        if (!marker_put(&m)) {
            return OD_FR_REBOOT;
        }
        if (od_claim_app_erase_images()) {
            m.image_progress = IMAGE_ERASED;
            if (!marker_put(&m)) {
                return OD_FR_REBOOT;
            }
        } else if (m.image_progress < OD_FR_MAX_ERASE_FAILS) {
            return OD_FR_REBOOT;
        }
    }
    if (m.image_progress == OD_FR_MAX_ERASE_FAILS) {
        od_log_error("factory reset: image erase incomplete, continuing");
        m.image_progress = IMAGE_WARNING_ATTEMPTED;
        if (!marker_put(&m)) {
            return OD_FR_REBOOT;
        }
        (void)od_claim_app_draw(OD_SETUP_SCREEN_RESET, 1u);
    }
#endif
    /* Best effort, before ESP32 wipes its NVS partition. */
    (void)od_hal_secret_erase(OD_HAL_SECRET_BUTTONS);
    (void)od_claim_app_erase_bonds();
    OD_SEC2_TRACE("factory reset R5b: bonds and extras erased");
#if OD_STORE_SLIDESHOW
    /* R2 erased the key required to authenticate any surviving preference. */
    if (!od_slideshow_sources_clear()) {
        od_log_warn("factory reset: playback preference erase failed, continuing");
    }
#endif
    if (od_config_store_clear() != OD_CONFIG_STORE_OK) {
        ++m.erase_attempts;
        if (m.erase_attempts < OD_FR_MAX_ERASE_FAILS) {
            (void)marker_put(&m);
            return OD_FR_REBOOT;
        }
#if OD_STORE_FACTORY_RESET
        od_log_error("factory reset: config erase failed");
        od_claim_app_signal(OD_CLAIM_SIG_FR_LOCKED, 0u);
        return OD_FR_LOCKED;
#else
        od_log_error("factory reset: config erase failed, continuing");
#endif
    }
    OD_SEC2_TRACE("factory reset R5c: config record erased");
    OD_SEC2_TRACE_PAUSE("factory reset R5c");
    /* R6 */
    (void)os2s_read(&st);
    st.flags = (uint8_t)(OD_SEC2_OS2S_FRESH | OD_SEC2_OS2S_MIGRATED | OD_SEC2_OS2S_PURGE);
    st.short_boots = 0u;
    st.key_gen = (uint16_t)(st.key_gen + 1u);
    if (!os2s_write(&st)) {
        return OD_FR_REBOOT;
    }
    OD_SEC2_TRACE("factory reset R6: OS2S FRESH, key_gen %u", (unsigned)st.key_gen);
    OD_SEC2_TRACE_PAUSE("factory reset R6");
    /* R7, R8 */
    (void)od_hal_secret_erase(OD_HAL_SECRET_MARKER);
    OD_SEC2_TRACE("factory reset R7: marker deleted; R8: reboot into fresh claim mode");
    od_claim_app_signal(OD_CLAIM_SIG_FR_DONE, 0u);
    return OD_FR_REBOOT;
}

enum od_fr_result od_fr_start(void)
{
#if OD_STORE_FACTORY_RESET
    struct od_fr_marker m = { .stage = STAGE_STORE_RESET };
    bool incomplete;

    /* Recover an orphaned inventory from a cut before its reset marker was saved. */
    od_store_record_result_t inventory = od_store_reset_finish(false, false, &incomplete);
    if (inventory == OD_STORE_RECORD_OK) {
        inventory = od_store_reset_begin();
    }
    if (inventory != OD_STORE_RECORD_OK) {
        od_log_error("factory reset: store inventory refused (%u)", (unsigned)inventory);
        return OD_FR_NONE;
    }
#else
    struct od_fr_marker m = { .stage = OD_FR_STAGE_SCRUB };
#endif

    /* R1 gates erasure on a durable marker. An inventory saved without its marker
     * leaves pending stores quarantined until exact-entry recovery. */
    if (!marker_put(&m)) {
        od_log_error("factory reset: marker write failed");
        return OD_FR_NONE;
    }
#if OD_STORE_FACTORY_RESET
    OD_SEC2_TRACE("factory reset R1: store reset marker written");
    OD_SEC2_TRACE_PAUSE("factory reset R1");
    return run(m, true);
#else
    OD_SEC2_TRACE("factory reset R1: marker written (stage 1)");
    OD_SEC2_TRACE_PAUSE("factory reset R1");
    return run(m);
#endif
}

enum od_fr_result od_fr_resume(void)
{
    struct od_fr_marker m;

    if (!od_fr_pending(&m)) {
#if OD_STORE_FACTORY_RESET
        /* An inventory without a marker quarantines pending entries but grants no
         * authority to interrupt ownership, clear config or erase images. */
        bool incomplete;
        (void)od_store_reset_finish(false, false, &incomplete);
#endif
        return OD_FR_NONE;
    }
#if OD_STORE_FACTORY_RESET
    return run(m, false);
#else
    return run(m);
#endif
}
