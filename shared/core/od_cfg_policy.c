/* od_cfg_policy.c -- SECURITY_V2 sections 10.1-10.4 and 10.6 over the stored config record.
 * See od_cfg_policy.h for the rules; this file is their only implementation. */
#include "od_cfg_policy.h"

#include "od_caps.h"
#if OD_STORE_CONFIG_BINDINGS
#include "od_store_registry.h"
#endif
#if OD_CAP_IMGSTORE
#include "od_cfg_index.h"
#endif

#include <stddef.h>
#include <string.h>

#include "od_claim_app.h"
#include "od_config_store.h"
#include "od_config_tlv.h"
#include "od_hal_crypto.h"
#include "od_hal_nvs.h"
#include "od_config.h"
#include "od_log.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_sec2_wire.h"

/* 0x27 SecurityConfig body offsets (opendisplay_structs.h, 64 bytes). */
#define S27_ENABLED   0u
#define S27_KEY       1u
#define S27_FLAGS     19u
#define S27_PIN       20u
#define S27_RES0      21u
#define S27_LEN       64u
#define S27_PIN_BITS  (OD_SECURITY_FLAG_RESET_PIN_ENABLED | OD_SECURITY_FLAG_RESET_PIN_POLARITY | \
                       OD_SECURITY_FLAG_RESET_PIN_PULLUP | OD_SECURITY_FLAG_RESET_PIN_PULLDOWN)
/* The secrets of 0x26 WifiConfig and 0x2D FindMyConfig (10.4), {offset, length} in a body, those of 0x2D
 * in the order of their OD_FINDMY_KEY_* bits. The walk takes the size of a body from the same structs. */
#define FIELD(type, name) { (uint8_t)offsetof(struct type, name), (uint8_t)sizeof(((struct type *)0)->name) }
#define SECRET_FIELDS 3u
static const uint8_t SECRETS[2][SECRET_FIELDS][2] = {
    { FIELD(WifiConfig, password), FIELD(WifiConfig, password_ext) },
    { FIELD(FindMyConfig, eik), FIELD(FindMyConfig, net_a_adv_key), FIELD(FindMyConfig, advertisement_key) },
};
#define S26_PW        offsetof(struct WifiConfig, password)
#define S26_EXT       offsetof(struct WifiConfig, password_ext)
#define S26_ENC       offsetof(struct WifiConfig, encryption_type)
#define S2D_SET       offsetof(struct FindMyConfig, keys_set)

#define INSERT_LEN    (2u + S27_LEN)   /* [00][27][body] */
/* 0x02 ManufacturerData: firmware_flags at byte 16. */
#define S02_FW_FLAGS  16u
OD_STATIC_ASSERT(offsetof(struct ManufacturerData, firmware_flags) == S02_FW_FLAGS, "0x02 layout");
OD_STATIC_ASSERT(sizeof(struct SecurityConfig) == S27_LEN, "0x27 layout");

/* The stored secrets of a LEGACY_SECRETS device, one 8-byte keyed digest per packet instance
 * that carries one, under a key drawn at boot. Keyed so a writer cannot construct different
 * secret bytes with the same digest; 8 bytes because RAM (BG22) and the bar is "adds no new
 * secret", not confidentiality. */
#define DIGESTS_MAX 4u
static struct {
    uint8_t key[16];
    uint8_t d[DIGESTS_MAX][8];
    uint8_t n;
    bool    valid;     /* key drawn and every stored instance fitted */
} g;

/* ------------------------------------------------------------------------- the scan --- */

struct scan {
    const uint8_t *base;
    uint32_t       last_end;        /* offset just past the last delivered body */
    uint32_t       insert_at;       /* header offset of the first packet with id > 0x27, or 0 */
    const uint8_t *effective27;     /* last complete singleton, independent of rewrite capacity */
    uint8_t       *p27[4];          /* every 0x27 instance (singletons are not trusted) */
    uint8_t        n27;
    bool           too_many_27;
    bool           secret;          /* any 0x26 / 0x2D secret byte */
    bool           key27;           /* any 0x27 with enabled != 0 or a non-zero key */
    bool           digest_miss;     /* a secret instance not among the stored digests */
    bool           record;          /* fill g.d (the boot scan) instead of checking against it */
    bool           scrub;           /* zero every secret field as it is found */
    bool           third_party;     /* a 0x02 with OD_FW_FLAG_THIRD_PARTY */
    bool           crc_ok;          /* the blob's own CRC, before the scan changed anything */
};

