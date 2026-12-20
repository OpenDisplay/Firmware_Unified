#if defined(OPENDISPLAY_FASTEPD)

#include "display_fastepd.h"
#include "od_controller_esp.h"
#include "display_service.h"
#include "od_log.h"
#include "structs.h"
/* No <Arduino.h>: this file never used one. Its only Arduino-shaped name -- the SPI object --
 * comes from the FastEPD vendor adapter below, which is permanent and deliberately not counted
 * by the arduino-free check in tools/check.sh. */
#include <SPI.h>
#include <string.h>
#include <FastEPD.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

extern struct od_config globalConfig;

// FastEPD's cached PCAL6416A write
extern void bbepPCALDigitalWrite(uint8_t pin, uint8_t value);
static void fastepd_inkplate_wakeup_off(void);

class OdFastEPD : public FASTEPD {
public:
    FASTEPDSTATE* state() { return &_state; }
};

// The controller description (0xB3 display_controller, read by
// od_controller_esp.cpp) -> FastEPD native parallel panel id, -1 if not a parallel panel.
// FastEPD owns the Inkplate bus/PMIC/IO-expanders internally.
static int fastepd_parallel_panel(void) {
    const struct od_controller_desc* c = od_controller_esp();
    if (c->cls != OD_CTRL_CLASS_PARALLEL) return -1;
    switch (c->parallel_panel) {
        case OD_CTRL_PARALLEL_INKPLATE5V2:   return BB_PANEL_INKPLATE5V2;
        case OD_CTRL_PARALLEL_INKPLATE10:    return BB_PANEL_INKPLATE10;
        case OD_CTRL_PARALLEL_M5PAPERS3:     return BB_PANEL_M5PAPERS3;
        default:                             return -1;
    }
}

static bool s_init_failed = false;

extern "C" bool fastepd_init_failed(void) {
    return s_init_failed;
}

static bool fastepd_panel_is_4gray(void);

static OdFastEPD g_epd;
static uint32_t s_direct_offset;
static bool s_hw_initialized = false;
static unsigned s_boot_rows;
/* The panel FastEPD's buffer was allocated for (fastepd_parallel_panel() value). FastEPD sizes
 * that buffer once, from the panel's native size, and cannot free or re-allocate it, so a
 * config that names another panel or another size takes a reboot. */
static int s_buf_panel = -2;

static uint16_t s_partial_x;
static uint16_t s_partial_y;
static uint16_t s_partial_w;
static uint16_t s_partial_h;
static uint32_t s_partial_plane_size;
static uint32_t s_partial_bytes_written;
static uint32_t s_partial_expected;

// True when the framebuffer is 4bpp (16-level gray): ED103TC2 gray or GRAY16.
static bool fastepd_panel_is_4gray(void) {
    if (globalConfig.display_count < 1) return false;
    const struct DisplayConfig& d = globalConfig.displays[0];
    if ((od_controller_esp()->flags & OD_CTRL_FLAG_GRAY16) != 0u) return true;
    return d.color_scheme == OD_COLOR_SCHEME_GRAY16;
}

// The pixel mode follows color_scheme, which a CONFIG_WRITE can change between transfers.
// FastEPD's mode is sticky per hardware init, so the warm paths re-assert it or incoming data
// is read at the previous config's depth.
static void fastepd_apply_mode(void) {
    if (!s_hw_initialized || !g_epd.currentBuffer()) return;
    const int want = fastepd_panel_is_4gray() ? BB_MODE_4BPP : BB_MODE_1BPP;
    if (g_epd.getMode() != want) {
        g_epd.setMode(want);
        g_epd.setPreviousMode((uint8_t)g_epd.getMode());
    }
}

// Every size below is FastEPD's native one, i.e. the size of the allocated buffer.
static unsigned row_pitch_bytes(void) {
    const unsigned w = (unsigned)g_epd.state()->native_width;
    return fastepd_panel_is_4gray() ? (w + 1u) / 2u : (w + 7u) / 8u;
}

