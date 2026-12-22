#include "od_boot_screen.h"
#include "od_boot_app.h"
#include "od_boot_payload.h"
#include "od_cfg_index.h"
#include "od_color.h"
#include "od_sec2_trace.h"
#include "qrcode/qrcode.h"
#include "boot_logo/logo_bitmap.h"
#include <stdio.h>
#include <string.h>

typedef struct { char c; uint8_t col[5]; } BootGlyph5x7;
static const BootGlyph5x7 BOOT_FONT5X7[] = {
    {' ', {0x00,0x00,0x00,0x00,0x00}}, {'!', {0x00,0x00,0x5F,0x00,0x00}},
    {'"', {0x00,0x07,0x00,0x07,0x00}}, {'#', {0x14,0x7F,0x14,0x7F,0x14}},
    {'%', {0x23,0x13,0x08,0x64,0x62}}, {'&', {0x36,0x49,0x55,0x22,0x50}},
    {'\'',{0x00,0x05,0x03,0x00,0x00}}, {'(', {0x00,0x1C,0x22,0x41,0x00}},
    {')', {0x00,0x41,0x22,0x1C,0x00}}, {'*', {0x14,0x08,0x3E,0x08,0x14}},
    {'+', {0x08,0x08,0x3E,0x08,0x08}}, {',', {0x00,0x50,0x30,0x00,0x00}},
    {'-', {0x08,0x08,0x08,0x08,0x08}}, {'.', {0x00,0x00,0x40,0x00,0x00}},
    {'/', {0x20,0x10,0x08,0x04,0x02}}, {'0', {0x3E,0x51,0x49,0x45,0x3E}},
    {'1', {0x00,0x42,0x7F,0x40,0x00}}, {'2', {0x62,0x51,0x49,0x49,0x46}},
    {'3', {0x22,0x49,0x49,0x49,0x36}}, {'4', {0x18,0x14,0x12,0x7F,0x10}},
    {'5', {0x2F,0x49,0x49,0x49,0x31}}, {'6', {0x3E,0x49,0x49,0x49,0x32}},
    {'7', {0x01,0x71,0x09,0x05,0x03}}, {'8', {0x36,0x49,0x49,0x49,0x36}},
    {'9', {0x26,0x49,0x49,0x49,0x3E}}, {':', {0x00,0x36,0x36,0x00,0x00}},
    {';', {0x00,0x56,0x36,0x00,0x00}}, {'<', {0x08,0x14,0x22,0x41,0x00}},
    {'=', {0x14,0x14,0x14,0x14,0x14}}, {'>', {0x00,0x41,0x22,0x14,0x08}},
    {'?', {0x02,0x01,0x51,0x09,0x06}}, {'@', {0x32,0x49,0x79,0x41,0x3E}},
    {'A', {0x7E,0x11,0x11,0x11,0x7E}}, {'B', {0x7F,0x49,0x49,0x49,0x36}},
    {'C', {0x3E,0x41,0x41,0x41,0x22}}, {'D', {0x7F,0x41,0x41,0x22,0x1C}},
    {'E', {0x7F,0x49,0x49,0x49,0x41}}, {'F', {0x7F,0x09,0x09,0x09,0x01}},
    {'G', {0x3E,0x41,0x49,0x49,0x7A}}, {'H', {0x7F,0x08,0x08,0x08,0x7F}},
    {'I', {0x00,0x41,0x7F,0x41,0x00}}, {'J', {0x20,0x40,0x40,0x3F,0x00}},
    {'K', {0x7F,0x08,0x14,0x22,0x41}}, {'L', {0x7F,0x40,0x40,0x40,0x40}},
    {'M', {0x7F,0x02,0x04,0x02,0x7F}}, {'N', {0x7F,0x02,0x0C,0x10,0x7F}},
    {'O', {0x3E,0x41,0x41,0x41,0x3E}}, {'P', {0x7F,0x09,0x09,0x09,0x06}},
    {'Q', {0x3E,0x41,0x51,0x21,0x5E}}, {'R', {0x7F,0x09,0x19,0x29,0x46}},
    {'S', {0x26,0x49,0x49,0x49,0x32}}, {'T', {0x01,0x01,0x7F,0x01,0x01}},
    {'U', {0x3F,0x40,0x40,0x40,0x3F}}, {'V', {0x07,0x18,0x20,0x18,0x07}},
    {'W', {0x3F,0x40,0x38,0x40,0x3F}}, {'X', {0x63,0x14,0x08,0x14,0x63}},
    {'Y', {0x07,0x08,0x70,0x08,0x07}}, {'Z', {0x61,0x51,0x49,0x45,0x43}},
    {'[', {0x00,0x7F,0x41,0x41,0x00}}, {'\\',{0x02,0x04,0x08,0x10,0x20}},
    {']', {0x00,0x41,0x41,0x7F,0x00}}, {'^', {0x04,0x02,0x01,0x02,0x04}},
    {'_', {0x40,0x40,0x40,0x40,0x40}}, {'`', {0x00,0x01,0x02,0x04,0x00}},
    {'a', {0x20,0x54,0x54,0x54,0x78}}, {'b', {0x7F,0x48,0x44,0x44,0x38}},
    {'c', {0x38,0x44,0x44,0x44,0x20}}, {'d', {0x38,0x44,0x44,0x48,0x7F}},
    {'e', {0x38,0x54,0x54,0x54,0x18}}, {'f', {0x08,0x7E,0x09,0x01,0x02}},
    {'g', {0x08,0x14,0x54,0x54,0x3C}}, {'h', {0x7F,0x08,0x04,0x04,0x78}},
    {'i', {0x00,0x44,0x7D,0x40,0x00}}, {'j', {0x20,0x40,0x44,0x3D,0x00}},
    {'k', {0x7F,0x10,0x28,0x44,0x00}}, {'l', {0x00,0x41,0x7F,0x40,0x00}},
    {'m', {0x7C,0x04,0x18,0x04,0x78}}, {'n', {0x7C,0x08,0x04,0x04,0x78}},
    {'o', {0x38,0x44,0x44,0x44,0x38}}, {'p', {0x7C,0x14,0x14,0x14,0x08}},
    {'q', {0x08,0x14,0x14,0x7C,0x40}}, {'r', {0x7C,0x08,0x04,0x04,0x08}},
    {'s', {0x48,0x54,0x54,0x54,0x20}}, {'t', {0x04,0x3F,0x44,0x40,0x20}},
    {'u', {0x3C,0x40,0x40,0x20,0x7C}}, {'v', {0x1C,0x20,0x40,0x20,0x1C}},
    {'w', {0x3C,0x40,0x30,0x40,0x3C}}, {'x', {0x44,0x28,0x10,0x28,0x44}},
    {'y', {0x0C,0x50,0x50,0x50,0x3C}}, {'z', {0x44,0x64,0x54,0x4C,0x44}},
    {'{', {0x00,0x08,0x36,0x41,0x00}}, {'|', {0x00,0x00,0x7F,0x00,0x00}},
    {'}', {0x00,0x41,0x36,0x08,0x00}}, {'~', {0x08,0x04,0x08,0x10,0x08}},
};

static const uint8_t* bootGlyph(char c) {
    for (unsigned i = 0; i < sizeof(BOOT_FONT5X7) / sizeof(BOOT_FONT5X7[0]); i++) {
        if (BOOT_FONT5X7[i].c == c) return BOOT_FONT5X7[i].col;
    }
    return BOOT_FONT5X7[0].col;
}

static inline void setBootPixelBlack(uint8_t* row, uint16_t x, int pitch, int bitsPerPixel, uint8_t colorScheme) {
    if (bitsPerPixel == 1) {
        int bytePos = x / 8;
        int bitPos = 7 - (x % 8);
        if (bytePos < pitch) row[bytePos] &= ~(1 << bitPos);
    } else if (bitsPerPixel == 2) {
        int bytePos = x / 4;
        int shift = 6 - ((x % 4) * 2);
        if (bytePos < pitch) row[bytePos] &= ~(0x03 << shift);
    } else {
        int bytePos = x / 2;
        if (bytePos < pitch) {
            if ((x % 2) == 0) row[bytePos] = (row[bytePos] & 0x0F);
            else row[bytePos] = (row[bytePos] & 0xF0);
        }
    }
    (void)colorScheme;
}

static inline void setBootPixelCode(uint8_t* row, uint16_t x, int pitch, int bitsPerPixel, uint8_t code) {
    if (bitsPerPixel == 1) {
        int bytePos = x / 8;
        int bitPos = 7 - (x % 8);
        if (bytePos < pitch) {
            if (code & 1) row[bytePos] |= (uint8_t)(1 << bitPos);
            else row[bytePos] &= (uint8_t)~(1 << bitPos);
        }
    } else if (bitsPerPixel == 2) {
        int bytePos = x / 4;
        int shift = 6 - ((x % 4) * 2);
        if (bytePos < pitch) {
            row[bytePos] &= (uint8_t)~(0x03 << shift);
            row[bytePos] |= (uint8_t)((code & 0x03) << shift);
        }
    } else {
        int bytePos = x / 2;
        if (bytePos < pitch) {
            if ((x % 2) == 0) row[bytePos] = (uint8_t)((row[bytePos] & 0x0F) | ((code & 0x0F) << 4));
            else row[bytePos] = (uint8_t)((row[bytePos] & 0xF0) | (code & 0x0F));
        }
    }
}

