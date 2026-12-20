#include "od_claim_random.h"
#include "od_hal_crypto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "Claim random check failed at line %d: %s\n", __LINE__, #expr); \
    exit(EXIT_FAILURE); \
} } while (0)

static uint8_t draws[16][32];
static unsigned calls, fail_at;
static uint16_t expected_len;

static void reset(uint16_t len)
{
    expected_len = len;
    calls = 0;
    fail_at = 0;
    memset(draws, 0, sizeof draws);
}

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    CHECK(len == expected_len && calls < 16);
    CHECK(memcmp(buf, (uint8_t[32]){0}, len) == 0);
    memcpy(buf, draws[calls++], len);
    return calls == fail_at ? OD_HAL_CRYPTO_ERROR : OD_HAL_CRYPTO_OK;
}

static void digits_domain(void)
{
    uint8_t digits[6];
    reset(3);
    /* The second draw is zero. Every rejected first draw must consume it. */
    for (unsigned n = 0; n < (1u << 20); ++n) {
        calls = 0;
        draws[0][0] = (uint8_t)(0xf0u | (n >> 16));
        draws[0][1] = (uint8_t)(n >> 8);
        draws[0][2] = (uint8_t)n;
        CHECK(od_claim_random_digits(digits));
        CHECK(calls == (n < 1000000u ? 1u : 2u));
        unsigned value = 0;
        for (unsigned i = 0; i < 6; ++i) {
            CHECK(digits[i] >= '0' && digits[i] <= '9');
            value = 10u * value + digits[i] - '0';
        }
        CHECK(value == (n < 1000000u ? n : 0u));
    }
}

static void submissions(void)
{
    static const uint8_t order[32] =
        "\xff\xff\xff\xff\x00\x00\x00\x00\xff\xff\xff\xff\xff\xff\xff\xff"
        "\xbc\xe6\xfa\xad\xa7\x17\x9e\x84\xf3\xb9\xca\xc2\xfc\x63\x25\x51";
    uint8_t scalar[32];
    reset(32);
    /* Reject zero, n, n+1 and 2^256-1 before accepting 1. */
    memcpy(draws[1], order, 32);
    memcpy(draws[2], order, 32);
    ++draws[2][31];
    memset(draws[3], 0xff, 32);
    draws[4][31] = 1;
    memcpy(draws[5], order, 32);
    --draws[5][31];
    draws[6][0] = 0x80;
    draws[6][31] = 0xff;
    for (unsigned i = 4; i <= 6; ++i) {
        CHECK(od_claim_random_scalar(scalar));
        CHECK(calls == i + 1);
        CHECK(memcmp(scalar, draws[i], 32) == 0);
    }
}

static void failures(void)
{
    uint8_t digits[6], scalar[32];
    /* A failing HAL may already have filled its destination with valid bytes. */
    for (unsigned failure = 0; failure <= 2; ++failure) {
        reset(3);
        memset(digits, 0xaa, sizeof digits);
        memset(draws, 0xff, sizeof draws);
        fail_at = failure;
        if (failure)
            memset(draws[failure - 1], 1, 3);
        CHECK(!od_claim_random_digits(digits));
        CHECK(calls == (failure ? failure : 16));
        CHECK(memcmp(digits, (uint8_t[6]){0}, 6) == 0);

        reset(32);
        memset(scalar, 0xaa, sizeof scalar);
        memset(draws, 0xff, sizeof draws);
        fail_at = failure;
        if (failure)
            memset(draws[failure - 1], 1, 32);
        CHECK(!od_claim_random_scalar(scalar));
        CHECK(calls == (failure ? failure : 16));
        CHECK(memcmp(scalar, (uint8_t[32]){0}, 32) == 0);
    }
}

int main(void)
{
    digits_domain();
    submissions();
    failures();
    return 0;
}
