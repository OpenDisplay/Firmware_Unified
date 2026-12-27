#include "od_hal_crypto.h"
#include "od_spake2.h"
#include "inner.h"
#include <ocrypto_spake2p_p256.h>

enum od_hal_crypto_status od_hal_crypto_spake2_share(uint8_t share[65],
        const uint8_t y[32], const uint8_t w[32])
{
    return ocrypto_spake2p_p256_get_key_share(share, w, y, od_spake2_n) == 0 ?
           OD_HAL_CRYPTO_OK : OD_HAL_CRYPTO_ERROR;
}

enum od_hal_crypto_status od_hal_crypto_spake2_secret(uint8_t k[65],
        const uint8_t y[32], const uint8_t w[32], const uint8_t peer[65])
{
    /* With L absent and w1 = y, SPAKE2+ computes a second copy of K in V. */
    uint8_t v[65];
    int rc = ocrypto_spake2p_p256_get_ZV(k, v, w, y, y, peer, od_spake2_m, NULL);
    BR_WIPE(v);
    /* Oberon reports invalid common values when it cannot add peer and -w*M. */
    return rc == 0 ? OD_HAL_CRYPTO_OK : OD_HAL_CRYPTO_BAD_POINT;
}
