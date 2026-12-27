#include "od_tlsr_crypto_backend.h"
#include <stdio.h>
#include <openssl/sha.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s\n", #c); exit(1); } } while (0)

enum { WINDOW = 512 };
static uint16_t samples[2 * WINDOW];
static unsigned reads, elapsed;
static int stage;

void aes_encrypt(uint8_t *key, uint8_t *in, uint8_t *out)
{
    (void)key;
    (void)in;
    (void)out;
    abort();
}

void adc_init(void)
{
    CHECK(stage == 0);
    stage = 1;
    elapsed = reads = 0;
}

void adc_set_chn_enable_and_max_state_cnt(int channel, int count)
{
    CHECK(stage == 1 && channel == ADC_RNS_CHN && count == 2);
    stage = 2;
}

void adc_set_mode(int mode)
{
    if (mode == ADC_RNS_MODE) {
        CHECK(stage == 2);
        stage = 3;
    } else {
        CHECK(stage == 6 && mode == ADC_NORMAL_MODE);
        stage = 0;
    }
}

void RNG_Set(int source, int update)
{
    CHECK(stage == 3 && source == SAR_ADC_RNG_MODE && update == CLOCLK_UPDATA);
    stage = 4;
}

void adc_power_on_sar_adc(int on)
{
    CHECK(stage == (on ? 4 : 5));
    ++stage;
}

void sleep_us(unsigned us)
{
    CHECK(stage == 5);
    elapsed += us;
}

uint16_t RNG_Read(void)
{
    CHECK(stage == 5 && reads < 2 * WINDOW);
    CHECK(elapsed == (reads ? 50u : 250u));
    elapsed = 0;
    return samples[reads++];
}

static void fill(void)
{
    for (unsigned i = 0; i < 2 * WINDOW; ++i)
        samples[i] = (uint16_t)(i * 40503u);
}

static void reject(unsigned at)
{
    uint8_t out[35];
    memset(out, 0xaa, sizeof out);
    CHECK(!od_tlsr_random(out, sizeof out));
    CHECK(stage == 0 && reads == at + 1);
    CHECK(memcmp(out, (uint8_t[35]){0}, sizeof out) == 0);
}

static void accept(void)
{
    uint8_t out[35];
    CHECK(od_tlsr_random(out, sizeof out));
    CHECK(stage == 0 && reads == 2 * WINDOW);
}

int main(void)
{
    uint8_t expected[64], out[36];
    fill();
    SHA256((const uint8_t *)samples, 2 * WINDOW, expected);
    SHA256((const uint8_t *)(samples + WINDOW), 2 * WINDOW, expected + 32);
    out[35] = 0x55;
    CHECK(od_tlsr_random(out, 35));
    CHECK(stage == 0 && reads == 2 * WINDOW && out[35] == 0x55);
    CHECK(memcmp(out, expected, 35) == 0);
    CHECK(od_tlsr_random(out, 3));
    CHECK(stage == 0 && reads == WINDOW && memcmp(out, expected, 3) == 0);

    /* Repetition count: 10 equal samples pass, the 11th fails, also across a block edge. */
    for (unsigned i = 0; i < 10; ++i)
        samples[600 + i] = 7;
    accept();
    samples[610] = 7;
    reject(610);
    fill();
    for (unsigned i = 0; i < 11; ++i)
        samples[WINDOW - 5 + i] = 7;
    reject(WINDOW + 5);

    /* Adaptive proportion: the window's first value 176 times passes, 177 fails. */
    fill();
    for (unsigned i = 0; i < 176; ++i)
        samples[WINDOW + 2 * i] = samples[WINDOW];
    accept();
    samples[WINDOW + 352] = samples[WINDOW];
    reject(WINDOW + 352);
    fill();
    for (unsigned i = WINDOW; i < 2 * WINDOW; ++i)
        samples[i] = i & 1 ? 0xffff : 0;
    reject(WINDOW + 352);

    /* Static upper bits alone are no failure. */
    fill();
    for (unsigned i = 0; i < 2 * WINDOW; ++i)
        samples[i] &= 0x0fff;
    accept();

    memset(samples, 0xff, sizeof samples);
    CHECK(!od_tlsr_random(out, 3));
    CHECK(stage == 0 && reads == 11);
    CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0);
    return 0;
}
