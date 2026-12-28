/* cfg_policy_test.c -- the SEC2 config policy (od_cfg_policy.c) over the real od_sec2 state, the
 * real od_config_store and an in-memory medium.
 *
 * Two halves: py-opendisplay's independent vectors (tests/host/fixtures/sec2_vectors.json, V1 V10 V11
 * V13; any disagreement is a spec question, not a test to adjust), and the branches the vectors do
 * not reach (LOCKED, the scrub, the stale-key zeroing, unwalkable blobs, the marker an open writer
 * must not plant). */
#include "od_boot_payload.h"
#include "od_cfg_policy.h"
#include "od_config.h"
#include "od_config_store.h"
#include "od_config_tlv.h"
#include "od_hal_nvs.h"
#include "od_hal_radio.h"
#include "od_txq.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_sec2_kdf.h"
#include "od_sec2_wire.h"
#include "od_store_registry.h"
#include "session_fake.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_checks, g_failures;
static const char *g_case = "";
#define CHECK(cond)                                                                          \
    do {                                                                                     \
        ++g_checks;                                                                          \
        if (!(cond)) {                                                                       \
            ++g_failures;                                                                    \
            printf("FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, g_case, #cond);               \
        }                                                                                    \
    } while (0)
#define CASE(name) (g_case = (name))

struct v1 { const char *k, *label, *ctx, *out; };
struct v8 { const char *raw, *code; };
struct v10 { const char *name, *device, *blob; int verdict; const char *stored, *k_dev; int chunked; };
struct v11 { const char *name, *k_dev, *uid, *before, *written, *after, *read; bool clear; };
struct v13 { char k; uint32_t i; int t, ma, mi, pa, b, d, p; const char *url; };
#include "sec2_vectors.inc"

#define N(a) (sizeof(a) / sizeof((a)[0]))

static size_t unhex(const char *h, uint8_t *out, size_t cap)
{
    size_t n = strlen(h) / 2u;

    if (n > cap) {
        abort();
    }
    for (size_t i = 0; i < n; ++i) {
        unsigned b;
        sscanf(h + 2u * i, "%2x", &b);
        out[i] = (uint8_t)b;
    }
    return n;
}

/* ------------------------------------------------------------------------ the medium --- */

static uint8_t  g_rec[OD_CONFIG_STORE_MAX_RECORD];
static uint32_t g_rec_len;
static bool     g_rec_present, g_read_failed;
static int      g_nvs_read_error;   /* what every read gets, 0 for the record */
static int      g_nvs_fail;    /* writes left before a failure; < 0 never */

int od_hal_nvs_init(void) { return OD_HAL_NVS_OK; }
int od_hal_nvs_size(uint32_t *len)
{
    if (g_read_failed) return OD_HAL_NVS_EIO;
    if (!g_rec_present) { return OD_HAL_NVS_ENOENT; }
    *len = g_rec_len;
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_read(uint32_t off, void *buf, uint32_t len)
{
    if (g_nvs_read_error != 0) { return g_nvs_read_error; }
    if (!g_rec_present) { return OD_HAL_NVS_ENOENT; }
    if (off + len > g_rec_len) { return OD_HAL_NVS_E2BIG; }
    memcpy(buf, g_rec + off, len);
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_write(const void *rec, uint32_t len)
{
    if (g_nvs_fail == 0) { return OD_HAL_NVS_EIO; }
    if (g_nvs_fail > 0) { --g_nvs_fail; }
    memcpy(g_rec, rec, len);
    g_rec_len = len;
    g_rec_present = true;
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_erase(void)
{
    g_rec_present = false;
    g_rec_len = 0u;
    return OD_HAL_NVS_OK;
}

static void store_blob(const uint8_t *b, uint32_t n)
{
    static uint8_t ws[OD_CONFIG_STORE_MAX_RECORD];

    CHECK(od_config_store_save(ws, sizeof ws, b, n) == OD_CONFIG_STORE_OK);
}

static uint32_t stored(uint8_t *out)
{
    uint32_t n = OD_CONFIG_MAX_SIZE;

    if (od_config_store_load(out, &n) != OD_CONFIG_STORE_OK) {
        return 0u;
    }
    return n;
}

/* od_sec2's reply path is linked but never used here. */
od_radio_result_t od_hal_radio_send(od_origin_t o, uint32_t t, const uint8_t *f, uint16_t n)
{ (void)o; (void)t; (void)f; (void)n; return OD_RADIO_SENT; }
bool od_hal_radio_tag_is_live(od_origin_t o, uint32_t t) { (void)o; (void)t; return true; }
bool sec2c_radio_pop(uint8_t *buf, uint16_t *len) { (void)buf; (void)len; return false; }
void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{ (void)rp; (void)len; (void)why; }

/* ------------------------------------------------------------------ od_sec2_app hooks --- */

static uint8_t g_uid[8];
static struct SecurityConfig g_parsed;    /* the target's parsed 0x27 */
static bool g_parsed_present;

uint32_t od_sec2_app_now_ms(void) { return 1000u; }
void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, g_uid, 8u); }
uint8_t od_sec2_app_dflags(void) { return 0u; }
const struct SecurityConfig *od_sec2_app_security(void) { return g_parsed_present ? &g_parsed : NULL; }
static bool g_display_busy;
bool od_sec2_app_display_busy(void) { return g_display_busy; }
static unsigned g_key_screen;
void od_sec2_app_key_screen_changed(void) { ++g_key_screen; }

static bool find27(void *ctx, uint8_t id, od_span_t body)
{
    (void)ctx;
    if (id == 0x27u && body.n >= sizeof g_parsed) {
        memcpy(&g_parsed, body.p, sizeof g_parsed);
        g_parsed_present = true;
    }
    return true;
}

/* What a target does after a config change: re-parse 0x27 from the stored record. */
void od_claim_app_config_changed(void)
{
    uint8_t b[OD_CONFIG_MAX_SIZE];
    const uint32_t n = stored(b);

    g_parsed_present = false;
    if (n != 0u) {
        (void)od_config_tlv_walk(od_span_make(b, n), find27, NULL, NULL, NULL);
    }
}

static void put_key(uint8_t origin, uint16_t gen, const uint8_t key[16])
{
    struct od_sec2_key_rec k;
    struct od_sec2_state_rec s;
    uint8_t r[OD_SEC2_OS2K_LEN], t[OD_SEC2_OS2S_LEN];

    k.origin = origin;
    k.gen = gen;
    memcpy(k.key, key, 16u);
    od_sec2_os2k_encode(&k, r);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_KEY, r, sizeof r));
    memset(&s, 0, sizeof s);
    s.key_gen = gen;
    s.flags = OD_SEC2_OS2S_MIGRATED;
    od_sec2_os2s_encode(&s, t);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, t, sizeof t));
}

static void reset_all(void)
{
    fake_reset();
    g_rec_present = false;
    g_rec_len = 0u;
    g_nvs_fail = -1;
    g_parsed_present = false;
    memset(g_uid, 0, sizeof g_uid);
}

static void boot(void)
{
    od_claim_app_config_changed();
    (void)od_sec2_boot_ex(g_parsed_present ? &g_parsed : NULL, od_cfg_policy_stored_has_secrets());
}

/* [00 00 01] packets [crc] */
static uint32_t frame_blob(const uint8_t *packets, uint32_t n, uint8_t *out)
{
    uint16_t c;

    out[0] = 0u;
    out[1] = 0u;
    out[2] = 1u;
    memcpy(out + 3u, packets, n);
    c = od_config_tlv_crc16(od_span_make(out, 3u + n));
    out[3u + n] = (uint8_t)(c & 0xFFu);
    out[4u + n] = (uint8_t)(c >> 8);
    return n + 5u;
}

