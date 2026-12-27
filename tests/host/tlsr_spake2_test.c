#include "od_hal_crypto.h"
#include "od_spake2.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

enum od_hal_crypto_status soft_share(uint8_t *, const uint8_t *, const uint8_t *);
enum od_hal_crypto_status soft_secret(uint8_t *, const uint8_t *, const uint8_t *, const uint8_t *);

static void compare(const uint8_t y[32], const uint8_t w[32], const uint8_t peer[65])
{
    uint8_t expected[65], actual[65];
    assert(soft_share(expected, y, w) == OD_HAL_CRYPTO_OK);
    assert(od_hal_crypto_spake2_share(actual, y, w) == OD_HAL_CRYPTO_OK);
    assert(memcmp(actual, expected, sizeof actual) == 0);

    assert(soft_secret(expected, y, w, peer) == OD_HAL_CRYPTO_OK);
    assert(od_hal_crypto_spake2_secret(actual, y, w, peer) == OD_HAL_CRYPTO_OK);
    assert(memcmp(actual, expected, sizeof actual) == 0);
}

int main(void)
{
    uint8_t scalars[4][32] = {{[31] = 1}, {[31] = 2}, {[0] = 0x80}, {0}};
    memcpy(scalars[3], od_p256_order, 32);
    --scalars[3][31];

    for (unsigned i = 0; i < 4; ++i) {
        for (unsigned j = 0; j < 4; ++j) {
            uint8_t peer[65];
            assert(soft_share(peer, scalars[j], scalars[i]) == OD_HAL_CRYPTO_OK);
            compare(scalars[i], scalars[j], peer);
        }
    }

    /* w = q - 1 makes -M cancel the mask and M double. */
    uint8_t k[65];
    assert(od_hal_crypto_spake2_secret(k, scalars[1], scalars[3], od_spake2_minus_m)
           == OD_HAL_CRYPTO_BAD_POINT);
    compare(scalars[1], scalars[3], od_spake2_m);
    return 0;
}
