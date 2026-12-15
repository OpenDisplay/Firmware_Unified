#include "od_claim_crypto.h"
#include "od_hal_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "Claim crypto check failed at line %d: %s\n", __LINE__, #expr); \
    exit(EXIT_FAILURE); \
} } while (0)

struct vector {
    const char *uid, *H, *D, *digits, *y, *w, *pA, *pB, *Ke, *AAD, *cA, *cB;
    const char *J, *owner, *kc, *kr, *U, *V;
    uint32_t T, remaining_ms;
    uint16_t draw_ms, S;
    uint8_t a;
};
#include "claim_vectors.inc"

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
    const struct vector *v = vectors;
    uint8_t uid[8], h[8];
    decode(uid, 8, v->uid);
    decode(h, 8, v->H);
    return od_claim_crypto_start(&c, uid, v->T, h, v->draw_ms);
}

static bool share(const struct vector *v)
{
    uint8_t pa[65];
    decode(pa, 65, v->pA);
    return od_claim_crypto_share(&c, &slot, v->remaining_ms, v->S, v->a, od_span_make(pa, 65));
}

static void backend_cleanup(void)
{
    uint8_t pa[65], pb[65];
    const struct vector *v = vectors;
    for (unsigned fail = 0; fail <= 1; ++fail) {
        CHECK(start());
        memset(wipes, 0, sizeof wipes);
        fail_kdf = fail;
        CHECK(share(v) == !fail);
        /* The 40-byte password KDF uses two HMAC key setups, one Extract
         * and two Expand blocks. Count the padded keys and SHA schedules
         * together (256 bytes), and the PRK, digests and padding (64). */
        CHECK(wipes[256] == 15 && wipes[64] == 13 && wipes[32] == 6);
        CHECK(wipes[sizeof(br_hash_compat_context)] == 5);
        CHECK(wipes[sizeof(br_hmac_key_context)] == 1);
        CHECK(wipes[sizeof(br_hmac_context)] == 2);
        od_claim_crypto_abort(&c);
        clean();
    }
    for (unsigned fail = 0; fail <= 1; ++fail) {
        CHECK(start());
        decode(pa, 65, v->pA);
        pa[64] ^= fail;
        CHECK(od_claim_crypto_share(&c, &slot, v->remaining_ms, v->S, v->a, od_span_make(pa, 65)));
        CHECK(od_claim_crypto_step(&c, pb) == OD_CLAIM_CRYPTO_MORE);
        memset(wipes, 0, sizeof wipes);
        CHECK(od_claim_crypto_step(&c, pb) == (fail ? OD_CLAIM_CRYPTO_ERROR : OD_CLAIM_CRYPTO_MORE));
        /* Two scalar multiplications with five local points each, plus
         * the two muladd operands. Each field product or square clears
         * both its limb arrays and its 17-word intermediate product. */
        CHECK(wipes[108] == 12 && wipes[36] != 0);
        CHECK(wipes[72] != 0 && wipes[72] == wipes[144] && wipes[144] == wipes[136]);
        od_claim_crypto_abort(&c);
        clean();
    }
}

static void prepare(const struct vector *v)
{
    uint8_t pb[65];
    CHECK(share(v));
    CHECK(c.work == &slot && slot.leased);
    match(slot.tt.w, 32, v->w);
    CHECK(od_claim_crypto_step(&c, pb) == OD_CLAIM_CRYPTO_MORE);
    CHECK(cleared(pb, 65));
    CHECK(od_claim_crypto_step(&c, pb) == OD_CLAIM_CRYPTO_MORE);
    CHECK(cleared(pb, 65));
    CHECK(od_claim_crypto_step(&c, pb) == OD_CLAIM_CRYPTO_OK);
    match(pb, 65, v->pB);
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
    if (v->a < 3) {
        CHECK(memcmp(c.digits, v->digits, 6) == 0);
        match(c.d, 16, v->D);
    }
}

static void successes(void)
{
    uint8_t ca[32], cb[32], u[32], owner[16], receipt[32];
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
            match(c.j, 32, v->J);
            match(c.kr, 32, v->kr);
            match(slot.key.commit, 32, v->kc);
            match(slot.owner, 16, v->owner);
            CHECK(cleared(slot.ca, 32) && cleared(slot.cb, 32));
            decode(u, 32, v->U);
            CHECK(od_claim_crypto_commit(&c, v->a, 1, od_span_make(u, 32), owner));
            CHECK(c.work == NULL && cleared(&slot, sizeof slot));
            match(owner, 16, v->owner);
            match(c.u, 32, v->U);
            CHECK(od_claim_crypto_receipt(&c, &slot, receipt));
            match(receipt, 32, v->V);
            break;
        }
        clean();
    }
}

static void bad_shares(void)
{
    uint8_t pa[66], pb[65];
    for (size_t i = 0; i < sizeof invalid_shares / sizeof *invalid_shares; ++i) {
        size_t n = strlen(invalid_shares[i]) / 2;
        CHECK(n <= sizeof pa);
        decode(pa, n, invalid_shares[i]);
        CHECK(start());
        if (od_claim_crypto_share(&c, &slot, vectors[0].remaining_ms, 3, 1, od_span_make(pa, n))) {
            enum od_claim_result result = od_claim_crypto_step(&c, pb);
            if (result == OD_CLAIM_CRYPTO_MORE)
                result = od_claim_crypto_step(&c, pb);
            CHECK(result == OD_CLAIM_CRYPTO_ERROR && cleared(pb, 65));
        }
        clean();
    }
}