static size_t fb_byte_size(void) {
    return (size_t)row_pitch_bytes() * (size_t)g_epd.state()->native_height;
}

// True when the config still describes the panel the buffer was allocated for. A mismatch is
// a config written since boot; it fails the display until a reboot re-allocates.
static bool fb_matches_config(void) {
    const FASTEPDSTATE* st = g_epd.state();
    if (globalConfig.display_count < 1) return false;
    const struct DisplayConfig& d = globalConfig.displays[0];
    return fastepd_parallel_panel() == s_buf_panel &&
           d.pixel_width == (uint32_t)st->native_width &&
           d.pixel_height == (uint32_t)st->native_height;
}

// The framebuffer, or NULL (and the driver marked failed) when the config no longer matches it.
static uint8_t* fb(void) {
    uint8_t* p = g_epd.currentBuffer();
    if (!p) return nullptr;
    if (!fb_matches_config()) {
        if (!s_init_failed) {
            od_log_error("fastepd: config is %ux%u panel %d, buffer is %dx%d panel %d; reboot to apply",
                         (unsigned)globalConfig.displays[0].pixel_width,
                         (unsigned)globalConfig.displays[0].pixel_height, fastepd_parallel_panel(),
                         g_epd.state()->native_width, g_epd.state()->native_height, s_buf_panel);
        }
        s_init_failed = true;
        return nullptr;
    }
    return p;
}

static void blit_1bpp_rect(uint8_t* dst, const uint8_t* src, uint32_t src_len,
                           uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                           uint32_t* io_offset) {
    if (!dst || !src || !io_offset) return;
    const unsigned panel_pitch = ((unsigned)g_epd.state()->native_width + 7u) / 8u;
    const unsigned rect_pitch = (w + 7u) / 8u;
    uint32_t off = *io_offset;
    uint32_t end = off + src_len;
    uint32_t src_i = 0;
    while (off < end && src_i < src_len) {
        uint32_t row = off / rect_pitch;
        uint32_t col = off % rect_pitch;
        if (row >= h) break;
        uint32_t chunk = rect_pitch - col;
        if (chunk > end - off) chunk = end - off;
        memcpy(dst + (size_t)(y + row) * panel_pitch + (x / 8u) + col, src + src_i, chunk);
        off += chunk;
        src_i += chunk;
    }
    *io_offset = off;
}

void fastepd_epaper_begin(void) {
    s_boot_rows = 0;
    s_init_failed = false;
    initOrRestoreWireForOpenDisplay();

    // Native parallel panels (Inkplate): initPanel() sets up the bus/PMIC and
    // allocates the buffers. Guard on currentBuffer() — initPanel() re-allocs
    // without freeing, so a warm re-init would leak; deInit() keeps the bus up.
    int parallel = fastepd_parallel_panel();
    if (parallel >= 0) {
        if (!g_epd.currentBuffer()) {
            int prc = g_epd.initPanel(parallel);
            if (prc != BBEP_SUCCESS || !g_epd.currentBuffer()) {
                s_init_failed = true;
                s_hw_initialized = false;
                return;
            }
            s_buf_panel = parallel;
            g_epd.setMode(fastepd_panel_is_4gray() ? BB_MODE_4BPP : BB_MODE_1BPP);
            g_epd.setPreviousMode((uint8_t)g_epd.getMode());
            if (!fb_matches_config()) {
                (void)fb();   // logs and marks the failure
                s_hw_initialized = false;
                return;
            }
        } else if (!fb_matches_config()) {
            (void)fb();
            s_hw_initialized = false;
            return;
        } else {
            g_epd.einkPower(1);
            s_hw_initialized = true;   // fastepd_apply_mode() requires it
            fastepd_apply_mode();
        }
        s_hw_initialized = true;
        return;
    }

    // Not a parallel panel FastEPD knows. IT8951 panels never come here (display_native.cpp),
    // so FastEPD's own IT8951 path is never used.
    od_log_error("fastepd: 0xB3 names no panel this driver knows");
    s_init_failed = true;
    s_hw_initialized = false;
}