enum scan_mode { SCAN_CHECK = 0, SCAN_RECORD, SCAN_SCRUB, SCAN_STORED };

static bool any_nonzero(const uint8_t *p, uint32_t n)
{
    uint8_t acc = 0u;
    uint32_t i;

    for (i = 0u; i < n; ++i) {
        acc = (uint8_t)(acc | p[i]);
    }
    return acc != 0u;
}

/* Which secrets of a 0x26 or 0x2D body are set, bit n for the n-th of SECRETS. `clear` empties them. */
static uint8_t secrets(uint8_t id, uint8_t *body, bool clear)
{
    uint8_t set = 0u;
    uint8_t i;

    for (i = 0u; i < SECRET_FIELDS; ++i) {
        const uint8_t *f = SECRETS[id != 0x26u][i];

        if (any_nonzero(body + f[0], f[1])) {
            set |= (uint8_t)(1u << i);
        }
        if (clear) {
            memset(body + f[0], 0, f[1]);
        }
    }
    return set;
}

static bool digest(uint8_t id, const uint8_t *body, uint8_t out[8])
{
    uint8_t msg[1u + 32u + 28u + 20u];   /* the id and every secret, 0x2D having the most */
    uint8_t mac[16];
    uint32_t n = 1u;
    uint8_t i;
    bool ok;

    msg[0] = id;
    for (i = 0u; i < SECRET_FIELDS; ++i) {
        const uint8_t *f = SECRETS[id != 0x26u][i];

        memcpy(msg + n, body + f[0], f[1]);
        n += f[1];
    }
    ok = od_hal_crypto_cmac(g.key, msg, n, mac) == OD_HAL_CRYPTO_OK;
    memcpy(out, mac, 8u);
    memset(msg, 0, sizeof msg);
    memset(mac, 0, sizeof mac);
    return ok;
}

static bool crc_ok(const uint8_t *blob, uint32_t len)
{
    const uint16_t stored = (uint16_t)((uint16_t)blob[len - 2u] | ((uint16_t)blob[len - 1u] << 8));

    return od_config_tlv_crc16(od_span_make(blob, len - 2u)) == stored;
}

static void secret_instance(struct scan *sc, uint8_t id, const uint8_t *body)
{
    uint8_t d[8];
    uint8_t i;
    uint8_t diff;

    sc->secret = true;
    if (sc->scrub) {
        return;
    }
    if (sc->record) {
        if (g.n >= DIGESTS_MAX || !digest(id, body, g.d[g.n])) {
            g.valid = false;
        } else {
            ++g.n;
        }
        return;
    }
    if (!g.valid || !digest(id, body, d)) {
        sc->digest_miss = true;
        return;
    }
    for (i = 0u; i < g.n; ++i) {
        uint8_t k;

        diff = 0u;
        for (k = 0u; k < 8u; ++k) {
            diff = (uint8_t)(diff | (d[k] ^ g.d[i][k]));
        }
        if (diff == 0u) {
            return;
        }
    }
    sc->digest_miss = true;
}

static bool scan_cb(void *ctx, uint8_t id, od_span_t body)
{
    struct scan *sc = (struct scan *)ctx;
    uint8_t *b = (uint8_t *)(uintptr_t)body.p;   /* the walk only reads; this module owns the blob */
    const uint32_t off = (uint32_t)(body.p - sc->base);
    const uint32_t hdr = id >= OD_CFG_TLV_LEN_PREFIXED_MIN ? 4u : 2u;

    sc->last_end = off + (uint32_t)body.n;
    if (id > 0x27u && sc->insert_at == 0u) {
        sc->insert_at = off - hdr;
    }
    switch (id) {
    case 0x02:
        if (body.n > S02_FW_FLAGS && (b[S02_FW_FLAGS] & OD_FW_FLAG_THIRD_PARTY) != 0u) {
            sc->third_party = true;
        }
        break;
    case 0x26:
    case 0x2D:
        if (id == 0x26u && (b[S26_PW + 31u] == 0u || b[S26_EXT] == OD_WIFI_PASSWORD_SET)) {
            memset(b + S26_EXT, 0, 29u);   /* the sign of a read, or no part of a password that ends before it */
        } else if (id == 0x2Du) {
            b[S2D_SET] = 0u;               /* only a CONFIG_READ has it */
        }
        if (secrets(id, b, sc->scrub) != 0u) {
            secret_instance(sc, id, b);
        }
        break;
    case 0x27:
        if (body.n < S27_LEN) {
            break;
        }
        if (b[S27_ENABLED] != 0u || any_nonzero(b + S27_KEY, 16u)) {
            sc->key27 = true;
        }
        sc->effective27 = b;
        if (sc->n27 < (uint8_t)(sizeof sc->p27 / sizeof sc->p27[0])) {
            sc->p27[sc->n27++] = b;
        } else {
            sc->too_many_27 = true;
        }
        break;
    default:
        break;
    }
    return true;
}

