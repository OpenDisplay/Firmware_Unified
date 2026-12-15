/* OpenDisplay section 15.3. Balanced SPAKE2, display B. */
#include "od_claim_crypto.h"
#include "od_claim_random.h"
#include "od_hal_crypto.h"
#include "bearssl_ec.h"
#include <string.h>

#define EC br_ec_p256_m31
#define CURVE BR_EC_secp256r1
#define LABEL "OD/claim/1/"

enum phase { IDLE, WAITING, SEND_SHARE, UNMASK, MULTIPLY, CONFIRM, COMMIT, DURABLE };

typedef struct od_claim_scratch scratch;
typedef struct od_claim_crypto claim;

_Static_assert(sizeof(((scratch *)0)->tt) == 300, "RFC 9382 transcript");
_Static_assert(sizeof(scratch) <= 1072, "claim scratch budget");

/* RFC 9382 section 6. Negate M so muladd can unmask the incoming share. */
static const unsigned char minus_m[65] = {
    0x04, 0x88, 0x6e, 0x2f, 0x97, 0xac, 0xe4, 0x6e, 0x55, 0xba, 0x9d, 0xd7,
    0x24, 0x25, 0x79, 0xf2, 0x99, 0x3b, 0x64, 0xe1, 0x6e, 0xf3, 0xdc, 0xab,
    0x95, 0xaf, 0xd4, 0x97, 0x33, 0x3d, 0x8f, 0xa1, 0x2f, 0xa0, 0x0c, 0xaa,
    0xe8, 0xc1, 0xbc, 0x31, 0xde, 0xb1, 0xf4, 0xf1, 0x9a, 0x00, 0xfd, 0x53,
    0x71, 0xa3, 0x84, 0x1f, 0x6c, 0xe6, 0x38, 0x7a, 0x1f, 0x35, 0xab, 0x82,
    0xaa, 0x5e, 0xd1, 0xd2, 0xdf,
};
static const unsigned char point_n[65] = {
    0x04, 0xd8, 0xbb, 0xd6, 0xc6, 0x39, 0xc6, 0x29, 0x37, 0xb0, 0x4d, 0x99,
    0x7f, 0x38, 0xc3, 0x77, 0x07, 0x19, 0xc6, 0x29, 0xd7, 0x01, 0x4d, 0x49,
    0xa2, 0x4b, 0x4f, 0x98, 0xba, 0xa1, 0x29, 0x2b, 0x49, 0x07, 0xd6, 0x0a,
    0xa6, 0xbf, 0xad, 0xe4, 0x50, 0x08, 0xa6, 0x36, 0x33, 0x7f, 0x51, 0x68,
    0xc6, 0x4d, 0x9b, 0xd3, 0x60, 0x34, 0x80, 0x8c, 0xd5, 0x64, 0x49, 0x0b,
    0x1e, 0x65, 0x6e, 0xdb, 0xe7,
};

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
    size_t n;
    const uint8_t *q = EC.order(CURVE, &n);
    if (!q || n != 32)
        return false;
    memset(r, 0, 32);
    for (unsigned bit = 0; bit < 320; ++bit) {
        uint32_t carry = (wide[bit / 8] >> (7 - bit % 8)) & 1u;
        uint32_t borrow = 0;
        for (unsigned i = 32; i-- != 0;) {
            uint32_t v = 2u * r[i] + carry;
            r[i] = (uint8_t)v;
            carry = v >> 8;
            uint32_t sub = (uint32_t)r[i] - q[i] - borrow;
            tmp[i] = (uint8_t)sub;
            borrow = sub >> 31;
        }
        volatile uint32_t mask = 0u - (carry | (borrow ^ 1u));
        for (unsigned i = 0; i < 32; ++i)
            r[i] ^= (uint8_t)((r[i] ^ tmp[i]) & mask);
    }
    return !equal(od_span_make(r, 32), (const uint8_t[32]){0});
}

