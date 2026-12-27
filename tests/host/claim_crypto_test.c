#include "od_claim_crypto.h"
#include "od_hal_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "Claim crypto check failed at line %d: %s\n", __LINE__, #expr); \
    exit(EXIT_FAILURE); \
} } while (0)

#include "claim_vectors.inc"
#include "spake2_faults.inc"
#include "od_spake2.h"

static struct od_claim_crypto c;
static struct od_claim_scratch slot;
static unsigned draws, fail_draw, kdfs, fail_kdf;
static const uint8_t *forced_wide;

static void decode(uint8_t *out, size_t n, const char *hex)
{
    CHECK(strlen(hex) == n * 2);
    for (size_t i = 0; i < n; ++i)
        CHECK(sscanf(hex + i * 2, "%2hhx", out + i) == 1);
}

static void match(const uint8_t *out, size_t n, const char *hex)
{
    uint8_t expected[65];
    CHECK(n <= sizeof expected);
    decode(expected, n, hex);
    CHECK(memcmp(out, expected, n) == 0);
}

static bool cleared(const void *buf, size_t n)
{
    const uint8_t *p = buf;
    while (n--)
        if (*p++)
            return false;
    return true;
}

/* Inspect local objects immediately after the real volatile wipe, while
 * their lifetime is still active. Record only sizes, never contents. */
static unsigned wipes[513];

void __real_br_wipe(void *, size_t);
void __wrap_br_wipe(void *obj, size_t n)
{
    __real_br_wipe(obj, n);
    CHECK(n < sizeof wipes / sizeof *wipes && cleared(obj, n));
    ++wipes[n];
}

static void clean(void)
{
    CHECK(cleared(&c, sizeof c));
    CHECK(cleared(&slot, sizeof slot));
    draws = fail_draw = kdfs = fail_kdf = 0;
    forced_wide = NULL;
    fail_share = fail_secret = false;
    share_calls = secret_calls = 0;
}

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    ++draws;
    if (draws == 1) {
        CHECK(len == 16);
        decode(buf, len, vectors[0].D);
    } else if (draws == 2) {
        CHECK(len == 3);
        memcpy(buf, "\x00\x12\x79", 3);
    } else {
        CHECK(len == 32 && draws <= 5);
        decode(buf, len, vectors[draws - 3].y);
    }
    return draws == fail_draw ? OD_HAL_CRYPTO_ERROR : OD_HAL_CRYPTO_OK;
}

size_t __real_br_hkdf_produce(br_hkdf_context *, const void *, size_t, void *, size_t);
size_t __wrap_br_hkdf_produce(br_hkdf_context *h, const void *info, size_t len,
                              void *out, size_t n)
{
    size_t produced = __real_br_hkdf_produce(h, info, len, out, n);
    if (forced_wide && n == 40)
        memcpy(out, forced_wide, n);
    return ++kdfs == fail_kdf ? 0 : produced;
}

/* P2 changes one field of C with TT held fixed. BearSSL aliases the
 * SHA-256 update entry point to br_sha224_update. Each hash_field writes
 * a length followed by its payload. Intercept just the selected payload. */
static unsigned change_update;
void __real_br_sha224_update(br_sha224_context *, const void *, size_t);
void __wrap_br_sha224_update(br_sha224_context *ctx, const void *input, size_t n)
{
    uint8_t altered[65];
    if (change_update && --change_update == 0) {
        CHECK(n > 0 && n <= sizeof altered);
        memcpy(altered, input, n);
        altered[0] ^= 1;
        input = altered;
    }
    __real_br_sha224_update(ctx, input, n);
}

static bool start(void)
{
    uint8_t uid[8], h[12];
    decode(uid, 8, vectors[0].uid);
    decode(h, 12, vectors[0].H);
    return od_claim_crypto_start(&c, uid, h);
}

