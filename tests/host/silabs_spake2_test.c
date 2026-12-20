#include "od_hal_crypto.h"
#include "od_spake2.h"
#include "bearssl_ec.h"
#include "cryptoacc_management.h"
#include "ba414ep_config.h"
#include "sx_ecc_curves.h"
#include <openssl/ec.h>
#include <openssl/obj_mac.h>
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <string.h>

static uint8_t params[192];
const sx_ecc_curve_t sx_ecc_curve_p256 = { {params, sizeof params}, 0x1234 };
static bool held, initialized, wiped;
static int calls, releases, acquisitions, fail_at, collision;
static uint8_t *first;
static unsigned cleared;

int psa_crypto_init(void)
{
    assert(!held);
    size_t len;
    const uint8_t *g = br_ec_p256_m31.generator(BR_EC_secp256r1, &len);
    assert(len == 65);
    memcpy(params + 64, g + 1, 64);
    initialized = fail_at != -2;
    return initialized ? PSA_SUCCESS : -1;
}

int cryptoacc_management_acquire(void)
{
    assert(initialized && !held);
    ++acquisitions;
    if (fail_at == -1)
        return -1;
    held = true;
    wiped = false;
    first = NULL;
    calls = cleared = 0;
    return PSA_SUCCESS;
}

void __real_br_wipe(void *, size_t);
void __wrap_br_wipe(void *p, size_t n)
{
    __real_br_wipe(p, n);
    if (held) {
        assert(p == first && n == 128);
        assert(memcmp(p, (uint8_t[128]){0}, n) == 0);
        wiped = true;
    }
}

void mem2CryptoRAM_rev(block_t src, uint32_t size, uint32_t slot)
{
    assert(held && wiped && size == 32 && src.len == 32);
    assert(memcmp(src.addr, (uint8_t[32]){0}, 32) == 0);
    assert(slot >= 6 && slot <= 15);
    cleared |= 1u << slot;
}

int cryptoacc_management_release(void)
{
    assert(held && wiped && cleared == 0xffc0);
    held = false;
    ++releases;
    return fail_at == 4 ? -1 : PSA_SUCCESS;
}

static EC_POINT *point(const EC_GROUP *group, block_t raw)
{
    uint8_t sec1[65] = {4};
    assert(raw.len == 64);
    memcpy(sec1 + 1, raw.addr, 64);
    EC_POINT *p = EC_POINT_new(group);
    assert(p && EC_POINT_oct2point(group, p, sec1, sizeof sec1, NULL));
    return p;
}

/* Model the SDK's raw big-endian blocks with OpenSSL. Failures can leave
 * partial output. Never let the adapter send an exceptional pair to add. */
static uint32_t operation(block_t curve, block_t a, block_t b, block_t out,
                          uint32_t size, uint32_t flags, bool multiply)
{
    assert(held && !wiped && size == 32 && flags == sx_ecc_curve_p256.pk_flags);
    assert(curve.addr == params && curve.len == sizeof params && out.len == 64);
    if (++calls == 1)
        first = out.addr;
    if (calls == 2)
        assert(out.addr == first + 64);
    if (!multiply)
        assert(memcmp(a.addr, b.addr, 32) != 0);
    memset(out.addr, 0xa5, 64);
    if (calls == fail_at)
        return 1;

    EC_GROUP *group = EC_GROUP_new_by_curve_name(NID_X9_62_prime256v1);
    assert(group);
    EC_POINT *p = point(group, b);
    if (multiply) {
        assert(a.len == 32);
        BIGNUM *k = BN_bin2bn(a.addr, 32, NULL);
        assert(k && EC_POINT_mul(group, p, NULL, p, k, NULL));
        BN_free(k);
    } else {
        EC_POINT *q = point(group, a);
        assert(EC_POINT_add(group, p, p, q, NULL));
        EC_POINT_free(q);
    }
    if (calls == 2 && collision) {
        EC_POINT_free(p);
        p = point(group, block_t_convert(first, 64));
        if (collision < 0)
            assert(EC_POINT_invert(group, p, NULL));
    }
    uint8_t sec1[65];
    assert(EC_POINT_point2oct(group, p, POINT_CONVERSION_UNCOMPRESSED, sec1, 65, NULL) == 65);
    memcpy(out.addr, sec1 + 1, 64);
    EC_POINT_free(p);
    EC_GROUP_free(group);
    return CRYPTOLIB_SUCCESS;
}

uint32_t ecc_point_mul(block_t curve, block_t scalar, block_t p, block_t out,
                       uint32_t size, uint32_t flags)
{
    return operation(curve, scalar, p, out, size, flags, true);
}

uint32_t ecc_point_add(block_t curve, block_t a, block_t b, block_t out,
                       uint32_t size, uint32_t flags)
{
    return operation(curve, a, b, out, size, flags, false);
}

#ifndef OD_RFC_VECTORS
enum od_hal_crypto_status soft_share(uint8_t *, const uint8_t *, const uint8_t *);
enum od_hal_crypto_status soft_secret(uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *);

static void compare(const uint8_t *y, const uint8_t *w)
{
    uint8_t actual[65] = {0}, expected[65];
    assert(soft_share(expected, y, w) == OD_HAL_CRYPTO_OK);
    assert(od_hal_crypto_spake2_share(actual, y, w) == OD_HAL_CRYPTO_OK);
    assert(!held && memcmp(actual, expected, 65) == 0);
    actual[0] = 0;
    assert(soft_secret(expected, y, w, od_spake2_n) == OD_HAL_CRYPTO_OK);
    assert(od_hal_crypto_spake2_secret(actual, y, w, od_spake2_n) == OD_HAL_CRYPTO_OK);
    assert(!held && memcmp(actual, expected, 65) == 0);
}

int main(void)
{
    uint8_t y[32] = {0}, w[32] = {0}, out[65];
    y[31] = 2;
    w[31] = 1;
    compare(y, w);
    for (collision = -1; collision <= 1; collision += 2) {
        assert(od_hal_crypto_spake2_share(out, y, w) == OD_HAL_CRYPTO_ERROR);
        assert(!held && calls == 2);
    }
    collision = 0;
    assert(od_hal_crypto_spake2_secret(out, y, w, od_spake2_m) == OD_HAL_CRYPTO_BAD_POINT);
    assert(!held && calls == 1);
    assert(od_hal_crypto_spake2_secret(out, y, w, od_spake2_minus_m) == OD_HAL_CRYPTO_BAD_POINT);
    assert(!held && calls == 1);
    fail_at = 4;
    assert(od_hal_crypto_spake2_secret(out, y, w, od_spake2_m) == OD_HAL_CRYPTO_ERROR);
    for (fail_at = -2; fail_at <= 4; ++fail_at) {
        if (!fail_at)
            continue;
        for (int secret = 0; secret <= 1; ++secret) {
            calls = releases = acquisitions = 0;
            initialized = false;
            enum od_hal_crypto_status rc = secret ?
                od_hal_crypto_spake2_secret(out, y, w, od_spake2_n) :
                od_hal_crypto_spake2_share(out, y, w);
            assert(rc == OD_HAL_CRYPTO_ERROR);
            assert(!held && acquisitions == (fail_at != -2) && releases == (fail_at > 0));
            assert(calls == (fail_at < 0 ? 0 : fail_at == 4 ? 3 : fail_at));
        }
    }
    fail_at = 0;
    memcpy(w, od_p256_order, 32);
    --w[31];
    compare(y, w);
    compare(w, y);
    return 0;
}
#endif
