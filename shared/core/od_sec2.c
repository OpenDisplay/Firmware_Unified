/* od_sec2.c -- see od_sec2.h; docs/SECURITY_V3.md is the specification.
 *
 * RAM: one static struct. The pending union holds exactly either
 * a handshake (Ta scratch, the expected client tag, the device tag, sid) or a rotation (K_new).
 * Record keys never sit here: a handshake installs them in HAL slots 0/1 at HELLO, and the
 * session only becomes live at FINISH.
 *
 * The claim controller borrows the body buffer under its exclusive reservation.
 */
#include "od_sec2.h"
#if OD_CAP_BLE_CLAIM
#include "od_ble_claim_runtime.h"
#include "od_cfg_policy.h"
#endif
#if !OD_CAP_BLE_CLAIM_V2
#define od_bc_candidate() NULL
#endif
#include "od_slideshow_sources.h"

#include "od_hal_secret.h"
#include "od_nonce_window.h"
#include "od_reply.h"
#include "od_sec2_app.h"
#include "od_sec2_kdf.h"
#include "od_sec2_trace.h"
#include "od_store_inventory_app.h"

#include <string.h>

#define SLOT_H2D 0u
#define SLOT_D2H 1u

OD_STATIC_ASSERT(OD_HAL_CRYPTO_KEY_SLOTS >= 2u, "SEC2 needs one CCM slot per direction");

/* Transcript layout (sections 8.2, 9.3): prefix || 0x02 || dflags || uid || Qc || Qd || Nc || Nd.
 * Offsets are relative to the end of the prefix: 8 bytes for Ta. */
#define T_VER    0u
#define T_DFLAGS 1u
#define T_UID    2u
#define T_QC     10u
#define T_QD     74u
#define T_NC     138u
#define T_ND     154u
#define T_TAIL   170u
#define TA_PFX   8u
OD_STATIC_ASSERT(TA_PFX + T_TAIL == OD_SEC2_TA_LEN, "Ta layout");

enum pstep {
    P_NONE = 0,
    P_AUTH_HELLOED,
    P_ROTATE
};

static struct {
    enum od_sec2_state state;
    uint8_t  origin;
    uint16_t gen;
    uint8_t  k_dev[16];
    struct od_sec2_state_rec os2s;
    bool     os2s_valid;
    uint8_t  pending_key_cmd;
    uint16_t pending_gen;   /* rotation or non-wrap tombstone awaiting readback */
    uint64_t owner_transaction;
    bool boot_uncertain, repair_state, repair_marker, legacy_pending;
    bool history_known;           /* boot_uncertain, yet safe to update OS2S */
#if OD_PURGE_REWRITES_STORAGE
    bool restart_due;             /* UNCLAIM in this boot: the next one purges */
#endif

    /* the live session */
    bool       live;
    uint8_t    strikes;
    od_reply_t owner;
    uint32_t   tx_ctr;
    uint64_t   rx_last;
    uint64_t   rx_seen[OD_NONCE_BITMAP_WORDS];
    uint8_t    sid[16];
    uint32_t   start_ms;
    uint32_t   timeout_ms;

    /* the one pending handshake / rotation */
    uint8_t    pstep;
    uint32_t   p_ms;
    od_reply_t p_rp;
    union {
        uint8_t k_new[16];
        struct {
            uint8_t ta[OD_SEC2_TA_LEN];
            uint8_t exp_c[16];
            uint8_t tag_d[16];
            uint8_t sid[16];
        } a;
    } u;

    uint8_t    len;
    uint8_t    buf[OD_SEC2_BODY_MAX];

    /* handshake-start rate limiter (section 8.7): uptimes of the last 10 counted events */
    uint32_t ring[OD_SEC2_RATE_EVENTS];
    uint8_t  ring_n;
    uint8_t  ring_head;

    uint32_t tick_ms;             /* last pump / handshake call, for the stall compensation */
} s;

/* ---------------------------------------------------------------------------- helpers --- */

static void wipe(void *p, size_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;

    while (n-- != 0u) {
        *v++ = 0u;
    }
}

static bool ct_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    volatile uint8_t d = 0u;
    size_t i;

    for (i = 0; i < n; ++i) {
        d = (uint8_t)(d | (a[i] ^ b[i]));
    }
    return d == 0u;
}

#if OD_STORE_SLIDESHOW
/* The key is part of it because migrating a legacy key always restarts the generation at 1. */
static uint32_t period(const uint8_t key[16], bool claimed, uint16_t gen)
{
    const uint8_t context[] = { claimed, (uint8_t)gen, (uint8_t)(gen >> 8) };
    uint8_t tag[16];
    uint32_t out;
    if (od_sec2_kdf(key, "OD2/slide-src", context, sizeof context, tag) != OD_HAL_CRYPTO_OK) {
        return 0u;
    }
    memcpy(&out, tag, sizeof out);
    return out != 0u ? out : 1u;
}

static uint32_t unclaimed_period(uint16_t gen)
{
    static const uint8_t no_key[16];
    return period(no_key, false, gen);
}

uint32_t od_sec2_period(void)
{
    return s.state == OD_SEC2_CLAIMED ? period(s.k_dev, true, s.gen)
                                       : unclaimed_period(s.os2s.key_gen);
}
#endif

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static bool all_zero(const uint8_t *p, size_t n)
{
    uint8_t acc = 0u;

    while (n-- != 0u) {
        acc |= *p++;
    }
    return acc == 0u;
}

static uint16_t timeout_s(void)
{
    const struct SecurityConfig *sec = od_sec2_app_security();
    const uint16_t t = (sec != NULL) ? sec->session_timeout_seconds : 0u;

    if (t == 0u) {
        return OD_SEC2_DEFAULT_TIMEOUT_S;
    }
    return (t < 60u) ? 60u : t;
}

static uint8_t base_dflags(void)
{
    return (uint8_t)(od_sec2_app_dflags() & (OD_SEC2_DFLAG_HAS_PANEL | OD_SEC2_DFLAG_HAS_RESET_PIN));
}

static bool write_os2s(void)
{
    uint8_t rec[OD_SEC2_OS2S_LEN];

    od_sec2_os2s_encode(&s.os2s, rec);
    s.os2s_valid = od_hal_secret_write(OD_HAL_SECRET_STATE, rec, sizeof rec);
    return s.os2s_valid;
}

static bool write_os2k(uint8_t origin, uint16_t gen, const uint8_t key[16])
{
    struct od_sec2_key_rec k;
    uint8_t rec[OD_SEC2_OS2K_LEN];
    bool ok;

    k.origin = origin;
    k.gen = gen;
    memcpy(k.key, key, 16u);
    od_sec2_os2k_encode(&k, rec);
    ok = od_hal_secret_write(OD_HAL_SECRET_KEY, rec, sizeof rec);
    wipe(&k, sizeof k);
    wipe(rec, sizeof rec);
    return ok;
}

static void set_key(uint8_t origin, uint16_t gen, const uint8_t key[16])
{
    s.state = OD_SEC2_CLAIMED;
    s.legacy_pending = false;
    s.origin = origin;
    s.gen = gen;
    memcpy(s.k_dev, key, 16u);
}

static bool rate_allows(uint32_t now)
{
    return s.ring_n < OD_SEC2_RATE_EVENTS ||
           (uint32_t)(now - s.ring[s.ring_head]) >= OD_SEC2_RATE_WINDOW_MS;
}

static void rate_count(uint32_t now)
{
    s.ring[s.ring_head] = now;
    s.ring_head = (uint8_t)((s.ring_head + 1u) % OD_SEC2_RATE_EVENTS);
    if (s.ring_n < OD_SEC2_RATE_EVENTS) {
        s.ring_n++;
    }
}

/* ------------------------------------------------------------------------- state, boot --- */