static bool bootTextPixelBlack(uint16_t lx, uint16_t ly,
                               uint16_t x0, uint16_t y0,
                               const char* s, uint8_t scale,
                               uint16_t w_log, int maxX) {
    if (!s || scale == 0) return false;
    uint16_t clipRight = w_log;
    if (maxX >= 0 && (uint16_t)maxX < clipRight) clipRight = (uint16_t)maxX;
    if (lx >= clipRight || lx < x0) return false;
    if (ly < y0 || ly >= (uint16_t)(y0 + 7u * scale)) return false;
    uint8_t gy = (uint8_t)((ly - y0) / scale);
    uint16_t cursor = x0;
    for (const char* p = s; *p; p++) {
        uint16_t charEnd  = (uint16_t)(cursor + 5u * scale);
        uint16_t nextCursor = (uint16_t)(cursor + 6u * scale);
        if (lx < nextCursor) {
            if (lx >= charEnd) return false;  // inter-character gap
            uint8_t col = (uint8_t)((lx - cursor) / scale);
            return ((bootGlyph(*p)[col] >> gy) & 1) != 0;
        }
        cursor = nextCursor;
    }
    return false;
}

static bool bootQrPixelBlack(uint16_t lx, uint16_t ly,
                              int qrX, int qrY, int qrPx, int modulePx,
                              uint8_t quiet, uint8_t qrSize, QRCode* qr) {
    if (qrX < 0 || lx < (uint16_t)qrX || lx >= (uint16_t)(qrX + qrPx)) return false;
    if (qrY < 0 || ly < (uint16_t)qrY || ly >= (uint16_t)(qrY + qrPx)) return false;
    int16_t mx = (int16_t)((lx - (uint16_t)qrX) / (uint16_t)modulePx) - (int16_t)quiet;
    int16_t my = (int16_t)((ly - (uint16_t)qrY) / (uint16_t)modulePx) - (int16_t)quiet;
    if (mx < 0 || my < 0 || mx >= (int16_t)qrSize || my >= (int16_t)qrSize) return false;
    return qrcode_getModule(qr, (uint8_t)mx, (uint8_t)my);
}

static bool bootLogoPixelBlack(uint16_t lx, uint16_t ly,
                               int logoX, int logoY,
                               const uint8_t* bmp, int bmpW, int bmpH, int stride,
                               int maxX) {
    if ((int)lx < logoX || (int)lx >= logoX + bmpW) return false;
    if ((int)lx >= maxX) return false;
    if ((int)ly < logoY || (int)ly >= logoY + bmpH) return false;
    int bx = (int)lx - logoX;
    int by = (int)ly - logoY;
    return (bmp[by * stride + bx / 8] >> (7 - (bx & 7))) & 1;
}

static uint16_t bootTextWidth(const char* s, uint8_t scale) {
    return (!s || scale == 0) ? 0 : (uint16_t)(strlen(s) * 6U * scale);
}

static const uint8_t kSchemeWhiteValue[] = {
    0xFF,  // 0: OD_COLOR_SCHEME_MONO — 1bpp, bit 1 = white
    0xFF,  // 1: OD_COLOR_SCHEME_BWR — 1bpp bitplane, all-ones = white plane
    0xFF,  // 2: OD_COLOR_SCHEME_BWY — 1bpp bitplane
    0x55,  // 3: OD_COLOR_SCHEME_BWRY — 2bpp, code 01b per pixel = white
    0x11,  // 4: OD_COLOR_SCHEME_BWGBRY — 4bpp Spectra6, nibble 1 = white
    0xFF,  // 5: OD_COLOR_SCHEME_GRAY4 — 2bpp gray, code 11b per pixel = white
    0xFF,  // 6: OD_COLOR_SCHEME_GRAY16 — 4bpp Seeed 16-gray, nibble 15 = white
    0xFF,  // 7: OD_COLOR_SCHEME_SEVEN_COLOR — currently rendered as a mono stub
};

unsigned od_boot_claim_row(const struct od_config *cfg, enum od_bc_panel_job job,
                           uint32_t code, uint16_t y, const struct od_boot_bufs *bufs)
{
    if (!cfg || !cfg->display_count || !bufs || !bufs->row) return 0;
    const uint16_t w = cfg->displays[0].pixel_width, h = cfg->displays[0].pixel_height;
    const uint8_t scheme = cfg->displays[0].color_scheme, rot = cfg->displays[0].rotation;
    if (scheme >= sizeof kSchemeWhiteValue) return 0;
    unsigned bits = od_boot_app_bits_per_pixel(scheme);
    if (bits != 1 && bits != 2 && bits != 4) return 0;
    const unsigned pitch = (w * bits + 7) / 8;
    const uint16_t width = rot & 1 ? h : w, height = rot & 1 ? w : h;
    if (pitch > bufs->row_len || y >= h || rot > 3 || width < 66 || height < 9 ||
        job < OD_BC_CLEAR || job > OD_BC_RESTORE_RETRY || code > 999999) return 0;
    uint8_t white = scheme == OD_COLOR_SCHEME_SEVEN_COLOR && bits == 4 ? 0x11 : kSchemeWhiteValue[scheme];
    memset(bufs->row, white, pitch);
    if (job == OD_BC_CLEAR) return pitch;
    char digits[] = "000 000";
    const char *text = "OpenDisplay";
    if (job == OD_BC_CODE) {
        for (int i = 6; i >= 0; --i) {
            if (i == 3) continue;
            digits[i] = (char)('0' + code % 10);
            code /= 10;
        }
        text = digits;
    }
    unsigned scale = width / bootTextWidth(text, 1);
    if (scale > height / 9u) scale = height / 9u;
    if (scale > 32) scale = 32;
    const uint16_t left = (width - bootTextWidth(text, scale)) / 2;
    const uint16_t top = (height - 7 * scale) / 2;
    for (uint16_t x = 0; x < w; ++x) {
        uint16_t lx = rot & 1 ? y : x, ly = rot & 1 ? x : y;
        if (rot >= 2) lx = width - 1 - lx;
        if (rot == 1 || rot == 2) ly = height - 1 - ly;
        if (bootTextPixelBlack(lx, ly, left, top, text, scale, width, -1))
            setBootPixelBlack(bufs->row, x, pitch, bits, scheme);
    }
    return pitch;
}

static int bootLineStep(int scale) {
    return scale * 10;
}

// Returns the swatch index [0, numSwatches) containing logical pixel (lx, ly), or -1 if none.
static inline int bootSwatchIndex(uint16_t lx, uint16_t ly,
                                   int swatchY0, int swatchY1,
                                   int swatchW, int numSwatches, uint16_t w_log) {
    if (numSwatches <= 0 || swatchW <= 0) return -1;
    if ((int)ly < swatchY0 || (int)ly >= swatchY1) return -1;
    if (lx >= w_log) return -1;
    int idx = (int)lx / swatchW;
    if (idx >= numSwatches) idx = numSwatches - 1;  // rightmost swatch absorbs remainder
    return idx;
}

// Returns true if (lx, ly) lies on the 1-pixel border of its swatch box.
static inline bool bootSwatchIsBorder(uint16_t lx, uint16_t ly,
                                       int swatchY0, int swatchY1,
                                       int swatchW, int numSwatches, uint16_t w_log) {
    int idx = bootSwatchIndex(lx, ly, swatchY0, swatchY1, swatchW, numSwatches, w_log);
    if (idx < 0) return false;
    int boxX0 = idx * swatchW;
    int boxX1 = (idx == numSwatches - 1) ? (int)w_log : (idx + 1) * swatchW;
    return ((int)lx == boxX0 || (int)lx == boxX1 - 1 ||
            (int)ly == swatchY0 || (int)ly == swatchY1 - 1);
}


static uint16_t bootMaxTextWidth(const char* const* lines, unsigned n, int scale) {
    uint16_t maxW = 0;
    for (unsigned i = 0; i < n; i++) {
        uint16_t tw = bootTextWidth(lines[i], (uint8_t)scale);
        if (tw > maxW) maxW = tw;
    }
    return maxW;
}

static void formatBootColorSchemeText(uint8_t scheme, char* out, uint16_t outSize) {
    if (!out || outSize == 0) return;
    switch (scheme) {
        case OD_COLOR_SCHEME_MONO:         snprintf(out, outSize, "BW"); break;
        case OD_COLOR_SCHEME_BWR:          snprintf(out, outSize, "BWR"); break;
        case OD_COLOR_SCHEME_BWY:          snprintf(out, outSize, "BWY"); break;
        case OD_COLOR_SCHEME_BWRY:         snprintf(out, outSize, "BWRY"); break;
        case OD_COLOR_SCHEME_BWGBRY:       snprintf(out, outSize, "6 color"); break;
        case OD_COLOR_SCHEME_GRAY4:        snprintf(out, outSize, "4 gray"); break;
        case OD_COLOR_SCHEME_GRAY16:       snprintf(out, outSize, "16 gray"); break;
        case OD_COLOR_SCHEME_SEVEN_COLOR:  snprintf(out, outSize, "7 color"); break;
        default:                   snprintf(out, outSize, "?"); break;
    }
}