/* One walk over blob[0..len). true = it ended exactly at the CRC. */
static bool scan_blob(uint8_t *blob, uint32_t len, struct scan *sc, enum scan_mode mode)
{
    uint8_t unknown = 0u;
    enum od_config_tlv_result r;

    memset(sc, 0, sizeof *sc);
    sc->base = blob;
    sc->record = mode == SCAN_RECORD;
    sc->scrub = mode == SCAN_SCRUB;
    sc->last_end = OD_CFG_TLV_HEADER_LEN;
    sc->crc_ok = len > OD_CFG_TLV_CRC_LEN && crc_ok(blob, len);
    r = od_config_tlv_walk(od_span_make(blob, len), scan_cb, sc, NULL, &unknown);
    if (r != OD_CFG_TLV_OK || unknown) return false;
    if (sc->too_many_27 && mode == SCAN_CHECK) return false;
    /* The walker consumes burned legacy packets without a callback. */
    if (mode != SCAN_CHECK) {
        const uint32_t end = len - OD_CFG_TLV_CRC_LEN;
        while (sc->last_end < end) {
            if (end - sc->last_end < 2u) return false;
            uint8_t id = blob[sc->last_end + 1u];
            if (!od_config_tlv_is_burned(id)) return false;
            sc->last_end += 2u + od_config_tlv_body_size(id);
        }
    }
    return sc->last_end == len - OD_CFG_TLV_CRC_LEN;
}

static void crc_put(uint8_t *blob, uint32_t len)
{
    const uint16_t c = od_config_tlv_crc16(od_span_make(blob, len - 2u));

    blob[len - 2u] = (uint8_t)(c & 0xFFu);
    blob[len - 1u] = (uint8_t)(c >> 8);
}

/* ----------------------------------------------------------------- the 0x27 forms --- */

/* body becomes the at-rest form for the current key (section 10.2). `prev` is the 0x27 in force
 * (the reset pin is sticky, 10.6), or NULL. false = no key (not claimed). */
static bool at_rest(uint8_t body[S27_LEN], const struct SecurityConfig *prev)
{
    uint8_t kv1[16];

    if (!od_sec2_k_v1(kv1)) {
        return false;
    }
    if (prev != NULL && (prev->flags & OD_SECURITY_FLAG_RESET_PIN_ENABLED) != 0u &&
        (body[S27_FLAGS] & OD_SECURITY_FLAG_RESET_PIN_ENABLED) == 0u) {
        body[S27_FLAGS] = (uint8_t)((body[S27_FLAGS] & ~S27_PIN_BITS) | (prev->flags & S27_PIN_BITS));
        body[S27_PIN] = prev->reset_pin;
    }
    body[S27_ENABLED] = 1u;
    memcpy(body + S27_KEY, kv1, 16u);
    body[S27_RES0] = OD_SEC27_AT_REST_SEC2;
    memset(kv1, 0, sizeof kv1);
    return true;
}

/* The stored 0x27 at rest, for insertion or a CONFIG_CLEAR replacement. */
static bool stored_at_rest(uint8_t body[S27_LEN])
{
    const struct SecurityConfig *cur = od_sec2_app_security();

    if (cur != NULL) {
        memcpy(body, cur, S27_LEN);
    } else {
        memset(body, 0, S27_LEN);
        body[S27_PIN] = 0xFFu;
    }
    return at_rest(body, cur);
}

/* The stored 0x27 at rest into a blob that has none, before the first packet whose id is > 0x27. */
static bool insert_27(const struct scan *sc, uint8_t *blob, uint32_t *len, uint32_t cap)
{
    uint8_t body[S27_LEN];
    const uint32_t at = sc->insert_at != 0u ? sc->insert_at : *len - OD_CFG_TLV_CRC_LEN;

    if (*len + INSERT_LEN > cap || *len + INSERT_LEN > OD_CONFIG_MAX_SIZE || !stored_at_rest(body)) {
        return false;
    }
    memmove(blob + at + INSERT_LEN, blob + at, *len - at);
    blob[at] = 0u;
    blob[at + 1u] = 0x27u;
    memcpy(blob + at + 2u, body, S27_LEN);
    memset(body, 0, sizeof body);
    *len += INSERT_LEN;
    return true;
}

