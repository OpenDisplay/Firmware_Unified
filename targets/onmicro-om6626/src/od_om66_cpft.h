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

#endif
