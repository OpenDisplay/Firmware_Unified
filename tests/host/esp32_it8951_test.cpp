/* esp32_it8951_test -- targets/esp32-idf/src/display_it8951.cpp on host fakes (fake_esp32/).
 *
 * The driver keeps one DMA row buffer and no framebuffer: every frame, 1-bit or 16-gray, streams
 * into the controller row by row. These cases check:
 * - that the depth is chosen per stream, so one config serves 1-bit and 16-gray frames;
 * - that a short stream still loads a whole frame, padded white, and an overrun is refused;
 * - that the refresh sends the waveform it is given;
 * - that a geometry change never writes past an allocation (the fake heap keeps guard bytes);
 * - that a refresh timeout is reported and powers the controller down;
 * - that a failed init switches the board supply (EN) and controller supply (ITE_EN) off;
 * - on the IT8951 model (fake_it8951_*): that the first full refresh finds the record of the
 *   glass, that the load-state stream and the old plane of a partial write it so a waveform
 *   that draws against it does not ghost after a power cut, and that the driver reports the
 *   record lost whenever the controller loses its supply. */
#include "display_it8951.h"
#include "fake_esp32.h"

#include <stdio.h>
#include <string.h>

static unsigned g_checks;
static unsigned g_failures;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond);                \
        }                                                                        \
    } while (0)

enum { MOSI = 9, MISO = 8, SCLK = 7, CS = 10, BUSY = 13, RST = 12, EN = 11, ITE_EN = 21 };

static uint8_t g_data[8192];

static void panel(uint16_t w, uint16_t h, bool gray16, bool mirrored = true)
{
    od_it8951_set_layout(mirrored, 0u);
    od_it8951_set_panel(MOSI, MISO, SCLK, CS, BUSY, RST, EN, ITE_EN, w, h, gray16);
}

/* Init answers DEV_INFO with a plausible panel; afterwards every register reads 0 (LUT idle). */
static void begin(void)
{
    fake_esp32_rx_word = 0x0400u;
    od_it8951_epaper_begin();
    fake_esp32_rx_word = 0u;
}

static void power_cycle(void)
{
    od_it8951_sleep();
    od_it8951_mark_hw_deinitialized();
}

/* One config, both depths: a 1-bit frame then a 16-gray frame, each loaded whole. */
static void test_depth_per_stream(void)
{
    fake_esp32_reset();
    panel(64u, 8u, false);
    begin();
    CHECK(!od_it8951_init_failed());

    fake_esp32_log_clear();
    CHECK(od_it8951_stream_begin(false));          /* 8 B rows */
    memset(g_data, 0x00, 64u);
    CHECK(od_it8951_stream_write(g_data, 64u));
    od_it8951_refresh(OD_IT8951_WAVE_A2);
    CHECK(fake_esp32_bulk_bytes == 64u);
    CHECK(fake_esp32_last_dpy_mode() == (int)OD_IT8951_WAVE_A2);
    power_cycle();

    begin();                                       /* the controller is re-initialised */
    fake_esp32_log_clear();
    CHECK(od_it8951_stream_begin(true));           /* 32 B rows, same panel */
    memset(g_data, 0x0F, 256u);
    CHECK(od_it8951_stream_write(g_data, 256u));
    od_it8951_refresh(OD_IT8951_WAVE_GL16);
    CHECK(fake_esp32_bulk_bytes == 256u);
    CHECK(fake_esp32_last_dpy_mode() == (int)OD_IT8951_WAVE_GL16);
    CHECK(fake_esp32_guards_intact());
    power_cycle();
}

/* Rows the host did not send load white; a byte past the frame is refused. */
static void test_short_and_overrun(void)
{
    fake_esp32_reset();
    panel(64u, 8u, false, false);                  /* unmirrored: bytes keep their places */
    begin();

    fake_esp32_log_clear();
    CHECK(od_it8951_stream_begin(false));
    memset(g_data, 0x00, 65u);
    CHECK(od_it8951_stream_write(g_data, 12u));    /* one row and a half */
    od_it8951_refresh(OD_IT8951_WAVE_DU);
    CHECK(fake_esp32_bulk_bytes == 64u);
    CHECK(fake_esp32_bulk_first[0] == 0x00u && fake_esp32_bulk_first[11] == 0x00u);
    CHECK(fake_esp32_bulk_first[12] == 0xFFu && fake_esp32_bulk_first[63] == 0xFFu);

    CHECK(od_it8951_stream_begin(false));
    CHECK(od_it8951_stream_write(g_data, 64u));
    CHECK(!od_it8951_stream_write(g_data, 1u));
    CHECK(fake_esp32_guards_intact());
    power_cycle();
}

/* A mirrored 1-bit row is byte-reversed; an unmirrored one is bit-reversed per byte. */
static void test_mono_row_order(void)
{
    static const uint8_t row[8] = { 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x80u };

    fake_esp32_reset();
    panel(64u, 1u, false, true);
    begin();
    fake_esp32_log_clear();
    CHECK(od_it8951_stream_begin(false));
    CHECK(od_it8951_stream_write(row, sizeof row));
    od_it8951_refresh(OD_IT8951_WAVE_DU);
    CHECK(fake_esp32_bulk_first[0] == 0x80u && fake_esp32_bulk_first[7] == 0x01u);
    power_cycle();

    panel(64u, 1u, false, false);
    begin();
    fake_esp32_log_clear();
    CHECK(od_it8951_stream_begin(false));
    CHECK(od_it8951_stream_write(row, sizeof row));
    od_it8951_refresh(OD_IT8951_WAVE_DU);
    CHECK(fake_esp32_bulk_first[0] == 0x80u && fake_esp32_bulk_first[7] == 0x01u);
    CHECK(fake_esp32_bulk_first[1] == 0x40u);
    power_cycle();
}

