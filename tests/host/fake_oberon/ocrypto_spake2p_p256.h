#include <stdint.h>

int ocrypto_spake2p_p256_get_key_share(uint8_t share[65], const uint8_t w0[32],
        const uint8_t xy[32], const uint8_t mn[65]);
int ocrypto_spake2p_p256_get_ZV(uint8_t z[65], uint8_t v[65], const uint8_t w0[32],
        const uint8_t w1[32], const uint8_t xy[32], const uint8_t peer[65],
        const uint8_t nm[65], const uint8_t l[65]);