/* Only completed lookups enter the recovery table.
 * NULL denotes an absent or invalid record. No startup actions run here. */
enum owner_row {
    DOWNGRADE, STORED_KEY, MISSING_KEY, MIGRATE_KEY,
    FIRST_LEGACY_SECRETS, LEGACY_SECRETS, LOST_SECRETS_KEY, EMPTY
};

static enum owner_row owner_row(const struct od_sec2_key_rec *key,
                                const struct od_sec2_state_rec *state,
                                const struct SecurityConfig *sec, bool has_secrets)
{
    if (key != NULL) {
        return state != NULL && key->gen < state->key_gen ? DOWNGRADE : STORED_KEY;
    }
    if (sec != NULL && sec->reserved[0] == OD_SEC27_AT_REST_SEC2) {
        return MISSING_KEY;
    }
    if (sec != NULL && sec->encryption_enabled != 0u && !all_zero(sec->encryption_key, 16u)) {
        return MIGRATE_KEY;
    }
    if (!has_secrets) {
        return EMPTY;
    }
    if (state == NULL) {
        return FIRST_LEGACY_SECRETS;
    }
    return (state->flags & OD_SEC2_OS2S_LEGACY_SECRETS) ? LEGACY_SECRETS : LOST_SECRETS_KEY;
}

static bool completed(enum od_secret_status status)
{
    return status == OD_SECRET_OK || status == OD_SECRET_MISSING || status == OD_SECRET_MALFORMED;
}

static bool writer_idle(void)
{
#if OD_CAP_BLE_CLAIM
    return od_hal_secret_idle();
#else
    return true;
#endif
}

#if OD_CAP_BLE_CLAIM
static enum od_cfg_scan_status owner_config(const struct od_sec2_records *records,
                                             const struct SecurityConfig **sec, bool *secrets)
{
    struct od_sec2_key_rec key;
    *secrets = false;
    if (!completed(records->key_status) || !completed(records->state_status)) return OD_CFG_SCAN_INCOMPLETE;
    if (records->key_status == OD_SECRET_OK && od_sec2_os2k_decode(records->key, &key)) {
        wipe(&key, sizeof key);
        return OD_CFG_SCAN_OK;
    }
    return od_cfg_policy_scan_status(s.boot_uncertain, secrets, sec);
}

bool od_sec2_owner_config(const struct od_sec2_records *records,
                          const struct SecurityConfig **sec, bool *secrets)
{
    return owner_config(records, sec, secrets) == OD_CFG_SCAN_OK;
}
#endif

/* OS2S out of records just read. False leaves *out as it is. */
static bool read_state(const struct od_sec2_records *records, struct od_sec2_state_rec *out)
{
    return records->state_status == OD_SECRET_OK && od_sec2_os2s_decode(records->state, out);
}

/* A lower generation must be durable before replacing a higher key.
 * Until that replacement succeeds the current owner still works at boot. */
static bool floor_confirmed(uint16_t gen, uint8_t required_flags)
{
    struct od_sec2_records records;
    struct od_sec2_state_rec state;
    bool ok = od_sec2_owner_read(&records) && completed(records.key_status) &&
              read_state(&records, &state) &&
              state.key_gen == gen && (state.flags & required_flags) == required_flags;
    wipe(&records, sizeof records);
    return ok;
}

static bool prepare_wrap(bool release)
{
    struct od_sec2_state_rec next = s.os2s;
    uint8_t record[OD_SEC2_OS2S_LEN];
    /* Erase may land without a conclusive reply. The next boot must
     * already know to reclaim raw copies, even if scrub is the last write. */
    const uint8_t required = release ? OD_SEC2_OS2S_PURGE : 0u;
    next.flags |= required;
    next.key_gen = 0;
    od_sec2_os2s_encode(&next, record);
    if (!writer_idle() || !od_hal_secret_write(OD_HAL_SECRET_STATE, record, sizeof record) ||
        !floor_confirmed(0, required)) return false;
    /* History must preserve the floor. Add a new PURGE to RAM only once
     * release succeeds. Uncertain publication blocks history until readback. */
    s.os2s.key_gen = 0;
    s.os2s_valid = true;
    return true;
}

#if OD_PURGE_REWRITES_STORAGE
/* Keep the floor at the current generation. History writes must retain PURGE
 * even if OS2K erase lands but the driver reports failure. */
static bool prepare_release(uint16_t floor)
{
    if (!writer_idle()) return false;
    s.os2s.key_gen = floor;
    s.os2s.flags |= OD_SEC2_OS2S_PURGE;
    return write_os2s() && floor_confirmed(floor, OD_SEC2_OS2S_PURGE);
}
#endif

/* A failed OS2K operation can have landed. Only a durable match permits
 * success or continued use of the old session. */
static bool key_published(uint16_t gen, const uint8_t *next, bool *uncertain)
{
    uint8_t record[OD_SEC2_OS2K_LEN];
    struct od_sec2_key_rec key;
    bool published = false;
    *uncertain = true;
    if (!writer_idle()) return false;
#if OD_CAP_BLE_CLAIM
    enum od_secret_status status = od_hal_secret_lookup(OD_HAL_SECRET_KEY, record, sizeof record);
#else
    /* A boolean read can confirm a key but never an erase. */
    enum od_secret_status status = od_hal_secret_read(OD_HAL_SECRET_KEY, record, sizeof record)
                                   ? OD_SECRET_OK : OD_SECRET_UNCERTAIN;
#endif
    if (status == OD_SECRET_MISSING) {
        published = next == NULL;
        *uncertain = !published && !s.legacy_pending;
    } else if (status == OD_SECRET_OK && od_sec2_os2k_decode(record, &key)) {
        published = next && key.gen == gen && key.origin == OD_SEC2_ORIGIN_CLAIMED &&
                    ct_equal(key.key, next, sizeof key.key);
        *uncertain = !published && !(key.gen == s.gen && key.origin == s.origin &&
                                     ct_equal(key.key, s.k_dev, sizeof key.key));
    }
    wipe(&key, sizeof key);
    wipe(record, sizeof record);
    return published;
}

/* A surviving pre-wrap owner means release did not complete. Discard
 * the prepared purge before repairing the floor obscures that evidence. */
static void retained_wrap_owner(void)
{
    if (s.os2s.key_gen == 0) s.os2s.flags &= (uint8_t)~OD_SEC2_OS2S_PURGE;
}

/* Keep the original 0x27 usable until OS2K can stand on its own. */
static bool migrate(const uint8_t key[16])
{
    struct od_sec2_records records;
    struct od_sec2_key_rec stored;
    bool known = false;
    bool published = false;

    retained_wrap_owner();
    const bool higher = s.os2s.key_gen > 1u;
    s.os2s.key_gen = 1u;
    s.os2s.flags |= OD_SEC2_OS2S_MIGRATED;
    if (write_os2s() && (!higher || floor_confirmed(1u, 0u)) && writer_idle())
        (void)write_os2k(OD_SEC2_ORIGIN_LEGACY, 1u, key);
    if (!od_sec2_owner_read(&records)) goto cleanup;
    s.os2s_valid = read_state(&records, &s.os2s);
    if (!completed(records.key_status) || !completed(records.state_status)) goto cleanup;
    retained_wrap_owner();
    if (records.key_status == OD_SECRET_OK && od_sec2_os2k_decode(records.key, &stored)) {
        if (stored.origin != OD_SEC2_ORIGIN_LEGACY || stored.gen != 1u ||
            !ct_equal(stored.key, key, sizeof stored.key) || s.os2s.key_gen > stored.gen) goto cleanup;
        published = true;
    }
    set_key(OD_SEC2_ORIGIN_LEGACY, 1u, key);
    s.legacy_pending = !published;
    known = true;
cleanup:
    wipe(&stored, sizeof stored);
    wipe(&records, sizeof records);
    return known;
}

