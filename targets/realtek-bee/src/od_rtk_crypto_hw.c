/* The crypto backend's chip half: the AES-128 block and the random source.
 *
 * AES: the ROM's aes128_ecb_encrypt(). Its byte order is checked once against FIPS-197 C.1, as
 * telink does with its engine, and the part refuses AES if neither order matches.
 *
 * Random: below. */
#include "od_rtk_crypto_backend.h"

#include "od_rtk_store.h"

#include "od_sec2_app.h"

#include "od_rtk_log.h"

#include "od_hal_time.h"

#include "aes_api.h"
#include "platform_utils.h"
#include "rtl876x.h"

#include "bearssl_hash.h"
#include "bearssl_hmac.h"

#include <string.h>

enum order { ORDER_UNKNOWN = 0, ORDER_AS_IS, ORDER_REVERSED, ORDER_BROKEN };

static enum order s_aes_order;

static void wipe(void *p, size_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n-- != 0u) {
        *v++ = 0u;
    }
}

static void reverse(uint8_t *dst, const uint8_t *src, unsigned n)
{
    for (unsigned k = 0u; k < n; ++k) {
        dst[k] = src[n - 1u - k];
    }
}

static bool aes_raw(enum order o, const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    uint8_t k[16], d[16], r[16];
    bool ok;

    if (o == ORDER_REVERSED) {
        reverse(k, key, 16u);
        reverse(d, in, 16u);
        ok = aes128_ecb_encrypt(d, k, r);
        reverse(out, r, 16u);
    } else {
        memcpy(k, key, 16u);
        memcpy(d, in, 16u);
        ok = aes128_ecb_encrypt(d, k, out);
    }
    wipe(k, sizeof k);
    wipe(d, sizeof d);
    wipe(r, sizeof r);
    return ok;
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

    if (aes_raw(ORDER_AS_IS, key, pt, out) && memcmp(out, ct, 16u) == 0) {
        s_aes_order = ORDER_AS_IS;
        return;
    }
    s_aes_order = aes_raw(ORDER_REVERSED, key, pt, out) && memcmp(out, ct, 16u) == 0
                      ? ORDER_REVERSED : ORDER_BROKEN;
}

bool od_rtk_aes128(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    if (s_aes_order == ORDER_UNKNOWN) {
        aes_detect();
    }
    return s_aes_order != ORDER_BROKEN && aes_raw(s_aes_order, key, in, out);
}

/* ---- random: the TRNG, health-tested, through an HMAC-DRBG ----
 *
 * Source: the SoC's TRNG block (SoC_VENDOR RNG registers at 0x40006200). The SDK ships no driver
 * or documentation for it; libROM and the SDK libraries export only platform_random(), a PRNG.
 * One fixed setting is used, chosen on the tag by trying every combination: reset
 * released, LFSR post-processing bypassed (raw corrector output), block self-test off, default
 * clock, clock gating on.
 *
 * The block's own self-test is off because its configuration cannot be determined: with it on
 * and the reset defaults in RNG_st (+23C = 0x44450500) the block collects bits but never releases
 * a word, and RNG_st_return reads 0xF0 (all four done flags, no error flag), so no threshold in
 * the map can be tied to a documented meaning. The tests run in software instead:
 *
 * NIST SP 800-90B 4.4 on the raw bit stream, one sample per bit, with an assessed min-entropy of
 * H = 0.5 bit per bit (ones ratios measured on the tag: 0.48-0.51; 0.5 is the conservative
 * credit):
 *  - Repetition Count Test: cutoff C = 1 + ceil(20 / H) = 41 identical bits in a row.
 *  - Adaptive Proportion Test: window W = 1024 bits, cutoff C = 793, the smallest c with
 *    P(Binomial(1024, 2^-H) >= c) <= 2^-20.
 * The same two tests also run on 8-bit samples (the bytes of each raw word) with H = 4 bits per
 * byte: RCT cutoff 1 + ceil(20 / 4) = 6, APT window 512 bytes, cutoff 62 (the smallest c with
 * P(Binomial(512, 2^-4) >= c) <= 2^-20). They catch periodic patterns the bit tests pass, such as
 * 0xAA... or short cycles. Two further checks: a raw word equal to the one before it (kept across
 * calls and reseeds) fails, and every 64 words (2048 bits) the ones count must lie in
 * 1024 +/- 128.
 * All run continuously on every word taken. Before first use after power-up, whenever the block
 * is found reset (DLPS powers it down between radio events), and after any failure, a start-up
 * test runs them over 4096 bits (four full bit-APT windows) that are discarded.
 * A failure marks the source unhealthy: od_rtk_random() returns false (fail closed), the bits are
 * discarded, the failure is logged, and the start-up test is retried no sooner than
 * RETRY_MS later.
 *
 * Conditioning: HMAC-DRBG with SHA-256 (SP 800-90A). Every output is preceded by a reseed with
 * 512 fresh tested bits (256 bits of assessed entropy); instantiation takes 1024 tested bits. The
 * seed persisted in the secrets record (od_rtk_store_seed_*) and the device address are mixed in
 * at instantiation and count for nothing. At boot a new seed is drawn and persisted. */