/* 1-bit needs a width that is a multiple of 8; 16-gray does not. */
static void test_accepts(void)
{
    fake_esp32_reset();
    panel(540u, 960u, false);
    CHECK(!od_it8951_accepts(false, OD_IT8951_WAVE_DU));
    CHECK(od_it8951_accepts(true, OD_IT8951_WAVE_GC16));
    CHECK(!od_it8951_accepts(true, OD_IT8951_WAVE_MAX + 1u));
    begin();
    CHECK(!od_it8951_stream_begin(false));
    CHECK(od_it8951_stream_begin(true));
    power_cycle();
}

/* A config write grows the panel between transfers: the row buffer grows with it. */
static void test_growth(void)
{
    fake_esp32_reset();
    panel(800u, 600u, false);
    begin();
    CHECK(!od_it8951_init_failed());

    panel(1872u, 1404u, false);
    CHECK(od_it8951_stream_begin(true));
    memset(g_data, 0x5A, sizeof g_data);
    CHECK(od_it8951_stream_write(g_data, sizeof g_data));
    CHECK(fake_esp32_guards_intact());
    od_it8951_refresh(OD_IT8951_WAVE_GC16);
    CHECK(fake_esp32_guards_intact());
    power_cycle();
}

/* Boot rows at the set_panel depth, top to bottom; a row out of order is dropped. */
static void test_boot_rows(void)
{
    static uint8_t row[936];

    fake_esp32_reset();
    panel(1872u, 1404u, false);
    begin();
    memset(row, 0x00, sizeof row);
    fake_esp32_log_clear();
    for (uint16_t y = 0; y < 1404u; y++) {
        od_it8951_boot_write_row(y, row, 234u);
    }
    od_it8951_boot_write_row(5u, row, 234u);
    od_it8951_full_update();
    CHECK(fake_esp32_bulk_bytes == 234u * 1404u);
    CHECK(fake_esp32_last_dpy_mode() == (int)OD_IT8951_WAVE_GC16);
    CHECK(fake_esp32_guards_intact());
    power_cycle();
}

/* A refresh whose LUT never goes idle reports failed and powers the controller down; the next
 * frame re-initialises it and succeeds. */
static void test_refresh_timeout(void)
{
    fake_esp32_reset();
    panel(64u, 8u, false);
    begin();
    CHECK(od_it8951_stream_begin(false));
    memset(g_data, 0x00, 64u);
    CHECK(od_it8951_stream_write(g_data, 64u));
    fake_esp32_rx_word = 0x0001u;                  /* LUTAFSR stays busy */
    od_it8951_refresh(OD_IT8951_WAVE_DU);
    CHECK(!od_it8951_wait_refresh(30));
    CHECK(fake_esp32_pin_level(EN) == 0);
    CHECK(fake_esp32_pin_level(ITE_EN) == 0);

    begin();
    CHECK(od_it8951_stream_begin(false));
    CHECK(od_it8951_stream_write(g_data, 64u));
    od_it8951_refresh(OD_IT8951_WAVE_DU);
    CHECK(od_it8951_wait_refresh(30));
    power_cycle();
}

static void test_failed_init_powers_down(void)
{
    fake_esp32_reset();
    panel(1872u, 1404u, false);
    fake_esp32_rx_word = 0u;             /* DEV_INFO reads 0: no controller answering */
    od_it8951_epaper_begin();
    CHECK(od_it8951_init_failed());
    CHECK(fake_esp32_pin_level(EN) == 0);
    CHECK(fake_esp32_pin_level(ITE_EN) == 0);
    CHECK(fake_esp32_pin_level(CS) == 1);

    /* A transfer on the failed controller: the bytes are refused, not swallowed. */
    CHECK(!od_it8951_stream_begin(false));
    memset(g_data, 0x5A, 64u);
    CHECK(!od_it8951_stream_write(g_data, 64u));
    od_it8951_mark_hw_deinitialized();
}

/* ------------------------------------------------------------------ IT8951 model cases -- */

enum { MW = 64, MH = 8 };
static const uint32_t IMG_BUF = 0x2000u;
static uint8_t g_pic[MH][MW];       /* wire picture, gray 0..15 (mono: 0 or 15) */
static uint32_t g_seed = 7u;

static uint8_t rnd(void)
{
    g_seed = g_seed * 1103515245u + 12345u;
    return (uint8_t)(g_seed >> 16);
}

static void pic_random(bool mono)
{
    for (unsigned y = 0; y < MH; y++) {
        for (unsigned x = 0; x < MW; x++) {
            g_pic[y][x] = mono ? ((rnd() & 1u) ? 15u : 0u) : (uint8_t)(rnd() & 15u);
        }
    }
}

/* The wire frame: 16-gray high nibble first, 1-bit MSB first, 1 white. */
static size_t pic_pack(bool gray16, uint8_t *out)
{
    size_t n = 0u;

    for (unsigned y = 0; y < MH; y++) {
        for (unsigned x = 0; x < MW; x += gray16 ? 2u : 8u) {
            uint8_t b = 0u;

            if (gray16) {
                b = (uint8_t)((g_pic[y][x] << 4) | g_pic[y][x + 1u]);
            } else {
                for (unsigned k = 0; k < 8u; k++) {
                    b = (uint8_t)(b | ((g_pic[y][x + k] ? 1u : 0u) << (7u - k)));
                }
            }
            out[n++] = b;
        }
    }
    return n;
}

