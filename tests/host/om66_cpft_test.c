/* om66_cpft_test.c -- the ADC calibration and the PMU/radio trims from the OM6626's factory CPFT sector
 * (targets/onmicro-om6626/src/od_om66_cpft.h). The sector starts "CPFT", CRC16-CCITT (seed
 * 0x5555) at +4 over [len at +6 .. +6+len), flags at +8; the ADC blocks sit at fixed offsets. */
#include "od_om66_cpft.h"

#include <stdio.h>
#include <string.h>

static unsigned g_checks, g_failures;
#define CHECK(c)                                                                \
    do {                                                                        \
        ++g_checks;                                                             \
        if (!(c)) {                                                             \
            ++g_failures;                                                       \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                  \
        }                                                                       \
    } while (0)

/* The sector as read (OD_OM66_CPFT_READ bytes), plus room for a declared length that runs past
 * the read, so that case can carry a valid CRC and is refused for its length alone. */
static uint8_t s[OD_OM66_CPFT_READ + 16u];

/* Independent of the header: CRC-16/CCITT, MSB first, polynomial 0x1021, no final xor. */
static uint16_t ref_crc(const uint8_t *p, size_t n, uint16_t c)
{
    while (n--) {
        c ^= (uint16_t)(*p++ << 8);
        for (int i = 0; i < 8; i++) {
            c = (c & 0x8000u) ? (uint16_t)((c << 1) ^ 0x1021u) : (uint16_t)(c << 1);
        }
    }
    return c;
}

/* A sector whose flags are `flags` and whose byte +0x15 is `b15`, payload 0x62 bytes long. */
static void make(uint8_t flags, uint8_t b15)
{
    const uint16_t len = 0x62u;

    memset(s, 0xFF, sizeof s);
    memcpy(s, "CPFT", 4);
    s[6] = (uint8_t)len;
    s[7] = (uint8_t)(len >> 8);
    for (unsigned i = 8; i < 6u + len; i++) {
        s[i] = (uint8_t)(i * 7u + 3u);
    }
    s[8] = flags;
    s[0x15] = b15;
    const uint16_t crc = ref_crc(&s[6], len, 0x5555u);
    s[4] = (uint8_t)crc;
    s[5] = (uint8_t)(crc >> 8);
}

static void reseal(void)
{
    const uint16_t len = (uint16_t)(s[6] | (s[7] << 8));
    const uint16_t crc = ref_crc(&s[6], len, 0x5555u);
    s[4] = (uint8_t)crc;
    s[5] = (uint8_t)(crc >> 8);
}