#define TRNG_SPIN       200000u
#define RCT_CUTOFF      41u
#define APT_WINDOW      1024u
#define APT_CUTOFF      793u
#define BYTE_RCT_CUTOFF 6u
#define BYTE_APT_WINDOW 512u
#define BYTE_APT_CUTOFF 62u
#define ONES_BLOCK      64u       /* words */
#define ONES_MIN        (1024u - 128u)
#define ONES_MAX        (1024u + 128u)
#define STARTUP_WORDS   128u      /* 4096 bits */
#define RESEED_WORDS    16u       /* 512 bits, 256 credited */
#define INSTANTIATE_WORDS 32u     /* 1024 bits, 512 credited */
#define RETRY_MS        10000u

struct drbg {
    uint8_t k[32], v[32];
};

static struct drbg s_drbg;
static bool s_seeded;

/* Health state, carried across calls so the tests are continuous. */
static struct {
    bool     healthy;
    bool     backoff;      /* a test failed: the start-up test waits RETRY_MS */
    uint32_t failed_at;
    uint8_t  rct_bit;
    uint16_t rct_run;
    uint8_t  apt_first;
    uint16_t apt_seen;
    uint16_t apt_match;
    uint8_t  brct_val;
    uint8_t  brct_run;
    uint8_t  bapt_first;
    uint16_t bapt_seen;
    uint16_t bapt_match;
    bool     have_last;
    uint32_t last_word;
    uint8_t  ones_words;
    uint16_t ones;
} s_ht;

/* The block's control word as validated (see above). The reset bit is pulsed active first. */
static void trng_configure(void)
{
    SYSBLKCTRL->u_218.BITS_218.r_PON_FEN_RNG = 1u;
    SYSBLKCTRL->u_234.BITS_234.r_CKE_RNG = 1u;
    SoC_VENDOR->u_238.BITS_238.gating_en = 1u;
    SoC_VENDOR->u_200.BITS_200.rng_srst = 1u;
    platform_delay_us(10u);
    SoC_VENDOR->u_200.BITS_200.lfsr_bypass_1 = 1u;
    SoC_VENDOR->u_200.BITS_200.st_en = 0u;
    SoC_VENDOR->u_200.BITS_200.clk_hf_sel = 0u;
    SoC_VENDOR->u_200.BITS_200.mode = 0u;
    SoC_VENDOR->u_200.BITS_200.rng_srst = 0u;
    platform_delay_us(100u);
}

static bool trng_word(uint32_t *out)
{
    uint32_t spin = TRNG_SPIN;

    while (!SoC_VENDOR->u_21C.BITS_21C.out_ready) {
        if (--spin == 0u) {
            return false;
        }
    }
    *out = SoC_VENDOR->u_228.RNG_result;
    return true;
}

/* The previous raw word is kept: the word check spans calls, reseeds and failures. */
static void ht_reset(void)
{
    s_ht.rct_run = 0u;
    s_ht.apt_seen = 0u;
    s_ht.brct_run = 0u;
    s_ht.bapt_seen = 0u;
    s_ht.ones_words = 0u;
    s_ht.ones = 0u;
}