/* Also drops SHOW_KEY_ON_SCREEN (10.3): an open writer must not pre-arm a key display for the
 * device's future owner, and an unclaimed device has no key to show. */
static void unclaimed_form(uint8_t *b)
{
    b[S27_ENABLED] = 0u;
    memset(b + S27_KEY, 0, 16u);
    b[S27_FLAGS] = (uint8_t)(b[S27_FLAGS] & ~OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN);
    b[S27_RES0] = 0u;
}

/* Bit 1 of every 0x27 in an admitted record, against the bit in force: true when the record would
 * change what the NORMAL boot screen shows (10.7). A record without 0x27 on a claimed device has
 * the stored one inserted, so it changes nothing. */
static bool s_admit_show_key_changed;

/* An empty secret keeps the stored one (opendisplay_protocol.h SECTION 4j). The stored record is
 * read from the medium packet by packet: the workspace holds the new one. false: it could not be
 * read, and storing the new one would lose the secret. */
static bool keep_cb(void *ctx, uint8_t id, od_span_t body)
{
    uint8_t *b = (uint8_t *)(uintptr_t)body.p;
    uint32_t off = OD_CONFIG_STORE_HEADER_SIZE + OD_CFG_TLV_HEADER_LEN;
    uint8_t h[S26_ENC + 1u];   /* a packet header, or ssid to encryption_type */
    uint8_t set;
    uint8_t i;
    int rc;

    (void)ctx;
    if (id != 0x26u && id != 0x2Du) {
        return true;
    }
    set = secrets(id, b, false);
    if ((set & (OD_FINDMY_KEY_EIK | OD_FINDMY_KEY_ADVERTISEMENT)) != 0u) {
        set |= OD_FINDMY_KEY_EIK | OD_FINDMY_KEY_ADVERTISEMENT;   /* one pair */
    }
    if (id == 0x26u ? set != 0u : set == (1u << SECRET_FIELDS) - 1u) {
        return true;   /* nothing to keep */
    }
    /* E2BIG for its first bytes: the store cannot hold the record. In the loop it is the end of it. */
    if (od_hal_nvs_read(0u, h, 4u) == OD_HAL_NVS_E2BIG) {
        return false;
    }
    while ((rc = od_hal_nvs_read(off, h, 4u)) == OD_HAL_NVS_OK) {
        const uint8_t type = h[1];
        uint32_t n = od_config_tlv_body_size(type);

        off += 2u;
        if (type >= OD_CFG_TLV_LEN_PREFIXED_MIN) {
            n = 2u + ((uint32_t)h[2] | ((uint32_t)h[3] << 8));
        } else if (n == 0u) {
            break;
        }
        /* A whole body has the CRC behind it. */
        if (type == id && (rc = od_hal_nvs_read(off + n, h, OD_CFG_TLV_CRC_LEN)) == OD_HAL_NVS_OK) {
            bool same = true;

            if (id == 0x26u && (rc = od_hal_nvs_read(off, h, sizeof h)) == OD_HAL_NVS_OK) {
                same = memcmp(h, b, 31u) == 0 && h[S26_ENC] == b[S26_ENC] &&
                       (h[31] == b[31] || h[31] == 0u || b[31] == 0u);
                if (same) {
                    b[31] |= h[31];   /* hosts have cut a name of 32 bytes to 31 */
                }
            }
            for (i = 0u; same && i < SECRET_FIELDS && rc == OD_HAL_NVS_OK; ++i) {
                const uint8_t *f = SECRETS[id != 0x26u][i];

                if ((set & (1u << i)) == 0u) {
                    rc = od_hal_nvs_read(off + f[0], b + f[0], f[1]);
                }
            }
        }
        if (rc != OD_HAL_NVS_OK) {
            break;
        }
        off += n;
    }
    return rc != OD_HAL_NVS_EIO;
}

/* A claimed record must fit both the store and a CONFIG_WRITE of its read view. */
static bool claim_fits(uint32_t len, const struct scan *sc)
{
    const uint32_t n = len + (sc->n27 ? 0u : INSERT_LEN);
    return n <= OD_CONFIG_MAX_SIZE && n <= OD_CONFIG_ASM_MAX_TRANSFERABLE;
}

/* ------------------------------------------------------------------------- admit --- */