static struct od_sec2_evidence evaluate(const struct od_sec2_records *records,
                                        const struct SecurityConfig *sec, bool has_secrets,
                                        const struct od_sec2_key_rec *expected, bool apply)
{
    struct od_sec2_evidence result = { .state = OD_SEC2_LOCKED };
    struct od_sec2_key_rec k;
    struct od_sec2_state_rec state = {0};

    if (!completed(records->key_status) || !completed(records->state_status)) return result;
    bool key_valid = records->key_status == OD_SECRET_OK && od_sec2_os2k_decode(records->key, &k);
    if (s.pending_key_cmd && !key_valid && records->key_status != OD_SECRET_MISSING) return result;
    bool state_valid = read_state(records, &state);
    result.known = true;
    if (apply) {
        s.boot_uncertain = false;
        s.history_known = false;
        s.os2s_valid = state_valid;
        s.os2s = state;
        s.repair_state = false;
        wipe(s.k_dev, sizeof s.k_dev);
    }
    switch (owner_row(key_valid ? &k : NULL, state_valid ? &state : NULL, sec, has_secrets)) {
    case DOWNGRADE:
    case MISSING_KEY:
    case LOST_SECRETS_KEY:
        if (apply) s.state = OD_SEC2_LOCKED;
        break;
    case STORED_KEY:
        result.state = OD_SEC2_CLAIMED;
        result.durable = expected && k.origin == OD_SEC2_ORIGIN_CLAIMED &&
                         k.gen == expected->gen && ct_equal(k.key, expected->key, sizeof k.key);
        if (!apply) break;
        set_key(k.origin, k.gen, k.key);
        if (k.gen == UINT16_MAX) retained_wrap_owner();
        if (!s.os2s_valid || s.os2s.key_gen != k.gen) {
            s.os2s.key_gen = k.gen;
            s.os2s.flags |= OD_SEC2_OS2S_MIGRATED;
            s.repair_state = true;
        }
        break;
    case MIGRATE_KEY:
        result.state = OD_SEC2_CLAIMED;
        if (!apply) break;
        if (!migrate(sec->encryption_key)) {
            result.state = s.state = OD_SEC2_LOCKED;
            result.known = false;
            s.boot_uncertain = !s.owner_transaction;
            s.history_known = s.os2s_valid;
        }
        break;
    case FIRST_LEGACY_SECRETS:
        result.state = OD_SEC2_UNCLAIMED;
        if (!apply) break;
        s.state = result.state;
        s.os2s.flags = (uint8_t)(s.os2s.flags | OD_SEC2_OS2S_MIGRATED | OD_SEC2_OS2S_LEGACY_SECRETS);
        (void)write_os2s();
        break;
    case LEGACY_SECRETS:
        result.state = OD_SEC2_UNCLAIMED;
        if (!apply) break;
        s.state = result.state;
        break;
    case EMPTY:
        result.state = OD_SEC2_UNCLAIMED;
        if (!apply) break;
        s.state = result.state;
        if (s.os2s_valid && (s.os2s.flags & OD_SEC2_OS2S_LEGACY_SECRETS) != 0u) {
            /* the secrets were written away in normal mode: the flag goes with them */
            s.os2s.flags = (uint8_t)(s.os2s.flags & ~OD_SEC2_OS2S_LEGACY_SECRETS);
            (void)write_os2s();
        }
        break;
    }
    wipe(&k, sizeof k);
    return result;
}

struct od_sec2_evidence od_sec2_evaluate(const struct od_sec2_records *records,
                                         const struct SecurityConfig *sec, bool has_secrets,
                                         const struct od_sec2_key_rec *expected)
{
    return evaluate(records, sec, has_secrets, expected, false);
}

#if OD_CAP_STORE_INVENTORY
static void invalidate_store_session(void)
{
    od_store_inventory_invalidate_bindings();
    od_txq_drop_store_ble();
}
#endif

static void repair_state(void)
{
    if (s.repair_state) {
        s.repair_state = false;
        (void)write_os2s();
    }
}

void od_sec2_owner_repair(void)
{
    if (!s.repair_marker || s.legacy_pending || s.state != OD_SEC2_CLAIMED || s.owner_transaction) return;
    if (!writer_idle()) return;
    repair_state();
    if (!writer_idle()) return;
    s.repair_marker = false;
    od_sec2_app_rest_sync();
}

/* 10.7: a panel showing the key must not go on showing the dead one. */
static void redraw_rotated_key(void)
{
    const struct SecurityConfig *sc = od_sec2_app_security();
    if (sc != NULL && (sc->flags & OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN) != 0u)
        od_sec2_app_key_screen_changed();
}

#if OD_STORE_SLIDESHOW
static bool wrapped_release(void)
{
    return s.state == OD_SEC2_UNCLAIMED && s.os2s_valid && s.os2s.key_gen == 0 &&
           (s.os2s.flags & OD_SEC2_OS2S_PURGE) != 0u;
}
#endif

bool od_sec2_owner_refresh(const struct od_sec2_records *records,
                           const struct SecurityConfig *sec, bool has_secrets)
{
    if (s.owner_transaction || !writer_idle()) return false;
    if (!s.boot_uncertain && (s.state == OD_SEC2_LOCKED || s.live || s.pstep != P_NONE)) {
        struct od_sec2_evidence result = od_sec2_evaluate(records, sec, has_secrets, NULL);
        return result.known && result.state == s.state;
    }
#if OD_STORE_SLIDESHOW
    const bool recovering = s.boot_uncertain;
    const uint16_t unclaimed_gen = s.os2s.key_gen;
#endif
#if OD_CAP_STORE_INVENTORY
    const bool unclaimed = s.state == OD_SEC2_UNCLAIMED;
#endif
    struct od_sec2_evidence result = evaluate(records, sec, has_secrets, NULL, true);
#if OD_CAP_STORE_INVENTORY
    const bool claimed = unclaimed && s.state != OD_SEC2_UNCLAIMED;
    if (claimed) invalidate_store_session();
#endif
    const bool released = result.known && s.pending_key_cmd == OD_SEC2_KEY_UNCLAIM && s.pending_gen &&
                          result.state == OD_SEC2_UNCLAIMED && records->key_status == OD_SECRET_MISSING;
    if (released) {
        s.os2s.key_gen = s.pending_gen;
        s.os2s.flags |= OD_SEC2_OS2S_PURGE;
        if (!write_os2s()) {
            s.state = OD_SEC2_LOCKED;
            s.boot_uncertain = true;
            return false;
        }
    }
    if (result.known) {
        if (s.pending_key_cmd == OD_SEC2_KEY_ROTATE_CONFIRM &&
            result.state == OD_SEC2_CLAIMED && s.gen == s.pending_gen)
            redraw_rotated_key();
#if OD_PURGE_REWRITES_STORAGE
        if (s.pending_key_cmd == OD_SEC2_KEY_UNCLAIM && result.state == OD_SEC2_UNCLAIMED)
            s.restart_due = true;
#endif
        s.pending_key_cmd = 0;
        s.pending_gen = 0;
        s.repair_marker = result.state == OD_SEC2_CLAIMED;
    }
#if OD_STORE_SLIDESHOW
    if (claimed) od_slideshow_sources_claimed(unclaimed_period(unclaimed_gen));
    if (released || (recovering && result.known && wrapped_release())) od_slideshow_sources_unclaim();
#endif
    return result.known;
}

bool od_sec2_boot_uncertain(void)
{
    return s.boot_uncertain;
}

bool od_sec2_owner_pending(void)
{
    return s.owner_transaction != 0;
}

#if OD_PURGE_REWRITES_STORAGE
/* A purge that holds live records only in RAM must finish before a new
 * owner can be acknowledged. The flag also covers an unsaved tombstone. */
