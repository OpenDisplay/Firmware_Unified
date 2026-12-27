/* Telink's link layer uses reversed-order AES in some paths. Test the engine against
 * FIPS-197 C.1 in both byte orders and reject the part if neither matches. */
#include "od_tlsr_sdk.h"

#include "od_tlsr_crypto_backend.h"

#include <string.h>

enum order { ORDER_UNKNOWN = 0, ORDER_AS_IS, ORDER_REVERSED, ORDER_BROKEN };

static enum order s_aes_order;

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
        aes_encrypt(k, d, r);
        reverse(out, r, 16u);
    } else {
        memcpy(k, key, 16u);
        memcpy(d, in, 16u);
        aes_encrypt(k, d, out);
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

bool od_tlsr_aes128(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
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

#if OD_CAP_BLE_CLAIM_V2
#include "bearssl_hash.h"

static void wipe(void *p, size_t n)
{
    volatile uint8_t *v = p;
    while (n-- != 0u)
        *v++ = 0;
}

/* SP 800-90B 4.4 health tests on the raw 16-bit RNG register, sized for an ASSUMED min-entropy
 * of 2 bits per sample (alpha = 2^-20). The assumption is unqualified: it has to be checked
 * against a raw-sample dump from hardware. The tests catch a stuck or collapsed source, not a
 * deterministic one. RCT runs across the whole call. Each 32-byte block is SHA-256 over one
 * 512-sample APT window (~1024 bits assumed), released only after the window passes.
 * The superloop serializes this with battery measurements. Both users reinitialize the ADC.
 * The SDK's 23 kHz setting gives ~43 us per sample, so a block takes ~26 ms. */
enum { RNG_WINDOW = 512, RNG_RCT_CUTOFF = 11, RNG_APT_CUTOFF = 177 };

bool od_tlsr_random(uint8_t *buf, uint16_t len)
{
    struct {
        br_sha256_context hash;
        uint16_t raw[32];
        uint8_t digest[32];
    } w;
    unsigned done = 0, run = 0;
    uint16_t last = 0;

    adc_init();
    adc_set_chn_enable_and_max_state_cnt(ADC_RNS_CHN, 2);
    adc_set_mode(ADC_RNS_MODE);
    RNG_Set(SAR_ADC_RNG_MODE, CLOCLK_UPDATA);
    adc_power_on_sar_adc(1);
    sleep_us(200);

    while (done < len) {
        unsigned n = len - done, apt = 0;
        uint16_t ref = 0;
        if (n > sizeof w.digest)
            n = sizeof w.digest;
        br_sha256_init(&w.hash);
        for (unsigned i = 0; i < RNG_WINDOW; ++i) {
            sleep_us(50);
            const uint16_t x = RNG_Read();
            run = run && x == last ? run + 1 : 1;
            last = x;
            if (i == 0)
                ref = x;
            apt += x == ref;
            if (run >= RNG_RCT_CUTOFF || apt >= RNG_APT_CUTOFF)
                goto cleanup;
            w.raw[i % 32] = x;
            if (i % 32 == 31)
                br_sha256_update(&w.hash, w.raw, sizeof w.raw);
        }
        br_sha256_out(&w.hash, w.digest);
        memcpy(buf + done, w.digest, n);
        done += n;
    }
cleanup:
    adc_power_on_sar_adc(0);
    adc_set_mode(ADC_NORMAL_MODE);
    wipe(&w, sizeof w);
    if (done != len)
        wipe(buf, len);
    return done == len;
}
#else
/* generateRandomNum is the SDK's generator: a multiply-with-carry PRNG XORed with the system
 * timer, seeded once by random_generator_init() at boot from analog noise (main.c). It is not a
 * CSPRNG, and the noise's entropy on this part is not characterised (docs/FOLLOWUPS.md,
 * telink-tlsr). */
bool od_tlsr_random(uint8_t *buf, uint16_t len)
{
    generateRandomNum((int)len, buf);
    return true;
}
#endif
