/* The crypto backend on the chip: the AES-128 engine (drv_aes_hw), the hardware random number
 * generator (drv_rng) and micro-ecc's P-256 as the SDK ships it (components/crypto/micro_ecc).
 *
 * BYTE ORDER IS ESTABLISHED, NOT ASSUMED, as in od_tlsr_crypto_hw.c. The SDK builds micro-ecc
 * with OM_UECC_VLI_NATIVE_LITTLE_ENDIAN, and the AES driver does not document its order. So the
 * AES engine is run once against the FIPS-197 C.1 vector in both orders, and a generated P-256
 * key is accepted in whichever coordinate order lies on the curve. A part on which neither order
 * checks out reports a crypto error rather than producing wrong ciphertext. */
#include "od_om66_sdk.h"

#include "od_om66_crypto_backend.h"
#include "od_om66_target.h"

#include "od_sec2.h"

#include "uECC.h"

#include <string.h>

enum order { ORDER_UNKNOWN = 0, ORDER_AS_IS, ORDER_REVERSED, ORDER_BROKEN };

static enum order s_aes_order;
static enum order s_ecc_order;

static void reverse(uint8_t *dst, const uint8_t *src, unsigned n)
{
    unsigned k;
    for (k = 0u; k < n; ++k) {
        dst[k] = src[n - 1u - k];
    }
}

static void aes_raw(enum order o, const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    uint8_t k[16], d[16], r[16];

    if (o == ORDER_REVERSED) {
        reverse(k, key, 16u);
        reverse(d, in, 16u);
        drv_aes128_hw_encrypt(k, d, r);
        reverse(out, r, 16u);
    } else {
        drv_aes128_hw_encrypt(key, in, out);
    }
    memset(k, 0, sizeof k);
}

static void aes_detect(void)
{
    /* FIPS-197 appendix C.1 */
    static const uint8_t key[16] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                     0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };
    static const uint8_t pt[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                    0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
    static const uint8_t ct[16] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                                    0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
    uint8_t out[16];

    aes_raw(ORDER_AS_IS, key, pt, out);
    if (memcmp(out, ct, 16u) == 0) {
        s_aes_order = ORDER_AS_IS;
        return;
    }
    aes_raw(ORDER_REVERSED, key, pt, out);
    s_aes_order = memcmp(out, ct, 16u) == 0 ? ORDER_REVERSED : ORDER_BROKEN;
}

bool od_om66_aes128(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    if (s_aes_order == ORDER_UNKNOWN) {
        aes_detect();
    }
    if (s_aes_order == ORDER_BROKEN) {
        return false;
    }
    aes_raw(s_aes_order, key, in, out);
    return true;
}

bool od_om66_random(uint8_t *buf, uint16_t len)
{
    while (len != 0u) {
        uint32_t r = od_om66_rng();
        uint16_t n = len < 4u ? len : 4u;

        memcpy(buf, &r, n);
        buf += n;
        len = (uint16_t)(len - n);
    }
    return true;
}

static int ecc_rng(uint8_t *dest, unsigned size)
{
    return od_om66_random(dest, (uint16_t)size) ? 1 : 0;
}

static void coords_swap(uint8_t dst[64], const uint8_t src[64])
{
    reverse(dst, src, 32u);
    reverse(dst + 32, src + 32, 32u);
}

/* The SDK builds micro-ecc in native word order, so it reads and writes every key, point and
 * secret through uint32_t pointers and asserts (a silent while(1) in OM_ASSERT) that each one is
 * 4-byte aligned. The HAL's byte arrays carry no such guarantee, so everything crosses through
 * these word-aligned copies. */
bool od_om66_p256_keygen(uint8_t pub[64], uint8_t priv[32])
{
    uint32_t raw32[16], priv32[8];
    uint8_t *raw = (uint8_t *)raw32;
    int ok;

    om_uecc_set_rng(ecc_rng);
    ok = om_uecc_make_key(raw, (uint8_t *)priv32, om_uecc_secp256r1());
    memcpy(priv, priv32, sizeof priv32);
    memset(priv32, 0, sizeof priv32);
    if (ok != 1) {
        return false;
    }
    if (s_ecc_order != ORDER_REVERSED && od_sec2_point_valid(raw)) {
        s_ecc_order = ORDER_AS_IS;
        memcpy(pub, raw, 64u);
        return true;
    }
    coords_swap(pub, raw);
    if (od_sec2_point_valid(pub)) {
        s_ecc_order = ORDER_REVERSED;
        return true;
    }
    s_ecc_order = ORDER_BROKEN;
    return false;
}

bool od_om66_p256_agree(const uint8_t peer[64], const uint8_t priv[32], uint8_t z[32])
{
    uint32_t raw32[16], priv32[8], secret32[8];
    uint8_t *raw = (uint8_t *)raw32, *secret = (uint8_t *)secret32;
    int ok;

    if (s_ecc_order != ORDER_AS_IS && s_ecc_order != ORDER_REVERSED) {
        return false;
    }
    if (s_ecc_order == ORDER_REVERSED) {
        coords_swap(raw, peer);
    } else {
        memcpy(raw, peer, 64u);
    }
    memcpy(priv32, priv, sizeof priv32);
    ok = om_uecc_shared_secret(raw, (const uint8_t *)priv32, secret, om_uecc_secp256r1());
    memset(priv32, 0, sizeof priv32);
    if (ok != 1) {
        memset(secret32, 0, sizeof secret32);
        return false;
    }
    if (s_ecc_order == ORDER_REVERSED) {
        reverse(z, secret, 32u);
    } else {
        memcpy(z, secret, 32u);
    }
    memset(secret32, 0, sizeof secret32);
    return true;
}