static bool purge_blocks_claim(void)
{
    return (s.os2s.flags & OD_SEC2_OS2S_PURGE) != 0u;
}

bool od_sec2_restart_due(void)
{
    return s.restart_due;
}
#endif

bool od_sec2_owner_begin(uint64_t transaction, const uint8_t owner[16],
                         uint8_t out[OD_SEC2_OS2K_LEN])
{
    if (!transaction || od_sec2_owner_pending() || !writer_idle() || s.state != OD_SEC2_UNCLAIMED ||
        s.os2s.key_gen == UINT16_MAX) {
        return false;
    }
#if OD_PURGE_REWRITES_STORAGE
    if (purge_blocks_claim()) return false;
#endif
    struct od_sec2_key_rec key = { .origin = OD_SEC2_ORIGIN_CLAIMED, .gen = s.os2s.key_gen + 1u };
    memcpy(key.key, owner, sizeof key.key);
    od_sec2_os2k_encode(&key, out);
    wipe(&key, sizeof key);
#if OD_CAP_STORE_INVENTORY
    /* No SEC2 session ends here to do it: what the plaintext link was granted ends now. */
    invalidate_store_session();
#endif
    /* Keep the expected owner inaccessible to ordinary SEC2 until readback. */
    s.state = OD_SEC2_LOCKED;
    memcpy(s.k_dev, owner, sizeof s.k_dev);
    s.owner_transaction = transaction;
    return true;
}

struct od_sec2_evidence od_sec2_owner_settle(uint64_t transaction,
                                             const struct od_sec2_records *records,
                                             const struct SecurityConfig *sec, bool has_secrets)
{
    if (!transaction || transaction != s.owner_transaction || !writer_idle()) {
        return (struct od_sec2_evidence){ .state = OD_SEC2_LOCKED };
    }
    struct od_sec2_key_rec expected = { .gen = (uint16_t)(s.os2s.key_gen + 1u) };
    memcpy(expected.key, s.k_dev, sizeof expected.key);
#if OD_STORE_SLIDESHOW
    const uint16_t unclaimed_gen = s.os2s.key_gen;
#endif
    struct od_sec2_evidence result = evaluate(records, sec, has_secrets, &expected, true);
    wipe(&expected, sizeof expected);
    if (result.known) {
        s.owner_transaction = 0;
        s.repair_marker = result.state == OD_SEC2_CLAIMED;
#if OD_STORE_SLIDESHOW
        if (s.state == OD_SEC2_CLAIMED) od_slideshow_sources_claimed(unclaimed_period(unclaimed_gen));
#endif
    }
    return result;
}

enum od_sec2_state od_sec2_boot(const struct SecurityConfig *sec)
{
    return od_sec2_boot_ex(sec, false);
}

enum od_sec2_state od_sec2_boot_ex(const struct SecurityConfig *sec, bool has_secrets)
{
    return od_sec2_boot_checked(sec, &has_secrets);
}

void od_sec2_boot_locked(void)
{
    od_hal_crypto_ecdh_discard();
    od_hal_crypto_key_clear(SLOT_H2D);
    od_hal_crypto_key_clear(SLOT_D2H);
    wipe(&s, sizeof s);

    s.state = OD_SEC2_LOCKED;
}

enum od_sec2_state od_sec2_boot_checked(const struct SecurityConfig *sec, const bool *has_secrets)
{
    struct od_sec2_records records;
    od_sec2_boot_locked();
    s.boot_uncertain = true;
    if (!od_sec2_owner_read(&records)) goto cleanup;
    /* The boot history needs OS2S alone. It is kept while the owner is undecided, because the
     * five-cycle reset may be the only way out of that. */
    s.os2s_valid = s.history_known = read_state(&records, &s.os2s);
#if OD_CAP_BLE_CLAIM
    bool scanned;
    if (!has_secrets) {
        enum od_cfg_scan_status status = owner_config(&records, &sec, &scanned);
        if (status != OD_CFG_SCAN_OK) {
            /* Both secret lookups completed before a corrupt config was found.
             * Missing or malformed OS2S can start at zero. Never manufacture
             * state on a transient failure: its presence affects legacy recovery. */
            if (status == OD_CFG_SCAN_CORRUPT) s.history_known = true;
            goto cleanup;
        }
        has_secrets = &scanned;
    }
#else
    if (!has_secrets) goto cleanup;
#endif
    (void)evaluate(&records, sec, *has_secrets, NULL, true);
#if OD_STORE_SLIDESHOW
    /* Navigation has not started yet, so only the stored preference needs clearing. */
    if (wrapped_release()) (void)od_slideshow_sources_clear();
#endif
    repair_state();
cleanup:
    s.tick_ms = od_sec2_app_now_ms();
    wipe(&records, sizeof records);
    return s.state;
}

bool od_sec2_owner_read(struct od_sec2_records *records)
{
#if OD_CAP_BLE_CLAIM
    if (!writer_idle()) return false;
    records->key_status = od_hal_secret_lookup(OD_HAL_SECRET_KEY, records->key, sizeof records->key);
    records->state_status = od_hal_secret_lookup(OD_HAL_SECRET_STATE, records->state, sizeof records->state);
#else
    records->key_status = od_hal_secret_read(OD_HAL_SECRET_KEY, records->key, sizeof records->key)
                          ? OD_SECRET_OK : (s.pending_key_cmd ? OD_SECRET_UNCERTAIN : OD_SECRET_MISSING);
    records->state_status = od_hal_secret_read(OD_HAL_SECRET_STATE, records->state, sizeof records->state)
                            ? OD_SECRET_OK : OD_SECRET_MISSING;
#endif
    return true;
}

void od_sec2_force_locked(void)
{
    s.boot_uncertain = false;
    od_sec2_teardown();
    wipe(s.k_dev, sizeof s.k_dev);
    s.state = OD_SEC2_LOCKED;
}

#if OD_CAP_BLE_CLAIM
enum od_secret_status od_sec2_history_refresh(void)
{
    uint8_t rec[OD_SEC2_OS2S_LEN];

    if (!s.boot_uncertain || s.history_known) return OD_SECRET_OK;
    if (od_sec2_owner_pending() || !writer_idle()) return OD_SECRET_IO;
    enum od_secret_status status = od_hal_secret_lookup(OD_HAL_SECRET_STATE, rec, sizeof rec);
    if (status != OD_SECRET_OK) return status;
    if (!od_sec2_os2s_decode(rec, &s.os2s)) return OD_SECRET_MALFORMED;
    s.os2s_valid = s.history_known = true;
    return OD_SECRET_OK;
}
#endif

void od_sec2_os2s_get(struct od_sec2_state_rec *out, bool *valid)
{
    *out = s.os2s;
    if (valid != NULL) {
        *valid = s.os2s_valid;
    }
}

bool od_sec2_os2s_put(uint8_t flags, uint8_t short_boots)
{
    if (od_sec2_owner_pending() || (s.boot_uncertain && !s.history_known) || s.repair_state ||
        !writer_idle()) return false;
#if OD_PURGE_REWRITES_STORAGE
    const bool pending = purge_blocks_claim();
#endif
    s.os2s.flags = flags;
    s.os2s.short_boots = short_boots;
#if OD_PURGE_REWRITES_STORAGE
    if (pending) {
        if (write_os2s()) return true;
        s.os2s.flags |= OD_SEC2_OS2S_PURGE;
        return false;
    }
#endif
    return write_os2s();
}

bool od_sec2_key_is(const uint8_t key[16])
{
    return s.state == OD_SEC2_CLAIMED && ct_equal(key, s.k_dev, 16u);
}

bool od_sec2_legacy_secrets(void)
{
    return s.state == OD_SEC2_UNCLAIMED &&
           (s.os2s.flags & OD_SEC2_OS2S_LEGACY_SECRETS) != 0u;
}

enum od_sec2_state od_sec2_state(void)
{
    return s.state;
}