static bool glass_is_pic(bool mirrored)
{
    for (unsigned y = 0; y < MH; y++) {
        for (unsigned x = 0; x < MW; x++) {
            const uint16_t mx = (uint16_t)(mirrored ? MW - 1u - x : x);

            if (fake_it8951_glass(mx, (uint16_t)y) != (uint8_t)(g_pic[y][x] * 0x11u)) {
                return false;
            }
        }
    }
    return true;
}

static void model(bool gray16, uint32_t gap, bool mirrored = true)
{
    fake_esp32_reset();
    fake_it8951_enable(CS, EN, MW, MH, IMG_BUF, gap);
    panel(MW + 8u, MH, gray16, mirrored);           /* a fresh boot: no record offset yet */
    panel(MW, MH, gray16, mirrored);
    od_it8951_epaper_begin();
}

static bool draw(bool gray16, uint8_t waveform)
{
    const size_t n = pic_pack(gray16, g_data);

    if (!od_it8951_stream_begin(gray16) || !od_it8951_stream_write(g_data, (uint32_t)n)) {
        return false;
    }
    od_it8951_refresh(waveform);
    return od_it8951_wait_refresh(30);
}

static void cold(void)
{
    power_cycle();
    od_it8951_epaper_begin();
}

/* The first full refresh finds the record at an even gap, at either depth; an odd gap, which a
 * word burst cannot address row by row, leaves it unknown. */
static void test_state_calibration(void)
{
    static const uint32_t gaps[] = { 0u, 8u, 10u, 30u };

    for (unsigned d = 0; d < 2u; d++) {
        const bool gray16 = d != 0u;

        for (unsigned i = 0; i < sizeof gaps / sizeof gaps[0]; i++) {
            model(gray16, gaps[i]);
            CHECK(!od_it8951_init_failed());
            CHECK(!od_it8951_state_known() && !od_it8951_state_valid());
            pic_random(!gray16);
            CHECK(draw(gray16, OD_IT8951_WAVE_GC16));
            CHECK(od_it8951_state_known() && od_it8951_state_valid());
            CHECK(glass_is_pic(true));
            pic_random(!gray16);
            CHECK(draw(gray16, OD_IT8951_WAVE_DU));      /* warm: the record is right */
            CHECK(fake_it8951_ghosts == 0u && glass_is_pic(true));
            CHECK(fake_it8951_oob == 0u);
            power_cycle();
        }
    }
    model(true, 9u);
    pic_random(false);
    CHECK(draw(true, OD_IT8951_WAVE_GC16));
    CHECK(!od_it8951_state_known() && od_it8951_state_valid());
    CHECK(!od_it8951_state_begin(true));
    power_cycle();
}

/* A power cut loses the record: the model ghosts a cold DU. Loading the shown frame in load-state
 * mode first makes the same DU clean, and leaves the image buffer alone. */
static void test_load_state(void)
{
    static uint8_t shown[MH][MW];

    for (unsigned d = 0; d < 2u; d++) {
        const bool gray16 = d != 0u;

        model(gray16, 8u);
        pic_random(!gray16);
        CHECK(draw(gray16, OD_IT8951_WAVE_GC16));
        memcpy(shown, g_pic, sizeof shown);

        cold();
        CHECK(od_it8951_state_known() && !od_it8951_state_valid());
        pic_random(!gray16);
        CHECK(draw(gray16, OD_IT8951_WAVE_DU));
        CHECK(fake_it8951_ghosts == 1u);            /* the model sees the stale record */
        memcpy(shown, g_pic, sizeof shown);

        cold();
        memcpy(g_pic, shown, sizeof shown);
        {
            const size_t n = pic_pack(gray16, g_data);
            const unsigned refreshes = fake_it8951_refreshes;

            CHECK(od_it8951_state_begin(gray16));
            CHECK(od_it8951_stream_write(g_data, (uint32_t)n));
            CHECK(!od_it8951_stream_write(g_data, 1u));
            CHECK(od_it8951_state_commit());
            CHECK(od_it8951_state_valid());
            CHECK(fake_it8951_refreshes == refreshes);   /* nothing was drawn */
        }
        pic_random(!gray16);
        CHECK(draw(gray16, OD_IT8951_WAVE_DU));
        CHECK(fake_it8951_ghosts == 1u && glass_is_pic(true));
        CHECK(fake_it8951_oob == 0u && fake_esp32_guards_intact());

        /* A short load-state stream pads white. */
        cold();
        memset(g_pic, 15, sizeof g_pic);
        {
            const size_t n = pic_pack(gray16, g_data);

            CHECK(od_it8951_state_begin(gray16));
            CHECK(od_it8951_stream_write(g_data, (uint32_t)(n / 2u)));
            CHECK(od_it8951_state_commit());
        }
        /* the glass shows `shown`, not white: drawing against the padded record must ghost */
        pic_random(!gray16);
        CHECK(draw(gray16, OD_IT8951_WAVE_DU));
        CHECK(fake_it8951_ghosts == 2u);
        power_cycle();
    }
}