bool od_claim_crypto_start(claim *c, const uint8_t uid[8], uint32_t t,
                           const uint8_t h[8], uint16_t draw_ms)
{
    if (c->phase != IDLE || !t || !draw_ms || draw_ms > 60000)
        return false;
    c->phase = WAITING;
    memcpy(c->uid, uid, 8);
    memcpy(c->h, h, 8);
    c->t = t;
    c->draw_ms = draw_ms;
    if (od_hal_crypto_random(c->d, 16) != OD_HAL_CRYPTO_OK || !od_claim_random_digits(c->digits)) {
        od_claim_crypto_abort(c);
        return false;
    }
    return true;
}

bool od_claim_crypto_share(claim *c, scratch *w, uint32_t remaining_ms, uint16_t s,
                           uint8_t attempt, od_span_t pa)
{
    if (c->phase != WAITING || !remaining_ms || remaining_ms > 120000 ||
        (c->attempt && remaining_ms != c->remaining_ms) ||
        attempt != c->attempt + 1 || attempt > 3 || s <= c->s ||
        !pa.p || pa.n != 65 || pa.p[0] != 4 || !acquire(c, w))
        goto fail;
    c->remaining_ms = remaining_ms;
    c->attempt = attempt;
    c->s = s;
    memcpy(w->tt.pa, pa.p, 65);
    memcpy(w->tt.pb, point_n, 65);
    memcpy(w->tt.k, minus_m, 65);

    /* Use proof buffers as temporary storage until the curve work ends. */
    memcpy(w->aad, c->uid, 8);
    memcpy(w->aad + 8, c->d, 16);
    uint8_t wide[40];
    bool ok = derive(w, od_span_make(c->digits, 6), LABEL "password", od_span_make(w->aad, 24),
                     od_mut_span_make(wide, 40)) && reduce_password(w->tt.w, wide, w->ca);
    wipe(wide, sizeof wide);
    wipe(&w->engine, sizeof w->engine);
    wipe(w->ca, 32);
    if (!ok || !od_claim_random_scalar(w->key.y))
        goto fail;
    c->phase = SEND_SHARE;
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
    hash_number(h, 1, 1); /* profile */
    hash_number(h, 1, 1); /* suite */
    hash_field(h, FIELD(c->uid));
    hash_number(h, c->t, 4);
    hash_field(h, FIELD(c->h));
    hash_field(h, FIELD(c->d));
    hash_number(h, c->draw_ms, 2);
    hash_number(h, c->remaining_ms, 4);
    hash_number(h, c->s, 2);
    hash_number(h, c->attempt, 1);
    hash_field(h, FIELD(w->tt.pa));
    hash_field(h, FIELD(w->tt.pb));
    br_sha256_out(h, w->aad);
}

static bool proofs(const claim *c, scratch *w)
{
    w->tt.la[0] = 7;
    w->tt.lb[0] = 18;
    w->tt.lpa[0] = w->tt.lpb[0] = w->tt.lk[0] = 65;
    w->tt.lw[0] = 32;
    memcpy(w->tt.ia, "OD/host", 7);
    memcpy(w->tt.ib, "OD/display", 10);
    memcpy(w->tt.ib + 10, c->uid, 8);
    hash_context(c, w);
    od_span_t tt = od_span_make((const uint8_t *)&w->tt, sizeof w->tt);
    br_sha256_init(&w->engine.sha);
    br_sha256_update(&w->engine.sha, tt.p, tt.n);
    br_sha256_out(&w->engine.sha, w->hash);
    return derive(w, od_span_make(w->hash + 16, 16), "ConfirmationKeys", FIELD(w->aad),
                  od_mut_span_make(w->key.confirmation, 32)) &&
           mac(w, od_span_make(w->key.confirmation, 16), tt, w->ca) &&
           mac(w, od_span_make(w->key.confirmation + 16, 16), tt, w->cb);
}