// REFRESH_FULL: parallel panels flash-clear to flush ghosting. PaperS3 needs the
// library-default 10-pass clear: CLEAR_FAST's 8 passes leave residual banding there.
// Inkplates keep the faster clear they were tuned with.
static int fastepd_full_refresh_impl(void) {
    const int clear = (od_controller_esp()->parallel_panel == OD_CTRL_PARALLEL_M5PAPERS3)
                          ? CLEAR_SLOW
                          : CLEAR_FAST;
    return g_epd.fullUpdate(clear, true, NULL);
}

// FastEPD can overwrite its previous plane before the last row is accepted.
// After a failure only a successful full draw restores a usable baseline.
static bool s_refresh_failed;

static bool fastepd_refresh(bool fast) {
    if (!fb()) return false;
    extern bool bbep_dma_failed;
    bbep_dma_failed = false;
    const int rc = fast && !s_refresh_failed && !fastepd_panel_is_4gray()
                       ? g_epd.fastUpdate(true)
                       : fastepd_full_refresh_impl();
    /* FastEPD's final neutral row can still be queued when the update returns.
     * The vendor's transfer-complete ISR sets this after deasserting SPH. */
    extern volatile bool dma_is_done;
    while (!dma_is_done) vTaskDelay(1);
    s_refresh_failed = rc != BBEP_SUCCESS || bbep_dma_failed;
    if (s_refresh_failed) return false;
    g_epd.backupPlane();
    return true;
}

bool fastepd_setup_refresh(void) {
    return s_hw_initialized && s_boot_rows == (unsigned)g_epd.state()->native_height &&
           fastepd_refresh(false);
}

void fastepd_forget_setup(void) {
    uint8_t *p = fb();
    if (!p || !s_hw_initialized) return;
    memset(p, 0xff, fb_byte_size());
    g_epd.backupPlane();
    s_refresh_failed = true;  // No longer a baseline for a partial update.
}

void fastepd_full_update(void) {
    fastepd_refresh(false);
}

bool fastepd_wait_refresh(int timeout_sec) {
    (void)timeout_sec;
    return !s_init_failed && !s_refresh_failed;
}

void fastepd_sleep_after_refresh(void) {
    g_epd.einkPower(0);
    fastepd_inkplate_wakeup_off();
    g_epd.deInit();
}

void fastepd_boot_write_row(uint16_t y, const uint8_t* row, unsigned pitch) {
    uint8_t* p = fb();
    if (!p || !row || y >= (unsigned)g_epd.state()->native_height) return;
    unsigned rp = row_pitch_bytes();
    if (pitch < rp) return;
    memcpy(p + (size_t)y * rp, row, rp);
    if (y == s_boot_rows) ++s_boot_rows;
}

void fastepd_direct_write_reset(void) {
    if (!s_hw_initialized) {
        fastepd_epaper_begin();
    } else {
        g_epd.einkPower(1);
        fastepd_apply_mode();
    }
    s_direct_offset = 0;
    uint8_t* p = fb();
    if (p) {
        memset(p, 0xFF, fb_byte_size());
    }
}

bool fastepd_direct_write_chunk(const uint8_t* data, uint32_t len) {
    if (!data || len == 0) return true;
    uint8_t* base = fb();
    if (!base || s_init_failed || !s_hw_initialized) return false;
    size_t maxb = fb_byte_size();
    size_t room = (s_direct_offset < maxb) ? (maxb - s_direct_offset) : 0;
    size_t n = (len > room) ? room : (size_t)len;
    if (n) {
        memcpy(base + s_direct_offset, data, n);
        s_direct_offset += n;
    }
    return n == len;
}