static void pack_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t *out, size_t *n)
{
    for (unsigned r = 0; r < h; r++) {
        for (unsigned c = 0; c < w; c += 8u) {
            uint8_t b = 0u;

            for (unsigned k = 0; k < 8u; k++) {
                b = (uint8_t)(b | ((g_pic[y + r][x + c + k] ? 1u : 0u) << (7u - k)));
            }
            out[(*n)++] = b;
        }
    }
}

/* 0x0076 on a cold controller: the old plane rebuilds the record under the rectangle, the new
 * plane goes to the image buffer at 8 bpp, and the rectangle alone refreshes with DU. */
static void test_partial(void)
{
    static uint8_t before[MH][MW];
    const uint16_t px = 16u, py = 2u, pw = 24u, ph = 5u;

    for (unsigned m = 0; m < 2u; m++) {
        const bool mirrored = m == 0u;
        size_t n = 0u;

        model(false, 8u, mirrored);
        pic_random(true);
        CHECK(draw(false, OD_IT8951_WAVE_GC16));
        memcpy(before, g_pic, sizeof before);
        cold();

        pack_rect(px, py, pw, ph, g_data, &n);                       /* old plane */
        for (unsigned y = py; y < py + ph; y++) {
            for (unsigned x = px; x < px + pw; x++) {
                g_pic[y][x] = (rnd() & 1u) ? 15u : 0u;
            }
        }
        pack_rect(px, py, pw, ph, g_data, &n);                       /* new plane */
        fake_esp32_log_clear();
        CHECK(od_it8951_partial_begin(px, py, pw, ph));
        CHECK(!od_it8951_partial_refresh());                         /* nothing streamed yet */
        CHECK(od_it8951_partial_begin(px, py, pw, ph));
        CHECK(od_it8951_stream_write(g_data, (uint32_t)n - 1u));
        CHECK(!od_it8951_partial_refresh());                         /* one byte short */
        CHECK(od_it8951_partial_begin(px, py, pw, ph));
        CHECK(od_it8951_stream_write(g_data, (uint32_t)n));
        CHECK(!od_it8951_stream_write(g_data, 1u));
        CHECK(od_it8951_partial_refresh());
        CHECK(fake_esp32_last_dpy_mode() == (int)OD_IT8951_WAVE_DU);
        CHECK(fake_it8951_ghosts == 0u);
        CHECK(glass_is_pic(mirrored));                               /* outside: untouched */
        CHECK(fake_it8951_oob == 0u && fake_esp32_guards_intact());

        /* An old plane that is not what the glass shows: the model ghosts. */
        n = 0u;
        memcpy(g_pic, before, sizeof before);
        pack_rect(px, py, pw, ph, g_data, &n);
        pack_rect(px, py, pw, ph, g_data, &n);
        CHECK(od_it8951_partial_begin(px, py, pw, ph));
        CHECK(od_it8951_stream_write(g_data, (uint32_t)n));
        CHECK(od_it8951_partial_refresh());
        CHECK(fake_it8951_ghosts == 1u);
        power_cycle();
    }

    /* Unaligned or out-of-panel rectangles are refused. */
    model(false, 8u);
    CHECK(!od_it8951_partial_begin(4u, 0u, 8u, 1u));
    CHECK(!od_it8951_partial_begin(0u, 0u, 12u, 1u));
    CHECK(!od_it8951_partial_begin(56u, 0u, 16u, 1u));
    CHECK(!od_it8951_partial_begin(0u, 7u, 8u, 2u));
    CHECK(!od_it8951_partial_begin(0u, 0u, 0u, 1u));
    power_cycle();

    /* No record found: the rectangle refreshes with GC16 and the old plane is dropped. */
    {
        size_t n = 0u;

        model(false, 9u);
        pic_random(true);
        CHECK(draw(false, OD_IT8951_WAVE_GC16));
        CHECK(!od_it8951_state_known());
        pack_rect(px, py, pw, ph, g_data, &n);
        pack_rect(px, py, pw, ph, g_data, &n);
        fake_esp32_log_clear();
        CHECK(od_it8951_partial_begin(px, py, pw, ph));
        CHECK(od_it8951_stream_write(g_data, (uint32_t)n));
        CHECK(od_it8951_partial_refresh());
        CHECK(fake_esp32_last_dpy_mode() == (int)OD_IT8951_WAVE_GC16);
        CHECK(fake_it8951_ghosts == 0u && fake_it8951_oob == 0u);
        power_cycle();
    }
}

static void pack_rect16(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t *out, size_t *n)
{
    for (unsigned r = 0; r < h; r++) {
        for (unsigned c = 0; c < w; c += 2u) {
            out[(*n)++] = (uint8_t)((g_pic[y + r][x + c] << 4) | g_pic[y + r][x + c + 1u]);
        }
    }
}

static void pic_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool mono)
{
    for (unsigned r = y; r < (unsigned)y + h; r++) {
        for (unsigned c = x; c < (unsigned)x + w; c++) {
            g_pic[r][c] = mono ? ((rnd() & 1u) ? 15u : 0u) : (uint8_t)(rnd() & 15u);
        }
    }
}

/* Drive-mode rectangles (no old plane): either depth on one glass, drawn with a differential
 * waveform against the record the last frame left, the rest of the glass untouched. */
