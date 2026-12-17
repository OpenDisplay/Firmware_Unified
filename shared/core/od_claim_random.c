#include "od_claim_random.h"
#include "od_spake2.h"
#include "od_hal_crypto.h"

/* Bound work even if the source repeatedly returns unusable samples. */
#define MAX_DRAWS 16u

static void wipe(volatile uint8_t *p, size_t n)
{
    while (n-- != 0u)
        *p++ = 0;
}

bool od_claim_random_digits(uint8_t digits[6])
{
    for (unsigned attempt = 0; attempt < MAX_DRAWS; ++attempt) {
        wipe(digits, 6);
        if (od_hal_crypto_random(digits, 3) != OD_HAL_CRYPTO_OK)
            break;

        /* S2 samples 20 bits. Reducing the full range modulo a million
         * would give the first 48,576 codes twice the probability. */
        volatile uint32_t code = ((uint32_t)(digits[0] & 0x0fu) << 16) |
                                 ((uint32_t)digits[1] << 8) | digits[2];
        if (code < 1000000u) {
            for (unsigned i = 6; i != 0; --i) {
                digits[i - 1] = (uint8_t)('0' + code % 10u);
                code /= 10u;
            }
            return true;
        }
        code = 0;
    }
    wipe(digits, 6);
    return false;
}

static bool scalar_valid(const uint8_t scalar[32])
{
    uint32_t borrow = 0;
    uint32_t nonzero = 0;

    /* The final borrow in scalar - order means scalar < order. Visit
     * every byte regardless of the length of a matching prefix. */
    for (unsigned i = 32; i-- != 0;) {
        nonzero |= scalar[i];
        borrow = ((uint32_t)scalar[i] - od_p256_order[i] - borrow) >> 31;
    }
    return (borrow & (nonzero != 0)) != 0;
}

bool od_claim_random_scalar(uint8_t scalar[32])
{
    for (unsigned attempt = 0; attempt < MAX_DRAWS; ++attempt) {
        wipe(scalar, 32);
        if (od_hal_crypto_random(scalar, 32) != OD_HAL_CRYPTO_OK)
            break;
        if (scalar_valid(scalar))
            return true;
    }
    wipe(scalar, 32);
    return false;
}