// QR module pixel cap by panel size (qrModules=49 for v6 + quiet zone).
// 1872x1404: smaller text leaves more width for QR (~13 modules); height allows ~18.
static int bootQrModuleMax(uint16_t w, uint16_t h_full) {
    if (w >= 1872 && h_full >= 1404) return 18;
    if (w >= 1600 && h_full >= 1200) return 16;
    if (w >= 1200 && h_full >= 900)  return 12;
    if (w >= 800 && h_full >= 600)   return 8;
    if (w >= 800 && h_full >= 480)   return 7;
    if (w >= 600 && h_full >= 400 && h_full < 600) return 7;
    return 6;
}

// Max text scale for the middle zone (header/footer use their own logic).
static int bootMiddleScaleHi(uint16_t w_log, uint16_t h_log, bool useHighResLayout) {
    if (w_log >= 1600 && h_log >= 1200) return 10;
    if (w_log >= 800 && h_log >= 600) return 8;
    if (!useHighResLayout) return 2;
    if (h_log < 600) return (w_log >= 600) ? 3 : 2;
    return 6;
}

static int bootMiddlePad(int scale, uint16_t w_log, uint16_t h_log, bool useZoneLayout) {
    if (useZoneLayout && w_log < 800 && h_log >= 400 && h_log < 600) return 4 * scale;
    return 6 * scale;
}


// Returns the scale to draw at: `scale`, or the largest one that fits the line into the band with a
// space around each segment.
static int bootFooterLayoutSegs(const char* const* segs, int numSegs, int scale,
                                int bandLeft, int bandRight, int* xOut) {
    int textW = 0;   // at scale 1
    for (int i = 0; i < numSegs; i++) textW += (int)bootTextWidth(segs[i], 1);
    const int bandW = bandRight - bandLeft;
    if (textW * scale > bandW) scale = bandW / (textW + 6 * (numSegs + 1));
    const int gap = (bandW - textW * scale) / (numSegs + 1);
    int x = bandLeft + gap;
    for (int i = 0; i < numSegs; i++) {
        xOut[i] = x;
        x += (int)bootTextWidth(segs[i], (uint8_t)scale) + gap;
    }
    return scale;
}

static bool bootFooterTextPixelBlack(uint16_t lx, uint16_t ly, uint16_t footerInfoY,
                                     const char* const* segs, const int* segX, int numSegs,
                                     uint8_t scale, uint16_t w_log, int bandRight) {
    for (int i = 0; i < numSegs; i++) {
        if (bootTextPixelBlack(lx, ly, (uint16_t)segX[i], footerInfoY, segs[i], scale, w_log, bandRight)) {
            return true;
        }
    }
    return false;
}

static int bootHeaderLineGap(int manufScale) {
    int g = 4 * manufScale;
    return g < 4 ? 4 : g;
}

static int bootHeaderBlockH(const char* manuf, const char* model, int manufScale, int modelScale) {
    const int gap = bootHeaderLineGap(manufScale);
    if (manuf[0] && model[0]) return 7 * manufScale + gap + 7 * modelScale;
    if (manuf[0]) return 7 * manufScale;
    if (model[0]) return 7 * modelScale;
    return 0;
}

// Unused since bootPickHeaderScales switched to a direct formula instead of a search loop.
// Kept in case the search approach is revived.
// static bool bootHeaderTextFits(int headerH, const char* manuf, const char* model,
//                                int manufScale, int modelScale,
//                                int manufMaxW, int modelMaxW) {
//     const int blockH = bootHeaderBlockH(manuf, model, manufScale, modelScale);
//     if (blockH == 0) return true;
//     if (blockH > headerH - 8) return false;
//     if (manuf[0] && bootTextWidth(manuf, (uint8_t)manufScale) > (uint16_t)manufMaxW) return false;
//     if (model[0] && bootTextWidth(model, (uint8_t)modelScale) > (uint16_t)modelMaxW) return false;
//     return true;
// }

static void bootPickHeaderScales(int headerH, int headerMaxX, int pad,
                                 const char* manuf, const char* model,
                                 int* manufScaleOut, int* modelScaleOut) {
    *manufScaleOut = 1;
    *modelScaleOut = 1;
    if (!manuf[0] && !model[0]) return;

    const int availW = headerMaxX - pad;

    if (manuf[0] && model[0]) {
        int modelLen = (int)strlen(model);
        if (modelLen < 20) modelLen = 20;
        int modelS = availW / (modelLen * 6);
        if (modelS < 1) modelS = 1;
        int manufS = (modelS * 13 + 19) / 20;  // target: manuf scale = 65% of model scale, rounded up
        if (manufS < 1) manufS = 1;
        while (modelS > 1) {
            if (bootHeaderBlockH(manuf, model, manufS, modelS) <= headerH - 8) break;
            modelS--;
            manufS = (modelS * 13 + 19) / 20;  // target: manuf scale = 65% of model scale, rounded up
        }
        *manufScaleOut = manufS;
        *modelScaleOut = modelS;
        return;
    }

    if (model[0]) {
        int modelLen = (int)strlen(model);
        if (modelLen < 20) modelLen = 20;
        int modelS = availW / (modelLen * 6);
        if (modelS < 1) modelS = 1;
        while (modelS > 1 && bootHeaderBlockH("", model, 1, modelS) > headerH - 8) modelS--;
        *modelScaleOut = modelS;
        return;
    }

    int manufLen = (int)strlen(manuf);
    if (manufLen < 20) manufLen = 20;
    int manufS = availW / (manufLen * 6);
    if (manufS < 1) manufS = 1;
    while (manufS > 1 && bootHeaderBlockH(manuf, "", manufS, 1) > headerH - 8) manufS--;
    *manufScaleOut = manufS;
}

static bool bootLayoutFit(uint16_t w, uint16_t h, uint16_t h_full, int blockH, int pad, int qrModules, int* modulePxOut,
                          int* qrPxOut, bool* qrRightOut, int* qrXOut, int* qrYOut, int* availWOut,
                          int* textYOut, uint16_t maxTextW) {
    int textGap = pad;
    int sideGap = pad;
    int modulePx;
    int qrPx;
    int minDim = (int)((w < h) ? w : h);
    int moduleIdeal = (minDim - pad * 2) / qrModules;
    if (moduleIdeal < 1) moduleIdeal = 1;
    const int moduleMax = bootQrModuleMax(w, h_full);
    if (moduleIdeal > moduleMax) moduleIdeal = moduleMax;

    for (modulePx = moduleIdeal; modulePx >= 1; modulePx--) {
        qrPx = modulePx * qrModules;
        if (qrPx > (int)w - pad * 2) continue;
        // Landscape: text left, QR right — both vertically centered in the taller of the two
        if ((int)w >= pad * 2 + (int)maxTextW + sideGap + qrPx
            && (int)h >= pad * 2 + (blockH > qrPx ? blockH : qrPx)) {
            int availW = (int)w - pad * 2 - qrPx - sideGap;
            if ((int)maxTextW <= availW) {
                int combinedH = (blockH > qrPx) ? blockH : qrPx;
                int zoneY = ((int)h - combinedH) / 2;
                int qrX = (int)w - pad - qrPx;
                int qrY = zoneY;
                int textY = zoneY;
                if (blockH < qrPx) textY += (qrPx - blockH) / 2;
                else                qrY  += (blockH - qrPx) / 2;
                *modulePxOut = modulePx;
                *qrPxOut = qrPx;
                *qrRightOut = true;
                *qrXOut = qrX;
                *qrYOut = qrY;
                *availWOut = availW;
                *textYOut = textY;
                return true;
            }
        }
        // Portrait: text on top, QR below — both horizontally centered
        if ((int)w >= pad * 2 + (int)maxTextW && (int)h >= pad * 2 + blockH + textGap + qrPx) {
            int totalH = blockH + textGap + qrPx;
            int zoneY = ((int)h - totalH) / 2;
            *modulePxOut = modulePx;
            *qrPxOut = qrPx;
            *qrRightOut = false;
            *qrXOut = ((int)w - qrPx) / 2;
            *qrYOut = zoneY + blockH + textGap;
            *availWOut = (int)w - pad * 2;
            *textYOut = zoneY;
            return true;
        }
    }
    return false;
}

// 4-gray panels store each pixel's 2-bit code as two separate 1-bit controller
// planes (LSB -> PLANE_0, MSB -> PLANE_1) combined by the panel's gray LUT.
// De-interleave one bit of the packed 2bpp row into a 1bpp plane row (MSB-first)
// and stream it. planeRow scratch is separate so wide gray4 panels cannot overflow
// the 2bpp row buffer (pitch2bpp + planePitch can exceed 680 B).
/* The 2bpp row holds grey levels (0 black .. 3 white); levelToCode maps each to the panel's
 * 2-bit code (od_cfg_gray4_code_map) before the plane bit is taken. */
