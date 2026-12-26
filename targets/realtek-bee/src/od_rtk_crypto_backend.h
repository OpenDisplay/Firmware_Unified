/* The chip supplies AES and random. Both host and target use p256-m for ECDH.
 * Byte order matches the HAL, with FIPS-197 AES and big-endian coordinates and secret. */
#ifndef OD_RTK_CRYPTO_BACKEND_H
#define OD_RTK_CRYPTO_BACKEND_H

#include <stdbool.h>
#include <stdint.h>

bool od_rtk_aes128(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
/* false (buf wiped) until the TRNG has passed its tests, and whenever a batch fails. */
bool od_rtk_random(uint8_t *buf, uint16_t len);
/* At boot: draw a new persisted seed. */
#define OD_RTK_RNG_OK             0
#define OD_RTK_RNG_NO_TRNG        (-1)  /* the TRNG failed its start-up test: random unavailable */
#define OD_RTK_RNG_STORE_REFUSED  (-2)  /* random works; the new seed was not persisted */
int od_rtk_random_boot(void);
bool od_rtk_p256_keygen(uint8_t pub[64], uint8_t priv[32]);
/* The peer point has been checked on the curve by the caller. */
bool od_rtk_p256_agree(const uint8_t peer[64], const uint8_t priv[32], uint8_t z[32]);

#endif /* OD_RTK_CRYPTO_BACKEND_H */