static void test_rect(void)
{
    for (unsigned m = 0; m < 2u; m++) {
        const bool mirrored = m == 0u;
        size_t n = 0u;

        model(true, 8u, mirrored);
        pic_random(false);
        CHECK(draw(true, OD_IT8951_WAVE_GC16));

        pic_rect(6u, 1u, 10u, 3u, false);
        pack_rect16(6u, 1u, 10u, 3u, g_data, &n);
        fake_esp32_log_clear();
        CHECK(od_it8951_rect_begin(6u, 1u, 10u, 3u, true, false));
        CHECK(od_it8951_stream_write(g_data, (uint32_t)n));
        CHECK(!od_it8951_stream_write(g_data, 1u));
        od_it8951_refresh(OD_IT8951_WAVE_GL16);
        CHECK(od_it8951_wait_refresh(30));
        CHECK(fake_esp32_last_dpy_mode() == (int)OD_IT8951_WAVE_GL16);
        CHECK(fake_it8951_ghosts == 0u && glass_is_pic(mirrored));
        CHECK(od_it8951_state_valid());

        n = 0u;
        pic_rect(8u, 4u, 16u, 2u, true);
        pack_rect(8u, 4u, 16u, 2u, g_data, &n);
        CHECK(od_it8951_rect_begin(8u, 4u, 16u, 2u, false, false));
        CHECK(od_it8951_stream_write(g_data, (uint32_t)n));
        od_it8951_refresh(OD_IT8951_WAVE_DU);
        CHECK(od_it8951_wait_refresh(30));
        CHECK(fake_esp32_last_dpy_mode() == (int)OD_IT8951_WAVE_DU);
        CHECK(fake_it8951_ghosts == 0u && glass_is_pic(mirrored));
        CHECK(fake_it8951_oob == 0u && fake_esp32_guards_intact());

        /* A whole 16-gray frame after the rectangles still draws against a true record. */
        pic_random(false);
        CHECK(draw(true, OD_IT8951_WAVE_GL16));
        CHECK(fake_it8951_ghosts == 0u && glass_is_pic(mirrored));
        power_cycle();
    }

    /* Short streams do not refresh; alignment is per depth. */
    model(true, 8u);
    pic_random(false);
    CHECK(draw(true, OD_IT8951_WAVE_GC16));
    CHECK(od_it8951_rect_begin(2u, 0u, 4u, 1u, true, false));
    CHECK(od_it8951_stream_write(g_data, 1u));
    fake_esp32_log_clear();
    od_it8951_refresh(OD_IT8951_WAVE_GL16);
    CHECK(fake_esp32_last_dpy_mode() == -1);
    CHECK(!od_it8951_rect_begin(1u, 0u, 4u, 1u, true, false));
    CHECK(!od_it8951_rect_begin(0u, 0u, 3u, 1u, true, false));
    CHECK(!od_it8951_rect_begin(4u, 0u, 8u, 1u, false, false));
    CHECK(!od_it8951_rect_begin(60u, 0u, 6u, 1u, true, false));
    power_cycle();
}

/* The DPY_AREAs sent since the last log clear, as { x, y, w, h, mode }. Returns how many. */
static unsigned dpy_areas(uint16_t (*out)[5], unsigned cap)
{
    const uint32_t n = fake_esp32_word_count < FAKE_ESP32_WORDS_MAX ? fake_esp32_word_count
                                                                     : FAKE_ESP32_WORDS_MAX;
    unsigned found = 0u;

    for (uint32_t k = 0u; k + 12u <= n; k++) {
        if (fake_esp32_words[k] == 0x6000u && fake_esp32_words[k + 1u] == 0x0034u) {
            if (found < cap) {
                for (unsigned a = 0u; a < 5u; a++) {
                    out[found][a] = fake_esp32_words[k + 3u + 2u * a];
                }
            }
            found++;
        }
    }
    return found;
}

static bool in_rects(const uint16_t (*r)[4], unsigned count, unsigned x, unsigned y)
{
    for (unsigned i = 0; i < count; i++) {
        if (x >= r[i][0] && x < (unsigned)r[i][0] + r[i][2] && y >= r[i][1] &&
            y < (unsigned)r[i][1] + r[i][3]) {
            return true;
        }
    }
    return false;
}

/* A rectangle list at either depth, mirrored or not: each rectangle's rows land at its own place
 * in the image buffer, and the refresh sends one DPY_AREA per rectangle, in table order, with the
 * waveform. A stream that was started and abandoned first leaves the image buffer not matching
 * the glass, which is what makes the driver draw rectangle by rectangle. The image buffer outside
 * the rectangles is poisoned too: drawing any of it would show on the glass. */