static uint8_t save(const uint8_t *b, uint32_t n)
{
    static uint8_t ws[OD_CONFIG_STORE_MAX_RECORD];

    if (od_cfg_policy_save(ws, sizeof ws, b, n) == OD_CONFIG_STORE_OK) {
        return OD_CFG_POLICY_OK;
    }
    return od_config_store_save_error();
}

/* ------------------------------------------------------------------------ the vectors --- */

static void test_v1_kdf(void)
{
    CASE("V1: KDF for every label and context length");
    for (size_t i = 0; i < N(V1); ++i) {
        uint8_t k[16], ctx[OD_SEC2_CTX_MAX], want[16], got[16];
        const size_t cn = unhex(V1[i].ctx, ctx, sizeof ctx);

        (void)unhex(V1[i].k, k, sizeof k);
        (void)unhex(V1[i].out, want, sizeof want);
        CHECK(od_sec2_kdf(k, V1[i].label, ctx, (uint16_t)cn, got) == OD_HAL_CRYPTO_OK);
        CHECK(memcmp(got, want, 16u) == 0);
    }
}

static void test_v10_secrets(void)
{
    for (size_t i = 0; i < N(V10); ++i) {
        uint8_t blob[OD_CONFIG_MAX_SIZE], pk[OD_CONFIG_MAX_SIZE], sb[OD_CONFIG_MAX_SIZE];
        const uint32_t n = (uint32_t)unhex(V10[i].blob, blob, sizeof blob);

        CASE(V10[i].name);
        reset_all();
        if (strcmp(V10[i].device, "claimed") == 0) {
            uint8_t k[16];
            (void)unhex(V10[i].k_dev, k, sizeof k);
            put_key(OD_SEC2_ORIGIN_CLAIMED, 1u, k);
        } else if (V10[i].stored != NULL) {
            const uint32_t pn = (uint32_t)unhex(V10[i].stored, pk, sizeof pk);
            store_blob(sb, frame_blob(pk, pn, sb));
        }
        boot();
        if (strstr(V10[i].device, "LEGACY") != NULL) {
            CHECK(od_sec2_legacy_secrets());
        }
        CHECK(save(blob, n) == (V10[i].verdict < 0 ? OD_CFG_POLICY_OK : (uint8_t)V10[i].verdict));
    }
}

static bool blob_crc_ok(const uint8_t *b, uint32_t n)
{
    return od_config_tlv_crc16(od_span_make(b, n - 2u)) == (uint16_t)(b[n - 2u] | (b[n - 1u] << 8));
}

/* The record as a CONFIG_READ returns it. */
static void read_view(uint8_t *view, const uint8_t *rec, uint32_t n)
{
    memcpy(view, rec, n);
    od_cfg_policy_read_view(view, n);
}

/* The vectors return the WiFi password, as a display below READ_IDENT level 11 does. */
static bool hide_password(void *ctx, uint8_t id, od_span_t body)
{
    struct WifiConfig *w = (struct WifiConfig *)(uintptr_t)body.p;

    (void)ctx;
    if (id == 0x26u && w->password[0] != 0u) {
        memset(w->password, 0, sizeof w->password);
        w->password_ext[0] = OD_WIFI_PASSWORD_SET;
    }
    return true;
}

static void read_view_matches(const uint8_t *rec, uint32_t n, const char *frame_hex)
{
    uint8_t frame[OD_CONFIG_MAX_SIZE + 6u], view[OD_CONFIG_MAX_SIZE], *want = frame + 6u;
    const uint32_t fn = (uint32_t)unhex(frame_hex, frame, sizeof frame);
    uint16_t c;

    CHECK(fn == n + 6u && od_config_tlv_walk(od_span_make(want, n), hide_password, NULL, NULL, NULL) ==
                              OD_CFG_TLV_OK);
    if (blob_crc_ok(rec, n)) {
        c = od_config_tlv_crc16(od_span_make(want, n - 2u));
        want[n - 2u] = (uint8_t)(c & 0xFFu);
        want[n - 1u] = (uint8_t)(c >> 8);
    }
    read_view(view, rec, n);
    CHECK(memcmp(view, want, n) == 0);
}

static void test_v11_at_rest(void)
{
    for (size_t i = 0; i < N(V11); ++i) {
        uint8_t before[OD_CONFIG_MAX_SIZE], w[OD_CONFIG_MAX_SIZE], after[OD_CONFIG_MAX_SIZE];
        uint8_t got[OD_CONFIG_MAX_SIZE];
        const uint32_t bn = V11[i].before != NULL ?
                            (uint32_t)unhex(V11[i].before, before, sizeof before) : 0u;
        uint32_t an = 0u, gn;

        CASE(V11[i].name);
        /* A client-side verdict (no stored, written or read bytes) has nothing for the device. */
        if (V11[i].before == NULL && V11[i].written == NULL && V11[i].read == NULL) {
            continue;
        }
        reset_all();
        /* A before/after pair with no write and no CONFIG_CLEAR is an UNCLAIM scrub: the device
         * then holds the after image, unclaimed, and its read view is what the vector pins. */
        if (V11[i].after != NULL && V11[i].written == NULL && !V11[i].clear) {
            const uint32_t sn = (uint32_t)unhex(V11[i].after, before, sizeof before);
            store_blob(before, sn);
        } else if (bn != 0u) {
            store_blob(before, bn);
        }
        /* "claimed:" vectors that name no K_dev use the generator's default key. */
        if (V11[i].k_dev != NULL || V11[i].clear || strncmp(V11[i].name, "claimed:", 8u) == 0) {
            uint8_t k[16] = {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
                             0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f};
            if (V11[i].k_dev != NULL) { (void)unhex(V11[i].k_dev, k, sizeof k); }
            if (V11[i].uid != NULL) { (void)unhex(V11[i].uid, g_uid, sizeof g_uid); }
            else { const uint8_t u[8] = {0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77}; memcpy(g_uid, u, 8u); }
            put_key(OD_SEC2_ORIGIN_CLAIMED, 1u, k);
        }
        boot();
        if (V11[i].after != NULL) {
            an = (uint32_t)unhex(V11[i].after, after, sizeof after);
        }
        if (V11[i].clear) {
            CHECK(od_sec2_state() == OD_SEC2_CLAIMED);
            CHECK(od_cfg_policy_clear_store() == OD_CONFIG_STORE_OK);
            gn = stored(got);
            CHECK(gn == an && memcmp(got, after, an) == 0);
            continue;
        }
        if (V11[i].written != NULL) {
            const uint32_t wn = (uint32_t)unhex(V11[i].written, w, sizeof w);
            CHECK(od_sec2_state() == (V11[i].k_dev != NULL ? OD_SEC2_CLAIMED : OD_SEC2_UNCLAIMED));
            CHECK(save(w, wn) == OD_CFG_POLICY_OK);
            gn = stored(got);
            CHECK(gn == an && memcmp(got, after, an) == 0);
        }
        gn = stored(got);
        if (V11[i].read != NULL) {
            read_view_matches(got, gn, V11[i].read);
        }
    }
}

static void test_v13_url(void)
{
    CASE("V13: setup URL");
    for (size_t i = 0; i < N(V13); ++i) {
        char url[128];

        CHECK(od_setup_url_build(V13[i].k, V13[i].i, (uint8_t)V13[i].t, (uint8_t)V13[i].ma,
                                 (uint8_t)V13[i].mi, (uint8_t)V13[i].pa, (uint16_t)V13[i].b,
                                 (uint16_t)V13[i].d, (uint16_t)V13[i].p, url, sizeof url));
        CHECK(strcmp(url, V13[i].url) == 0);
    }
    CHECK(N(V13) >= 4u);   /* U1-U4 of 7.8.1 */
}

/* ------------------------------------------------------- branches beyond the vectors --- */

static const uint8_t K1[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };

