/* OpenDisplay section 15.3. Balanced SPAKE2, display B. */
#include "od_claim_crypto.h"
#include "od_claim_random.h"
#include "od_hal_crypto.h"
#include "od_sec2.h"
#include "od_spake2.h"
#include <string.h>

#define LABEL "OD/claim/2/"

enum phase { IDLE, WAITING, PREPARED, SECRET, PROOFS, CONFIRM, PROVED };

typedef struct od_claim_scratch scratch;
typedef struct od_claim_crypto claim;

_Static_assert(sizeof(((scratch *)0)->tt) == 316, "RFC 9382 transcript");
_Static_assert(sizeof(scratch) <= 1072, "claim scratch budget");

static void wipe(void *dest, size_t n)
{
    volatile uint8_t *p = dest;
    while (n-- != 0)
        *p++ = 0;
}

static void release(claim *c)
{
    if (c->work) {
        wipe(c->work, sizeof *c->work);
        c->work = NULL;
    }
}

void od_claim_crypto_abort(claim *c)
{
    release(c);
    wipe(c, sizeof *c);
}

static bool acquire(claim *c, scratch *w)
{
    if (!w || w->leased)
        return false;
    wipe(w, sizeof *w);
    w->leased = true;
    c->work = w;
    return true;
}

static bool equal(od_span_t a, const uint8_t *b)
{
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < a.n; ++i)
        diff |= a.p[i] ^ b[i];
    return diff == 0;
}

static bool derive(scratch *w, od_span_t key, const char *label, od_span_t suffix,
                   od_mut_span_t out)
{
    size_t n = strlen(label);
    if (n + suffix.n > sizeof w->info)
        return false;
    memcpy(w->info, label, n);
    memcpy(w->info + n, suffix.p, suffix.n);
    br_hkdf_context *h = &w->engine.hkdf;
    br_hkdf_init(h, &br_sha256_vtable, BR_HKDF_NO_SALT, 0);
    br_hkdf_inject(h, key.p, key.n);
    br_hkdf_flip(h);
    return br_hkdf_produce(h, w->info, n + suffix.n, out.p, out.n) == out.n;
}

static bool mac(scratch *w, od_span_t key, od_span_t data, uint8_t tag[32])
{
    br_hmac_key_init(&w->engine.mac.key, &br_sha256_vtable, key.p, key.n);
    br_hmac_init(&w->engine.mac.ctx, &w->engine.mac.key, 0);
    br_hmac_update(&w->engine.mac.ctx, data.p, data.n);
    return br_hmac_out(&w->engine.mac.ctx, tag) == 32;
}

/* At each bit the previous residue was below q, so 2*r + bit needs
 * at most one subtraction. Include the carry above bit 255 when selecting
 * the result. Both paths touch all 32 bytes on all 320 iterations. */
static bool reduce_password(uint8_t r[32], const uint8_t wide[40], uint8_t tmp[32])
{
    memset(r, 0, 32);
    for (unsigned bit = 0; bit < 320; ++bit) {
        uint32_t carry = (wide[bit / 8] >> (7 - bit % 8)) & 1u;
        uint32_t borrow = 0;
        for (unsigned i = 32; i-- != 0;) {
            uint32_t v = 2u * r[i] + carry;
            r[i] = (uint8_t)v;
            carry = v >> 8;
            uint32_t sub = (uint32_t)r[i] - od_p256_order[i] - borrow;
            tmp[i] = (uint8_t)sub;
            borrow = sub >> 31;
        }
        volatile uint32_t mask = 0u - (carry | (borrow ^ 1u));
        for (unsigned i = 0; i < 32; ++i)
            r[i] ^= (uint8_t)((r[i] ^ tmp[i]) & mask);
    }
    return !equal(od_span_make(r, 32), (const uint8_t[32]){0});
}

bool od_claim_crypto_start(claim *c, const uint8_t uid[8], const uint8_t h[12])
{
    if (c->phase != IDLE || !(h[0] | h[1] | h[2] | h[3]))
        return false;
    c->phase = WAITING;
    memcpy(c->uid, uid, 8);
    memcpy(c->h, h, 12);
    if (od_hal_crypto_random(c->d, 16) != OD_HAL_CRYPTO_OK || !od_claim_random_digits(c->digits)) {
        od_claim_crypto_abort(c);
        return false;
    }
    return true;
}

bool od_claim_crypto_prepare(claim *c, scratch *w)
{
    if (c->phase != WAITING || c->attempt >= 3 || !acquire(c, w))
        goto fail;
    ++c->attempt;

    /* Use proof buffers as temporary storage until the curve work ends. */
    memcpy(w->aad, c->uid, 8);
    memcpy(w->aad + 8, c->d, 16);
    uint8_t wide[40];
    bool ok = derive(w, od_span_make(c->digits, 6), LABEL "password", od_span_make(w->aad, 24),
                     od_mut_span_make(wide, 40)) && reduce_password(w->tt.w, wide, w->ca);
    wipe(wide, sizeof wide);
    wipe(&w->engine, sizeof w->engine);
    wipe(w->ca, 32);
    if (!ok || !od_claim_random_scalar(w->key.y) ||
        od_hal_crypto_spake2_share(w->tt.pb, w->key.y, w->tt.w) != OD_HAL_CRYPTO_OK)
        goto fail;
    c->phase = PREPARED;
    return true;
fail:
    od_claim_crypto_abort(c);
    return false;
}

static void little(uint8_t out[4], uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i)
        out[i] = (uint8_t)(v >> (8 * i));
}

