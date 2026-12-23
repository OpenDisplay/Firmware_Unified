/* od_om66_cpft.h -- the ADC calibration in the OM6626's factory CPFT sector.
 *
 * The ADC computes nothing useful until its gain and offset registers hold the factory values:
 * with them at zero every sample reads 0. The vendor's drv_cpft_uninit() (ROM library) loads
 * them, but it pairs with drv_cpft_init(), which also re-trims the PMU and, on a chip whose
 * eFuse asks for a customer licence check that fails, recurses until the stack is gone. So the
 * target reads the ADC part of the sector itself, with the offsets and flag bits that
 * drv_cpft_uninit() uses, and hands it to the driver.
 *
 * Sector at flash 0x3000, read-only to this firmware:
 *   +0    "CPFT"
 *   +4    CRC-16/CCITT (seed 0x5555) over [+6, +6 + len)
 *   +6    len (LE16)
 *   +8    flags: bit 2 per-gain table, bit 4 VBAT gain, bit 5 temperature table
 *   +0xF  packed eFuse-style gain error (14 bit), vos (15 bit), vos_temp (10 bit)
 *   +0x15 bit 2: VBG trim pair present
 *   +0x24 per-gain table (3 x {gain_error, vos, vos_temp}, LE16 each)
 *   +0x36 VBAT gain error (LE16)
 *   +0x38 VBG trims at 3.3 V (2 x LE16)
 *   +0x3C VBG trims and temperatures at 2.3 V / 3.3 V (4 x LE16)
 *
 * Plain C, no SDK header, so the host tests cover it. */
#ifndef OD_OM66_CPFT_H
#define OD_OM66_CPFT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define OD_OM66_CPFT_ADDR 0x3000u
#define OD_OM66_CPFT_READ 0x100u    /* bytes the target reads; a longer len is refused */

/* Each block as the bytes the SDK's packed drv_adc_*_t structs hold. */
struct od_om66_adc_cal {
    uint16_t efuse[3];              /* drv_adc_calib_t: gain_error, vos, vos_temp */
    bool has_flash;
    uint8_t flash[18];              /* drv_adc_flash_calib_t */
    bool has_vbat;
    uint8_t vbat[2];                /* drv_adc_flash_calib_ex_t */
    bool has_ex2;
    uint8_t ex2[4];                 /* drv_adc_flash_calib_ex_2_t */
    bool has_ex3;
    uint8_t ex3[8];                 /* drv_adc_flash_calib_ex_3_t */
};

static inline uint16_t od_om66_cpft_crc(const uint8_t *p, size_t n)
{
    uint16_t c = 0x5555u;

    while (n--) {
        c ^= (uint16_t)(*p++ << 8);
        for (unsigned i = 0; i < 8u; i++) {
            c = (c & 0x8000u) ? (uint16_t)((c << 1) ^ 0x1021u) : (uint16_t)(c << 1);
        }
    }
    return c;
}

/* Parse the first `n` bytes of the sector. false: not a valid CPFT sector, or its length does
 * not cover the blocks it flags; `out` is then undefined and the ADC stays uncalibrated. */