/* [00][26] WiFi with a password byte, [00][27] given body. */
static uint32_t pkt26(uint8_t *p, uint8_t pw)
{
    p[0] = 0u;
    p[1] = 0x26u;
    memset(p + 2u, 0, 160u);
    p[2] = 'N';
    p[2u + 32u] = pw;
    return 162u;
}

static uint32_t pkt27(uint8_t *p, uint8_t enabled, const uint8_t *key, uint8_t flags, uint8_t pin,
                      uint8_t res0)
{
    p[0] = 0u;
    p[1] = 0x27u;
    memset(p + 2u, 0, 64u);
    p[2] = enabled;
    if (key != NULL) { memcpy(p + 3u, key, 16u); }
    p[2u + 19u] = flags;
    p[2u + 20u] = pin;
    p[2u + 21u] = res0;
    return 66u;
}

static void test_claim_capacity(void)
{
    const uint32_t limit = OD_CONFIG_MAX_SIZE == 3120u ? 3120u : 4000u;
    const uint32_t base = limit - 66u;
    uint8_t packets[OD_CONFIG_MAX_SIZE] = {0, 0xf0};
    uint8_t blob[OD_CONFIG_MAX_SIZE], view[OD_CONFIG_MAX_SIZE];
    struct od_config_asm a = {0};

    CASE("claim needs room for a missing security packet and its write-back");
    reset_all();
    boot();
    const uint32_t sizes[] = {limit, base + 1u, base};
    for (unsigned i = 0; i < N(sizes); ++i) {
        const uint32_t n = sizes[i];
        packets[2] = (uint8_t)(n - 9u);
        packets[3] = (uint8_t)((n - 9u) >> 8);
        CHECK(frame_blob(packets, n - 5u, blob) == n);
        CHECK(save(blob, n) == OD_CFG_POLICY_OK);
        CHECK(od_cfg_policy_claim_fits() == (n == base));
    }

    put_key(OD_SEC2_ORIGIN_CLAIMED, 1, K1);
    boot();
    od_cfg_policy_rest_sync();
    CHECK(stored(blob) == limit && blob[4] == 0x27 && blob[26] == OD_SEC27_AT_REST_SEC2);
    CHECK(od_cfg_policy_claim_fits());
    read_view(view, blob, limit);
    CHECK(!memcmp(view + 6, K1, sizeof K1) && view[26] == 0);

    uint8_t first[CONFIG_CHUNK_SIZE_WITH_PREFIX] = {(uint8_t)limit, (uint8_t)(limit >> 8)};
    memcpy(first + 2, view, CONFIG_CHUNK_SIZE);
    CHECK(od_config_asm_start(&a, od_span_make(first, sizeof first)) == OD_CONFIG_ASM_ACCEPTED);
    for (uint32_t off = CONFIG_CHUNK_SIZE; off < limit; off += CONFIG_CHUNK_SIZE) {
        uint32_t n = limit - off < CONFIG_CHUNK_SIZE ? limit - off : CONFIG_CHUNK_SIZE;
        CHECK(od_config_asm_chunk(&a, od_span_make(view + off, n)) ==
              (off + n == limit ? OD_CONFIG_ASM_COMPLETE : OD_CONFIG_ASM_ACCEPTED));
    }
    CHECK(save(a.buffer, a.total_size) == OD_CFG_POLICY_OK);
    CHECK(stored(view) == limit && !memcmp(blob, view, limit));

    const uint32_t over = base + 1u;
    packets[2] = (uint8_t)(over - 9u);
    packets[3] = (uint8_t)((over - 9u) >> 8);
    CHECK(frame_blob(packets, over - 5u, view) == over);
    CHECK(save(view, over) == OD_ERR_CONFIG_WRITE_FAILED);
    CHECK(stored(view) == limit && !memcmp(blob, view, limit));
}