static void makeGray4PlaneRow(uint8_t *planeRow, const uint8_t* row2bpp,
                              int planePitch, uint16_t w, int bitSel, const uint8_t levelToCode[4]) {
    memset(planeRow, 0x00, planePitch);
    for (uint16_t x = 0; x < w; x++) {
        uint8_t level = (uint8_t)((row2bpp[x >> 2] >> (6 - ((x & 3) << 1))) & 0x03);
        uint8_t code = levelToCode[level];
        if ((code >> bitSel) & 0x01) planeRow[x >> 3] |= (uint8_t)(0x80 >> (x & 7));
    }
}

// Spectra 6 footer swatches: palette order black/white/yellow/red/blue/green →
// firmware nibbles 0,1,2,3,5,6 (4 unused). Same as py-opendisplay BWGBRY_MAP.
static const uint8_t kBwgbrySwatchCodes[] = {0, 1, 2, 3, 5, 6};

// 4-gray swatches are drawn as grey levels (0=black..3=white): a direct-2bpp sink takes levels,
// and the plane split maps them to panel codes (makeGray4PlaneRow).
static void bootGray4FillSwatchCodes(uint8_t out[4]) {
    for (int level = 0; level < 4; level++) {
        out[level] = (uint8_t)level;
    }
}

/* The layout the boot frame goes out in: the display's frame layout, or the linear one. The
 * renderer hands the walk rows packed at bpp, so a non-linear layout must pack at that depth. */
static bool bootLayout(const struct DisplayConfig *d, int bpp, od_color_frame_layout_t *L) {
    if (od_color_layout_is_linear(d)) {
        memset(L, 0, sizeof *L);
        L->parts = 1u;
        L->bits_per_pixel = (uint8_t)bpp;
        L->cell_bits = (uint8_t)bpp;
        L->part_width = d->pixel_width;
        L->part_stride = d->pixel_width;
        return true;
    }
    return od_color_frame_layout(d, d->color_scheme, L) == OD_COLOR_OK &&
           L->bits_per_pixel == (uint8_t)bpp;
}

static int bootWrite(void *ctx, uint16_t y, uint8_t part, const uint8_t *p, uint16_t n) {
    (void)ctx;
    return od_boot_app_write_row(y, part, p, n);
}

/* White as one code at bpp, from a scheme's packed white byte. */
static uint8_t bootWhiteCode(uint8_t whiteValue, int bpp) {
    return (uint8_t)((whiteValue >> (8 - bpp)) & ((1u << bpp) - 1u));
}

/* A plane that is all `code` (the BWR/BWY colour plane with no colour drawn). */
static bool bootConstPlane(uint8_t *row, int pitch, uint8_t fill, const od_color_frame_layout_t *L,
                           uint16_t w, uint16_t h, bool invert, uint8_t *scratch, size_t scratchLen) {
    od_frame_walk_t walk;
    uint16_t y, x0, x1;
    bool ok = od_frame_walk_init(&walk, L, w, h, (uint8_t)(fill & 1u), invert, scratch, scratchLen);

    while (ok && od_frame_walk_next(&walk, &y, &x0, &x1)) {
        memset(row, fill, (size_t)pitch);
        ok = od_frame_walk_emit(&walk, row, bootWrite, NULL);
    }
    return ok && od_frame_walk_finish(&walk, bootWrite, NULL);
}

