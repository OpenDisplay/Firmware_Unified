#include "od_hal_crypto.h"
#include "od_spake2.h"
#include <ocrypto_spake2p_p256.h>
#undef NDEBUG
#include <assert.h>
#include <string.h>

static const uint8_t y[32] = {1}, w[32] = {2};
static uint8_t output[65], *pending;
static int result, wipes;

int ocrypto_spake2p_p256_get_key_share(uint8_t share[65], const uint8_t w0[32],
        const uint8_t xy[32], const uint8_t mn[65])
{
    assert(share == output && w0 == w && xy == y);
    assert(memcmp(mn, od_spake2_n, 65) == 0);
    memcpy(share, od_spake2_m, 65);
    return result;
}

int ocrypto_spake2p_p256_get_ZV(uint8_t z[65], uint8_t v[65], const uint8_t w0[32],
        const uint8_t w1[32], const uint8_t xy[32], const uint8_t peer[65],
        const uint8_t nm[65], const uint8_t l[65])
{
    assert(z == output && v && v != z && w0 == w && w1 == y && xy == y);
    assert(peer == od_spake2_n && l == NULL);
    assert(memcmp(nm, od_spake2_m, 65) == 0);
    pending = v;
    memcpy(z, od_spake2_minus_m, 65);
    memcpy(v, z, 65);
    return result;
}

void __real_br_wipe(void *, size_t);
void __wrap_br_wipe(void *obj, size_t n)
{
    assert(obj == pending && n == 65);
    __real_br_wipe(obj, n);
    assert(memcmp(obj, (uint8_t[65]){0}, 65) == 0);
    pending = NULL;
    ++wipes;
}

int main(void)
{
    assert(od_hal_crypto_spake2_share(output, y, w) == OD_HAL_CRYPTO_OK);
    assert(memcmp(output, od_spake2_m, 65) == 0);
    assert(od_hal_crypto_spake2_secret(output, y, w, od_spake2_n) == OD_HAL_CRYPTO_OK);
    assert(memcmp(output, od_spake2_minus_m, 65) == 0);
    assert(wipes == 1);

    result = -1;
    assert(od_hal_crypto_spake2_share(output, y, w) == OD_HAL_CRYPTO_ERROR);
    assert(od_hal_crypto_spake2_secret(output, y, w, od_spake2_n) == OD_HAL_CRYPTO_BAD_POINT);
    assert(wipes == 2);
    return 0;
}
