#include "od_tlsr_crypto_backend.h"
#include <stdio.h>
#include <openssl/sha.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s\n", #c); exit(1); } } while (0)

static uint16_t samples[128];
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
    CHECK(stage == 1 && channel == ADC_MISC_CHN && count == 2);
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
    CHECK(stage == 5 && reads < 128);
    CHECK(elapsed == (reads ? 50u : 250u));
    elapsed = 0;
    return samples[reads++];
}

static void reject(void)
{
    uint8_t out[35];
    memset(out, 0xaa, sizeof out);
    CHECK(!od_tlsr_random(out, sizeof out));
    CHECK(stage == 0 && reads > 64);
    CHECK(memcmp(out, (uint8_t[35]){0}, sizeof out) == 0);
}

int main(void)
{
    uint8_t expected[64], out[36];
    for (unsigned i = 0; i < 128; ++i)
        samples[i] = (uint16_t)(i * 40503u);
    SHA256((const uint8_t *)samples, 128, expected);
    SHA256((const uint8_t *)(samples + 64), 128, expected + 32);
    out[35] = 0x55;
    CHECK(od_tlsr_random(out, 35));
    CHECK(stage == 0 && reads == 128 && out[35] == 0x55);
    CHECK(memcmp(out, expected, 35) == 0);
    CHECK(od_tlsr_random(out, 3));
    CHECK(stage == 0 && reads == 64 && memcmp(out, expected, 3) == 0);

    for (unsigned i = 64; i < 128; ++i)
        samples[i] = (uint16_t)((samples[i] & ~1u) | (i < 79));
    reject();
    for (unsigned i = 64; i < 128; ++i)
        samples[i] ^= 1;
    reject();
    for (unsigned i = 64; i < 128; ++i)
        samples[i] = (uint16_t)((i * 40503u) & 0x7fff);
    reject();
    for (unsigned i = 64; i < 128; ++i)
        samples[i] = i & 1 ? 0xffff : 0;
    reject();
    memset(samples + 64, 0, 128);
    reject();
    memset(samples, 0xff, sizeof samples);
    CHECK(!od_tlsr_random(out, 3));
    CHECK(stage == 0 && reads == 6);
    CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0);
    return 0;
}