bool od_boot_screen_render(const struct od_config *cfg,
                           bool partial_available,
                           const struct od_boot_bufs *bufs) {
    if (cfg == NULL || cfg->display_count == 0u || bufs == NULL ||
        bufs->row == NULL || bufs->qr == NULL) {
      return false;
    }
    const uint16_t w = cfg->displays[0].pixel_width;
    const uint16_t h = cfg->displays[0].pixel_height;
    const uint8_t rotation = cfg->displays[0].rotation; // 0=0°,1=90°,2=180°,3=270°
    const bool is90or270 = (rotation == 1 || rotation == 3);
    const uint16_t w_log = is90or270 ? h : w;  // logical (user-visible) width
    const uint16_t h_log = is90or270 ? w : h;  // logical (user-visible) height
    // Three-zone layout on medium+ screens only
    // Landscape: header 20% / middle 65% / footer 15% / footerInfo 4% (taken from footer)
    // Portrait:  header 15% / middle 73% / footer 12% / footerInfo 3% (taken from footer)
    const bool useZoneLayout = (w_log >= 400 && h_log >= 300);
    const bool useHighResLayout = useZoneLayout && (w_log >= 600 && h_log >= 400);
    const bool isLandscape = w_log > h_log;
    const int headerH  = useZoneLayout ? (int)h_log * (isLandscape ? 20 : 15) / 100 : 0;
    const int footerH  = useZoneLayout ? (int)h_log * (isLandscape ? 15 : 12) / 100 : 0;
    const int targetFooterInfoH = useZoneLayout ? (int)h_log * (isLandscape ? 4 : 3) / 100 : 0;
    int footerInfoScale = (targetFooterInfoH - 4) / 7;
    const int footerInfoH = footerInfoScale * 7 + 4;
    const int footerY0 = (int)h_log - footerH;
    const int middleH  = footerY0 - headerH;
    const uint8_t colorScheme = cfg->displays[0].color_scheme;
    if (colorScheme == OD_COLOR_SCHEME_GRAY8) {
        return false;
    }
    const bool useBitplanes = (colorScheme == OD_COLOR_SCHEME_BWR || colorScheme == OD_COLOR_SCHEME_BWY);
    const bool direct2bpp = od_boot_app_direct_2bpp();
    const int bitsPerPixel = od_boot_app_bits_per_pixel(colorScheme);
    if (bitsPerPixel != 1 && bitsPerPixel != 2 && bitsPerPixel != 4) {
        return false;
    }
    int pitch;
    if (bitsPerPixel == 4) pitch = (w + 1) / 2;
    else if (bitsPerPixel == 2) pitch = (w + 3) / 4;
    else pitch = (w + 7) / 8;
    uint8_t whiteValue = (colorScheme < sizeof(kSchemeWhiteValue))
        ? kSchemeWhiteValue[colorScheme]
        : 0xFF;
    /* 7-colour is 4bpp on the wire (ACeP white = code 1); only a 1bpp stub renders it as mono. */
    if (colorScheme == OD_COLOR_SCHEME_SEVEN_COLOR && bitsPerPixel == 4) whiteValue = 0x11;

    // Footer color swatches: one box per color the scheme can produce, 1px black border.
    const int footerPadTop = useZoneLayout ? 8 : 0;
    int swatchY0 = 0;
    const int swatchY1 = (int)h_log;
    int swatchH = 0;
    int swatchW = 0;
    char footerSchemeStr[16] = "";
    char footerResStr[16] = "";
    const char* footerSegs[6];
    int footerSegX[6] = {0};
    int numFooterSegs = 0;
    uint8_t swatchCode[16] = {0};
    bool    swatchIsColor[16] = {false};
    int     numSwatches = 0;
    if (useZoneLayout && footerH > footerPadTop + 20) {
        switch (colorScheme) {
            case OD_COLOR_SCHEME_MONO:
            case OD_COLOR_SCHEME_SEVEN_COLOR:
                swatchCode[0] = 0; swatchCode[1] = 1;
                numSwatches = 2;
                break;
            case OD_COLOR_SCHEME_BWR:
            case OD_COLOR_SCHEME_BWY:
                swatchCode[0] = 0; swatchIsColor[0] = false;
                swatchCode[1] = 1; swatchIsColor[1] = false;
                swatchCode[2] = 1; swatchIsColor[2] = true;  // red/yellow: PLANE_1 bit set
                numSwatches = 3;
                break;
            case OD_COLOR_SCHEME_BWRY:
                swatchCode[0] = 0; swatchCode[1] = 1; swatchCode[2] = 2; swatchCode[3] = 3;
                numSwatches = 4;
                break;
            case OD_COLOR_SCHEME_BWGBRY:
                for (int i = 0; i < 6; i++) swatchCode[i] = kBwgbrySwatchCodes[i];
                numSwatches = 6;
                break;
            case OD_COLOR_SCHEME_GRAY4:
                bootGray4FillSwatchCodes(swatchCode);
                numSwatches = 4;
                break;
            case OD_COLOR_SCHEME_GRAY16:
                for (int i = 0; i < 16; i++) swatchCode[i] = (uint8_t)i;
                numSwatches = 16;
                break;
            default:
                break;
        }
    }
    const bool colorSwatchPlane1 = useBitplanes && numSwatches > 0;

    char last6[7];
    const uint32_t last3 = od_boot_app_device_id24() & 0xFFFFFFu;
    snprintf(last6, sizeof(last6), "%06lX", (unsigned long)last3);

    char url[OD_BOOT_URL_SIZE];
    /* SECURITY_V2 10.7: od_boot_screen_key() is the whole policy; this renderer only spends it.
     * key[] is K_dev when SHOWN and zeros otherwise, so the key lines, the small-screen hex and
     * the QR payload all agree. It is wiped before anything else can return. */
    uint8_t key[OD_BOOT_KEY_SIZE];
    const enum od_boot_key_state keyState = od_boot_screen_key(key);
    char k1[24], k2[24];
    if (useZoneLayout) {
        od_boot_format_key_line("KEY1:", keyState, key, 8u, k1, sizeof(k1));
        od_boot_format_key_line("KEY2:", keyState, key + 8, 8u, k2, sizeof(k2));
    } else {
        char keyHex[OD_BOOT_KEY_HEX_SIZE];
        od_boot_format_key_display(keyState, key, keyHex);
        memcpy(k1, keyHex, 16);
        k1[16] = '\0';
        memcpy(k2, keyHex + 16, 16);
        k2[16] = '\0';
        memset(keyHex, 0, sizeof keyHex);
    }
    const bool urlOk = od_boot_url_build(cfg->displays[0].legacy_tag_type, last3,
                                         keyState == OD_BOOT_KEY_SHOWN ? key : NULL,
                                         cfg->manufacturer_data.manufacturer_id, url, sizeof(url));
#if OD_SEC2_TRACE_BUILD
    {
        char kt[48];
        const int ktLen = snprintf(kt, sizeof kt, "%s|%s", k1, k2);
        OD_SEC2_TRACE("NORMAL screen key: state=%u (0 NOT_SET 1 HIDDEN 2 SHOWN) zone=%u "
                      "key_fnv64=%08lx%08lx text_fnv64=%08lx%08lx text_len=%u lines=%u+%u "
                      "url_fnv64=%08lx%08lx url_len=%u tag=0x%04x mfr=0x%04x",
                      (unsigned)keyState, (unsigned)useZoneLayout,
                      OD_SEC2_TRACE_U64(od_sec2_trace_fnv64(key, sizeof key)),
                      OD_SEC2_TRACE_U64(od_sec2_trace_fnv64(kt, ktLen > 0 ? (size_t)ktLen : 0u)),
                      (unsigned)(ktLen > 0 ? ktLen : 0), (unsigned)strlen(k1), (unsigned)strlen(k2),
                      OD_SEC2_TRACE_U64(od_sec2_trace_fnv64(url, urlOk ? strlen(url) : 0u)),
                      (unsigned)(urlOk ? strlen(url) : 0u),
                      (unsigned)cfg->displays[0].legacy_tag_type,
                      (unsigned)cfg->manufacturer_data.manufacturer_id);
        memset(kt, 0, sizeof kt);
    }
#endif
    memset(key, 0, sizeof key);
    if (!urlOk) return false;

    QRCode qr;
    const uint8_t qrVersion = 6;
    uint16_t qrBufSize = qrcode_getBufferSize(qrVersion);
    if (qrBufSize == 0 || qrBufSize > bufs->qr_len) return false;
    if (qrcode_initText(&qr, bufs->qr, qrVersion, ECC_MEDIUM, url) != 0) return false;

    const uint8_t qrSize = qr.size;
    const uint8_t quiet = 4;
    const uint16_t qrModules = (uint16_t)(qrSize + 2 * quiet);

// ARRANGING THESE IN ORDER OF HOW THEY SHOW UP.
// ADDED HANDLING OF OPTIONAL EXTENDED DATA LINES FOR MANUFACTURER AND MODEL.
// IF NOT PRESENT, THEY WILL BE EMPTY STRINGS.
    char manufLine[32] = "";
    char modelLine[32] = "";
#if OD_CONFIG_WITH_DATA_EXTENDED
    if (cfg->data_extended_loaded) {
        snprintf(manufLine, sizeof(manufLine), "%s",
                 (const char *)cfg->data_extended.manufacturer_name);
        snprintf(modelLine, sizeof(modelLine), "%s",
                 (const char *)cfg->data_extended.model_name);
    }
#endif
    const char* domainLine = useZoneLayout ? "URL:  OpenDisplay.org" : "OpenDisplay.org";
    char nameLine[32];
    char fwLine[32];
    uint8_t fwMajor = 0, fwMinor = 0, fwPatch = 0;
    od_boot_app_firmware_version(&fwMajor, &fwMinor, &fwPatch);
    od_boot_format_fw_line(useZoneLayout, 'O', fwMajor, fwMinor, fwPatch, od_boot_app_build_id(),
                           fwLine, sizeof(fwLine));
    if (useZoneLayout) {
        snprintf(nameLine, sizeof(nameLine), "ID:   OD%s", last6);
    } else {
        snprintf(nameLine, sizeof(nameLine), "OD%s", last6);
    }

    char vStr[8] = "";
    char tStr[8] = "";
    if (useZoneLayout) {
        float batV = od_boot_app_battery_volts();
        float chipT = od_boot_app_chip_temp_c();
        if (batV >= 0.0f) snprintf(vStr, sizeof(vStr), "%.2fV", (double)batV);
        else snprintf(vStr, sizeof(vStr), "--V");
        if (chipT > -900.0f) snprintf(tStr, sizeof(tStr), "%.1fC", (double)chipT);
        else snprintf(tStr, sizeof(tStr), "--C");
    }

    int middleScaleText = 1;
    int pad = 6;
    int fwKey1Gap = 0;
    int modulePx = 1;
    int qrPx = (int)qrModules;
    bool qrRight = false;
    int qrX = 0;
    int qrY = 0;
    int availW = (int)w_log;
    int textY = 0;
    const bool ultraHiResPanel = useZoneLayout && (w_log >= 1872 && h_log >= 1404);
    {
        const char* bootLinesFull[] = {
            domainLine, nameLine, fwLine, k1, k2,
        };
        const char* bootLinesReduced[] = {
            domainLine, nameLine, fwLine, k1, k2,
        };
        const unsigned numBootLines = useZoneLayout ? 5u : 5u;
        const char* const* bootLines = useZoneLayout ? bootLinesFull : bootLinesReduced;
        uint16_t maxTextW;
        bool layoutOk = false;
        int tryScale;
        fwKey1Gap = 0;

        const int scaleHi = bootMiddleScaleHi(w_log, h_log, useHighResLayout);
        for (tryScale = useZoneLayout ? scaleHi : 1; tryScale >= 1 && !layoutOk; tryScale--) {
            middleScaleText = ultraHiResPanel ? (tryScale > 2 ? tryScale - 2 : 1) : tryScale;
            pad = bootMiddlePad(middleScaleText, w_log, h_log, useZoneLayout);
            fwKey1Gap = useZoneLayout ? middleScaleText * 6 : 0;
            maxTextW = bootMaxTextWidth(bootLines, numBootLines, middleScaleText);
            int contentH = useZoneLayout
                ? (4 * bootLineStep(middleScaleText) + fwKey1Gap + 7 * middleScaleText)
                : (((int)numBootLines - 1) * bootLineStep(middleScaleText) + 7 * middleScaleText);
            layoutOk = bootLayoutFit(w_log, (uint16_t)middleH, h_log, contentH, pad, (int)qrModules, &modulePx, &qrPx, &qrRight, &qrX,
                                     &qrY, &availW, &textY, maxTextW);
        }
        if (!layoutOk) {
            middleScaleText = 1;
            pad = bootMiddlePad(middleScaleText, w_log, h_log, useZoneLayout);
            fwKey1Gap = useZoneLayout ? middleScaleText * 6 : 0;
            modulePx = 1;
            qrPx = modulePx * (int)qrModules;
            qrRight = false;
            qrX = ((int)w_log - qrPx) / 2;
            int contentH = useZoneLayout
                ? (4 * bootLineStep(middleScaleText) + fwKey1Gap + 7 * middleScaleText)
                : (((int)numBootLines - 1) * bootLineStep(middleScaleText) + 7 * middleScaleText);
            int totalH = contentH + pad + qrPx;
            int zoneY = (middleH - totalH) / 2;
            if (zoneY < pad) zoneY = pad;
            if (zoneY + totalH > middleH - pad) zoneY = middleH - pad - totalH;
            if (zoneY < pad) zoneY = pad;
            textY = zoneY;
            qrY = zoneY + contentH + pad;
            availW = (int)w_log - pad * 2;
        }
        // Translate layout coordinates into the middle zone
        qrY  += headerH;
        textY += headerH;
    }

    const int middleFwKey1Gap = useZoneLayout ? middleScaleText * 6 : 0;

    if (useZoneLayout && vStr[0] != '\0') {
        footerSegs[numFooterSegs++] = vStr;
        footerSegs[numFooterSegs++] = tStr;
        if (useHighResLayout) {
            formatBootColorSchemeText(colorScheme, footerSchemeStr, sizeof(footerSchemeStr));
            footerSegs[numFooterSegs++] = footerSchemeStr;
            if (partial_available && cfg->displays[0].partial_update_support) {
                footerSegs[numFooterSegs++] = "+Partial Refresh";
            }
            snprintf(footerResStr, sizeof(footerResStr), "%ux%u",
                     (unsigned)w_log, (unsigned)h_log);
            footerSegs[numFooterSegs++] = footerResStr;
        }
    }

    const int contentRightX = (int)w_log - pad;

    const int footerBandLeft = pad;
    const int footerBandRight = (int)w_log - pad;
    if (numFooterSegs > 0) {
        footerInfoScale = bootFooterLayoutSegs(footerSegs, numFooterSegs, footerInfoScale,
                                               footerBandLeft, footerBandRight, footerSegX);
    }
    swatchY0 = footerY0 + footerPadTop + (numFooterSegs > 0 ? footerInfoH : 0);
    swatchH = swatchY1 - swatchY0;
    if (numSwatches > 0 && swatchH > 2) {
        swatchW = (int)w_log / numSwatches;
    }

    int textOriginX = qrRight ? pad : ((int)w_log - availW) / 2;
    if (textOriginX < pad) textOriginX = pad;
    int textMaxX = (int)w_log;
    int domX   = textOriginX;
    int nameX  = textOriginX;
    int fwX    = textOriginX;
    int k1X    = textOriginX;
    int k2X    = textOriginX;

    int headerManufScale = 1;
    int headerModelScale = 1;
    int headerTextMaxX = (int)w_log - pad;
    int headerManufMaxX = (int)w_log;
    int headerModelMaxX = (int)w_log;
    int manufX = pad;
    int modelX = pad;
    uint16_t manufY = 0;
    uint16_t modelY = 0;

    const uint8_t* logoBmp = NULL;
    int logoW = 0, logoH = 0, logoStride = 0;
    int logoX = pad;
    int logoY = 8;
    if (useZoneLayout) {
#if OD_BOOT_LOGO_SIZES >= 2
        // Logo scale: largest size whose height fits in headerH-16 and width is under 30% of logical width.
        const int maxLogoH = headerH - 16;
        const int maxLogoW = w_log * 3 / 10;
        int logoScale = 1;
#endif
#if OD_BOOT_LOGO_SIZES >= 3
        if (BOOT_LOGO_H_S3 <= maxLogoH && BOOT_LOGO_W_S3 < maxLogoW) logoScale = 3;
        else
#endif
#if OD_BOOT_LOGO_SIZES >= 2
        if (BOOT_LOGO_H_S2 <= maxLogoH && BOOT_LOGO_W_S2 < maxLogoW) logoScale = 2;
#endif
#if OD_BOOT_LOGO_SIZES >= 3
        if (logoScale >= 3) {
            logoBmp = BOOT_LOGO_BITMAP_S3; logoW = BOOT_LOGO_W_S3;
            logoH = BOOT_LOGO_H_S3; logoStride = BOOT_LOGO_STRIDE_S3;
        } else
#endif
#if OD_BOOT_LOGO_SIZES >= 2
        if (logoScale >= 2) {
            logoBmp = BOOT_LOGO_BITMAP_S2; logoW = BOOT_LOGO_W_S2;
            logoH = BOOT_LOGO_H_S2; logoStride = BOOT_LOGO_STRIDE_S2;
        } else
#endif
        {
            logoBmp = BOOT_LOGO_BITMAP_S1; logoW = BOOT_LOGO_W_S1;
            logoH = BOOT_LOGO_H_S1; logoStride = BOOT_LOGO_STRIDE_S1;
        }
        logoX = contentRightX - logoW;
        logoY = (headerH - logoH) / 2;
    }
    if (useZoneLayout && qrRight) {
        /* Keep full QR box (data + quiet on both sides). Using qrSize+quiet here
         * used to shift the code right by one quiet zone and clip the right edge. */
        qrX = contentRightX - qrPx;
        textMaxX = qrX - pad;
    }
    if (useZoneLayout) {
        headerTextMaxX = logoX - pad;
        if (manufLine[0] || modelLine[0]) {
            bootPickHeaderScales(headerH, headerTextMaxX, pad,
                                 manufLine, modelLine, &headerManufScale, &headerModelScale);
            headerManufMaxX = headerTextMaxX;
            headerModelMaxX = headerTextMaxX;
            const int headerGap = bootHeaderLineGap(headerManufScale);
            int headerBlockH = bootHeaderBlockH(manufLine, modelLine, headerManufScale, headerModelScale);
            const int headerBlockY0 = (headerH - headerBlockH) / 2;
            if (manufLine[0]) {
                manufY = (uint16_t)headerBlockY0;
                modelY = (uint16_t)(headerBlockY0 + 7 * headerManufScale + headerGap);
            } else {
                modelY = (uint16_t)headerBlockY0;
            }
        }
    }
    int textStartY = textY;
    const uint16_t footerInfoY = (uint16_t)(footerY0 + (footerPadTop + footerInfoH - 7 * footerInfoScale) / 2);

    uint8_t* row = bufs->row;
    // bb_epaper 4-gray (scheme 5) needs the packed 2bpp image split into two
    // 1-bit controller planes, so render the frame once per plane and
    // de-interleave. Every other scheme writes a single packed plane in one pass.
    const bool gray4Split = (colorScheme == OD_COLOR_SCHEME_GRAY4) && !direct2bpp;
    uint8_t gray4Codes[4] = {3, 1, 2, 0};
    if (gray4Split) {
        od_cfg_gray4_code_map(cfg->displays[0].instance_number, cfg->displays[0].panel_ic_type,
                              gray4Codes);
    }
    const int planePitch = (w + 7) / 8;
    const int planePasses = (gray4Split || colorSwatchPlane1) ? 2 : 1;
    const size_t rowRequired = (size_t)pitch + (gray4Split ? (size_t)planePitch : 0u);
    od_color_frame_layout_t layout;
    bool outputOk = true;
    if (rowRequired > bufs->row_len ||
        !bootLayout(&cfg->displays[0], (gray4Split || useBitplanes) ? 1 : bitsPerPixel, &layout)) {
        return false;
    }
    uint8_t *const scratch = bufs->row + rowRequired;
    const size_t scratchLen = bufs->row_len - rowRequired;
    if (od_boot_app_begin_frame(w, h, layout.parts) != 0) return false;
    {
      for (int pass = 0; pass < planePasses && outputOk; pass++) {
        const int bitSel = pass;  // pass 0 -> LSB/PLANE_0, pass 1 -> MSB/PLANE_1
        const int targetPlane = (gray4Split || colorSwatchPlane1)
            ? (pass == 0 ? OD_BOOT_PLANE_PRIMARY : OD_BOOT_PLANE_SECOND)
            : (useBitplanes ? OD_BOOT_PLANE_PRIMARY : od_boot_app_default_plane(colorScheme));
        const int ls = bootLineStep(middleScaleText);
        const uint16_t domY  = (uint16_t)textStartY;
        const uint16_t nameY = (uint16_t)(textStartY + ls);
        const uint16_t fwY   = (uint16_t)(textStartY + ls * 2);
        const uint16_t k1Y   = useZoneLayout
            ? (uint16_t)(fwY + ls + middleFwKey1Gap)
            : (uint16_t)(fwY + ls);
        const uint16_t k2Y   = (uint16_t)(k1Y + ls);
        const bool colorPlanePass = colorSwatchPlane1 && pass == 1;
        const int planeBpp = (gray4Split || useBitplanes) ? 1 : bitsPerPixel;
        od_frame_walk_t walk;
        uint16_t y_native, xFrom, xTo;
        if (od_boot_app_begin_plane(targetPlane) != 0 ||
            !od_frame_walk_init(&walk, &layout, w, h,
                                (colorPlanePass || gray4Split) ? 0u : bootWhiteCode(whiteValue, planeBpp),
                                ((layout.plane_invert >> pass) & 1u) != 0u, scratch, scratchLen)) {
            outputOk = false;
            break;
        }
        while (outputOk && od_frame_walk_next(&walk, &y_native, &xFrom, &xTo)) {
            memset(row, colorPlanePass ? 0x00 : whiteValue, pitch);
            for (uint16_t x_native = xFrom; x_native < xTo; x_native++) {
                // Map native pixel to logical (user-visible) coordinates
                uint16_t lx, ly;
                switch (rotation) {
                    case 1:  lx = y_native; ly = (uint16_t)(h_log - 1u - x_native); break; // 90° CW
                    case 2:  lx = (uint16_t)(w_log - 1u - x_native); ly = (uint16_t)(h_log - 1u - y_native); break; // 180°
                    case 3:  lx = (uint16_t)(w_log - 1u - y_native); ly = x_native; break; // 270° CW
                    default: lx = x_native; ly = y_native; break;
                }

                if (colorPlanePass) {
                    // BWR/BWY color plane: only colored swatch interiors get bit=1.
                    int si = bootSwatchIndex(lx, ly, swatchY0, swatchY1, swatchW, numSwatches, w_log);
                    bool isBorder = bootSwatchIsBorder(lx, ly, swatchY0, swatchY1, swatchW, numSwatches, w_log);
                    if (si >= 0 && !isBorder && swatchIsColor[si]) {
                        setBootPixelCode(row, x_native, pitch, 1, 1);
                    }
                    continue;
                }

                bool isSwatchBorder = bootSwatchIsBorder(lx, ly, swatchY0, swatchY1, swatchW, numSwatches, w_log);
                bool black =
                    isSwatchBorder ||
                    (useZoneLayout && (
                        ly == (uint16_t)headerH || ly == (uint16_t)(headerH + 1) ||
                        ly == (uint16_t)footerY0 || ly == (uint16_t)(footerY0 + 1))) ||
                    (useZoneLayout && manufLine[0] && bootTextPixelBlack(lx, ly, (uint16_t)manufX, manufY, manufLine, (uint8_t)headerManufScale, w_log, headerManufMaxX)) ||
                    (useZoneLayout && modelLine[0] && bootTextPixelBlack(lx, ly, (uint16_t)modelX, modelY, modelLine, (uint8_t)headerModelScale, w_log, headerModelMaxX)) ||
                    bootTextPixelBlack(lx, ly, (uint16_t)domX,   domY,   domainLine, (uint8_t)middleScaleText, w_log, textMaxX) ||
                    bootTextPixelBlack(lx, ly, (uint16_t)nameX,  nameY,  nameLine,   (uint8_t)middleScaleText, w_log, textMaxX) ||
                    bootTextPixelBlack(lx, ly, (uint16_t)fwX,    fwY,    fwLine,     (uint8_t)middleScaleText, w_log, textMaxX) ||
                    (numFooterSegs > 0 && bootFooterTextPixelBlack(lx, ly, footerInfoY, footerSegs, footerSegX,
                        numFooterSegs, (uint8_t)footerInfoScale, w_log, footerBandRight)) ||
                    bootTextPixelBlack(lx, ly, (uint16_t)k1X,    k1Y,    k1,         (uint8_t)middleScaleText, w_log, textMaxX) ||
                    bootTextPixelBlack(lx, ly, (uint16_t)k2X,    k2Y,    k2,         (uint8_t)middleScaleText, w_log, textMaxX) ||
                    bootQrPixelBlack(lx, ly, qrX, qrY, qrPx, modulePx, quiet, qrSize, &qr)
                    || (useZoneLayout && logoW > 0 && bootLogoPixelBlack(lx, ly, logoX, logoY, logoBmp, logoW, logoH, logoStride, (int)w_log))
                    ;
                if (black) {
                    setBootPixelBlack(row, x_native, pitch, bitsPerPixel, colorScheme);
                } else {
                    int si = bootSwatchIndex(lx, ly, swatchY0, swatchY1, swatchW, numSwatches, w_log);
                    if (si >= 0) setBootPixelCode(row, x_native, pitch, bitsPerPixel, swatchCode[si]);
                }
            }
            const uint8_t *out = row;
            if (gray4Split) {
                uint8_t *planeRow = row + pitch;
                makeGray4PlaneRow(planeRow, row, planePitch, w, bitSel, gray4Codes);
                out = planeRow;
            }
            if (!od_frame_walk_emit(&walk, out, bootWrite, NULL)) outputOk = false;
        }
        if (outputOk && !od_frame_walk_finish(&walk, bootWrite, NULL)) outputOk = false;
        if (od_boot_app_end_plane(targetPlane) != 0) outputOk = false;
      }

      if (useBitplanes && !colorSwatchPlane1 && outputOk) {
            if (od_boot_app_begin_plane(OD_BOOT_PLANE_SECOND) != 0 ||
                !bootConstPlane(row, pitch, 0x00, &layout, w, h,
                                (layout.plane_invert & OD_PLANE_INVERT_1) != 0u, scratch, scratchLen)) {
                outputOk = false;
            }
            if (od_boot_app_end_plane(OD_BOOT_PLANE_SECOND) != 0) outputOk = false;
        }
    }
    if (od_boot_app_end_frame() != 0) outputOk = false;
    return outputOk;
}