bool od_sec2_needs_session(void)
{
    return s.state != OD_SEC2_UNCLAIMED;
}

bool od_sec2_dfu_needs_unlock(void)
{
    struct od_sec2_claim_mode cm;

    od_sec2_app_claim_mode(&cm);
    return s.state != OD_SEC2_UNCLAIMED || s.boot_uncertain ||
           (s.os2s.flags & OD_SEC2_OS2S_PURGE) != 0u || cm.active || cm.quarantined;
}

static bool legacy_secrets_open(void)
{
    return od_sec2_legacy_secrets();
}

uint8_t od_sec2_ident_flags(void)
{
    uint8_t f = OD_IDENT_FLAG_SEC_V2;

    if (s.state != OD_SEC2_UNCLAIMED) {
        f |= OD_IDENT_FLAG_CLAIMED;
    }
    if (legacy_secrets_open()) {
        f |= OD_IDENT_FLAG_LEGACY_SECRETS;
    }
    return f;
}

static bool derive_from_kdev(const char *label, uint8_t out[16])
{
    uint8_t uid[OD_SEC2_UID_LEN];

    if (s.state != OD_SEC2_CLAIMED) {
        return false;
    }
    od_sec2_app_uid(uid);
    return od_sec2_kdf(s.k_dev, label, uid, sizeof uid, out) == OD_HAL_CRYPTO_OK;
}

bool od_sec2_k_lan(uint8_t out[16])
{
    return derive_from_kdev("OD2/k-lan", out);
}

bool od_sec2_k_dev(uint8_t out[16])
{
    if (s.state != OD_SEC2_CLAIMED) {
        return false;
    }
    memcpy(out, s.k_dev, 16u);
    return true;
}

bool od_sec2_k_v1(uint8_t out[16])
{
    if (s.legacy_pending) return false;
    if (s.state == OD_SEC2_CLAIMED && s.origin == OD_SEC2_ORIGIN_LEGACY) {
        memcpy(out, s.k_dev, 16u);       /* a migrated, never rotated key IS the v1 key */
        return true;
    }
    return derive_from_kdev("OD2/v1-compat", out);
}

/* ---------------------------------------------------------------------------- session --- */

void od_sec2_teardown(void)
{
    if (s.live) {
#if OD_CAP_STORE_INVENTORY
        invalidate_store_session();
#endif
        od_hal_crypto_key_clear(SLOT_H2D);
        od_hal_crypto_key_clear(SLOT_D2H);
    }
    s.live = false;
    s.strikes = 0u;
    s.tx_ctr = 0u;
    s.rx_last = 0u;
    memset(s.rx_seen, 0, sizeof s.rx_seen);
    wipe(s.sid, sizeof s.sid);
    if (s.pstep == P_ROTATE) {
        s.pstep = P_NONE;                 /* the pending key dies with the session */
        wipe(&s.u, sizeof s.u);
    }
}

bool od_sec2_session_live(const od_reply_t *rp)
{
    if (!s.live) {
        return false;
    }
    if ((uint32_t)(od_sec2_app_now_ms() - s.start_ms) >= s.timeout_ms) {
        od_sec2_teardown();
        return false;
    }
    return rp == NULL || od_reply_same(rp, &s.owner);
}

#if OD_CAP_STORE_INVENTORY || (defined(OD_IMGSTORE_GROUPS) && OD_IMGSTORE_GROUPS)
bool od_sec2_session_snapshot(const od_reply_t *rp, uint8_t sid[16],
                             uint32_t *now_ms, uint32_t *remaining_ms)
{
    if (rp->origin != OD_ORIGIN_BLE || !s.live || !od_reply_same(rp, &s.owner)) return false;

    const uint32_t now = od_sec2_app_now_ms();
    const uint32_t elapsed = now - s.start_ms;
    if (elapsed >= s.timeout_ms) {
        od_sec2_teardown();
        return false;
    }

    memcpy(sid, s.sid, sizeof s.sid);
    *now_ms = now;
    *remaining_ms = s.timeout_ms - elapsed;
    return true;
}

bool od_sec2_session_peek(const od_reply_t *rp, uint8_t sid[16])
{
    if (rp->origin != OD_ORIGIN_BLE || !s.live || !od_reply_same(rp, &s.owner) ||
        (uint32_t)(od_sec2_app_now_ms() - s.start_ms) >= s.timeout_ms) {
        return false;
    }
    memcpy(sid, s.sid, sizeof s.sid);
    return true;
}
#endif

static void session_open(const od_reply_t *rp, const uint8_t sid[16], uint32_t now)
{
#if OD_CAP_STORE_INVENTORY
    invalidate_store_session();
#endif
    s.live = true;
    s.strikes = 0u;
    s.tx_ctr = 0u;
    s.rx_last = 0u;
    memset(s.rx_seen, 0, sizeof s.rx_seen);
    memcpy(s.sid, sid, 16u);
    s.owner = *rp;
    s.start_ms = now;
    s.timeout_ms = (uint32_t)timeout_s() * 1000u;
}

/* k_h2d, k_d2h into the slots, sid out: KDF(PRK, "OD2/h2d" | "OD2/d2h" | "OD2/sid", T). */
static enum od_hal_crypto_status derive_session(const uint8_t prk[16], const uint8_t *t,
                                                uint16_t tlen, uint8_t sid[16])
{
    uint8_t k[16];
    enum od_hal_crypto_status cs;

    cs = od_sec2_kdf(prk, "OD2/h2d", t, tlen, k);
    if (cs == OD_HAL_CRYPTO_OK) {
        cs = od_hal_crypto_key_set(SLOT_H2D, k);
    }
    if (cs == OD_HAL_CRYPTO_OK) {
        cs = od_sec2_kdf(prk, "OD2/d2h", t, tlen, k);
    }
    if (cs == OD_HAL_CRYPTO_OK) {
        cs = od_hal_crypto_key_set(SLOT_D2H, k);
    }
    if (cs == OD_HAL_CRYPTO_OK) {
        cs = od_sec2_kdf(prk, "OD2/sid", t, tlen, sid);
    }
    wipe(k, sizeof k);
    return cs;
}

/* Discard provisional session keys if authentication failed. */
static void clear_pending(bool failed)
{
    if (failed && s.pstep == P_AUTH_HELLOED && !s.live) {
        od_hal_crypto_key_clear(SLOT_H2D);
        od_hal_crypto_key_clear(SLOT_D2H);
    }
    od_hal_crypto_ecdh_discard();
    wipe(&s.u, sizeof s.u);
    s.pstep = P_NONE;
}

void od_sec2_disconnect(void)
{
#if OD_CAP_STORE_INVENTORY
    if (!s.live) {
        /* Plain connections also issue bindings. */
        invalidate_store_session();
    }
#endif
    od_sec2_teardown();
    clear_pending(true);
    s.len = 0u;
}

/* The loop was blocked for `gap` ms (no pump, no handshake frame): the peer could not have
 * answered sooner than the device let it, so move the pending step's clocks forward. */
static void stall_check(uint32_t now)
{
    const uint32_t gap = (uint32_t)(now - s.tick_ms);

    if (gap > OD_SEC2_STALL_MS) {
        if (s.pstep != P_NONE) {
            s.p_ms += gap;
        }
    }
    s.tick_ms = now;
}

/* ---------------------------------------------------------------------- record layer --- */

static void nonce13(uint8_t n[13], uint8_t dir, uint32_t ctr)
{
    memset(n, 0, 13u);
    n[0] = dir;
    wr32(&n[1], ctr);
}