uint8_t od_cfg_policy_admit(uint8_t *blob, uint32_t *len, uint32_t cap)
{
    struct scan sc;
    enum od_sec2_state st;
    uint8_t i;

    if (blob == NULL || len == NULL || !scan_blob(blob, *len, &sc, SCAN_CHECK)) {
        return OD_ERR_CONFIG_WRITE_FAILED;
    }
    if (od_cfg_policy_read_only()) {
        return OD_ERR_CONFIG_READ_ONLY;
    }
    if (sc.third_party) {
        return OD_ERR_CONFIG_WRITE_FAILED;
    }

#if !OD_SEC2
    (void)st;
    (void)i;
    (void)cap;
    if (sc.secret || sc.key27) {
        return OD_ERR_CONFIG_SECRET_NEEDS_CLAIM;
    }
#else
    st = od_sec2_state();
    s_admit_show_key_changed = false;
    if (st == OD_SEC2_CLAIMED) {
        const struct SecurityConfig *cur = od_sec2_app_security();
        const uint8_t was = cur != NULL ? (uint8_t)(cur->flags & OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN) : 0u;

        if (!claim_fits(*len, &sc)) {
            return OD_ERR_CONFIG_WRITE_FAILED;
        }
        for (i = 0u; i < sc.n27; ++i) {
            if ((uint8_t)(sc.p27[i][S27_FLAGS] & OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN) != was) {
                s_admit_show_key_changed = true;
            }
        }
        for (i = 0u; i < sc.n27; ++i) {
            if (any_nonzero(sc.p27[i] + S27_KEY, 16u) && !od_sec2_key_is(sc.p27[i] + S27_KEY)) {
                return OD_ERR_CONFIG_KEY_MISMATCH;
            }
        }
        for (i = 0u; i < sc.n27; ++i) {
            if (!at_rest(sc.p27[i], od_sec2_app_security())) {
                return OD_ERR_CONFIG_WRITE_FAILED;
            }
        }
        if (sc.n27 == 0u && !insert_27(&sc, blob, len, cap)) {
            return OD_ERR_CONFIG_WRITE_FAILED;
        }
    } else if (st == OD_SEC2_UNCLAIMED) {
        if (sc.key27) {
            return OD_ERR_CONFIG_SECRET_NEEDS_CLAIM;
        }
        if (sc.secret && (!od_sec2_legacy_secrets() || sc.digest_miss)) {
            return OD_ERR_CONFIG_SECRET_NEEDS_CLAIM;
        }
        /* The marker is evidence of a claim at the next boot (10.1 row 3): an open writer must
         * not be able to plant it and lock the device. */
        for (i = 0u; i < sc.n27; ++i) {
            unclaimed_form(sc.p27[i]);
        }
    } else {
        if (sc.secret || sc.key27) {
            return OD_ERR_CONFIG_SECRET_NEEDS_CLAIM;
        }
        /* LOCKED: not claimed as far as this firmware can prove, so the bit is not stored. */
        for (i = 0u; i < sc.n27; ++i) {
            sc.p27[i][S27_FLAGS] = (uint8_t)(sc.p27[i][S27_FLAGS] & ~OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN);
        }
    }
#endif
    if (od_config_tlv_walk(od_span_make(blob, *len), keep_cb, NULL, NULL, NULL) != OD_CFG_TLV_OK) {
        return OD_ERR_CONFIG_WRITE_FAILED;
    }
    if (sc.crc_ok) {
        crc_put(blob, *len);
    }
    return OD_CFG_POLICY_OK;
}

/* od_ident_app.h's seam, declared here: that header needs the build's OD_IDENT_TARGET. */
const struct od_config *od_ident_app_config(void);

bool od_cfg_policy_read_only(void)
{
    const struct od_config *cfg = od_ident_app_config();

    return cfg != NULL && cfg->loaded &&
           (cfg->manufacturer_data.firmware_flags & OD_FW_FLAG_CONFIG_READ_ONLY) != 0u;
}