/* Every field in this profile is shorter than 256 bytes. */
static void hash_field(br_sha256_context *h, od_span_t field)
{
    uint8_t size[8] = {(uint8_t)field.n};
    br_sha256_update(h, size, 8);
    br_sha256_update(h, field.p, field.n);
}

static void hash_number(br_sha256_context *h, uint32_t v, unsigned n)
{
    uint8_t bytes[4];
    little(bytes, v);
    hash_field(h, od_span_make(bytes, n));
}

#define FIELD(a) od_span_make((a), sizeof(a))

static void hash_context(const claim *c, scratch *w)
{
    static const uint8_t purpose[] = LABEL "create-owner";
    br_sha256_context *h = &w->engine.sha;
    br_sha256_init(h);
    hash_field(h, od_span_make(purpose, sizeof purpose - 1));
    hash_field(h, FIELD(w->tt.ia));
    hash_field(h, FIELD(w->tt.ib));
    hash_number(h, 2, 1); /* SEC2 */
    hash_number(h, 2, 1); /* profile */
    hash_number(h, 1, 1); /* suite */
    hash_field(h, FIELD(c->uid));
    hash_field(h, FIELD(c->h));
    hash_field(h, FIELD(c->d));
    hash_number(h, c->remaining_ms, 4);
    hash_number(h, c->attempt, 1);
    hash_field(h, FIELD(w->tt.pa));
    hash_field(h, FIELD(w->tt.pb));
    br_sha256_out(h, w->aad);
}

static bool proofs(const claim *c, scratch *w)
{
    w->tt.la[0] = 15;
    w->tt.lb[0] = 26;
    w->tt.lpa[0] = w->tt.lpb[0] = w->tt.lk[0] = 65;
    w->tt.lw[0] = 32;
    memcpy(w->tt.ia, LABEL "host", 15);
    memcpy(w->tt.ib, LABEL "display", 18);
    memcpy(w->tt.ib + 18, c->uid, 8);
    hash_context(c, w);
    od_span_t tt = od_span_make((const uint8_t *)&w->tt, sizeof w->tt);
    br_sha256_init(&w->engine.sha);
    br_sha256_update(&w->engine.sha, tt.p, tt.n);
    br_sha256_out(&w->engine.sha, w->hash);
    return derive(w, od_span_make(w->hash + 16, 16), LABEL "ConfirmationKeys", FIELD(w->aad),
                  od_mut_span_make(w->key.confirmation, 32)) &&
           mac(w, od_span_make(w->key.confirmation, 16), tt, w->ca) &&
           mac(w, od_span_make(w->key.confirmation + 16, 16), tt, w->cb);
}

bool od_claim_crypto_submit(claim *c, od_span_t pa)
{
    if (c->phase != PREPARED || !c->remaining_ms || c->remaining_ms > 180000 ||
        !pa.p || pa.n != 65 || pa.p[0] != 4 || equal(pa, c->work->tt.pb)) {
        od_claim_crypto_abort(c);
        return false;
    }
    memcpy(c->work->tt.pa, pa.p, 65);
    c->phase = SECRET;
    return true;
}

enum od_claim_result od_claim_crypto_step(claim *c)
{
    scratch *w = c->work;
    switch (c->phase) {
    case SECRET: {
        enum od_hal_crypto_status status = OD_HAL_CRYPTO_BAD_POINT;
        if (od_sec2_point_valid(w->tt.pa + 1))
            status = od_hal_crypto_spake2_secret(w->tt.k, w->key.y, w->tt.w, w->tt.pa);
        if (status == OD_HAL_CRYPTO_BAD_POINT) {
            od_claim_crypto_abort(c);
            return OD_CLAIM_CRYPTO_BAD_POINT;
        }
        if (status != OD_HAL_CRYPTO_OK)
            break;
        c->phase = PROOFS;
        return OD_CLAIM_CRYPTO_MORE;
    }
    case PROOFS:
        if (!proofs(c, w))
            break;
        wipe(&w->tt, sizeof w->tt);
        wipe(&w->engine, sizeof w->engine);
        wipe(w->hash + 16, 16);
        wipe(&w->key, sizeof w->key);
        c->phase = CONFIRM;
        return OD_CLAIM_CRYPTO_OK;
    }
    od_claim_crypto_abort(c);
    return OD_CLAIM_CRYPTO_ERROR;
}

enum od_claim_result od_claim_crypto_confirm(claim *c, od_span_t ca, uint8_t cb[32])
{
    scratch *w = c->work;
    if (c->phase != CONFIRM || !ca.p || ca.n != 32)
        goto fail;
    if (!equal(ca, w->ca)) {
        wipe(cb, 32);
        if (c->attempt < 3) {
            release(c);
            c->phase = WAITING;
        } else {
            od_claim_crypto_abort(c);
        }
        return OD_CLAIM_CRYPTO_MISMATCH;
    }
    wipe(c->digits, sizeof c->digits);
    br_sha256_init(&w->engine.sha);
    hash_field(&w->engine.sha, FIELD(w->aad));
    hash_field(&w->engine.sha, FIELD(w->ca));
    hash_field(&w->engine.sha, FIELD(w->cb));
    br_sha256_out(&w->engine.sha, w->aad);
    if (!derive(w, od_span_make(w->hash, 16), LABEL "owner", FIELD(w->aad),
                od_mut_span_make(c->owner, 16)))
        goto fail;
    memcpy(cb, w->cb, 32);
    release(c);
    c->phase = PROVED;
    return OD_CLAIM_CRYPTO_OK;
fail:
    wipe(cb, 32);
    od_claim_crypto_abort(c);
    return OD_CLAIM_CRYPTO_ERROR;
}