static void test_branches(void)
{
    uint8_t pk[600], b[700], got[OD_CONFIG_MAX_SIZE];
    uint32_t n, gn;

    CASE("ownership reads the last singleton and all secrets beyond the rewrite cap");
    reset_all();
    n = 0;
    for (unsigned i = 0; i < 5; ++i) {
        n += pkt27(pk + n, 0, NULL, 0, 0xff, i == 4 ? OD_SEC27_AT_REST_SEC2 : 0);
    }
    n += pkt26(pk + n, 1);
    gn = frame_blob(pk, n, b);
    store_blob(b, gn);
    const struct SecurityConfig *last = NULL;
    bool found;
    CHECK(od_cfg_policy_scan_secrets(false, &found, &last) && found);
    CHECK(last && last->reserved[0] == OD_SEC27_AT_REST_SEC2);
    put_key(OD_SEC2_ORIGIN_CLAIMED, 1, K1);
    boot();
    g_nvs_fail = 0;
    od_cfg_policy_rest_sync();
    CHECK(stored(got) == gn && memcmp(got, b, gn) == 0);
    g_nvs_fail = 1;
    od_cfg_policy_rest_sync();
    CHECK(stored(got) == gn && g_nvs_fail == 0);
    for (unsigned i = 0; i < 5; ++i) {
        const uint8_t *body = got + 5 + 66 * i;
        CHECK(body[0] && body[21] == OD_SEC27_AT_REST_SEC2);
        CHECK(memcmp(body + 1, got + 6, 16) == 0);
    }
    CHECK(memcmp(got + 3 + 5 * 66, b + 3 + 5 * 66, 162) == 0);
    g_nvs_fail = -1;
    CHECK(save(b, gn) == OD_ERR_CONFIG_WRITE_FAILED);
    CHECK(od_cfg_policy_scrub() && stored(got) == gn);
    for (unsigned i = 0; i < 5; ++i) {
        const uint8_t *body = got + 5 + 66 * i;
        CHECK(!body[0] && !body[21] && memcmp(body + 1, (uint8_t[16]){0}, 16) == 0);
    }
    CHECK(got[5 + 5 * 66] == 'N' && !got[5 + 5 * 66 + 32]);
    pk[n++] = 0;
    gn = frame_blob(pk, n, b);
    store_blob(b, gn);
    CHECK(!od_cfg_policy_scan_secrets(true, &found, &last));

    CASE("unclaimed: a planted SEC2 marker is stored as 0 (no remote path to LOCKED)");
    reset_all();
    boot();
    n = frame_blob(pk, pkt27(pk, 0u, NULL, 0u, 0xFFu, OD_SEC27_AT_REST_SEC2), b);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    gn = stored(got);
    CHECK(gn == n && got[3u + 2u + 21u] == 0u);
    CHECK(od_config_tlv_crc16(od_span_make(got, gn - 2u)) ==
          (uint16_t)(got[gn - 2u] | (got[gn - 1u] << 8)));     /* a valid CRC stays valid */
    boot();
    CHECK(od_sec2_state() == OD_SEC2_UNCLAIMED);

    CASE("a dangling byte after the last packet: refused 0x00 on every device");
    reset_all();
    boot();
    n = pkt26(pk, 0u);
    pk[n++] = 0xAAu;
    n = frame_blob(pk, n, b);
    CHECK(save(b, n) == OD_ERR_CONFIG_WRITE_FAILED);
    CHECK(!g_rec_present);

    CASE("an unknown legacy id abandons the walk: refused 0x00");
    n = pkt26(pk, 0u);
    pk[n++] = 0u;
    pk[n++] = 0x3Fu;
    n = frame_blob(pk, n, b);
    CHECK(save(b, n) == OD_ERR_CONFIG_WRITE_FAILED);

    CASE("LOCKED: a secret is refused 0x10, a clean blob is stored, CONFIG_CLEAR is refused");
    reset_all();
    n = frame_blob(pk, pkt27(pk, 1u, K1, 0u, 0xFFu, OD_SEC27_AT_REST_SEC2), b);
    store_blob(b, n);
    const struct SecurityConfig *recovered = NULL;
    bool secrets;
    CHECK(od_cfg_policy_scan_secrets(false, &secrets, &recovered) && !secrets);
    CHECK(recovered && recovered->reserved[0] == OD_SEC27_AT_REST_SEC2);
    boot();
    CHECK(od_sec2_state() == OD_SEC2_LOCKED);
    n = frame_blob(pk, pkt26(pk, 7u), b);
    CHECK(save(b, n) == OD_ERR_CONFIG_SECRET_NEEDS_CLAIM);
    CHECK(od_cfg_policy_clear_store() == OD_CONFIG_STORE_IO);
    CHECK(g_rec_present);

    CASE("claimed: a write disabling the reset pin keeps the stored pin (10.6)");
    reset_all();
    n = frame_blob(pk, pkt27(pk, 1u, K1, OD_SECURITY_FLAG_RESET_PIN_ENABLED |
                                         OD_SECURITY_FLAG_RESET_PIN_PULLUP, 7u,
                             OD_SEC27_AT_REST_SEC2), b);
    store_blob(b, n);
    put_key(OD_SEC2_ORIGIN_LEGACY, 1u, K1);
    boot();
    CHECK(od_sec2_state() == OD_SEC2_CLAIMED);
    n = frame_blob(pk, pkt27(pk, 0u, NULL, 0u, 0xFFu, 0u), b);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    gn = stored(got);
    CHECK(got[3u + 2u + 0u] == 1u && memcmp(got + 6u, K1, 16u) == 0);   /* LEGACY: K_v1 = K_dev */
    CHECK(got[3u + 2u + 19u] == (OD_SECURITY_FLAG_RESET_PIN_ENABLED | OD_SECURITY_FLAG_RESET_PIN_PULLUP));
    CHECK(got[3u + 2u + 20u] == 7u && got[3u + 2u + 21u] == OD_SEC27_AT_REST_SEC2);

    CASE("claimed: a write that MOVES the pin while keeping it enabled is honoured");
    n = frame_blob(pk, pkt27(pk, 0u, NULL, OD_SECURITY_FLAG_RESET_PIN_ENABLED, 9u, 0u), b);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    gn = stored(got);
    CHECK(got[3u + 2u + 19u] == OD_SECURITY_FLAG_RESET_PIN_ENABLED && got[3u + 2u + 20u] == 9u);

    CASE("claimed: no room for the 0x27 insertion is refused 0x00, nothing stored");
    {
        static uint8_t big[OD_CONFIG_MAX_SIZE];
        const uint32_t body = OD_CONFIG_MAX_SIZE - 9u;
        uint8_t keep[OD_CONFIG_MAX_SIZE];
        const uint32_t kn = stored(keep);

        memset(big, 0, sizeof big);
        big[2] = 1u;
        big[4] = 0xF0u;
        big[5] = (uint8_t)(body & 0xFFu);
        big[6] = (uint8_t)(body >> 8);
        CHECK(save(big, OD_CONFIG_MAX_SIZE) == OD_ERR_CONFIG_WRITE_FAILED);
        CHECK(stored(got) == kn && memcmp(got, keep, kn) == 0);
    }

    CASE("scrub: every secret zeroed, 0x27 unclaimed, the rest kept, one rewrite");
    reset_all();
    {
        uint32_t m = pkt26(pk, 0x55u);
        m += pkt26(pk + m, 0x66u);
        m += pkt27(pk + m, 1u, K1, OD_SECURITY_FLAG_RESET_PIN_ENABLED, 3u, OD_SEC27_AT_REST_SEC2);
        n = frame_blob(pk, m, b);
    }
    store_blob(b, n);
    put_key(OD_SEC2_ORIGIN_LEGACY, 1u, K1);
    boot();
    CHECK(od_cfg_policy_scrub());
    gn = stored(got);
    CHECK(gn == n);
    CHECK(got[3u + 2u + 32u] == 0u && got[3u + 162u + 2u + 32u] == 0u);
    CHECK(got[3u + 2u] == 'N');
    {
        const uint8_t *s27 = got + 3u + 324u + 2u;
        uint8_t zero[16] = {0};
        CHECK(s27[0] == 0u && memcmp(s27 + 1u, zero, 16u) == 0 && s27[21] == 0u);
        CHECK(s27[19] == OD_SECURITY_FLAG_RESET_PIN_ENABLED && s27[20] == 3u);
    }

    CASE("scrub: a valid storage record too short for the inner CRC is dropped whole");
    for (n = 0u; n < OD_CFG_TLV_CRC_LEN; ++n) {
        reset_all();
        store_blob(b, n);
        CHECK(od_cfg_policy_scrub());
        CHECK(!g_rec_present);
    }

    CASE("scrub: an unwalkable record is dropped whole");
    reset_all();
    n = pkt26(pk, 0x55u);
    n += pkt27(pk + n, 0u, NULL, 0u, 0xFFu, 0u);
    pk[n++] = 0u;
    pk[n++] = 0x3Fu;              /* abandons the walk: what follows could hold anything */
    n = frame_blob(pk, n, b);
    store_blob(b, n);
    boot();
    CHECK(g_parsed_present);
    CHECK(od_cfg_policy_scrub());
    CHECK(!g_rec_present && !g_parsed_present);

    CASE("scrub: a record damaged after it was loaded is dropped whole, not during a display pass");
    reset_all();
    n = pkt26(pk, 0x55u);
    n += pkt27(pk + n, 0u, NULL, 0u, 0xFFu, 0u);
    n = frame_blob(pk, n, b);
    store_blob(b, n);
    boot();
    g_rec[OD_CONFIG_STORE_HEADER_SIZE] ^= 1u;
    g_display_busy = true;
    CHECK(!od_cfg_policy_scrub());
    CHECK(g_rec_present && g_parsed_present);
    g_display_busy = false;
    CHECK(od_cfg_policy_scrub());
    CHECK(!g_rec_present && !g_parsed_present);

    CASE("scrub: nothing to do without a record, but one that cannot be read reports false");
    CHECK(od_cfg_policy_scrub());
    store_blob(b, n);
    g_read_failed = true;
    CHECK(!od_cfg_policy_scrub());
    g_read_failed = false;
    CHECK(g_rec_present);

    CASE("scrub: a medium failure reports false");
    reset_all();
    n = frame_blob(pk, pkt26(pk, 0x55u), b);
    store_blob(b, n);
    g_nvs_fail = 0;
    CHECK(!od_cfg_policy_scrub());

    CASE("stale 2.x key (enabled 0, key set) is zeroed once, in place");
    reset_all();
    n = frame_blob(pk, pkt27(pk, 0u, K1, 0u, 0xFFu, 0u), b);
    store_blob(b, n);
    CHECK(od_cfg_policy_zero_stale_key());
    CHECK(!od_cfg_policy_zero_stale_key());
    gn = stored(got);
    {
        uint8_t zero[16] = {0};
        CHECK(memcmp(got + 6u, zero, 16u) == 0);
    }

    CASE("row 2 repair: a claimed device with no config record gets a 0x27-only one");
    reset_all();
    put_key(OD_SEC2_ORIGIN_LEGACY, 1u, K1);
    boot();
    od_cfg_policy_rest_sync();
    gn = stored(got);
    CHECK(gn == 71u && got[4] == 0x27u && got[5] == 1u && memcmp(got + 6u, K1, 16u) == 0);
    CHECK(got[5u + 21u] == OD_SEC27_AT_REST_SEC2);

    CASE("LEGACY_SECRETS: the identical secret is accepted, and one extra new one is not");
    reset_all();
    n = frame_blob(pk, pkt26(pk, 0x55u), b);
    store_blob(b, n);
    boot();
    CHECK(od_sec2_legacy_secrets());
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    {
        uint32_t m = pkt26(pk, 0x55u);
        m += pkt26(pk + m, 0x56u);
        n = frame_blob(pk, m, b);
    }
    CHECK(save(b, n) == OD_ERR_CONFIG_SECRET_NEEDS_CLAIM);
}