/* ------------------------------------------------- the setup screen family (7.8) --- */

#ifdef OD_IDENT_TARGET
#include "opendisplay_protocol.h"
#define OD_BOOT_SETUP_TARGET ((uint8_t)(OD_IDENT_TARGET))
#else
#define OD_BOOT_SETUP_TARGET 0u
#endif

struct setup_layout {
    int scale[OD_SETUP_LINES_MAX];
    int x[OD_SETUP_LINES_MAX];
    int y[OD_SETUP_LINES_MAX];
    bool show[OD_SETUP_LINES_MAX];
    bool qr;
    int qrX, qrY, qrPx, modulePx;
};

static int setupScaleOf(const struct od_setup_content *c, unsigned i, int s, int bigS)
{
    return (c->big != OD_SETUP_NO_BIG && i == c->big) ? bigS : s;
}

/* Height of the shown lines, and the widest of them. */
static void setupBlock(const struct od_setup_content *c, const bool *show, int s, int bigS,
                       int *hOut, uint16_t *wOut)
{
    int h = 0;
    int lastS = 0;
    uint16_t w = 0;

    for (unsigned i = 0; i < c->n; i++) {
        if (!show[i]) continue;
        const int si = setupScaleOf(c, i, s, bigS);
        const uint16_t tw = bootTextWidth(c->line[i], (uint8_t)si);
        h += bootLineStep(si);
        lastS = si;
        if (tw > w) w = tw;
    }
    if (lastS > 0) h -= 3 * lastS;   /* no gap under the last line */
    *hOut = h;
    *wOut = w;
}