/* SP 800-90B 4.4.1 and 4.4.2 on one byte; false on a failure. */
static bool ht_byte(uint8_t b)
{
    if (s_ht.brct_run != 0u && b == s_ht.brct_val) {
        if (++s_ht.brct_run >= BYTE_RCT_CUTOFF) {
            return false;
        }
    } else {
        s_ht.brct_val = b;
        s_ht.brct_run = 1u;
    }
    if (s_ht.bapt_seen == 0u) {
        s_ht.bapt_first = b;
        s_ht.bapt_match = 1u;
        s_ht.bapt_seen = 1u;
        return true;
    }
    if (b == s_ht.bapt_first && ++s_ht.bapt_match >= BYTE_APT_CUTOFF) {
        return false;
    }
    if (++s_ht.bapt_seen >= BYTE_APT_WINDOW) {
        s_ht.bapt_seen = 0u;
    }
    return true;
}

/* SP 800-90B 4.4.1 and 4.4.2 on one bit; false on a failure. */
static bool ht_bit(uint8_t b)
{
    if (s_ht.rct_run != 0u && b == s_ht.rct_bit) {
        if (++s_ht.rct_run >= RCT_CUTOFF) {
            return false;
        }
    } else {
        s_ht.rct_bit = b;
        s_ht.rct_run = 1u;
    }
    if (s_ht.apt_seen == 0u) {
        s_ht.apt_first = b;
        s_ht.apt_match = 1u;
        s_ht.apt_seen = 1u;
        return true;
    }
    if (b == s_ht.apt_first && ++s_ht.apt_match >= APT_CUTOFF) {
        return false;
    }
    if (++s_ht.apt_seen >= APT_WINDOW) {
        s_ht.apt_seen = 0u;
    }
    return true;
}

static void ht_fail(const char *what)
{
    s_ht.healthy = false;
    s_ht.backoff = true;
    s_ht.failed_at = od_hal_uptime_ms();
    ht_reset();
    od_rtk_log("od: rng health test failed (%s); random unavailable\n", what);
}

/* n words, each bit through both tests. False (and the source unhealthy) on a timeout or a
 * test failure; the caller discards the words then. */
static bool trng_take(uint32_t *w, unsigned n)
{
    for (unsigned i = 0u; i < n; ++i) {
        if (!trng_word(&w[i])) {
            ht_fail("no data");
            return false;
        }
        if (s_ht.have_last && w[i] == s_ht.last_word) {
            ht_fail("repeated word");
            return false;
        }
        s_ht.have_last = true;
        s_ht.last_word = w[i];
        for (unsigned k = 0u; k < 4u; ++k) {
            if (!ht_byte((uint8_t)(w[i] >> (8u * k)))) {
                ht_fail("byte RCT/APT cutoff");
                return false;
            }
        }
        for (unsigned k = 0u; k < 32u; ++k) {
            if (!ht_bit((uint8_t)((w[i] >> k) & 1u))) {
                ht_fail("bit RCT/APT cutoff");
                return false;
            }
        }
        s_ht.ones = (uint16_t)(s_ht.ones + __builtin_popcount(w[i]));
        if (++s_ht.ones_words == ONES_BLOCK) {
            const bool ok = s_ht.ones >= ONES_MIN && s_ht.ones <= ONES_MAX;

            s_ht.ones_words = 0u;
            s_ht.ones = 0u;
            if (!ok) {
                ht_fail("ones count");
                return false;
            }
        }
    }
    return true;
}

/* The block still holds the validated setting. DLPS powers the core peripherals down, and a
 * block that comes back reset has been powered up again: that needs a new start-up test. */
static bool trng_powered(void)
{
    return SYSBLKCTRL->u_218.BITS_218.r_PON_FEN_RNG && SYSBLKCTRL->u_234.BITS_234.r_CKE_RNG &&
           SoC_VENDOR->u_200.BITS_200.lfsr_bypass_1 && !SoC_VENDOR->u_200.BITS_200.st_en &&
           !SoC_VENDOR->u_200.BITS_200.rng_srst;
}

/* Start-up test before first use, after the block was powered down, and after a failure; only
 * the last is rate-limited. */