/* 0x26 with a password of `len` bytes: 'p' in password, 'q' in password_ext. */
static uint32_t pkt26_len(uint8_t *p, unsigned len)
{
    const uint32_t n = pkt26(p, 0u);

    memset(p + 2u + 32u, 'p', len < 32u ? len : 32u);
    memset(p + 2u + offsetof(struct WifiConfig, password_ext), 'q', len > 32u ? len - 32u : 0u);
    return n;
}

static void test_long_password(void)
{
    enum { PW = 5u + 32u, EXT = 5u + offsetof(struct WifiConfig, password_ext), EXT_LEN = 29u };
    static const uint8_t zero[32] = {0};
    uint8_t pk[200], b[300], got[OD_CONFIG_MAX_SIZE];
    uint32_t n, gn;

    CASE("a password of 61 bytes needs a claim, and an owner's is stored whole");
    reset_all();
    boot();
    n = frame_blob(pk, pkt26_len(pk, 61u), b);
    CHECK(save(b, n) == OD_ERR_CONFIG_SECRET_NEEDS_CLAIM);
    put_key(OD_SEC2_ORIGIN_CLAIMED, 1u, K1);
    boot();
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    gn = stored(got);
    CHECK(memcmp(got + PW, b + PW, 32u) == 0 && memcmp(got + EXT, b + EXT, EXT_LEN) == 0);
    CHECK(blob_crc_ok(got, gn));

    CASE("UNCLAIM's scrub takes both parts");
    CHECK(od_cfg_policy_scrub());
    gn = stored(got);
    CHECK(memcmp(got + PW, zero, 32u) == 0 && memcmp(got + EXT, zero, EXT_LEN) == 0);
    CHECK(got[5] == 'N' && blob_crc_ok(got, gn));

    CASE("password_ext behind a shorter password is no part of it: stored as 0");
    reset_all();
    put_key(OD_SEC2_ORIGIN_CLAIMED, 1u, K1);
    boot();
    n = pkt26_len(pk, 61u);
    pk[2u + 63u] = 0u;
    n = frame_blob(pk, n, b);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    gn = stored(got);
    CHECK(memcmp(got + PW, b + PW, 32u) == 0 && memcmp(got + EXT, zero, EXT_LEN) == 0);
    CHECK(blob_crc_ok(got, gn));

    CASE("password_ext without a password is not a secret");
    reset_all();
    boot();
    n = pkt26(pk, 0u);
    pk[2u + EXT - 5u] = 1u;
    n = frame_blob(pk, n, b);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    gn = stored(got);
    CHECK(gn == n && memcmp(got + EXT, zero, EXT_LEN) == 0 && blob_crc_ok(got, gn));

    CASE("LEGACY_SECRETS: the same 61 bytes are accepted, another last byte is new");
    reset_all();
    n = frame_blob(pk, pkt26_len(pk, 61u), b);
    store_blob(b, n);
    boot();
    CHECK(od_sec2_legacy_secrets());
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    b[EXT + EXT_LEN - 1u] = 'x';
    CHECK(save(b, n) == OD_ERR_CONFIG_SECRET_NEEDS_CLAIM);
}

/* ---------------------------------------- secrets that stay in the display (SECTION 4j) --- */

/* 0x26 for network `ssid` with a password of `len` bytes 'p' / 'q'; type 3 is WPA2. */
static uint32_t pkt26_net(uint8_t *p, const char *ssid, uint8_t type, unsigned len)
{
    const uint32_t n = pkt26_len(p, len);

    memset(p + 2u, 0, 32u);
    memcpy(p + 2u, ssid, strlen(ssid));
    p[2u + offsetof(struct WifiConfig, encryption_type)] = type;
    return n;
}

/* 0x2D with every byte of a key `eik`, `net_a` and `adv`, 0 for none. */
static uint32_t pkt2d(uint8_t *p, uint8_t eik, uint8_t net_a, uint8_t adv)
{
    struct FindMyConfig f;

    memset(&f, 0, sizeof f);
    memset(f.eik, eik, sizeof f.eik);
    memset(f.net_a_adv_key, net_a, sizeof f.net_a_adv_key);
    memset(f.advertisement_key, adv, sizeof f.advertisement_key);
    p[0] = 0u;
    p[1] = 0x2Du;
    memcpy(p + 2u, &f, sizeof f);
    return 2u + (uint32_t)sizeof f;
}

/* The i-th stored body of packet `id`, or NULL. */
struct nth { uint8_t id; unsigned skip; const uint8_t *body; };
static bool nth_cb(void *ctx, uint8_t id, od_span_t body)
{
    struct nth *f = ctx;

    if (id == f->id && f->skip-- == 0u) { f->body = body.p; }
    return true;
}
static const uint8_t *stored_body(uint8_t id, unsigned i)
{
    static uint8_t rec[OD_CONFIG_MAX_SIZE];
    struct nth f = { id, i, NULL };
    const uint32_t n = stored(rec);

    CHECK(n != 0u && blob_crc_ok(rec, n));
    (void)od_config_tlv_walk(od_span_make(rec, n), nth_cb, &f, NULL, NULL);
    return f.body;
}
static unsigned stored_password_len(unsigned i)
{
    const struct WifiConfig *w = (const struct WifiConfig *)stored_body(0x26u, i);
    unsigned n = 0u;

    if (w == NULL) { return 999u; }
    while (n < 32u && w->password[n] == 'p') { ++n; }
    while (n >= 32u && n < 61u && w->password_ext[n - 32u] == 'q') { ++n; }
    for (unsigned k = n; k < 61u; ++k) {
        CHECK((k < 32u ? w->password[k] : w->password_ext[k - 32u]) == 0u);
    }
    return n;
}
static bool stored_name_is(const char *name)
{
    const struct WifiConfig *w = (const struct WifiConfig *)stored_body(0x26u, 0u);

    return w != NULL && memcmp(w->ssid, name, 32u) == 0;
}
/* Which first bytes of the stored keys are what: eik, net_a, adv as three hex digits. */
static unsigned stored_keys(unsigned i)
{
    const struct FindMyConfig *f = (const struct FindMyConfig *)stored_body(0x2Du, i);

    if (f == NULL) { return 0x999u; }
    CHECK(f->keys_set == 0u);
    CHECK(f->eik[0] == f->eik[31] && f->net_a_adv_key[0] == f->net_a_adv_key[27] &&
          f->advertisement_key[0] == f->advertisement_key[19]);
    return ((unsigned)f->eik[0] << 8) | ((unsigned)f->net_a_adv_key[0] << 4) | f->advertisement_key[0];
}

static void claim(void)
{
    reset_all();
    put_key(OD_SEC2_ORIGIN_CLAIMED, 1u, K1);
    boot();
}

static uint8_t save_packets(const uint8_t *pk, uint32_t n)
{
    uint8_t b[OD_CONFIG_MAX_SIZE];

    n = frame_blob(pk, n, b);
    return save(b, n);
}