static void test_rect_list(void)
{
    static const uint16_t gray[3][4] = { { 2u, 0u, 6u, 2u }, { 20u, 3u, 10u, 3u },
                                         { 40u, 7u, 24u, 1u } };
    static const uint16_t mono[2][4] = { { 8u, 0u, 8u, 2u }, { 24u, 4u, 16u, 3u } };

    for (unsigned c = 0; c < 4u; c++) {
        const bool gray16 = (c & 1u) == 0u;
        const bool mirrored = c < 2u;
        const uint16_t (*r)[4] = gray16 ? gray : mono;
        const unsigned count = gray16 ? 3u : 2u;
        uint16_t areas[4][5];
        size_t n = 0u;

        model(gray16, 8u, mirrored);
        pic_random(!gray16);
        CHECK(draw(gray16, OD_IT8951_WAVE_GC16));
        CHECK(od_it8951_rects_begin(r, (uint8_t)count, gray16));
        CHECK(od_it8951_stream_write(g_data, 1u));
        for (unsigned i = 0; i < count; i++) {
            pic_rect(r[i][0], r[i][1], r[i][2], r[i][3], !gray16);
            if (gray16) {
                pack_rect16(r[i][0], r[i][1], r[i][2], r[i][3], g_data, &n);
            } else {
                pack_rect(r[i][0], r[i][1], r[i][2], r[i][3], g_data, &n);
            }
        }
        CHECK(od_it8951_rects_begin(r, (uint8_t)count, gray16));
        /* Chunks that do not end on a row or a rectangle. */
        CHECK(od_it8951_stream_write(g_data, 3u));
        CHECK(od_it8951_stream_write(g_data + 3u, (uint32_t)n - 4u));
        CHECK(od_it8951_stream_write(g_data + n - 1u, 1u));
        CHECK(!od_it8951_stream_write(g_data, 1u));

        for (unsigned y = 0; y < MH; y++) {
            for (unsigned x = 0; x < MW; x++) {
                uint8_t *p = fake_it8951_mem(IMG_BUF + y * MW + (mirrored ? MW - 1u - x : x));

                if (in_rects(r, count, x, y)) {
                    CHECK(*p == (uint8_t)(g_pic[y][x] << 4));
                } else {
                    *p = (uint8_t)((15u - g_pic[y][x]) << 4);
                }
            }
        }
        fake_esp32_log_clear();
        od_it8951_refresh(OD_IT8951_WAVE_GL16);
        CHECK(od_it8951_wait_refresh(30));
        CHECK(dpy_areas(areas, 4u) == count);
        for (unsigned i = 0; i < count; i++) {
            const uint16_t mx = mirrored ? (uint16_t)(MW - r[i][0] - r[i][2]) : r[i][0];

            CHECK(areas[i][0] == mx && areas[i][1] == r[i][1] && areas[i][2] == r[i][2] &&
                  areas[i][3] == r[i][3] && areas[i][4] == OD_IT8951_WAVE_GL16);
        }
        CHECK(fake_it8951_ghosts == 0u && glass_is_pic(mirrored));
        CHECK(od_it8951_state_valid());
        CHECK(fake_it8951_oob == 0u && fake_esp32_guards_intact());
        power_cycle();
    }

    /* A clear waveform first, after an abandoned stream: two DPY_AREAs per rectangle. */
    {
        size_t n = 0u;

        model(true, 8u);
        pic_random(false);
        CHECK(draw(true, OD_IT8951_WAVE_GC16));
        CHECK(od_it8951_rects_begin(gray, 3u, true));
        for (unsigned i = 0; i < 3u; i++) {
            pic_rect(gray[i][0], gray[i][1], gray[i][2], gray[i][3], false);
            pack_rect16(gray[i][0], gray[i][1], gray[i][2], gray[i][3], g_data, &n);
        }
        CHECK(od_it8951_rects_begin(gray, 3u, true));
        CHECK(od_it8951_stream_write(g_data, (uint32_t)n));
        {
            const unsigned refreshes = fake_it8951_refreshes;

            od_it8951_refresh_then(OD_IT8951_WAVE_INIT, OD_IT8951_WAVE_GC16);
            CHECK(od_it8951_wait_refresh(30));
            CHECK(fake_it8951_refreshes == refreshes + 6u);
        }
        CHECK(glass_is_pic(true) && fake_it8951_oob == 0u);
        power_cycle();
    }

    /* A stream that stops inside a later rectangle draws nothing; a bad table is refused. */
    {
        static const uint16_t bad[2][4] = { { 2u, 0u, 6u, 2u }, { 3u, 3u, 10u, 3u } };
        static uint16_t many[OD_IT8951_RECTS_MAX + 1u][4];

        model(true, 8u);
        pic_random(false);
        CHECK(draw(true, OD_IT8951_WAVE_GC16));
        CHECK(od_it8951_rects_begin(gray, 3u, true));
        CHECK(od_it8951_stream_write(g_data, 6u + 5u));
        fake_esp32_log_clear();
        od_it8951_refresh(OD_IT8951_WAVE_GL16);
        CHECK(fake_esp32_last_dpy_mode() == -1);
        CHECK(!od_it8951_rects_begin(bad, 2u, true));
        CHECK(!od_it8951_rects_begin(gray, 0u, true));
        for (unsigned i = 0; i <= OD_IT8951_RECTS_MAX; i++) {
            many[i][0] = 0u; many[i][1] = 0u; many[i][2] = 2u; many[i][3] = 1u;
        }
        CHECK(!od_it8951_rects_begin(many, (uint8_t)(OD_IT8951_RECTS_MAX + 1u), true));
        CHECK(od_it8951_rects_begin(many, (uint8_t)OD_IT8951_RECTS_MAX, true));
        power_cycle();
    }
}

/* Streams new pixels into each rectangle of the list and refreshes it; returns how many
 * DPY_AREAs the refresh sent (0 if it failed). */
static unsigned draw_list(const uint16_t (*r)[4], unsigned count, bool gray16, uint8_t waveform,
                          uint16_t (*areas)[5])
{
    size_t n = 0u;

    for (unsigned i = 0; i < count; i++) {
        pic_rect(r[i][0], r[i][1], r[i][2], r[i][3], !gray16);
        if (gray16) {
            pack_rect16(r[i][0], r[i][1], r[i][2], r[i][3], g_data, &n);
        } else {
            pack_rect(r[i][0], r[i][1], r[i][2], r[i][3], g_data, &n);
        }
    }
    if (!od_it8951_rects_begin(r, (uint8_t)count, gray16) ||
        !od_it8951_stream_write(g_data, (uint32_t)n)) {
        return 0u;
    }
    fake_esp32_log_clear();
    od_it8951_refresh(waveform);
    return od_it8951_wait_refresh(30) ? dpy_areas(areas, 4u) : 0u;
}