static bool setupLayout(const struct od_setup_content *c, uint16_t w, uint16_t h, bool full,
                        uint16_t qrModules, bool warning, struct setup_layout *L)
{
    const int hi = full ? bootMiddleScaleHi(w, h, w >= 600 && h >= 400) : 1;
    bool show[OD_SETUP_LINES_MAX];
    int s;

    memset(L, 0, sizeof *L);
    for (unsigned i = 0; i < OD_SETUP_LINES_MAX; i++) show[i] = i < c->n;

    if (!full && c->qr && !warning) {
        /* Reduced layout: the QR at the largest module the panel allows, the text beside or
         * above it only where it still fits -- the QR wins. */
        const int minDim = (int)(w < h ? w : h);
        const int pad = 6;
        int modulePx = minDim / (int)qrModules;
        int blockH;
        uint16_t maxW;

        if (modulePx > bootQrModuleMax(w, h)) modulePx = bootQrModuleMax(w, h);
        if (modulePx < 1) return false;
        L->qr = true;
        L->modulePx = modulePx;
        L->qrPx = modulePx * (int)qrModules;
        setupBlock(c, show, 1, 1, &blockH, &maxW);
        if ((int)w - L->qrPx >= (int)maxW + 2 * pad && (int)h >= blockH + 2 * pad) {
            const int textW = (int)w - L->qrPx;
            int y = ((int)h - blockH) / 2;
            L->qrX = (int)w - L->qrPx;
            L->qrY = ((int)h - L->qrPx) / 2;
            for (unsigned i = 0; i < c->n; i++) {
                L->scale[i] = 1;
                L->x[i] = (textW - (int)bootTextWidth(c->line[i], 1)) / 2;
                L->y[i] = y;
                L->show[i] = true;
                y += bootLineStep(1);
            }
        } else if ((int)h - L->qrPx >= blockH + 2 * pad && (int)w >= (int)maxW + 2 * pad) {
            const int textH = (int)h - L->qrPx;
            int y = (textH - blockH) / 2;
            L->qrX = ((int)w - L->qrPx) / 2;
            L->qrY = (int)h - L->qrPx;
            for (unsigned i = 0; i < c->n; i++) {
                L->scale[i] = 1;
                L->x[i] = ((int)w - (int)bootTextWidth(c->line[i], 1)) / 2;
                L->y[i] = y;
                L->show[i] = true;
                y += bootLineStep(1);
            }
        } else {
            L->qrX = ((int)w - L->qrPx) / 2;
            L->qrY = ((int)h - L->qrPx) / 2;
        }
        return true;
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        for (s = hi; s >= 1; s--) {
            const int pad = (warning ? 4 : 6) * s;
            int bigS = s;
            int blockH;
            uint16_t maxW;

            if (c->big != OD_SETUP_NO_BIG) {
                /* the code digits at the largest scale the width and a third of the height allow */
                const int byW = ((int)w - 2 * pad) / (int)(6u * strlen(c->line[c->big]));
                const int byH = (int)h / 30;
                bigS = byW < byH ? byW : byH;
                if (bigS > 4 * s) bigS = 4 * s;
                if (bigS < s) bigS = s;
            }
            setupBlock(c, show, s, bigS, &blockH, &maxW);
            if (c->qr) {
                int modulePx, qrPx, qrX, qrY, availW, textY;
                bool qrRight;

                if (!bootLayoutFit(w, h, h, blockH, pad, (int)qrModules, &modulePx, &qrPx, &qrRight,
                                   &qrX, &qrY, &availW, &textY, maxW)) {
                    continue;
                }
                L->qr = true;
                L->qrX = qrX;
                L->qrY = qrY;
                L->qrPx = qrPx;
                L->modulePx = modulePx;
                {
                    const int originX = qrRight ? pad : ((int)w - availW) / 2;
                    int y = textY;
                    for (unsigned i = 0; i < c->n; i++) {
                        if (!show[i]) continue;
                        const int si = setupScaleOf(c, i, s, bigS);
                        int x = originX + (availW - (int)bootTextWidth(c->line[i], (uint8_t)si)) / 2;
                        if (x < pad) x = pad;
                        L->scale[i] = si;
                        L->x[i] = x;
                        L->y[i] = y;
                        L->show[i] = true;
                        y += bootLineStep(si);
                    }
                }
                return true;
            }
            if ((int)maxW <= (int)w - 2 * pad && blockH <= (int)h - 2 * pad) {
                int y = ((int)h - blockH) / 2;
                for (unsigned i = 0; i < c->n; i++) {
                    if (!show[i]) continue;
                    const int si = setupScaleOf(c, i, s, bigS);
                    L->scale[i] = si;
                    L->x[i] = ((int)w - (int)bootTextWidth(c->line[i], (uint8_t)si)) / 2;
                    L->y[i] = y;
                    L->show[i] = true;
                    y += bootLineStep(si);
                }
                return true;
            }
        }
        if (warning) return false;
        /* Nothing fits: the QR wins on SETUP / RESET, the code on CODE. */
        for (unsigned i = 0; i < c->n; i++) {
            show[i] = (c->big != OD_SETUP_NO_BIG && i == c->big);
        }
        if (c->qr) {
            const int minDim = (int)(w < h ? w : h);
            int modulePx = minDim / (int)qrModules;
            if (modulePx < 1) return false;
            if (modulePx > bootQrModuleMax(w, h)) modulePx = bootQrModuleMax(w, h);
            L->qr = true;
            L->modulePx = modulePx;
            L->qrPx = modulePx * (int)qrModules;
            L->qrX = ((int)w - L->qrPx) / 2;
            L->qrY = ((int)h - L->qrPx) / 2;
            return true;
        }
    }
    return false;
}