enum od_config_store_result od_cfg_policy_save(void *workspace, uint32_t workspace_cap,
                                               const uint8_t *payload, uint32_t len)
{
    uint8_t *slot;
    uint32_t n = len;
    uint32_t cap;
    uint8_t rc;

    if (workspace == NULL || payload == NULL || workspace_cap < OD_CONFIG_STORE_HEADER_SIZE) {
        od_config_store_set_save_error(OD_ERR_CONFIG_WRITE_FAILED);
        return OD_CONFIG_STORE_IO;
    }
    cap = workspace_cap - OD_CONFIG_STORE_HEADER_SIZE;
    if (len > OD_CONFIG_MAX_SIZE || len > cap) {
        od_config_store_set_save_error(OD_ERR_CONFIG_WRITE_FAILED);
        return OD_CONFIG_STORE_TOO_BIG;
    }
    slot = od_config_store_payload(workspace);
    if (payload != slot) {
        memmove(slot, payload, len);
    }
    s_admit_show_key_changed = false;
    rc = od_cfg_policy_admit(slot, &n, cap);
    if (rc != OD_CFG_POLICY_OK) {
        od_log_warn("Config write refused by the SEC2 policy: 0x%02x", (unsigned)rc);
        od_config_store_set_save_error(rc);
        return OD_CONFIG_STORE_IO;
    }
    {
        const bool redraw = s_admit_show_key_changed;
        s_admit_show_key_changed = false;
#if OD_STORE_CONFIG_BINDINGS
        if (!od_store_app_admit_bindings(od_span_make(slot, n))) {
            od_config_store_set_save_error(OD_ERR_CONFIG_WRITE_FAILED);
            return OD_CONFIG_STORE_IO;
        }
#endif
#if OD_CAP_IMGSTORE
        uint32_t generation;
        if (!od_cfg_index_admit(od_span_make(slot, n), OD_CFG_DEFAULT_LUT_MATCH, &generation)) {
            od_config_store_set_save_error(OD_ERR_CONFIG_WRITE_FAILED);
            return OD_CONFIG_STORE_IO;
        }
        const enum od_config_store_result r =
            od_config_store_save_current(workspace, workspace_cap, slot, n, generation);
#else
        const enum od_config_store_result r = od_config_store_save(workspace, workspace_cap, slot, n);
#endif
        /* 10.7: a stored toggle of SHOW_KEY_ON_SCREEN redraws the boot screen at once (the
         * target ignores it in claim mode, od_sec2_app.h). */
        if (r == OD_CONFIG_STORE_OK && redraw) {
            od_sec2_app_key_screen_changed();
        }
        return r;
    }
}

/* --------------------------------------------------------- stored-record rewrites --- */

/* The record loaded into the workspace: *blob / *len. */
static enum od_config_store_result read_ws(uint8_t **ws_out, uint32_t *cap_out, uint8_t **blob, uint32_t *len)
{
    uint32_t cap = 0u;
    uint8_t *ws;

    if (od_claim_app_workspace_busy()) {
        return OD_CONFIG_STORE_BUSY;
    }
    ws = od_claim_app_workspace(&cap);
    if (ws == NULL || cap < OD_CONFIG_STORE_MAX_RECORD) {
        return OD_CONFIG_STORE_BUSY;
    }
    *blob = od_config_store_payload(ws);
    *len = cap - OD_CONFIG_STORE_HEADER_SIZE;
    *ws_out = ws;
    *cap_out = cap;
    return od_config_store_load(*blob, len);
}

bool od_cfg_policy_claim_fits(void)
{
    uint8_t *ws, *blob;
    uint32_t cap, len;
    struct scan sc;
    const enum od_config_store_result r = read_ws(&ws, &cap, &blob, &len);

    return r == OD_CONFIG_STORE_EMPTY ||
           (r == OD_CONFIG_STORE_OK && scan_blob(blob, len, &sc, SCAN_STORED) && claim_fits(len, &sc));
}

static bool load_ws(uint8_t **ws, uint32_t *cap, uint8_t **blob, uint32_t *len)
{
    return read_ws(ws, cap, blob, len) == OD_CONFIG_STORE_OK;
}

static bool store_only_27(uint8_t *ws, uint32_t cap, bool rest_sync)
{
    uint8_t *p = od_config_store_payload(ws);
    const uint32_t n = OD_CFG_TLV_HEADER_LEN + INSERT_LEN + OD_CFG_TLV_CRC_LEN;

    p[0] = 0u;
    p[1] = 0u;
    p[2] = 1u;
    p[3] = 0u;
    p[4] = 0x27u;
    if (!stored_at_rest(p + 5u)) {
        return false;
    }
    crc_put(p, n);
    if (rest_sync) return od_config_store_save_rest(ws, cap, p, n) == OD_CONFIG_STORE_OK;
    return od_config_store_save(ws, cap, p, n) == OD_CONFIG_STORE_OK;
}

