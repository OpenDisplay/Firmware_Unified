#include "od_tlsr_crypto_backend.h"

#include "od_hal_crypto.h"
#include "p256-m.h"

int p256_generate_random(uint8_t *output, unsigned output_size)
{
    if (output_size > UINT16_MAX) {
        return -1;
    }
    return od_hal_crypto_random(output, (uint16_t)output_size) == OD_HAL_CRYPTO_OK ? 0 : -1;
}

bool od_tlsr_p256_keygen(uint8_t pub[64], uint8_t priv[32])
{
    return p256_gen_keypair(priv, pub) == P256_SUCCESS;
}

bool od_tlsr_p256_agree(const uint8_t peer[64], const uint8_t priv[32], uint8_t z[32])
{
    return p256_ecdh_shared_secret(z, priv, peer) == P256_SUCCESS;
}