static bool share(const struct vector *v)
{
    uint8_t pa[65];
    decode(pa, 65, v->A);
    c.remaining_ms = v->remaining_ms;
    return od_claim_crypto_prepare(&c, &slot) &&
           od_claim_crypto_submit(&c, od_span_make(pa, 65));
}

/* RFC 5869 case 1. Leave part of T(1) buffered across calls, then
 * consume it and start T(2) with the same HMAC workspace. */
static void hkdf_resume(void)
{
    br_hkdf_context *h = &slot.engine.hkdf;
    uint8_t salt[13], ikm[22], info[10], out[42];
    memset(ikm, 0x0b, sizeof ikm);
    decode(salt, sizeof salt, "000102030405060708090a0b0c");
    decode(info, sizeof info, "f0f1f2f3f4f5f6f7f8f9");
    br_hkdf_init(h, &br_sha256_vtable, salt, sizeof salt);
    CHECK(cleared(&h->u.prk_ctx, sizeof h->u.prk_ctx));
    br_hkdf_inject(h, ikm, sizeof ikm);
    br_hkdf_flip(h);
    CHECK(cleared(&h->u.hmac_ctx, sizeof h->u.hmac_ctx));
    CHECK(cleared(h->buf, sizeof h->buf));
    CHECK(__real_br_hkdf_produce(h, info, sizeof info, out, 13) == 13);
    CHECK(cleared(&h->u.hmac_ctx, sizeof h->u.hmac_ctx));
    CHECK(__real_br_hkdf_produce(h, info, sizeof info, out + 13, 29) == 29);
    CHECK(cleared(&h->u.hmac_ctx, sizeof h->u.hmac_ctx));
    match(out, sizeof out, "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c"
                           "5db02d56ecc4c5bf34007208d5b887185865");
    for (unsigned i = 2; i < 255; ++i)
        CHECK(__real_br_hkdf_produce(h, info, sizeof info, out, 32) == 32);
    /* Only the remaining 22 bytes of T(255) are available. */
    CHECK(__real_br_hkdf_produce(h, info, sizeof info, out, 23) == 22);
    CHECK(cleared(&h->u.hmac_ctx, sizeof h->u.hmac_ctx));
    memset(h, 0, sizeof *h);
}

/* RFC 4231 case 6 exercises key hashing before the two padded blocks. */
static void long_key(void)
{
    static const char msg[] = "Test Using Larger Than Block-Size Key - Hash Key First";
    uint8_t key[131], tag[32];
    memset(key, 0xaa, sizeof key);
    br_hmac_key_init(&slot.engine.mac.key, &br_sha256_vtable, key, sizeof key);
    br_hmac_init(&slot.engine.mac.ctx, &slot.engine.mac.key, 0);
    br_hmac_update(&slot.engine.mac.ctx, msg, sizeof msg - 1);
    CHECK(br_hmac_out(&slot.engine.mac.ctx, tag) == sizeof tag);
    match(tag, sizeof tag, "60e431591ee0b67f0d8a26aacbf5b77f"
                           "8e0bc6213728c5140546040f0ee37f54");
    memset(&slot.engine, 0, sizeof slot.engine);
}