static void test_secrets_never_read(void)
{
    uint8_t pk[600], rec[OD_CONFIG_MAX_SIZE], view[OD_CONFIG_MAX_SIZE];
    const struct WifiConfig *w;
    const struct FindMyConfig *f;
    uint32_t n, gn;

    CASE("a read returns no secret, says which are stored and has a CRC of its own");
    claim();
    n = pkt26_net(pk, "Net", 3u, 61u);
    n += pkt2d(pk + n, 1u, 0u, 3u);
    n += pkt26_net(pk + n, "Open", 0u, 0u);
    CHECK(save_packets(pk, n) == OD_CFG_POLICY_OK);
    gn = stored(rec);
    read_view(view, rec, gn);
    CHECK(blob_crc_ok(view, gn));
    for (uint32_t i = 0u; i + 4u < gn; ++i) {
        CHECK(memcmp(view + i, "pppp", 4u) != 0 && memcmp(view + i, "qqqq", 4u) != 0);
    }
    w = (const struct WifiConfig *)(view + 5u);
    CHECK(memcmp(w->ssid, "Net", 4u) == 0 && w->encryption_type == 3u);
    CHECK(w->password_ext[0] == OD_WIFI_PASSWORD_SET && w->password_ext[1] == 0u);
    f = (const struct FindMyConfig *)(view + 5u + 162u + 66u);
    CHECK(f->keys_set == (OD_FINDMY_KEY_EIK | OD_FINDMY_KEY_ADVERTISEMENT));
    CHECK(f->eik[0] == 0u && f->eik[31] == 0u && f->advertisement_key[0] == 0u &&
          f->advertisement_key[19] == 0u);
    w = (const struct WifiConfig *)((const uint8_t *)f + sizeof *f + 2u);
    CHECK(memcmp(w->ssid, "Open", 5u) == 0 && w->password_ext[0] == 0u);

    CASE("what was read is written back: every secret stays");
    CHECK(save(view, gn) == OD_CFG_POLICY_OK);
    CHECK(stored(view) == gn && memcmp(view, rec, gn) == 0);

    CASE("a wrong CRC stays wrong");
    memcpy(view, rec, gn);
    view[gn - 1u] ^= 1u;
    od_cfg_policy_read_view(view, gn);
    CHECK(!blob_crc_ok(view, gn));

    CASE("bytes this firmware cannot walk read as 0");
    reset_all();
    n = pkt26_net(pk, "Net", 3u, 8u);
    pk[n++] = 0u;
    pk[n++] = 0x3Fu;
    n += pkt26_net(pk + n, "Net2", 3u, 8u);
    gn = frame_blob(pk, n, rec);
    memcpy(view, rec, gn);
    od_cfg_policy_read_view(view, gn);
    CHECK(memcmp(view + 5u, "Net", 4u) == 0 && blob_crc_ok(view, gn));
    for (uint32_t i = 3u + 162u; i < gn - 2u; ++i) { CHECK(view[i] == 0u); }

    CASE("a record too short to walk");
    memset(view, 0x5A, 8u);
    for (n = 0u; n < 5u; ++n) { od_cfg_policy_read_view(view + 1u, n); }
    CHECK(view[0] == 0x5Au && view[6] == 0x5Au);

    CASE("LEGACY_SECRETS: an unclaimed display does not return them either");
    reset_all();
    gn = frame_blob(pk, pkt26_net(pk, "Net", 3u, 8u), rec);
    store_blob(rec, gn);
    boot();
    CHECK(od_sec2_legacy_secrets());
    read_view(view, rec, gn);
    CHECK(view[5u + 32u] == 0u && ((const struct WifiConfig *)(view + 5u))->password_ext[0] == 1u);
    CHECK(save(view, gn) == OD_CFG_POLICY_OK && stored_password_len(0u) == 8u);
    boot();
    CHECK(od_sec2_legacy_secrets());
}

static void test_kept_password(void)
{
    static const char name32[] = "abcdefghijklmnopqrstuvwxyz012345";
    uint8_t pk[600];
    uint32_t n;

    CASE("an empty password keeps the one of the same network");
    claim();
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 61u)) == OD_CFG_POLICY_OK);
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 61u);

    CASE("a typed one replaces it, and nothing of the longer one stays");
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 9u)) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 9u);

    CASE("a typed one of 32 bytes beside the sign of a read does not get a 33rd");
    n = pkt26_net(pk, "Net", 3u, 32u);
    pk[2u + offsetof(struct WifiConfig, password_ext)] = OD_WIFI_PASSWORD_SET;
    CHECK(save_packets(pk, n) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 32u);

    CASE("another security type or name: the empty password counts");
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 0u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 0u);
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 9u)) == OD_CFG_POLICY_OK);
    CHECK(save_packets(pk, pkt26_net(pk, "Net2", 3u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 0u);

    CASE("a name of 32 bytes that a host cut to 31 is the same network, and is whole again");
    CHECK(save_packets(pk, pkt26_net(pk, name32, 3u, 9u)) == OD_CFG_POLICY_OK);
    n = pkt26_net(pk, name32, 3u, 0u);
    pk[2u + 31u] = 0u;
    CHECK(save_packets(pk, n) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 9u && stored_name_is(name32));
    n = pkt26_net(pk, name32, 3u, 9u);
    pk[2u + 31u] = 0u;
    CHECK(save_packets(pk, n) == OD_CFG_POLICY_OK);
    CHECK(!stored_name_is(name32));   /* with a password it counts as it is written */
    CHECK(save_packets(pk, pkt26_net(pk, name32, 3u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 9u && stored_name_is(name32));

    CASE("another name is not, also when only its last byte differs");
    n = pkt26_net(pk, name32, 3u, 0u);
    pk[2u + 31u] = (uint8_t)'6';
    CHECK(save_packets(pk, n) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 0u);
    CHECK(save_packets(pk, pkt26_net(pk, name32, 3u, 9u)) == OD_CFG_POLICY_OK);
    n = pkt26_net(pk, name32, 3u, 0u);
    pk[2u + 30u] = pk[2u + 31u] = 0u;
    CHECK(save_packets(pk, n) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 0u);

    CASE("a config without the packet deletes it");
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 9u)) == OD_CFG_POLICY_OK);
    CHECK(save_packets(pk, pkt2d(pk, 0u, 0u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 0u);

    CASE("each instance keeps its own, found behind packets of both kinds");
    n = pkt2d(pk, 0u, 0u, 0u);
    pk[n++] = 0u;
    pk[n++] = 0xF0u;
    pk[n++] = 3u;
    pk[n++] = 0u;
    memset(pk + n, 0x26, 3u);
    n += 3u;
    n += pkt26_net(pk + n, "A", 3u, 10u);
    n += pkt26_net(pk + n, "B", 3u, 40u);
    CHECK(save_packets(pk, n) == OD_CFG_POLICY_OK);
    n = pkt26_net(pk, "B", 3u, 0u);
    n += pkt26_net(pk + n, "A", 3u, 0u);
    CHECK(save_packets(pk, n) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 40u && stored_password_len(1u) == 10u);

    CASE("nothing stored: the empty password is stored as it is");
    claim();
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 0u);

    CASE("a stored config without packets: stored as it is, too");
    reset_all();
    {
        uint8_t b[8];

        store_blob(b, frame_blob(pk, 0u, b));
    }
    boot();
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 0u);

    CASE("the stored record cannot be read, or is larger than this build reads: refused, and it stays");
    claim();
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 9u)) == OD_CFG_POLICY_OK);
    for (unsigned i = 0u; i < 2u; ++i) {
        g_nvs_read_error = i == 0u ? OD_HAL_NVS_EIO : OD_HAL_NVS_E2BIG;
        CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 0u)) == OD_ERR_CONFIG_WRITE_FAILED);
        g_nvs_read_error = 0;
        CHECK(stored_password_len(0u) == 9u);
    }

    CASE("a typed password replaces such a record");
    g_nvs_read_error = OD_HAL_NVS_E2BIG;
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 8u)) == OD_CFG_POLICY_OK);
    g_nvs_read_error = 0;
    CHECK(stored_password_len(0u) == 8u);

    CASE("a stored packet that is cut off gives nothing, and does not block the next write");
    for (uint32_t cut = 1u; cut <= 20u; ++cut) {
        uint8_t b[300];

        n = frame_blob(pk, pkt26_net(pk, "Net", 3u, 61u) - cut, b);
        store_blob(b, n);
        CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 0u)) == OD_CFG_POLICY_OK);
        CHECK(stored_password_len(0u) == 0u);
    }

    CASE("UNCLAIM's scrub: an empty password finds nothing to keep");
    claim();
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 9u)) == OD_CFG_POLICY_OK);
    CHECK(od_cfg_policy_scrub());
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_password_len(0u) == 0u);
}