/* While the image buffer holds the glass, a rectangle list is drawn with one DPY_AREA over the
 * rectangles' bounding box (mirrored like a rectangle), which leaves the buffer holding the glass
 * for the next list. After a 1-bit frame (packed, not an 8 bpp image) or a power cut without
 * PSRAM it is drawn rectangle by rectangle. */
static void test_rect_list_one_refresh(void)
{
    static const uint16_t gray[3][4] = { { 6u, 1u, 6u, 2u }, { 20u, 3u, 10u, 2u },
                                         { 34u, 5u, 8u, 1u } };
    static const uint16_t mono[2][4] = { { 8u, 0u, 8u, 2u }, { 32u, 4u, 16u, 3u } };
    uint16_t areas[4][5];

    for (unsigned m = 0; m < 2u; m++) {
        const bool mirrored = m == 0u;

        model(true, 8u, mirrored);
        pic_random(false);
        CHECK(draw(true, OD_IT8951_WAVE_GC16));
        for (unsigned k = 0; k < 2u; k++) {
            CHECK(draw_list(gray, 3u, true, OD_IT8951_WAVE_GL16, areas) == 1u);
            CHECK(areas[0][0] == (mirrored ? MW - 42u : 6u) && areas[0][1] == 1u &&
                  areas[0][2] == 36u && areas[0][3] == 5u &&
                  areas[0][4] == OD_IT8951_WAVE_GL16);
            CHECK(fake_it8951_ghosts == 0u && glass_is_pic(mirrored));
        }
        CHECK(fake_it8951_oob == 0u && fake_esp32_guards_intact());
        power_cycle();
    }

    model(false, 8u);
    pic_random(true);
    CHECK(draw(false, OD_IT8951_WAVE_GC16));
    CHECK(draw_list(mono, 2u, false, OD_IT8951_WAVE_DU, areas) == 2u);
    CHECK(fake_it8951_ghosts == 0u && glass_is_pic(true));
    power_cycle();

    model(true, 8u);
    fake_esp32_no_psram = true;
    pic_random(false);
    CHECK(draw(true, OD_IT8951_WAVE_GC16));
    cold();
    CHECK(draw_list(gray, 3u, true, OD_IT8951_WAVE_GC16, areas) == 3u);
    CHECK(glass_is_pic(true) && fake_it8951_oob == 0u);
    power_cycle();
}

/* A power cut loses the image buffer. The 16-gray copy of the glass reloads it, mirrored as a
 * frame is, so a list after the cut is still one DPY_AREA and the glass between the rectangles
 * keeps what it showed, including a rectangle drawn before the cut. A 1-bit frame or a
 * geometry change leaves no copy, and the list is drawn rectangle by rectangle. */
static void test_copy_reload(void)
{
    static const uint16_t gray[3][4] = { { 6u, 1u, 6u, 2u }, { 20u, 3u, 10u, 2u },
                                         { 34u, 5u, 8u, 1u } };
    static const uint16_t between[1][4] = { { 14u, 2u, 4u, 2u } };
    uint16_t areas[4][5];

    for (unsigned m = 0; m < 2u; m++) {
        const bool mirrored = m == 0u;

        model(true, 8u, mirrored);
        pic_random(false);
        CHECK(draw(true, OD_IT8951_WAVE_GC16));
        CHECK(draw_list(between, 1u, true, OD_IT8951_WAVE_GL16, areas) == 1u);
        cold();
        CHECK(draw_list(gray, 3u, true, OD_IT8951_WAVE_GC16, areas) == 1u);
        CHECK(areas[0][0] == (mirrored ? MW - 42u : 6u) && areas[0][1] == 1u &&
              areas[0][2] == 36u && areas[0][3] == 5u);
        for (unsigned y = 0; y < MH; y++) {
            for (unsigned x = 0; x < MW; x++) {
                const uint32_t mx = mirrored ? MW - 1u - x : x;

                CHECK(*fake_it8951_mem(IMG_BUF + y * MW + mx) == (uint8_t)(g_pic[y][x] << 4));
            }
        }
        CHECK(fake_it8951_ghosts == 0u && glass_is_pic(mirrored));
        CHECK(fake_it8951_oob == 0u && fake_esp32_guards_intact());
        power_cycle();
    }

    model(true, 8u);
    pic_random(false);
    CHECK(draw(true, OD_IT8951_WAVE_GC16));
    pic_random(true);
    CHECK(draw(false, OD_IT8951_WAVE_GC16));
    cold();
    CHECK(draw_list(gray, 3u, true, OD_IT8951_WAVE_GC16, areas) == 3u);
    CHECK(glass_is_pic(true));
    power_cycle();

    model(true, 8u);
    pic_random(false);
    CHECK(draw(true, OD_IT8951_WAVE_GC16));
    {
        const size_t blocks = fake_esp32_live_blocks();

        panel(MW + 8u, MH, true);
        CHECK(fake_esp32_live_blocks() == blocks - 1u);
    }
    panel(MW, MH, true);
    cold();
    CHECK(draw_list(gray, 3u, true, OD_IT8951_WAVE_GC16, areas) == 3u);
    CHECK(glass_is_pic(true) && fake_it8951_oob == 0u);
    power_cycle();
}

