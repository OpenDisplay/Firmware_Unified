#include "od_hal_crypto.h"
#include "od_spake2.h"
#include "bearssl_ec.h"
#include <string.h>

#define EC br_ec_p256_m31
#define CURVE BR_EC_secp256r1

enum od_hal_crypto_status od_hal_crypto_spake2_share(uint8_t share[65],
        const uint8_t y[32], const uint8_t w[32])
{
    memcpy(share, od_spake2_n, 65);
    return EC.muladd(share, NULL, 65, w, 32, y, 32, CURVE) ?
           OD_HAL_CRYPTO_OK : OD_HAL_CRYPTO_ERROR;
}

enum od_hal_crypto_status od_hal_crypto_spake2_secret(uint8_t k[65],
        const uint8_t y[32], const uint8_t w[32], const uint8_t peer[65])
{
    static const uint8_t one = 1;
    memcpy(k, od_spake2_minus_m, 65);
    if (!EC.muladd(k, peer, 65, w, 32, &one, 1, CURVE))
        return OD_HAL_CRYPTO_BAD_POINT;
    return EC.mul(k, 65, y, 32, CURVE) ? OD_HAL_CRYPTO_OK : OD_HAL_CRYPTO_ERROR;
}