static bool trng_ready(void)
{
    uint32_t w[16];
    bool ok = true;

    if (s_ht.healthy && trng_powered()) {
        return true;
    }
    s_ht.healthy = false;
    if (s_ht.backoff && (uint32_t)(od_hal_uptime_ms() - s_ht.failed_at) < RETRY_MS) {
        return false;
    }
    trng_configure();
    ht_reset();
    for (unsigned done = 0u; ok && done < STARTUP_WORDS; done += 16u) {
        ok = trng_take(w, 16u);
    }
    wipe(w, sizeof w);
    s_ht.healthy = ok;
    if (ok && s_ht.backoff) {
        s_ht.backoff = false;
        od_rtk_log("od: rng start-up test passed again\n");
    }
    return ok;
}


static void hmac(const uint8_t key[32], const void *a, size_t an, uint8_t sep, bool with_sep,
                 const void *b, size_t bn, uint8_t out[32])
{
    br_hmac_key_context kc;
    br_hmac_context hc;

    br_hmac_key_init(&kc, &br_sha256_vtable, key, 32u);
    br_hmac_init(&hc, &kc, 0u);
    br_hmac_update(&hc, a, an);
    if (with_sep) {
        br_hmac_update(&hc, &sep, 1u);
    }
    if (b != NULL && bn != 0u) {
        br_hmac_update(&hc, b, bn);
    }
    br_hmac_out(&hc, out);
    wipe(&kc, sizeof kc);
    wipe(&hc, sizeof hc);
}

/* SP 800-90A 10.1.2.2 */
static void drbg_update(const void *data, size_t n)
{
    hmac(s_drbg.k, s_drbg.v, 32u, 0x00u, true, data, n, s_drbg.k);
    hmac(s_drbg.k, s_drbg.v, 32u, 0, false, NULL, 0u, s_drbg.v);
    if (data != NULL && n != 0u) {
        hmac(s_drbg.k, s_drbg.v, 32u, 0x01u, true, data, n, s_drbg.k);
        hmac(s_drbg.k, s_drbg.v, 32u, 0, false, NULL, 0u, s_drbg.v);
    }
}

static bool drbg_seed(void)
{
    struct {
        uint32_t trng[INSTANTIATE_WORDS];
        uint8_t stored[32];
        uint8_t uid[8];
    } in;
    bool ok = trng_ready() && trng_take(in.trng, INSTANTIATE_WORDS);

    if (ok) {
        if (!od_rtk_store_seed_read(in.stored)) {
            memset(in.stored, 0, sizeof in.stored);
        }
        od_sec2_app_uid(in.uid);
        memset(s_drbg.k, 0x00, sizeof s_drbg.k);
        memset(s_drbg.v, 0x01, sizeof s_drbg.v);
        drbg_update(&in, sizeof in);
        s_seeded = true;
    }
    wipe(&in, sizeof in);
    return ok;
}

bool od_rtk_random(uint8_t *buf, uint16_t len)
{
    uint32_t fresh[RESEED_WORDS];
    bool ok = (s_seeded || drbg_seed()) && trng_ready() && trng_take(fresh, RESEED_WORDS);

    /* Reseeded with fresh tested input before every output: each key or nonce request is
     * backed by 256 bits of assessed entropy. */
    if (ok) {
        drbg_update(fresh, sizeof fresh);
        for (unsigned done = 0u; done < len;) {
            const unsigned n = len - done < 32u ? len - done : 32u;

            hmac(s_drbg.k, s_drbg.v, 32u, 0, false, NULL, 0u, s_drbg.v);
            memcpy(buf + done, s_drbg.v, n);
            done += n;
        }
        drbg_update(NULL, 0u);
    } else if (buf != NULL) {
        wipe(buf, len);
    }
    wipe(fresh, sizeof fresh);
    return ok;
}

int od_rtk_random_boot(void)
{
    uint8_t seed[32];
    int rc = OD_RTK_RNG_OK;

    if (!od_rtk_random(seed, sizeof seed)) {
        rc = OD_RTK_RNG_NO_TRNG;
    } else if (!od_rtk_store_seed_write(seed)) {
        rc = OD_RTK_RNG_STORE_REFUSED;
    }
    wipe(seed, sizeof seed);
    return rc;
}