enum od_sec2_open od_sec2_open(uint16_t cmd, od_span_t rec, uint8_t *out, size_t out_cap,
                               uint16_t *out_len)
{
    uint8_t nonce[13];
    uint8_t aad[3];
    uint32_t ctr;
    uint16_t plain_len = 0u;
    enum od_hal_crypto_status cs;

    if (!s.live) {
        return OD_SEC2_OPEN_NO_SESSION;
    }
    if (rec.n < OD_SEC2_H2D_MIN || rec.p == NULL) {
        return OD_SEC2_OPEN_RECORD;
    }
    ctr = rd32(rec.p);
    if (ctr == 0u || ctr == 0xFFFFFFFFu ||
        od_nonce_check(s.rx_seen, s.rx_last, ctr) != NONCE_OK) {
        return OD_SEC2_OPEN_REPLAY;
    }
    if (out == NULL || out_len == NULL || out_cap < rec.n - OD_SEC2_H2D_MIN) {
        return OD_SEC2_OPEN_NO_ROOM;
    }
    nonce13(nonce, 0x48u, ctr);
    aad[0] = OD_SEC2_VERSION;
    aad[1] = (uint8_t)(cmd >> 8);
    aad[2] = (uint8_t)cmd;
    cs = od_hal_crypto_ccm_decrypt(SLOT_H2D, nonce, 13u, aad, 3u,
                                   rec.p + OD_SEC2_REC_HDR,
                                   (uint16_t)(rec.n - OD_SEC2_REC_HDR),
                                   out, (uint16_t)out_cap, &plain_len);
    if (cs == OD_HAL_CRYPTO_AUTH_FAILED) {
        if (++s.strikes >= OD_SEC2_STRIKES) {
            return OD_SEC2_OPEN_BAD_TAG_TEARDOWN;
        }
        return OD_SEC2_OPEN_BAD_TAG;
    }
    if (cs != OD_HAL_CRYPTO_OK) {
        return OD_SEC2_OPEN_CRYPTO_ERROR;
    }
    od_nonce_commit(s.rx_seen, &s.rx_last, ctr);
    *out_len = plain_len;
    return OD_SEC2_OPEN_OK;
}

enum od_sec2_seal od_sec2_seal(od_span_t frame, uint8_t *out, size_t out_cap, uint16_t *out_len)
{
    static const uint8_t aad[2] = { OD_SEC2_VERSION, OD_SEC2_SEALED_STATUS };
    uint8_t nonce[13];
    uint16_t ct_len = 0u;
    uint32_t ctr;

    if (!s.live) {
        return OD_SEC2_SEAL_NO_SESSION;
    }
    if (frame.n > OD_SEC2_PLAIN_RESP_MAX) {
        return OD_SEC2_SEAL_TOO_LONG;
    }
    if (out == NULL || out_len == NULL || out_cap < frame.n + OD_SEC2_D2H_OVERHEAD) {
        return OD_SEC2_SEAL_NO_ROOM;
    }
    if (s.tx_ctr >= OD_SEC2_CTR_MAX) {
        od_sec2_teardown();
        return OD_SEC2_SEAL_EXHAUSTED;
    }
    ctr = ++s.tx_ctr;
    out[0] = OD_SEC2_SEALED_STATUS;
    wr32(&out[1], ctr);
    nonce13(nonce, 0x44u, ctr);
    if (od_hal_crypto_ccm_encrypt(SLOT_D2H, nonce, 13u, aad, 2u, frame.p, (uint16_t)frame.n,
                                  &out[1u + OD_SEC2_REC_HDR],
                                  (uint16_t)(out_cap - 1u - OD_SEC2_REC_HDR),
                                  &ct_len) != OD_HAL_CRYPTO_OK) {
        return OD_SEC2_SEAL_CRYPTO_ERROR;
    }
    *out_len = (uint16_t)(1u + OD_SEC2_REC_HDR + ct_len);
    if (ctr == OD_SEC2_CTR_MAX) {
        od_sec2_teardown();               /* nothing more can be sealed under this key */
    }
    return OD_SEC2_SEAL_OK;
}

void od_sec2_pump(void)
{
    stall_check(od_sec2_app_now_ms());
#if OD_CAP_BLE_CLAIM
    od_bc_runtime_pump();
#endif
}

uint16_t od_sec2_owner_generation(void)
{
    return s.os2s_valid ? s.os2s.key_gen : 0;
}

od_mut_span_t od_sec2_claim_buffer(void)
{
#if OD_PURGE_REWRITES_STORAGE
    if (purge_blocks_claim()) return od_mut_span_make(NULL, 0);
#endif
    if (s.live || s.pstep != P_NONE) return od_mut_span_make(NULL, 0);
    return od_mut_span_make(s.buf, sizeof s.buf);
}

static void reply_error(od_tx_reservation_t *r, const od_reply_t *rp, uint8_t cmd_lo,
                        uint8_t sub, uint8_t err)
{
    uint8_t f[4];

    f[0] = RESP_NACK;
    f[1] = cmd_lo;
    f[2] = sub;
    f[3] = err;
    (void)od_reply_plain(r, rp, f, sizeof f);
}

/* -------------------------------------------------------------------------------- auth --- */

static uint8_t auth_hello(const od_reply_t *rp, uint32_t now, od_span_t body)
{
    uint8_t *const ta = s.u.a.ta;
    uint8_t *const t = ta + TA_PFX;
    const uint8_t *candidate = od_bc_candidate();
    uint8_t z[32];
    uint8_t k[16];
    enum od_hal_crypto_status cs;

    if (!candidate) {
        if (!rate_allows(now)) return OD_SEC_ERR_RATE_LIMITED;
        rate_count(now);
#if OD_CAP_BLE_CLAIM_V2
        /* The radio may still own the FINISH reply in s.buf until cleanup drains. */
        if (od_bc_restoring()) return OD_SEC_ERR_BUSY;
#endif
        if (od_sec2_app_display_busy()) return OD_SEC_ERR_BUSY;
    }
    memcpy(s.buf, body.p + 2, body.n - 2);
    od_sec2_teardown();                   /* a HELLO replaces the live session */
    clear_pending(true);
    if (!od_sec2_point_valid(&s.buf[2])) {
        return OD_SEC_ERR_BAD_POINT;
    }
    memcpy(ta, "OD2/auth", TA_PFX);
    t[T_VER] = OD_SEC2_VERSION;
    t[T_DFLAGS] = (uint8_t)(base_dflags() | (candidate ? OD_SEC2_DFLAG_INSTALL : 0u) |
                            (!candidate && s.origin == OD_SEC2_ORIGIN_LEGACY ? OD_SEC2_DFLAG_KEY_LEGACY : 0u));
    od_sec2_app_uid(&t[T_UID]);
#if OD_CAP_BLE_CLAIM_V2
    if (candidate && !od_bc_uid_matches(&t[T_UID])) {
        clear_pending(true);
        return OD_SEC_ERR_BAD_STATE;
    }
#endif
    memcpy(&t[T_QC], &s.buf[2], OD_SEC2_POINT_LEN);
    memcpy(&t[T_NC], &s.buf[66], 16u);

    cs = od_hal_crypto_ecdh_keygen(&t[T_QD]);
    if (cs == OD_HAL_CRYPTO_OK) {
        cs = od_hal_crypto_random(&t[T_ND], 16u);
    }
    if (cs == OD_HAL_CRYPTO_OK) {
        cs = od_hal_crypto_ecdh_agree(&t[T_QC], z);
    }
    if (cs == OD_HAL_CRYPTO_OK) {
        cs = od_sec2_kdf(candidate ? candidate : s.k_dev, "OD2/k-ext", &t[T_UID], 8u, k);
    }
    if (cs == OD_HAL_CRYPTO_OK) {
        cs = od_sec2_extract(k, z, k);    /* k becomes PRK_auth */
    }
    if (cs == OD_HAL_CRYPTO_OK) {
        cs = od_sec2_kdf(k, "OD2/auth-c", ta, OD_SEC2_TA_LEN, s.u.a.exp_c);
    }
    if (cs == OD_HAL_CRYPTO_OK) {
        cs = od_sec2_kdf(k, "OD2/auth-d", ta, OD_SEC2_TA_LEN, s.u.a.tag_d);
    }
    if (cs == OD_HAL_CRYPTO_OK) {
        cs = derive_session(k, ta, OD_SEC2_TA_LEN, s.u.a.sid);
    }
    wipe(z, sizeof z);
    wipe(k, sizeof k);
    s.pstep = P_AUTH_HELLOED;             /* so a failure below releases the slots */
    if (cs != OD_HAL_CRYPTO_OK) {
        clear_pending(true);
        return cs == OD_HAL_CRYPTO_BAD_POINT ? OD_SEC_ERR_BAD_POINT : OD_SEC_ERR_CRYPTO_ERROR;
    }
    s.buf[0] = t[T_DFLAGS];
    memcpy(&s.buf[1], &t[T_QD], OD_SEC2_POINT_LEN);
    memcpy(&s.buf[65], &t[T_ND], 16u);
    wipe(ta, OD_SEC2_TA_LEN);             /* keep only the tags and sid */
    s.len = 81u;
    s.p_ms = now;
    s.p_rp = *rp;
    return 0u;
}