enum od_config_store_result od_cfg_policy_clear_store(void)
{
    uint32_t cap = 0u;
    uint8_t *ws;

#if OD_SEC2
    if (od_sec2_state() == OD_SEC2_CLAIMED) {
        if (od_claim_app_workspace_busy() || (ws = od_claim_app_workspace(&cap)) == NULL ||
            cap < OD_CONFIG_STORE_MAX_RECORD || !store_only_27(ws, cap, false)) {
            return OD_CONFIG_STORE_IO;
        }
        od_claim_app_config_changed();
        return OD_CONFIG_STORE_OK;
    }
    if (od_sec2_state() == OD_SEC2_LOCKED) {
        return OD_CONFIG_STORE_IO;    /* gated before here; never erase claim evidence */
    }
#endif
    (void)cap;
    (void)ws;
    return od_config_store_clear();
}

enum od_cfg_scan_status od_cfg_policy_scan_status(bool record, bool *secrets,
                                                  const struct SecurityConfig **security)
{
    uint8_t *ws;
    uint8_t *blob;
    uint32_t cap;
    uint32_t len;
    struct scan sc;

    enum od_config_store_result status = read_ws(&ws, &cap, &blob, &len);
    *secrets = false;
    if (record) memset(&g, 0, sizeof g);
    if (status == OD_CONFIG_STORE_EMPTY) return OD_CFG_SCAN_OK;
    if (status == OD_CONFIG_STORE_CORRUPT) return OD_CFG_SCAN_CORRUPT;
    if (status != OD_CONFIG_STORE_OK) return OD_CFG_SCAN_INCOMPLETE;
    if (record) g.valid = od_hal_crypto_random(g.key, sizeof g.key) == OD_HAL_CRYPTO_OK;
    bool complete = scan_blob(blob, len, &sc, record ? SCAN_RECORD : SCAN_STORED);
    if (security && sc.effective27) {
        /* Match the parser's last singleton, even if its startup read failed. */
        *security = (const struct SecurityConfig *)sc.effective27;
    }
    *secrets = sc.secret;
    return complete ? OD_CFG_SCAN_OK : OD_CFG_SCAN_INCOMPLETE;
}

bool od_cfg_policy_stored_has_secrets(void)
{
    bool secrets;
    (void)od_cfg_policy_scan_secrets(true, &secrets, NULL);
    return secrets;
}

bool od_cfg_policy_zero_stale_key(void)
{
    uint8_t *ws;
    uint8_t *blob;
    uint32_t cap;
    uint32_t len;
    struct scan sc;
    bool changed = false;
    uint8_t i;

    if (!load_ws(&ws, &cap, &blob, &len) || !scan_blob(blob, len, &sc, SCAN_CHECK)) {
        return false;
    }
    for (i = 0u; i < sc.n27; ++i) {
        if (sc.p27[i][S27_ENABLED] == 0u && sc.p27[i][S27_RES0] != OD_SEC27_AT_REST_SEC2 &&
            any_nonzero(sc.p27[i] + S27_KEY, 16u)) {
            memset(sc.p27[i] + S27_KEY, 0, 16u);
            changed = true;
        }
    }
    if (!changed) {
        return false;
    }
    if (sc.crc_ok) {
        crc_put(blob, len);
    }
    if (od_config_store_save(ws, cap, blob, len) != OD_CONFIG_STORE_OK) {
        return false;
    }
    od_claim_app_config_changed();
    return true;
}

/* ------------------------------------------------- scrub and 0x27 at rest (od_sec2) --- */

/* A validated stored record can have more singletons than admission
 * accepts. Rewrite all of them in the workspace before one atomic save. */
static bool rewrite_27(void *ctx, uint8_t id, od_span_t body)
{
    if (id != 0x27u) return true;
    if (body.n != S27_LEN) return false;
    uint8_t *packet = (uint8_t *)(uintptr_t)body.p;
    if (!ctx) {
        unclaimed_form(packet);
        return true;
    }
    uint8_t before[S27_LEN];
    memcpy(before, body.p, sizeof before);
    bool ok = at_rest(packet, od_sec2_app_security());
    if (ok && memcmp(before, body.p, sizeof before) != 0) *(bool *)ctx = true;
    memset(before, 0, sizeof before);
    return ok;
}