/* The record is valid only while the controller keeps its supply; a geometry change forgets
 * where it is. */
static void test_state_validity(void)
{
    model(true, 8u);
    pic_random(false);
    CHECK(draw(true, OD_IT8951_WAVE_GC16));
    CHECK(od_it8951_state_valid());
    od_it8951_sleep();
    CHECK(!od_it8951_state_valid() && od_it8951_state_known());
    od_it8951_epaper_begin();
    CHECK(!od_it8951_state_valid());
    od_it8951_mark_hw_deinitialized();
    CHECK(!od_it8951_state_valid());

    od_it8951_epaper_begin();
    pic_random(false);
    CHECK(draw(true, OD_IT8951_WAVE_GC16));
    panel(MW, MH, true);                              /* same geometry: kept */
    CHECK(od_it8951_state_known() && od_it8951_state_valid());
    panel(MW, MH - 1u, true);
    CHECK(!od_it8951_state_known() && !od_it8951_state_valid());
    power_cycle();
    fake_it8951_disable();
}

/* INIT then GC16: two refreshes of the one loaded frame, whole panel or rectangle. */
static void test_refresh_then(void)
{
    for (unsigned g = 0; g < 2u; g++) {
        const bool gray16 = g == 1u;
        unsigned before;
        size_t n;
        size_t rn = 0u;

        model(gray16, 8u);
        pic_random(!gray16);
        n = pic_pack(gray16, g_data);

        before = fake_it8951_refreshes;
        CHECK(od_it8951_stream_begin(gray16) && od_it8951_stream_write(g_data, (uint32_t)n));
        od_it8951_refresh_then(OD_IT8951_WAVE_INIT, OD_IT8951_WAVE_GC16);
        CHECK(od_it8951_wait_refresh(30));
        CHECK(fake_it8951_refreshes == before + 2u);
        CHECK(fake_esp32_last_dpy_mode() == (int)OD_IT8951_WAVE_GC16);
        CHECK(glass_is_pic(true) && od_it8951_state_valid());

        pic_rect(8u, 1u, 8u, 2u, !gray16);
        if (gray16) {
            pack_rect16(8u, 1u, 8u, 2u, g_data, &rn);
        } else {
            pack_rect(8u, 1u, 8u, 2u, g_data, &rn);
        }
        before = fake_it8951_refreshes;
        CHECK(od_it8951_rect_begin(8u, 1u, 8u, 2u, gray16, false));
        CHECK(od_it8951_stream_write(g_data, (uint32_t)rn));
        od_it8951_refresh_then(OD_IT8951_WAVE_INIT, OD_IT8951_WAVE_GC16);
        CHECK(od_it8951_wait_refresh(30));
        CHECK(fake_it8951_refreshes == before + 2u);
        CHECK(fake_esp32_last_dpy_mode() == (int)OD_IT8951_WAVE_GC16);
        CHECK(glass_is_pic(true) && fake_it8951_ghosts == 0u);
        CHECK(fake_it8951_oob == 0u && fake_esp32_guards_intact());
        power_cycle();
    }
}

/* A whole frame after a rectangle, the controller cut in between (screen_timeout 0). */
static void test_whole_after_rect_cold(void)
{
    for (unsigned c = 0; c < 2u; c++) {
        const uint8_t clear = c == 0u ? OD_IT8951_WAVE_NONE : OD_IT8951_WAVE_INIT;
        size_t n = 0u;

        model(true, 8u);
        pic_random(false);
        {
            const size_t m = pic_pack(true, g_data);

            CHECK(od_it8951_stream_begin(true) && od_it8951_stream_write(g_data, (uint32_t)m));
            od_it8951_refresh_then(OD_IT8951_WAVE_INIT, OD_IT8951_WAVE_GC16);
            CHECK(od_it8951_wait_refresh(30) && glass_is_pic(true));
        }
        cold();
        pic_random(false);
        CHECK(draw(true, OD_IT8951_WAVE_GC16));
        CHECK(glass_is_pic(true));
        cold();
        pic_rect(400u % MW, 1u, 8u, 2u, false);
        pack_rect16(400u % MW, 1u, 8u, 2u, g_data, &n);
        CHECK(od_it8951_rect_begin(400u % MW, 1u, 8u, 2u, true, false));
        CHECK(od_it8951_stream_write(g_data, (uint32_t)n));
        od_it8951_refresh_then(clear, OD_IT8951_WAVE_GC16);
        CHECK(od_it8951_wait_refresh(30));
        CHECK(glass_is_pic(true));
        cold();
        pic_random(false);
        CHECK(draw(true, OD_IT8951_WAVE_GC16));
        CHECK(glass_is_pic(true));
        CHECK(fake_it8951_oob == 0u);
        power_cycle();
    }
}

int main(void)
{
    test_depth_per_stream();
    test_short_and_overrun();
    test_mono_row_order();
    test_accepts();
    test_growth();
    test_boot_rows();
    test_refresh_timeout();
    test_failed_init_powers_down();
    test_state_calibration();
    test_load_state();
    test_partial();
    test_rect();
    test_rect_list();
    test_rect_list_one_refresh();
    test_copy_reload();
    test_refresh_then();
    test_whole_after_rect_cold();
    test_state_validity();
    printf("esp32_it8951: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
