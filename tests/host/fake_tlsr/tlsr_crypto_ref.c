/* Host substitutes for the chip's AES engine and random generator. */
#include "od_tlsr_crypto_backend.h"

#include "aes128.h"

#include <openssl/rand.h>

#include <string.h>

bool tlsr_ref_fail_random;

bool od_tlsr_aes128(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    od_test_aes128_encrypt(key, in, out);
    return true;
}

bool od_tlsr_random(uint8_t *buf, uint16_t len)
{
    if (tlsr_ref_fail_random) {
        memset(buf, 0xa5, len);
        return false;
    }
    return len == 0u || RAND_bytes(buf, len) == 1;
}