static inline bool od_om66_cpft_adc_cal(const uint8_t *s, size_t n, struct od_om66_adc_cal *out)
{
    size_t len;
    uint8_t flags;

    if (n < 8u || memcmp(s, "CPFT", 4) != 0) {
        return false;
    }
    len = (size_t)s[6] | ((size_t)s[7] << 8);
    if (6u + len > n || 6u + len < 0x44u) {
        return false;
    }
    if (od_om66_cpft_crc(&s[6], len) != (uint16_t)(s[4] | (s[5] << 8))) {
        return false;
    }

    memset(out, 0, sizeof *out);
    out->efuse[0] = (uint16_t)((s[0x0F] >> 1) | ((s[0x10] & 0x7Fu) << 7));
    out->efuse[1] = (uint16_t)((s[0x11] << 1) | (s[0x10] >> 7) | ((s[0x12] & 0x3Fu) << 9));
    out->efuse[2] = (uint16_t)((s[0x13] << 2) | (s[0x12] >> 6));

    flags = s[8];
    if ((flags & 0x04u) != 0u) {
        out->has_flash = true;
        memcpy(out->flash, &s[0x24], sizeof out->flash);
    }
    if ((flags & 0x10u) != 0u) {
        out->has_vbat = true;
        memcpy(out->vbat, &s[0x36], sizeof out->vbat);
    }
    if ((s[0x15] & 0x04u) != 0u) {
        out->has_ex2 = true;
        memcpy(out->ex2, &s[0x38], sizeof out->ex2);
    }
    if ((flags & 0x20u) != 0u) {
        out->has_ex3 = true;
        memcpy(out->ex3, &s[0x3C], sizeof out->ex3);
    }
    return true;
}

/* The PMU and radio trims the vendor's drv_cpft_init() (stock R30 runs it) takes from the
 * sector, with its offsets and bit fields:
 *   +8    flags: bit 0 ana_ldo valid, bit 1 KDCO tables and PLL bias valid
 *   +0xC  PMU word: trim_vref [3:0], pfd_ldo [5:4], pa_ldo [9:6], dig_ldo [13:10],
 *         dcdc_vout [18:14], vco_ldo [21:19], buff_ldo [24:22]
 *   +0x14 RC32M tune, used when +0x15 bit 0
 *   +0x20 RF word: ana_ldo [2:0], kdco_1m [8:3], kdco_2m [14:9], PLL bias [20:15], vco_cur [24:21]
 * -1 marks a field the sector does not set (the SDK then calibrates or keeps its default). */
struct od_om66_trim {
    int8_t trim_vref, pfd_ldo, pa_ldo, dig_ldo, dcdc_vout, vco_ldo, buff_ldo;
    int16_t rc32m;
    int8_t ana_ldo, vco_cur, kdco_lut_1m, kdco_lut_2m, con_bias_idac_pll;
};

static inline uint32_t od_om66_cpft_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline bool od_om66_cpft_trim(const uint8_t *s, size_t n, struct od_om66_trim *out)
{
    struct od_om66_adc_cal unused;
    uint32_t p, w;

    if (!od_om66_cpft_adc_cal(s, n, &unused)) {
        return false;
    }
    p = od_om66_cpft_le32(&s[0x0C]);
    w = od_om66_cpft_le32(&s[0x20]);
    out->trim_vref = (int8_t)(p & 0x0Fu);
    out->pfd_ldo = (int8_t)((p >> 4) & 0x03u);
    out->pa_ldo = (int8_t)((p >> 6) & 0x0Fu);
    out->dig_ldo = (int8_t)((p >> 10) & 0x0Fu);
    out->dcdc_vout = (int8_t)((p >> 14) & 0x1Fu);
    out->vco_ldo = (int8_t)((p >> 19) & 0x07u);
    out->buff_ldo = (int8_t)((p >> 22) & 0x07u);
    out->rc32m = (s[0x15] & 0x01u) != 0u ? (int16_t)s[0x14] : -1;
    out->ana_ldo = (s[8] & 0x01u) != 0u ? (int8_t)(w & 0x07u) : -1;
    out->vco_cur = (int8_t)((w >> 21) & 0x0Fu);
    if ((s[8] & 0x02u) != 0u) {
        out->kdco_lut_1m = (int8_t)((w >> 3) & 0x3Fu);
        out->kdco_lut_2m = (int8_t)((w >> 9) & 0x3Fu);
        out->con_bias_idac_pll = (int8_t)((w >> 15) & 0x3Fu);
    } else {
        out->kdco_lut_1m = out->kdco_lut_2m = out->con_bias_idac_pll = -1;
    }
    return true;
}

#endif