bool od_cfg_policy_scrub(void)
{
    uint8_t *ws;
    uint8_t *blob;
    uint32_t cap;
    uint32_t len;
    struct scan sc;
    const enum od_config_store_result loaded = read_ws(&ws, &cap, &blob, &len);

    if (loaded == OD_CONFIG_STORE_CORRUPT || loaded == OD_CONFIG_STORE_TOO_BIG ||
        (loaded == OD_CONFIG_STORE_OK && !scan_blob(blob, len, &sc, SCAN_SCRUB))) {
        /* Damaged for good, or not walkable to the end: what lies past the walk cannot be
         * scrubbed field by field, so the record goes whole (it may hold a secret the walk never
         * reached). The reload then takes away the settings the target still runs on. A display
         * pass needs them to its end, so it refuses this like the rewrite below. */
        if (od_sec2_app_display_busy() || od_config_store_clear() != OD_CONFIG_STORE_OK) {
            return false;
        }
        od_claim_app_config_changed();
        return od_claim_app_scrub_extras();
    }
    if (loaded != OD_CONFIG_STORE_OK) {
        /* No record: nothing to scrub there. Busy or unreadable: a failure. */
        return loaded == OD_CONFIG_STORE_EMPTY && od_claim_app_scrub_extras();
    }
    if (sc.n27 && od_config_tlv_walk(od_span_make(blob, len), rewrite_27, NULL, NULL, NULL) != OD_CFG_TLV_OK)
        return false;
    if (sc.crc_ok) {
        crc_put(blob, len);
    }
    if (od_config_store_save(ws, cap, blob, len) != OD_CONFIG_STORE_OK) {
        return false;
    }
    od_claim_app_config_changed();
    return od_claim_app_scrub_extras();
}

void od_cfg_policy_rest_sync(void)
{
    uint8_t *ws;
    uint8_t *blob;
    uint32_t cap;
    uint32_t len;
    struct scan sc;
    bool changed = false;

    if (od_sec2_state() != OD_SEC2_CLAIMED) {
        return;
    }
    if (!load_ws(&ws, &cap, &blob, &len)) {
        uint8_t probe;
        uint32_t probe_len = 0u;

        /* 10.1 row 2: the config record is gone, so write one holding only 0x27. */
        if (!od_claim_app_workspace_busy() &&
            od_config_store_load(&probe, &probe_len) == OD_CONFIG_STORE_EMPTY &&
            (ws = od_claim_app_workspace(&cap)) != NULL && cap >= OD_CONFIG_STORE_MAX_RECORD &&
            store_only_27(ws, cap, true)) {
            od_claim_app_config_changed();
        }
        return;
    }
    if (!scan_blob(blob, len, &sc, SCAN_STORED)) {
        return;   /* a record this firmware cannot walk is not rewritten in place */
    }
    if (sc.n27) {
        if (od_config_tlv_walk(od_span_make(blob, len), rewrite_27, &changed, NULL, NULL) != OD_CFG_TLV_OK)
            return;
    } else {
        if (!insert_27(&sc, blob, &len, OD_CONFIG_MAX_SIZE)) {
            return;
        }
        changed = true;
    }
    if (!changed) {
        return;
    }
    if (sc.crc_ok) {
        crc_put(blob, len);
    }
    if (od_config_store_save_rest(ws, cap, blob, len) == OD_CONFIG_STORE_OK) {
        od_claim_app_config_changed();
    }
}

/* ---------------------------------------------------------------------- read view --- */

static bool view_cb(void *ctx, uint8_t id, od_span_t body)
{
    uint8_t *b = (uint8_t *)(uintptr_t)body.p;

    (void)ctx;
    if (id == 0x26u) {
        b[S26_EXT] = secrets(id, b, true) != 0u ? OD_WIFI_PASSWORD_SET : 0u;
    } else if (id == 0x2Du) {
        b[S2D_SET] = secrets(id, b, true);
    } else if (id == 0x27u) {
        memset(b + S27_KEY, 0, 16u);
        b[S27_ENABLED] = od_sec2_k_dev(b + S27_KEY) ? 1u : 0u;
        b[S27_RES0] = 0u;
    }
    return true;
}

void od_cfg_policy_read_view(uint8_t *blob, uint32_t len)
{
    struct scan sc;

    if (!scan_blob(blob, len, &sc, SCAN_STORED) && sc.last_end + OD_CFG_TLV_CRC_LEN < len) {
        memset(blob + sc.last_end, 0, len - OD_CFG_TLV_CRC_LEN - sc.last_end);
    }
    (void)od_config_tlv_walk(od_span_make(blob, len), view_cb, NULL, NULL, NULL);
    if (sc.crc_ok) {
        crc_put(blob, len);
    }
}