int main(void)
{
    struct od_om66_adc_cal cal;

    /* Every block present: each comes from its own offset. */
    make(0x3Fu, 0x07u);
    CHECK(od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    CHECK(cal.has_flash && memcmp(cal.flash, &s[0x24], sizeof cal.flash) == 0);
    CHECK(cal.has_vbat && memcmp(cal.vbat, &s[0x36], sizeof cal.vbat) == 0);
    CHECK(cal.has_ex2 && memcmp(cal.ex2, &s[0x38], sizeof cal.ex2) == 0);
    CHECK(cal.has_ex3 && memcmp(cal.ex3, &s[0x3C], sizeof cal.ex3) == 0);

    /* The packed eFuse-style words at +0xF..+0x13: 14-bit gain, 15-bit vos, 10-bit vos_temp. */
    s[0x0F] = 0xA5u; s[0x10] = 0xC3u; s[0x11] = 0x5Au; s[0x12] = 0x96u; s[0x13] = 0x3Cu;
    reseal();
    CHECK(od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    CHECK(cal.efuse[0] == (uint16_t)((0xA5u >> 1) | ((0xC3u & 0x7Fu) << 7)));
    CHECK(cal.efuse[1] == (uint16_t)((0x5Au << 1) | (0xC3u >> 7) | ((0x96u & 0x3Fu) << 9)));
    CHECK(cal.efuse[2] == (uint16_t)((0x3Cu << 2) | (0x96u >> 6)));

    /* Each block only with its flag. */
    make(0x00u, 0x00u);
    CHECK(od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    CHECK(!cal.has_flash && !cal.has_vbat && !cal.has_ex2 && !cal.has_ex3);
    make(0x04u, 0x00u);
    CHECK(od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    CHECK(cal.has_flash && !cal.has_vbat && !cal.has_ex2 && !cal.has_ex3);
    make(0x10u, 0x00u);
    CHECK(od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    CHECK(!cal.has_flash && cal.has_vbat && !cal.has_ex2 && !cal.has_ex3);
    make(0x00u, 0x04u);
    CHECK(od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    CHECK(!cal.has_flash && !cal.has_vbat && cal.has_ex2 && !cal.has_ex3);
    make(0x20u, 0x00u);
    CHECK(od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    CHECK(!cal.has_flash && !cal.has_vbat && !cal.has_ex2 && cal.has_ex3);

    /* Not a CPFT sector: wrong magic, a CRC that does not match, a length past the read. */
    make(0x3Fu, 0x07u);
    s[0] = 'X';
    CHECK(!od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    make(0x3Fu, 0x07u);
    s[0x30] ^= 0x01u;
    CHECK(!od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    make(0x3Fu, 0x07u);
    s[6] = 0xFBu; /* len 0xFB: 6 + len is past the 0x100 bytes read */
    reseal();
    CHECK(!od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    make(0x3Fu, 0x07u);
    s[6] = 0x20u; /* len shorter than the blocks it flags */
    reseal();
    CHECK(!od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    memset(s, 0xFF, sizeof s); /* erased */
    CHECK(!od_om66_cpft_adc_cal(s, OD_OM66_CPFT_READ, &cal));
    make(0x3Fu, 0x07u);
    CHECK(!od_om66_cpft_adc_cal(s, 0x20u, &cal)); /* a read too short for the header's length */

    /* The PMU and radio trims: the PMU word at +0xC and the RF word at +0x20 (LE32), packed as
     * the vendor's drv_cpft_init() unpacks them. */
    {
        struct od_om66_trim tr;
        /* vref 9, pfd 2, pa 5, dig 6, dcdc 9, vco_ldo 6, buff 4 */
        const uint32_t pmu = 9u | (2u << 4) | (5u << 6) | (6u << 10) | (9u << 14) | (6u << 19) |
                             (4u << 22) | 0xFE000000u;
        /* ana 2, kdco 1M 15, kdco 2M 21, PLL bias 43, vco_cur 0 */
        const uint32_t rf = 2u | (15u << 3) | (21u << 9) | (43u << 15) | (0u << 21) | 0xFE000000u;

        make(0x3Fu, 0x07u);
        for (unsigned i = 0; i < 4u; i++) {
            s[0x0C + i] = (uint8_t)(pmu >> (8u * i));
            s[0x20 + i] = (uint8_t)(rf >> (8u * i));
        }
        s[0x14] = 0x58u;
        reseal();
        CHECK(od_om66_cpft_trim(s, OD_OM66_CPFT_READ, &tr));
        CHECK(tr.trim_vref == 9 && tr.pfd_ldo == 2 && tr.pa_ldo == 5 && tr.dig_ldo == 6);
        CHECK(tr.dcdc_vout == 9 && tr.vco_ldo == 6 && tr.buff_ldo == 4);
        CHECK(tr.rc32m == 0x58);
        CHECK(tr.ana_ldo == 2 && tr.vco_cur == 0);
        CHECK(tr.kdco_lut_1m == 15 && tr.kdco_lut_2m == 21 && tr.con_bias_idac_pll == 43);

        /* vco_cur sits in [24:21] */
        s[0x22] = (uint8_t)((s[0x22] & 0x1Fu) | (0x0Bu << 5));
        s[0x23] = (uint8_t)((s[0x23] & 0xFEu) | 0x01u);
        reseal();
        CHECK(od_om66_cpft_trim(s, OD_OM66_CPFT_READ, &tr) && tr.vco_cur == 0x0B);

        /* flags bit 0 clear: no ana_ldo; bit 1 clear: no KDCO/PLL bias; +0x15 bit 0 clear: no
         * RC32M tune. The rest still come through. */
        s[8] = 0x3Cu;
        s[0x15] = 0x06u;
        reseal();
        CHECK(od_om66_cpft_trim(s, OD_OM66_CPFT_READ, &tr));
        CHECK(tr.ana_ldo == -1 && tr.rc32m == -1);
        CHECK(tr.kdco_lut_1m == -1 && tr.kdco_lut_2m == -1 && tr.con_bias_idac_pll == -1);
        CHECK(tr.trim_vref == 9 && tr.dcdc_vout == 9);

        /* an invalid sector gives no trims */
        s[0x30] ^= 0x01u;
        CHECK(!od_om66_cpft_trim(s, OD_OM66_CPFT_READ, &tr));
        memset(s, 0xFF, sizeof s);
        CHECK(!od_om66_cpft_trim(s, OD_OM66_CPFT_READ, &tr));
    }

    printf("om66_cpft: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