static void backend_cleanup(void)
{
    uint8_t pa[65];
    const struct vector *v = vectors;
    for (unsigned fail = 0; fail <= 1; ++fail) {
        CHECK(start());
        memset(wipes, 0, sizeof wipes);
        fail_kdf = fail;
        CHECK(share(v) == !fail);
        /* muladd: five local points, two operands and a generator
         * accumulator with two temporaries per four-bit window. */
        CHECK(wipes[108] == (fail ? 0 : 5 + 2 + 1 + 2 * 64));
        /* The 40-byte password KDF uses two HMAC key setups, one Extract
         * and two Expand blocks. Count the SHA schedules (256 bytes),
         * and padded keys, PRK, digests and padding (64 bytes). */
        CHECK(wipes[256] == 11 && wipes[64] == 17 && wipes[32] == 6);
        CHECK(wipes[sizeof(br_hash_compat_context)] == 5);
        CHECK(wipes[sizeof(br_hmac_key_context)] >= 1);
        CHECK(wipes[sizeof(br_hmac_context)] == 3);
        od_claim_crypto_abort(&c);
        clean();
    }
    enum { VALID, OFF_CURVE, IDENTITY };
    for (unsigned test = VALID; test <= IDENTITY; ++test) {
        uint8_t one[40] = {0};
        CHECK(start());
        decode(pa, 65, v->A);
        if (test == OFF_CURVE)
            pa[64] ^= 1;
        if (test == IDENTITY) {
            one[39] = 1;
            forced_wide = one;
            memcpy(pa, od_spake2_m, sizeof pa);
        }
        c.remaining_ms = v->remaining_ms;
        CHECK(od_claim_crypto_prepare(&c, &slot));
        CHECK(od_claim_crypto_submit(&c, od_span_make(pa, 65)));
        memset(wipes, 0, sizeof wipes);
        CHECK(od_claim_crypto_step(&c) ==
              (test == VALID ? OD_CLAIM_CRYPTO_MORE : OD_CLAIM_CRYPTO_BAD_POINT));
        CHECK(secret_calls == (test != OFF_CURVE));
        /* muladd wipes two operands and five points per multiplication.
         * The final mul adds one operand and five more points. */
        if (test == OFF_CURVE) {
            CHECK(!wipes[108] && !wipes[36]);
        } else {
            CHECK(wipes[108] == (test == VALID ? 18 : 12) && wipes[36] != 0);
            CHECK(wipes[72] != 0 && wipes[72] == wipes[144] && wipes[144] == wipes[136]);
        }
        if (test == VALID)
            od_claim_crypto_abort(&c);
        clean();
    }
}

static void backend_errors(void)
{
    /* Reduction of q gives zero. Never pass it to the curve backend. */
    uint8_t wide[40] = {0};
    memcpy(wide + 8, od_p256_order, 32);
    forced_wide = wide;
    CHECK(start());
    CHECK(!od_claim_crypto_prepare(&c, &slot));
    CHECK(!share_calls);
    clean();

    for (unsigned secret = 0; secret <= 1; ++secret) {
        CHECK(start());
        if (secret) {
            CHECK(share(vectors));
            fail_secret = true;
            CHECK(od_claim_crypto_step(&c) == OD_CLAIM_CRYPTO_ERROR);
        } else {
            fail_share = true;
            CHECK(!od_claim_crypto_prepare(&c, &slot));
        }
        CHECK(share_calls == 1 && secret_calls == secret && kdfs == 1);
        clean();
        uint8_t ca[32], cb[32];
        decode(ca, 32, vectors[0].cA);
        memset(cb, 0xa5, sizeof cb);
        CHECK(od_claim_crypto_confirm(&c, od_span_make(ca, 32), cb) == OD_CLAIM_CRYPTO_ERROR);
        CHECK(cleared(cb, sizeof cb));
        clean();
    }
}

static void prepare(const struct vector *v)
{
    CHECK(share(v));
    CHECK(c.work == &slot && slot.leased);
    match(slot.tt.w, 32, v->w);
    match(slot.tt.pb, 65, v->B);
    CHECK(od_claim_crypto_step(&c) == OD_CLAIM_CRYPTO_MORE);
    CHECK(od_claim_crypto_step(&c) == OD_CLAIM_CRYPTO_OK);
    match(slot.hash, 16, v->Ke);
    match(slot.aad, 32, v->AAD);
    CHECK(cleared(&slot.tt, sizeof slot.tt));
    CHECK(cleared(&slot.engine, sizeof slot.engine));
    CHECK(cleared(&slot.key, sizeof slot.key));
}