static uint8_t auth_finish(const od_reply_t *rp, uint32_t now)
{
    if ((uint32_t)(now - s.p_ms) > OD_SEC2_HELLO_TO_FINISH_MS) {
        clear_pending(true);
        return OD_SEC_ERR_EXPIRED;
    }
    if (!ct_equal(s.buf, s.u.a.exp_c, 16u)) {
        if (!od_bc_candidate()) rate_count(now);
        clear_pending(true);
        return OD_SEC_ERR_AUTH_FAILED;
    }
#if OD_CAP_BLE_CLAIM_V2
    if (od_bc_candidate()) {
        if (!od_bc_accept()) return OD_SEC_ERR_EXPIRED;
        wipe(s.u.a.exp_c, sizeof s.u.a.exp_c);
        return 0;
    }
#endif
    session_open(rp, s.u.a.sid, now);
    od_sec2_install_reply(s.buf);
    s.len = 18u;
    clear_pending(false);
    return 0u;
}

void od_sec2_install_reply(uint8_t out[18])
{
    uint16_t to = timeout_s();
    memcpy(out, s.u.a.tag_d, 16u);
    out[16] = (uint8_t)to;
    out[17] = (uint8_t)(to >> 8);
}

void od_sec2_install_hello_sent(void)
{
    s.p_ms = od_sec2_app_now_ms();
}

bool od_sec2_install_expired(void)
{
    return s.pstep == P_AUTH_HELLOED &&
           od_sec2_app_now_ms() - s.p_ms > OD_SEC2_HELLO_TO_FINISH_MS;
}

void od_sec2_install_open(void)
{
    session_open(&s.p_rp, s.u.a.sid, od_sec2_app_now_ms());
    clear_pending(false);
}

/* ------------------------------------------------------------------- command handling --- */

static void reply_status(od_tx_reservation_t *r, const od_reply_t *rp)
{
    uint8_t f[OD_SEC2_STATUS_LEN];
    uint8_t flags = 0u;
    uint8_t state;
    uint8_t df = base_dflags();
    const uint16_t to = timeout_s();

    if (s.state == OD_SEC2_LOCKED) {
        state = OD_SEC2_STATE_LOCKED;
    } else if (s.state == OD_SEC2_CLAIMED) {
        state = OD_SEC2_STATE_CLAIMED;
    } else {
        state = OD_SEC2_STATE_UNCLAIMED;
    }
    if (od_sec2_session_live(rp)) {
        flags |= OD_SEC2_SFLAG_SESSION_ACTIVE;
    }
    if (legacy_secrets_open()) {
        flags |= OD_SEC2_SFLAG_LEGACY_SECRETS;
    }
    if (s.state == OD_SEC2_CLAIMED && s.origin == OD_SEC2_ORIGIN_LEGACY) {
        flags |= OD_SEC2_SFLAG_ROTATION_SUGGESTED;
        df |= OD_SEC2_DFLAG_KEY_LEGACY;
    }
    f[0] = RESP_ACK;
    f[1] = (uint8_t)CMD_SEC_STATUS;
    f[2] = OD_SEC2_VERSION;
    f[3] = state;
    f[4] = flags;
    f[5] = f[6] = 0u;
    od_sec2_app_uid(&f[7]);
    f[15] = (uint8_t)to;
    f[16] = (uint8_t)(to >> 8);
    f[17] = df;
    f[18] = 0u;
#if OD_CAP_BLE_CLAIM_V2
    od_bc_status(rp, f);
#endif
    (void)od_reply_plain(r, rp, f, sizeof f);
}

od_frame_outcome_t od_sec2_command(od_tx_reservation_t *r, const od_reply_t *rp, uint16_t cmd,
                                   od_span_t body)
{
    const uint32_t now = od_sec2_app_now_ms();
    const uint8_t cmd_lo = (uint8_t)cmd;
    const uint8_t sub = (body.n >= 1u) ? body.p[0] : 0u;
    uint8_t err;

#if !OD_CAP_BLE_CLAIM
    /* No claim service pumps storage here. Retry on the next status or auth request. */
    if (s.boot_uncertain && s.pending_key_cmd) {
        struct od_sec2_records records;
        if (od_sec2_owner_read(&records) && records.state_status == OD_SECRET_OK &&
            od_sec2_owner_refresh(&records, NULL, false)) od_sec2_owner_repair();
        wipe(&records, sizeof records);
    }
#endif
    if (cmd == CMD_AUTHENTICATE) {
        uint8_t f[3];
        f[0] = RESP_ACK;
        f[1] = cmd_lo;
        f[2] = (s.state == OD_SEC2_UNCLAIMED) ? AUTH_STATUS_NOT_CONFIG : AUTH_STATUS_V2_REQUIRED;
        (void)od_reply_plain(r, rp, f, sizeof f);
        return OD_FRAME_AUTH_CONTROL;
    }
    if (cmd == CMD_SEC_STATUS) {
        if (body.n) {
            reply_error(r, rp, cmd_lo, 0, OD_SEC_ERR_MALFORMED);
            return OD_FRAME_AUTH_CONTROL;
        }
        reply_status(r, rp);
        return OD_FRAME_DISCOVERY;
    }
    stall_check(now);
    const bool install = od_bc_candidate() != NULL;
    const bool hello = sub == OD_SEC2_AUTH_HELLO;
    const struct od_sec2_link link = od_sec2_app_link(rp->tag);
    if (rp->origin != OD_ORIGIN_BLE) {
        err = OD_SEC_ERR_WRONG_TRANSPORT;
    } else if (link.mtu < OD_SEC2_AUTH_MTU_MIN || link.write < OD_SEC2_AUTH_WRITE_MIN ||
               link.notify < OD_SEC2_AUTH_NOTIFY_MIN) {
        clear_pending(true);
        if (link.notify < 4) {
            od_sec2_app_close(rp->tag);
            return OD_FRAME_AUTH_CONTROL;
        }
        err = OD_SEC_ERR_UNSUPPORTED;
    } else if ((!hello && sub != OD_SEC2_AUTH_FINISH) ||
               body.n != (hello ? 84u : 18u) || body.p[1] != 0x80 ||
               (hello && (body.p[2] != OD_SEC2_VERSION || body.p[3] < OD_SEC2_AUTH_CEILING_MIN ||
                          body.p[3] > OD_SEC2_AUTH_CEILING_MAX))) {
        err = OD_SEC_ERR_MALFORMED;
        clear_pending(true);
    } else if (!install && s.state != OD_SEC2_CLAIMED) {
        err = s.state == OD_SEC2_LOCKED ? OD_SEC_ERR_LOCKED : OD_SEC_ERR_NOT_CLAIMED;
    } else if (install && od_sec2_install_expired()) {
        err = OD_SEC_ERR_EXPIRED;
        clear_pending(true);
    } else if (install && hello && s.pstep == P_AUTH_HELLOED) {
        err = OD_SEC_ERR_BUSY;
    } else if (!hello && (s.pstep != P_AUTH_HELLOED || !od_reply_same(rp, &s.p_rp))) {
        err = OD_SEC_ERR_BAD_STATE;
    } else if (hello) {
        err = auth_hello(rp, now, body);
    } else {
        memcpy(s.buf, body.p + 2, body.n - 2);
        err = auth_finish(rp, now);
    }
#if OD_CAP_BLE_CLAIM_V2
    if (install) {
        if (err || hello) od_bc_auth_reply(sub, s.buf, err ? 0 : s.len, err);
        return OD_FRAME_AUTH_CONTROL;
    }
#endif
    if (err) {
        reply_error(r, rp, cmd_lo, sub, err);
        return OD_FRAME_AUTH_CONTROL;
    }
    uint8_t f[85] = {RESP_ACK, CMD_SEC_AUTH, sub, 0x80};
    memcpy(f + 4, s.buf, s.len);
    (void)od_reply_plain(r, rp, f, 4 + s.len);
    return s.live ? OD_FRAME_AUTH_ESTABLISHED : OD_FRAME_AUTH_CONTROL;
}