enum od_claim_result od_claim_crypto_step(claim *c, uint8_t pb[65])
{
    static const uint8_t one = 1;
    scratch *w = c->work;
    wipe(pb, 65);
    switch (c->phase) {
    case SEND_SHARE:
        if (!EC.muladd(w->tt.pb, NULL, 65, w->tt.w, 32, w->key.y, 32, CURVE) ||
            equal(FIELD(w->tt.pa), w->tt.pb))
            break;
        c->phase = UNMASK;
        return OD_CLAIM_CRYPTO_MORE;
    case UNMASK:
        /* m31 checks the SEC1 prefix, coordinate bounds, curve equation
         * and a nonidentity sum. P-256 has cofactor one. */
        if (!EC.muladd(w->tt.k, w->tt.pa, 65, w->tt.w, 32, &one, 1, CURVE))
            break;
        c->phase = MULTIPLY;
        return OD_CLAIM_CRYPTO_MORE;
    case MULTIPLY:
        if (!EC.mul(w->tt.k, 65, w->key.y, 32, CURVE) || !proofs(c, w))
            break;
        memcpy(pb, w->tt.pb, 65);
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
    br_sha256_out(&w->engine.sha, c->j);

    od_span_t ke = od_span_make(w->hash, 16);
    if (!derive(w, ke, LABEL "owner", FIELD(c->j), od_mut_span_make(w->owner, 16)) ||
        !derive(w, ke, LABEL "commit", FIELD(c->j), od_mut_span_make(w->key.commit, 32)) ||
        !derive(w, ke, LABEL "receipt", FIELD(c->j), od_mut_span_make(c->kr, 32)))
        goto fail;
    memcpy(cb, w->cb, 32);
    wipe(w->cb, 32);
    wipe(w->ca, 32);
    wipe(w->hash, 32);
    wipe(&w->engine, sizeof w->engine);
    c->phase = COMMIT;
    return OD_CLAIM_CRYPTO_OK;
fail:
    wipe(cb, 32);
    od_claim_crypto_abort(c);
    return OD_CLAIM_CRYPTO_ERROR;
}

static uint8_t *append(uint8_t *dst, od_span_t field)
{
    memset(dst, 0, 8);
    dst[0] = (uint8_t)field.n;
    memcpy(dst + 8, field.p, field.n);
    return dst + 8 + field.n;
}

/* Reuse the retired transcript. Commit and receipt have distinct keys,
 * direction labels and inputs. Only the durable receipt includes U. */
static bool install_tag(const claim *c, scratch *w, bool receipt, uint8_t tag[32])
{
    static const uint8_t to_b[] = LABEL "A-to-B";
    static const uint8_t to_a[] = LABEL "B-to-A";
    static const uint8_t install = 1, durable = 1;
    uint8_t *start = (uint8_t *)&w->tt;
    uint8_t num[4];
    uint8_t *p = append(start, od_span_make(receipt ? to_a : to_b, sizeof to_b - 1));
    p = append(p, FIELD(c->j));
    little(num, c->t);
    p = append(p, od_span_make(num, 4));
    little(num, c->s);
    p = append(p, od_span_make(num, 2));
    p = append(p, od_span_make(&c->attempt, 1));
    if (receipt)
        p = append(p, FIELD(c->u));
    p = append(p, od_span_make(receipt ? &durable : &install, 1));
    return mac(w, od_span_make(receipt ? c->kr : w->key.commit, 32),
               od_span_make(start, (size_t)(p - start)), tag);
}

bool od_claim_crypto_commit(claim *c, uint8_t attempt, uint8_t action, od_span_t tag,
                            uint8_t owner[16])
{
    if (c->phase != COMMIT || attempt != c->attempt || action != 1 || !tag.p || tag.n != 32 ||
        !install_tag(c, c->work, false, c->u) || !equal(tag, c->u)) {
        wipe(owner, 16);
        od_claim_crypto_abort(c);
        return false;
    }
    memcpy(owner, c->work->owner, 16);
    release(c);
    c->phase = DURABLE;
    return true;
}

bool od_claim_crypto_receipt(claim *c, scratch *work, uint8_t tag[32])
{
    bool ok = c->phase == DURABLE && acquire(c, work) && install_tag(c, work, true, tag);
    if (!ok)
        wipe(tag, 32);
    od_claim_crypto_abort(c);
    return ok;
}