void fastepd_direct_refresh(int refresh_mode) {
    fastepd_refresh(refresh_mode == 1);
}

// FastEPD's Inkplate einkPower(0) drops the rails but leaves the TPS65186 WAKEUP
// asserted, so the PMIC stays awake and the board idles high.
static void fastepd_inkplate_wakeup_off(void) {
    const uint8_t p = od_controller_esp()->parallel_panel;
    if (od_controller_esp()->cls != OD_CTRL_CLASS_PARALLEL ||
        (p != OD_CTRL_PARALLEL_INKPLATE5V2 && p != OD_CTRL_PARALLEL_INKPLATE10)) return;
    FASTEPDSTATE* st = g_epd.state();
    if (st) bbepPCALDigitalWrite(st->panelDef.ioShiftSTR, 0); // WAKEUP low -> PMIC shutdown
}

void fastepd_direct_sleep(void) {
    g_epd.einkPower(0);
    fastepd_inkplate_wakeup_off();
    g_epd.deInit();
}

void fastepd_mark_hw_deinitialized(void) {
    s_hw_initialized = false;
}

void fastepd_partial_prepare(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    if (!s_hw_initialized) {
        fastepd_epaper_begin();
    } else {
        g_epd.einkPower(1);
        fastepd_apply_mode();
    }
    s_partial_x = x;
    s_partial_y = y;
    s_partial_w = w;
    s_partial_h = h;
    s_partial_plane_size = ((uint32_t)(w + 7u) / 8u) * h;
    s_partial_expected = s_partial_plane_size * 2u;
    s_partial_bytes_written = 0;
}

bool fastepd_partial_write_chunk(const uint8_t* data, uint32_t len) {
    if (!data || len == 0) return true;
    if (s_partial_bytes_written >= s_partial_expected) return false;
    if (len > s_partial_expected - s_partial_bytes_written) return false;

    uint8_t* prev = g_epd.previousBuffer();
    uint8_t* cur = fb();
    if (!cur) return false;
    const FASTEPDSTATE* st = g_epd.state();
    if ((uint32_t)s_partial_x + s_partial_w > (uint32_t)st->native_width ||
        (uint32_t)s_partial_y + s_partial_h > (uint32_t)st->native_height) return false;

    uint32_t remaining = len;
    const uint8_t* p = data;

    if (s_partial_bytes_written < s_partial_plane_size) {
        uint32_t into_old = s_partial_plane_size - s_partial_bytes_written;
        if (into_old > remaining) into_old = remaining;
        if (prev) {
            uint32_t off = s_partial_bytes_written;
            blit_1bpp_rect(prev, p, into_old, s_partial_x, s_partial_y, s_partial_w, s_partial_h, &off);
        }
        s_partial_bytes_written += into_old;
        p += into_old;
        remaining -= into_old;
    }

    if (remaining > 0 && s_partial_bytes_written >= s_partial_plane_size) {
        uint32_t new_off = s_partial_bytes_written - s_partial_plane_size;
        uint32_t off = new_off;
        blit_1bpp_rect(cur, p, remaining, s_partial_x, s_partial_y, s_partial_w, s_partial_h, &off);
        s_partial_bytes_written += remaining;
    }

    return true;
}

bool fastepd_partial_refresh(int refresh_mode) {
    if (s_partial_bytes_written != s_partial_expected) return false;
    return fastepd_refresh(refresh_mode != 0);
}


/* The FastEPD adapter's SPI object is this file's: display_native.cpp's displayReleaseSpiBus()
 * calls here for any panel that is not IT8951. The parallel driver drives the S3 LCD peripheral
 * and never takes SPI. */
void fastepd_release_spi_bus(void) {
    if (od_controller_esp()->cls == OD_CTRL_CLASS_PARALLEL) return;
    SPI.end();
}

#endif