static void mismatch(const struct vector *v)
{
    uint8_t ca[32], cb[32];
    decode(ca, 32, v->cA);
    ca[31] ^= 1;
    memset(cb, 0xaa, 32);
    CHECK(od_claim_crypto_confirm(&c, od_span_make(ca, 32), cb) == OD_CLAIM_CRYPTO_MISMATCH);
    CHECK(cleared(cb, 32) && cleared(&slot, sizeof slot));
    if (v != &vectors[2]) {
        CHECK(memcmp(c.digits, v->digits, 6) == 0);
        match(c.d, 16, v->D);
    }
}

static void successes(void)
{
    uint8_t ca[32], cb[32];
    for (unsigned success = 0; success <= 3; ++success) {
        clean();
        CHECK(start());
        CHECK(!start() && draws == 2);
        for (unsigned i = 0; i < 3; ++i) {
            const struct vector *v = &vectors[i];
            CHECK(memcmp(c.digits, v->digits, 6) == 0);
            prepare(v);
            CHECK(draws == i + 3);
            if (success != i) {
                mismatch(v);
                continue;
            }
            decode(ca, 32, v->cA);
            CHECK(od_claim_crypto_confirm(&c, od_span_make(ca, 32), cb) == OD_CLAIM_CRYPTO_OK);
            match(cb, 32, v->cB);
            CHECK(cleared(c.digits, 6) && cleared(slot.hash, 32));
            match(c.owner, 16, v->owner);
            CHECK(!c.work && cleared(&slot, sizeof slot));
            od_claim_crypto_abort(&c);
            break;
        }
        clean();
    }
}

static void bad_shares(void)
{
    uint8_t pa[66];
    memcpy(pa, od_spake2_n, 65);
    pa[0] = 0x06;
    CHECK(start() && od_claim_crypto_prepare(&c, &slot));
    c.remaining_ms = 1;
    CHECK(!od_claim_crypto_submit(&c, od_span_make(pa, 65)));
    clean();
    for (size_t i = 0; i <= sizeof invalid_shares / sizeof *invalid_shares; ++i) {
        const char *hex = i ? invalid_shares[i - 1] : vectors[0].B;
        size_t n = strlen(hex) / 2;
        CHECK(n <= sizeof pa);
        decode(pa, n, hex);
        CHECK(start() && od_claim_crypto_prepare(&c, &slot));
        c.remaining_ms = 1;
        bool framed = n == 65 && pa[0] == 4 && memcmp(pa, slot.tt.pb, 65) != 0;
        CHECK(od_claim_crypto_submit(&c, od_span_make(pa, n)) == framed);
        if (framed)
            CHECK(od_claim_crypto_step(&c) == OD_CLAIM_CRYPTO_BAD_POINT);
        clean();
    }
}

int main(void)
{
    for (unsigned fail = 1; fail <= 3; ++fail) {
        fail_draw = fail;
        if (fail < 3) {
            CHECK(!start());
        } else {
            CHECK(start());
            CHECK(!od_claim_crypto_prepare(&c, &slot));
        }
        CHECK(draws == fail);
        clean();
    }
    long_key();
    hkdf_resume();
    backend_cleanup();
    backend_errors();
    successes();
    bad_shares();
    for (unsigned field = 1; field <= 13; ++field) {
        CHECK(start() && share(vectors));
        CHECK(od_claim_crypto_step(&c) == OD_CLAIM_CRYPTO_MORE);
        change_update = 2 * field;
        CHECK(od_claim_crypto_step(&c) == OD_CLAIM_CRYPTO_OK);
        mismatch(vectors);
        od_claim_crypto_abort(&c);
        clean();
    }
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(start() && od_claim_crypto_prepare(&c, &slot));
        c.remaining_ms = (uint32_t[]){0, 1, 180000, 180001}[i];
        uint8_t pa[65];
        decode(pa, 65, vectors[0].A);
        CHECK(od_claim_crypto_submit(&c, od_span_make(pa, 65)) == (i == 1 || i == 2));
        od_claim_crypto_abort(&c);
        clean();
    }
    return 0;
}