static void test_kept_findmy_keys(void)
{
    uint8_t pk[600];
    uint32_t n;

    CASE("empty keys keep the stored ones");
    claim();
    CHECK(save_packets(pk, pkt2d(pk, 1u, 2u, 3u)) == OD_CFG_POLICY_OK);
    n = pkt2d(pk, 0u, 0u, 0u);
    pk[2u + offsetof(struct FindMyConfig, keys_set)] = 7u;
    pk[2u] = 1u;                                           /* a flag changes */
    CHECK(save_packets(pk, n) == OD_CFG_POLICY_OK);
    CHECK(stored_keys(0u) == 0x123u && stored_body(0x2Du, 0u)[0] == 1u);

    CASE("net_a_adv_key alone is replaced, the pair stays");
    CHECK(save_packets(pk, pkt2d(pk, 0u, 5u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_keys(0u) == 0x153u);

    CASE("eik and advertisement_key are one pair: a new eik takes no old advertisement_key");
    CHECK(save_packets(pk, pkt2d(pk, 7u, 0u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_keys(0u) == 0x750u);
    CHECK(save_packets(pk, pkt2d(pk, 0u, 0u, 8u)) == OD_CFG_POLICY_OK);
    CHECK(stored_keys(0u) == 0x058u);

    CASE("new keys for all of them replace a record that cannot be read, one alone does not");
    for (unsigned i = 0u; i < 6u; ++i) {
        CHECK(save_packets(pk, pkt2d(pk, 1u, 2u, 3u)) == OD_CFG_POLICY_OK);
        g_nvs_read_error = i % 2u == 0u ? OD_HAL_NVS_EIO : OD_HAL_NVS_E2BIG;
        n = pkt2d(pk, i / 2u == 2u ? 0u : 4u, 5u, i / 2u == 0u ? 6u : 0u);
        CHECK(save_packets(pk, n) == (i / 2u == 2u ? OD_ERR_CONFIG_WRITE_FAILED : OD_CFG_POLICY_OK));
        g_nvs_read_error = 0;
        CHECK(stored_keys(0u) == (i / 2u == 0u ? 0x456u : i / 2u == 1u ? 0x450u : 0x123u));
    }

    CASE("a config without the packet deletes them");
    CHECK(save_packets(pk, pkt26_net(pk, "Net", 3u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(save_packets(pk, pkt2d(pk, 0u, 0u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_keys(0u) == 0x000u);

    CASE("LEGACY_SECRETS: kept without a claim, a new one is refused");
    reset_all();
    {
        uint8_t b[300];
        n = frame_blob(pk, pkt2d(pk, 1u, 2u, 3u), b);
        store_blob(b, n);
    }
    boot();
    CHECK(od_sec2_legacy_secrets());
    CHECK(save_packets(pk, pkt2d(pk, 0u, 0u, 0u)) == OD_CFG_POLICY_OK);
    CHECK(stored_keys(0u) == 0x123u);
    CHECK(save_packets(pk, pkt2d(pk, 0u, 5u, 0u)) == OD_ERR_CONFIG_SECRET_NEEDS_CLAIM);
    CHECK(stored_keys(0u) == 0x123u);
}

/* SECURITY_V2 10.3 / 10.7: SHOW_KEY_ON_SCREEN is stored only on a claimed device, and a stored
 * toggle asks the target for a boot-screen redraw. */
/* The config in force, as the target's parse holds it (od_ident_app.h). */
static struct od_config g_live;
const struct od_config *od_ident_app_config(void) { return &g_live; }

/* [00][02][ManufacturerData] with firmware_flags = flags. */
static uint32_t pkt02(uint8_t *p, uint8_t flags)
{
    memset(p, 0, 2u + sizeof(struct ManufacturerData));
    p[1] = 0x02u;
    p[2u + offsetof(struct ManufacturerData, firmware_flags)] = flags;
    return 2u + (uint32_t)sizeof(struct ManufacturerData);
}

static void test_firmware_flags(void)
{
    uint8_t pk[64], b[96];
    uint32_t n;

    CASE("a 0x02 with THIRD_PARTY is refused 0x00 and nothing is stored");
    reset_all();
    memset(&g_live, 0, sizeof g_live);
    boot();
    n = frame_blob(pk, pkt02(pk, OD_FW_FLAG_THIRD_PARTY), b);
    CHECK(save(b, n) == OD_ERR_CONFIG_WRITE_FAILED);
    CHECK(!g_rec_present);

    CASE("CONFIG_READ_ONLY in the written 0x02 is stored (it locks the next write)");
    n = frame_blob(pk, pkt02(pk, OD_FW_FLAG_CONFIG_READ_ONLY), b);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    CHECK(g_rec_present);
    CHECK(!od_cfg_policy_read_only());

    CASE("with CONFIG_READ_ONLY in force every store is refused 0x02");
    g_live.loaded = true;
    g_live.manufacturer_data.firmware_flags = OD_FW_FLAG_CONFIG_READ_ONLY;
    CHECK(od_cfg_policy_read_only());
    n = frame_blob(pk, pkt02(pk, 0u), b);
    CHECK(save(b, n) == OD_ERR_CONFIG_READ_ONLY);

    CASE("an unloaded config is never locked");
    g_live.loaded = false;
    CHECK(!od_cfg_policy_read_only());
    memset(&g_live, 0, sizeof g_live);
}

static void test_show_key(void)
{
    const uint8_t SK = OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN;
    uint8_t pk[200], b[300], got[OD_CONFIG_MAX_SIZE];
    uint32_t n;

    CASE("SHOW_KEY: an unclaimed write stores bit 1 as 0, other flags as sent, no redraw");
    reset_all();
    boot();
    g_key_screen = 0u;
    n = frame_blob(pk, pkt27(pk, 0u, NULL, (uint8_t)(SK | OD_SECURITY_FLAG_RESET_PIN_ENABLED), 4u, 0u), b);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    (void)stored(got);
    CHECK(got[3u + 2u + 19u] == OD_SECURITY_FLAG_RESET_PIN_ENABLED);
    CHECK(g_key_screen == 0u);

    CASE("SHOW_KEY: a LOCKED device stores bit 1 as 0");
    reset_all();
    n = frame_blob(pk, pkt27(pk, 1u, K1, 0u, 0xFFu, OD_SEC27_AT_REST_SEC2), b);
    store_blob(b, n);
    boot();
    CHECK(od_sec2_state() == OD_SEC2_LOCKED);
    g_key_screen = 0u;
    n = frame_blob(pk, pkt27(pk, 0u, NULL, SK, 0xFFu, 0u), b);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    (void)stored(got);
    CHECK((got[3u + 2u + 19u] & SK) == 0u);
    CHECK(g_key_screen == 0u);

    CASE("SHOW_KEY: claimed, set -> stored as sent and one redraw; same again -> none; clear -> one");
    reset_all();
    n = frame_blob(pk, pkt27(pk, 1u, K1, 0u, 0xFFu, OD_SEC27_AT_REST_SEC2), b);
    store_blob(b, n);
    put_key(OD_SEC2_ORIGIN_LEGACY, 1u, K1);
    boot();
    CHECK(od_sec2_state() == OD_SEC2_CLAIMED);
    g_key_screen = 0u;
    n = frame_blob(pk, pkt27(pk, 0u, NULL, SK, 0xFFu, 0u), b);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    od_claim_app_config_changed();
    (void)stored(got);
    CHECK((got[3u + 2u + 19u] & SK) != 0u);
    CHECK(g_key_screen == 1u);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    od_claim_app_config_changed();
    CHECK(g_key_screen == 1u);
    /* a write without 0x27 keeps the stored one, and with it the bit: no redraw */
    n = frame_blob(pk, pkt26(pk, 0u), b);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    od_claim_app_config_changed();
    CHECK(g_key_screen == 1u);
    CHECK(g_parsed_present && (g_parsed.flags & SK) != 0u);
    n = frame_blob(pk, pkt27(pk, 0u, NULL, 0u, 0xFFu, 0u), b);
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    od_claim_app_config_changed();
    CHECK(g_key_screen == 2u);
    CHECK(g_parsed_present && (g_parsed.flags & SK) == 0u);

    CASE("SHOW_KEY: a refused claimed write (wrong key) asks for nothing");
    {
        uint8_t bad[16];
        memcpy(bad, K1, 16u);
        bad[0] ^= 0xFFu;
        n = frame_blob(pk, pkt27(pk, 1u, bad, SK, 0xFFu, 0u), b);
    }
    CHECK(save(b, n) == OD_ERR_CONFIG_KEY_MISMATCH);
    CHECK(g_key_screen == 2u);

    CASE("SHOW_KEY: a store failure asks for nothing");
    n = frame_blob(pk, pkt27(pk, 0u, NULL, SK, 0xFFu, 0u), b);
    g_nvs_fail = 0;
    CHECK(save(b, n) != OD_CFG_POLICY_OK);
    g_nvs_fail = -1;
    CHECK(g_key_screen == 2u);

    CASE("SHOW_KEY: UNCLAIM's scrub clears it");
    CHECK(save(b, n) == OD_CFG_POLICY_OK);
    od_claim_app_config_changed();
    CHECK(g_key_screen == 3u);
    CHECK(od_cfg_policy_scrub());
    (void)stored(got);
    CHECK((got[3u + 2u + 19u] & SK) == 0u);
}

enum { LEGACY_ID = 3u, CARRIER_ID = 14u };
static const od_store_binding_t legacy = {
    .id = LEGACY_ID, .kind = OD_STORE_KIND_SPI_NOR, .route = 0u, .chip_select = 25u,
    .length = 2u * 1024u * 1024u,
};
static const od_store_binding_t carrier = {
    .id = CARRIER_ID, .kind = OD_STORE_KIND_SPI_NOR, .route = 1u, .chip_select = 9u,
    .length = 4u * 1024u * 1024u,
};
static const uint8_t binding_packet[] = {0u, OD_PKT_STORE_BINDINGS, 3u, 0u,
                                         OD_STORE_BINDINGS_VERSION, 1u, CARRIER_ID};

static bool reload_bindings(od_store_registry_t *registry, od_span_t config)
{
    return od_store_registry_reload(registry, &legacy, 1u, LEGACY_ID, &carrier, 1u, config);
}

bool od_store_app_admit_bindings(od_span_t config)
{
    od_store_registry_t candidate = {0};
    return reload_bindings(&candidate, config);
}

static void check_stored_binding(uint32_t baseline_len, const uint8_t device_key[16])
{
    uint8_t got[OD_CONFIG_MAX_SIZE];
    const uint32_t len = stored(got);
    const uint32_t binding_at = (uint32_t)OD_CFG_TLV_HEADER_LEN + baseline_len +
                                2u + (uint32_t)sizeof(struct SecurityConfig);
    CHECK(len == binding_at + sizeof binding_packet + OD_CFG_TLV_CRC_LEN);
    if (len != binding_at + sizeof binding_packet + OD_CFG_TLV_CRC_LEN) {
        return;
    }
    CHECK(memcmp(got + binding_at, binding_packet, sizeof binding_packet) == 0);
    CHECK(od_config_tlv_crc16(od_span_make(got, len - 2u)) ==
          (uint16_t)(got[len - 2u] | ((uint16_t)got[len - 1u] << 8)));
    uint8_t compat_key[16];
    g_parsed_present = false;
    CHECK(od_config_tlv_walk(od_span_make(got, len), find27, NULL, NULL, NULL) == OD_CFG_TLV_OK);
    CHECK(g_parsed_present && g_parsed.encryption_enabled == 1u &&
          g_parsed.reserved[0] == OD_SEC27_AT_REST_SEC2);
    CHECK(od_sec2_kdf(device_key, "OD2/v1-compat", g_uid, sizeof g_uid, compat_key) == OD_HAL_CRYPTO_OK);
    CHECK(memcmp(g_parsed.encryption_key, compat_key, sizeof compat_key) == 0);

    od_store_registry_t registry = {0};
    CHECK(reload_bindings(&registry, od_span_make(got, len)));
    CHECK(od_store_registry_legacy(&registry) == od_store_registry_find(&registry, LEGACY_ID));
    CHECK(od_store_registry_find(&registry, CARRIER_ID) != NULL);
}

static void test_claimed_binding_rewrites(void)
{
    const struct DisplayConfig display = {
        .pixel_width = 32u, .pixel_height = 32u, .color_scheme = OD_COLOR_SCHEME_MONO,
    };
    uint8_t packets[2u + sizeof display + sizeof binding_packet] = {0u, 0x20u};
    uint8_t blob[sizeof packets + OD_CFG_TLV_HEADER_LEN + OD_CFG_TLV_CRC_LEN];
    const uint32_t baseline_len = 2u + sizeof display;
    memcpy(packets + 2u, &display, sizeof display);
    memcpy(packets + baseline_len, binding_packet, sizeof binding_packet);
    const uint32_t len = frame_blob(packets, sizeof packets, blob);

    CASE("claim repair inserts security before the binding at the end of stored config");
    reset_all();
    CHECK(save(blob, len) == OD_CFG_POLICY_OK);
    put_key(OD_SEC2_ORIGIN_CLAIMED, 1u, K1);
    boot();
    CHECK(od_sec2_state() == OD_SEC2_CLAIMED);
    od_cfg_policy_rest_sync();
    check_stored_binding(baseline_len, K1);

    CASE("a claimed config write inserts security before the binding during admission");
    CHECK(save(blob, len) == OD_CFG_POLICY_OK);
    check_stored_binding(baseline_len, K1);

    CASE("security sync after a committed rotation preserves the binding bytes and suffix");
    uint8_t rotated[sizeof K1];
    memcpy(rotated, K1, sizeof rotated);
    rotated[0] ^= 0x80u;
    put_key(OD_SEC2_ORIGIN_CLAIMED, 2u, rotated);
    boot();
    CHECK(od_sec2_state() == OD_SEC2_CLAIMED);
    od_cfg_policy_rest_sync();
    check_stored_binding(baseline_len, rotated);
}

int main(void)
{
    CASE("an unreadable or incomplete configuration is not an empty scan");
    bool secrets;
    CHECK(od_cfg_policy_scan_secrets(true, &secrets, NULL) && !secrets);
    g_read_failed = true;
    CHECK(!od_cfg_policy_scan_secrets(false, &secrets, NULL));
    g_read_failed = false;
    g_nvs_fail = -1;
    store_blob((const uint8_t[]){0}, 1);
    CHECK(!od_cfg_policy_scan_secrets(true, &secrets, NULL));
    CHECK(od_hal_nvs_erase() == OD_HAL_NVS_OK);
    test_v1_kdf();
    test_v10_secrets();
    test_v11_at_rest();
    test_v13_url();
    test_claim_capacity();
    test_branches();
    test_long_password();
    test_secrets_never_read();
    test_kept_password();
    test_kept_findmy_keys();
    test_show_key();
    test_firmware_flags();
    test_claimed_binding_rewrites();
    printf("cfg_policy: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