bool od_boot_screen_render_setup(const struct od_config *cfg, enum od_setup_screen kind,
                                 uint32_t code, const struct od_boot_bufs *bufs)
{
    struct od_setup_content content;
    struct setup_layout L;
    QRCode qr;
    uint8_t fwMajor = 0, fwMinor = 0, fwPatch = 0;
    const uint8_t quiet = 4;

    if (cfg == NULL || cfg->display_count == 0u || bufs == NULL ||
        bufs->row == NULL || bufs->qr == NULL) {
        return false;
    }
    const uint16_t w = cfg->displays[0].pixel_width;
    const uint16_t h = cfg->displays[0].pixel_height;
    const uint8_t rotation = cfg->displays[0].rotation;
    const bool is90or270 = (rotation == 1 || rotation == 3);
    const uint16_t w_log = is90or270 ? h : w;
    const uint16_t h_log = is90or270 ? w : h;
    const bool full = (w_log >= 400 && h_log >= 300);
    const uint8_t colorScheme = cfg->displays[0].color_scheme;
    if (colorScheme == OD_COLOR_SCHEME_GRAY8 || w == 0u || h == 0u) {
        return false;
    }
    const bool useBitplanes = (colorScheme == OD_COLOR_SCHEME_BWR || colorScheme == OD_COLOR_SCHEME_BWY);
    const bool direct2bpp = od_boot_app_direct_2bpp();
    const int bitsPerPixel = od_boot_app_bits_per_pixel(colorScheme);
    if (bitsPerPixel != 1 && bitsPerPixel != 2 && bitsPerPixel != 4) {
        return false;
    }
    const int pitch = bitsPerPixel == 4 ? (w + 1) / 2 : bitsPerPixel == 2 ? (w + 3) / 4 : (w + 7) / 8;
    uint8_t whiteValue = (colorScheme < sizeof(kSchemeWhiteValue)) ? kSchemeWhiteValue[colorScheme] : 0xFF;
    if (colorScheme == OD_COLOR_SCHEME_SEVEN_COLOR && bitsPerPixel == 4) whiteValue = 0x11;

    od_boot_app_firmware_version(&fwMajor, &fwMinor, &fwPatch);
    if (!od_setup_content_build(kind, full, code, od_boot_app_device_id24() & 0xFFFFFFu,
                                OD_BOOT_SETUP_TARGET, fwMajor, fwMinor, fwPatch,
                                cfg->manufacturer_data.simple_config_driver_index,
                                cfg->manufacturer_data.simple_config_display_index,
                                cfg->manufacturer_data.simple_config_power_index, &content)) {
        return false;
    }
    OD_SEC2_TRACE("setup screen kind=%u (1 SETUP 2 CODE 3 RESET) full=%u qr=%u url_len=%u url=%s",
                  (unsigned)kind, (unsigned)full, (unsigned)content.qr,
                  (unsigned)strlen(content.url), content.qr ? content.url : "-");
    uint16_t qrModules = 0;
    uint8_t qrSize = 0;
    if (content.qr) {
        const uint16_t qrBufSize = qrcode_getBufferSize(6);
        if (qrBufSize == 0 || qrBufSize > bufs->qr_len) return false;
        if (qrcode_initText(&qr, bufs->qr, 6, ECC_MEDIUM, content.url) != 0) return false;
        qrSize = qr.size;
        qrModules = (uint16_t)(qrSize + 2 * quiet);
    }
    const bool warning = kind == OD_SETUP_SCREEN_RESET && code != 0u;
    if (!setupLayout(&content, w_log, h_log, full, qrModules, warning, &L)) return false;

    uint8_t *row = bufs->row;
    const bool gray4Split = (colorScheme == OD_COLOR_SCHEME_GRAY4) && !direct2bpp;
    uint8_t gray4Codes[4] = {3, 1, 2, 0};
    if (gray4Split) {
        od_cfg_gray4_code_map(cfg->displays[0].instance_number, cfg->displays[0].panel_ic_type,
                              gray4Codes);
    }
    const int planePitch = (w + 7) / 8;
    const int planePasses = gray4Split ? 2 : 1;
    const size_t rowRequired = (size_t)pitch + (gray4Split ? (size_t)planePitch : 0u);
    od_color_frame_layout_t layout;
    bool outputOk = true;
    if (rowRequired > bufs->row_len ||
        !bootLayout(&cfg->displays[0], (gray4Split || useBitplanes) ? 1 : bitsPerPixel, &layout)) {
        return false;
    }
    uint8_t *const scratch = bufs->row + rowRequired;
    const size_t scratchLen = bufs->row_len - rowRequired;
    if (od_boot_app_begin_frame(w, h, layout.parts) != 0) return false;
    {
        for (int pass = 0; pass < planePasses && outputOk; pass++) {
            const int targetPlane = gray4Split
                ? (pass == 0 ? OD_BOOT_PLANE_PRIMARY : OD_BOOT_PLANE_SECOND)
                : (useBitplanes ? OD_BOOT_PLANE_PRIMARY : od_boot_app_default_plane(colorScheme));
            const int planeBpp = (gray4Split || useBitplanes) ? 1 : bitsPerPixel;
            od_frame_walk_t walk;
            uint16_t y_native, xFrom, xTo;
            if (od_boot_app_begin_plane(targetPlane) != 0 ||
                !od_frame_walk_init(&walk, &layout, w, h,
                                    gray4Split ? 0u : bootWhiteCode(whiteValue, planeBpp),
                                    ((layout.plane_invert >> pass) & 1u) != 0u, scratch, scratchLen)) {
                outputOk = false;
                break;
            }
            while (outputOk && od_frame_walk_next(&walk, &y_native, &xFrom, &xTo)) {
                memset(row, whiteValue, pitch);
                for (uint16_t x_native = xFrom; x_native < xTo; x_native++) {
                    uint16_t lx, ly;
                    switch (rotation) {
                        case 1:  lx = y_native; ly = (uint16_t)(h_log - 1u - x_native); break;
                        case 2:  lx = (uint16_t)(w_log - 1u - x_native); ly = (uint16_t)(h_log - 1u - y_native); break;
                        case 3:  lx = (uint16_t)(w_log - 1u - y_native); ly = x_native; break;
                        default: lx = x_native; ly = y_native; break;
                    }
                    bool black = L.qr && bootQrPixelBlack(lx, ly, L.qrX, L.qrY, L.qrPx, L.modulePx,
                                                          quiet, qrSize, &qr);
                    for (unsigned i = 0; i < content.n && !black; i++) {
                        black = L.show[i] &&
                                bootTextPixelBlack(lx, ly, (uint16_t)L.x[i], (uint16_t)L.y[i],
                                                   content.line[i], (uint8_t)L.scale[i], w_log, -1);
                    }
                    if (black) {
                        setBootPixelBlack(row, x_native, pitch, bitsPerPixel, colorScheme);
                    }
                }
                const uint8_t *out = row;
                if (gray4Split) {
                    uint8_t *planeRow = row + pitch;
                    makeGray4PlaneRow(planeRow, row, planePitch, w, pass, gray4Codes);
                    out = planeRow;
                }
                if (!od_frame_walk_emit(&walk, out, bootWrite, NULL)) outputOk = false;
            }
            if (outputOk && !od_frame_walk_finish(&walk, bootWrite, NULL)) outputOk = false;
            if (od_boot_app_end_plane(targetPlane) != 0) outputOk = false;
        }
        if (useBitplanes && outputOk) {
            if (od_boot_app_begin_plane(OD_BOOT_PLANE_SECOND) != 0 ||
                !bootConstPlane(row, pitch, 0x00, &layout, w, h,
                                (layout.plane_invert & OD_PLANE_INVERT_1) != 0u, scratch, scratchLen)) {
                outputOk = false;
            }
            if (od_boot_app_end_plane(OD_BOOT_PLANE_SECOND) != 0) outputOk = false;
        }
    }
    if (od_boot_app_end_frame() != 0) outputOk = false;
    return outputOk;
}