static void altered_context(void)
{
    const struct vector *v = vectors;
    uint8_t ca[32], cb[32], pb[65];
    decode(ca, 32, v->cA);
    decode(cb, 32, v->cB);
    for (unsigned field = 1; field <= 16; ++field) {
        CHECK(start() && share(v));
        CHECK(od_claim_crypto_step(&c, pb) == OD_CLAIM_CRYPTO_MORE);
        CHECK(od_claim_crypto_step(&c, pb) == OD_CLAIM_CRYPTO_MORE);
        change_update = field * 2;
        CHECK(od_claim_crypto_step(&c, pb) == OD_CLAIM_CRYPTO_OK);
        CHECK(!change_update);
        match(slot.hash, 16, v->Ke);
        CHECK(memcmp(slot.cb, cb, 32) != 0);
        CHECK(od_claim_crypto_confirm(&c, od_span_make(ca, 32), pb) == OD_CLAIM_CRYPTO_MISMATCH);
        CHECK(cleared(pb, 32));
        od_claim_crypto_abort(&c);
        clean();
    }
}

static void failures(void)
{
    const struct vector *v = vectors;
    uint8_t ca[32], cb[32], pb[65], u[32], owner[16];
    decode(ca, 32, v->cA);
    decode(u, 32, v->U);
    for (unsigned i = 1; i <= 3; ++i) {
        fail_draw = i;
        CHECK(!(start() && share(v)));
        CHECK(draws == i);
        clean();
    }
    for (unsigned i = 1; i <= 5; ++i) {
        fail_kdf = i;
        CHECK(start());
        if (i == 1) {
            CHECK(!share(v));
        } else if (i == 2) {
            CHECK(share(v));
            CHECK(od_claim_crypto_step(&c, pb) == OD_CLAIM_CRYPTO_MORE);
            CHECK(od_claim_crypto_step(&c, pb) == OD_CLAIM_CRYPTO_MORE);
            CHECK(od_claim_crypto_step(&c, pb) == OD_CLAIM_CRYPTO_ERROR);
        } else {
            prepare(v);
            CHECK(od_claim_crypto_confirm(&c, od_span_make(ca, 32), cb) == OD_CLAIM_CRYPTO_ERROR);
            CHECK(cleared(cb, 32));
        }
        clean();
    }
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(start());
        prepare(v);
        CHECK(od_claim_crypto_confirm(&c, od_span_make(ca, 32), cb) == OD_CLAIM_CRYPTO_OK);
        if (i == 3)
            u[31] ^= 1;
        memset(owner, 0xaa, 16);
        CHECK(!od_claim_crypto_commit(&c, i == 0 ? 2 : 1, i == 1 ? 2 : 1,
                                      od_span_make(u, i == 2 ? 31 : 32), owner));
        CHECK(cleared(owner, 16));
        clean();
    }
}

/* All three project branches use the same password and nonce. Exercise
 * the wrap boundaries and the full 320-bit input independently. */
static void reduction(void)
{
    uint8_t wide[40] = {0};
    forced_wide = wide;
    CHECK(start() && !share(vectors));
    clean();
    decode(wide + 8, 32, "ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551");
    forced_wide = wide;
    CHECK(start() && !share(vectors));
    clean();
    ++wide[39];
    forced_wide = wide;
    CHECK(start() && share(vectors));
    CHECK(cleared(slot.tt.w, 31) && slot.tt.w[31] == 1);
    od_claim_crypto_abort(&c);
    clean();
    memset(wide, 0xff, 40);
    forced_wide = wide;
    CHECK(start() && share(vectors));
    match(slot.tt.w, 32, "fffffffe00000001431905529c0166cd22159165b6faae70f756a571fc632550");
    od_claim_crypto_abort(&c);
    clean();
}

static void phases(void)
{
    uint8_t out[65];
    const struct vector *v = vectors;
    CHECK(start());
    slot.leased = true;
    CHECK(!share(v));
    CHECK(slot.leased);
    slot.leased = false;
    clean();
    for (unsigned stop = 0; stop <= 4; ++stop) {
        CHECK(start() && share(v));
        for (unsigned j = 0; j < stop && j < 3; ++j)
            CHECK(od_claim_crypto_step(&c, out) != OD_CLAIM_CRYPTO_ERROR);
        if (stop == 4)
            CHECK(od_claim_crypto_confirm(&c, od_span_make(out, 31), out) == OD_CLAIM_CRYPTO_ERROR);
        else
            od_claim_crypto_abort(&c);
        clean();
    }
    CHECK(start());
    prepare(v);
    CHECK(!od_claim_crypto_receipt(&c, &slot, out));
    clean();
    CHECK(start());
    prepare(v);
    mismatch(v);
    CHECK(!share(v));
    clean();
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(start());
        prepare(v);
        mismatch(v);
        struct vector retry = vectors[1];
        if (i == 0)
            retry.remaining_ms--;
        if (i == 1)
            retry.S = v->S;
        if (i == 2)
            retry.a++;
        CHECK(!share(&retry));
        clean();
    }
}

int main(void)
{
    backend_cleanup();
    successes();
    bad_shares();
    altered_context();
    failures();
    reduction();
    phases();
    printf("scratch %zu, transaction %zu\n", sizeof slot, sizeof c);
    return 0;
}