/* ------------------------------------------------------------------------------ SEC_KEY --- */

od_cmd_result_t od_sec2_key_cmd(const od_cmd_ctx_t *ctx, od_span_t body)
{
    const uint8_t sub = (body.n >= 1u) ? body.p[0] : 0u;
    uint8_t f[3u + 16u];
    uint8_t kconf[16];
    uint8_t ctx24[OD_SEC2_UID_LEN + 16u];
    uint8_t tag[16];
    uint8_t err = 0u;
    uint8_t n = 3u;
    bool teardown = false;
    bool uncertain = false;
    enum { KEEP, ROTATED, UNCLAIMED } after = KEEP;
    /* A provisional legacy owner can have a higher surviving state floor. */
    const uint16_t floor = s.os2s.key_gen > s.gen ? s.os2s.key_gen : s.gen;
    const uint16_t gen = (uint16_t)(floor + 1u);

    if (ctx->rp.origin != OD_ORIGIN_BLE) {
        err = OD_SEC_ERR_WRONG_TRANSPORT;
    } else if (od_sec2_owner_pending() || s.state != OD_SEC2_CLAIMED || !s.live) {
        err = OD_SEC_ERR_NOT_CLAIMED;
    } else if (sub == OD_SEC2_KEY_ROTATE && body.n == 1u) {
        if (od_hal_crypto_random(s.u.k_new, 16u) != OD_HAL_CRYPTO_OK) {
            err = OD_SEC_ERR_CRYPTO_ERROR;
        } else {
            s.pstep = P_ROTATE;
            memcpy(&f[3], s.u.k_new, 16u);
            n = 19u;
        }
    } else if (sub == OD_SEC2_KEY_ROTATE_CONFIRM && body.n == 17u) {
        if (s.pstep != P_ROTATE) {
            err = OD_SEC_ERR_BAD_STATE;
        } else {
            od_sec2_app_uid(ctx24);
            memcpy(&ctx24[OD_SEC2_UID_LEN], s.sid, 16u);
            if (od_sec2_kdf(s.u.k_new, "OD2/k-conf", ctx24, OD_SEC2_UID_LEN, kconf) !=
                    OD_HAL_CRYPTO_OK ||
                od_sec2_kdf(kconf, "OD2/rotate-c", ctx24, sizeof ctx24, tag) != OD_HAL_CRYPTO_OK) {
                err = OD_SEC_ERR_CRYPTO_ERROR;
            } else if (!ct_equal(tag, body.p + 1, 16u)) {
                err = OD_SEC_ERR_AUTH_FAILED;
#if OD_STORE_SLIDESHOW
            } else if (!od_slideshow_sources_prepare_rotation(period(s.u.k_new, true, gen))) {
                err = OD_SEC_ERR_STORAGE_ERROR;
#endif
            } else if ((gen == 0 && !prepare_wrap(false)) ||
                       (!write_os2k(OD_SEC2_ORIGIN_CLAIMED, gen, s.u.k_new) &&
                        !key_published(gen, s.u.k_new, &uncertain))) {
                err = OD_SEC_ERR_STORAGE_ERROR;
            } else {
                OD_SEC2_TRACE_PAUSE("rotate step 2 (OS2K gen+1 written)");
                after = ROTATED;
            }
            if (err != 0u) {
                s.pstep = P_NONE;
                wipe(&s.u, sizeof s.u);
            }
        }
    } else if (sub == OD_SEC2_KEY_UNCLAIM && body.n == 3u && body.p[1] == 0xA5u &&
               body.p[2] == 0x5Au) {
        if ((gen == 0 && !prepare_wrap(true)) ||
#if OD_PURGE_REWRITES_STORAGE
            (gen != 0 && !prepare_release(floor)) ||
#endif
            !od_sec2_app_scrub() || (!od_hal_secret_erase(OD_HAL_SECRET_KEY) &&
                                     !key_published(gen, NULL, &uncertain))) {
            err = OD_SEC_ERR_STORAGE_ERROR;
        } else {
            after = UNCLAIMED;
        }
    } else {
        err = OD_SEC_ERR_MALFORMED;
    }

    if (after != KEEP) {
        s.os2s.key_gen = gen;             /* rotation: the new gen; unclaim: a tombstone */
        if (after == UNCLAIMED) {
            /* 10.4a: the scrubbed secrets and the erased key leave the medium at the next boot */
            s.os2s.flags = (uint8_t)(s.os2s.flags | OD_SEC2_OS2S_PURGE);
#if OD_PURGE_REWRITES_STORAGE
            s.restart_due = true;
#endif
        }
        if (gen != 0) (void)write_os2s();
        OD_SEC2_TRACE_PAUSE(after == ROTATED ? "rotate step 3 (OS2S key_gen written)"
                                             : "unclaim (OS2S tombstone written)");
        teardown = true;
    }
    f[0] = (err != 0u) ? RESP_NACK : RESP_ACK;
    f[1] = (uint8_t)CMD_SEC_KEY;
    f[2] = sub;
    if (err != 0u) {
        f[3] = err;
        n = 4u;
    }
    /* Seal under the current session before moving RAM state.
     * STORAGE_ERROR promises the old owner survived. With no proof either
     * way, use lost-reply recovery so the host retains both candidates. */
    if (!uncertain) (void)od_reply(ctx->r, &ctx->rp, f, n);
    if (uncertain) {
        s.pending_key_cmd = sub;
        s.pending_gen = gen;
        od_sec2_force_locked();
        s.boot_uncertain = true;
    } else if (after == ROTATED) {
        set_key(OD_SEC2_ORIGIN_CLAIMED, gen, s.u.k_new);
        od_sec2_app_rest_sync();
        OD_SEC2_TRACE_PAUSE("rotate step 4 (0x27 at rest rewritten)");
        redraw_rotated_key();
    } else if (after == UNCLAIMED) {
#if OD_STORE_SLIDESHOW
        od_slideshow_sources_unclaim();
#endif
        s.state = OD_SEC2_UNCLAIMED;
        wipe(s.k_dev, sizeof s.k_dev);
    }
    if (teardown) {
        s.pstep = P_NONE;
        wipe(&s.u, sizeof s.u);
        od_sec2_teardown();
    }
    wipe(f, sizeof f);
    wipe(kconf, sizeof kconf);
    wipe(tag, sizeof tag);
    return (err != 0u) ? OD_CMD_NACK : OD_CMD_OK;
}
