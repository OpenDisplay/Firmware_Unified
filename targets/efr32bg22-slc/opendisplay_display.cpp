#include "opendisplay_display.h"
#include "od_diag.h"
#include "od_fmt.h"
#include "od_color.h"
#include "od_cfg_index.h"
#include "opendisplay_ble.h"
#include "opendisplay_config_parser.h"
#include "opendisplay_constants.h"
#include "opendisplay_runtime.h"
#include "od_epd_shim.h"
#include "od_epd_io_silabs.h"
#include "od_epd.h"
#include "od_cmd_flash.h"
#include "od_store.h"
#include "od_slideshow.h"
#include "od_boot_payload.h"
#include "od_boot_app.h"
#include "od_action.h"
#include "od_action_app.h"
#include "od_claim_mode.h"
#include "od_sec2_app.h"
#include "od_claim_app.h"
#include "od_ble_claim_epd.h"
#include "od_config_store.h"
#include "od_caps.h"
#include "od_txq.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "od_link_policy.h"
#include "opendisplay_pipe.h"
#include "opendisplay_protocol.h"
#include "em_cmu.h"
#include "em_gpio.h"
#include "em_system.h"
#include "qrcode/qrcode.h"
#include "od_hal_time.h"
#include <stdio.h>
#include <string.h>

#define OPENDISPLAY_DECOMPRESSION_CHUNK_SIZE 256u
#define OD_REFRESH_TX_TIMEOUT_MS 2000u

static bool s_boot_applied;
static bool s_key_redraw;      /* the requested boot screen is the SECURITY_V2 10.7 redraw */
static uint8_t s_decompression_chunk[OPENDISPLAY_DECOMPRESSION_CHUNK_SIZE];

enum XferAppMode : uint8_t {
  XFER_APP_IDLE = 0,
  XFER_APP_FULL,
  XFER_APP_STORE,
  /* Same byte stream as FULL, but the panel is already up at a named mode and the stream
   * carries several frames. Kept distinct so the pass advance cannot fire on a 0x0070. */
  XFER_APP_DRIVE,
};

struct XferAppHardwareState {
  od_color_geometry_t geometry;
  /* Multi-pass drive state, all zero on the ordinary 0x0070 path. `frame_bytes` is 0 for a
   * single-pass transfer, which is what makes the pass-advance check below inert there. */
  uint32_t frame_bytes;
  XferAppMode mode;
  uint8_t current_plane;
  bool panel_up;
  uint8_t drive_passes;
  uint8_t drive_pass;
};

static XferAppHardwareState s_xfer_app;

/* -1 = nothing queued. Set by a command, consumed by the loop. */
static int16_t s_pending_slot = -1;

static void displayed_etag_forget(void);

static const struct DisplayConfig *display_cfg(void)
{
  const struct GlobalConfig *cfg = opendisplay_get_global_config();
  if (cfg == nullptr || cfg->display_count == 0u) {
    return nullptr;
  }
  return &cfg->displays[0];
}

static bool decode_pin(uint8_t v, GPIO_Port_TypeDef *port_out, uint8_t *pin_out)
{
  unsigned pr;
  unsigned pn;
  if (v == GPIO_PIN_UNUSED) {
    return false;
  }
  pr = (unsigned)(v >> 4) & 0x0Fu;
  pn = (unsigned)(v & 0x0Fu);
  if (pr > (unsigned)GPIO_PORT_MAX || pn > 15u) {
    return false;
  }
  *port_out = (GPIO_Port_TypeDef)(gpioPortA + pr);
  *pin_out = (uint8_t)pn;
  return true;
}

static void display_park_signal_pin(uint8_t pin_cfg)
{
  GPIO_Port_TypeDef port;
  uint8_t pin;

  if (!decode_pin(pin_cfg, &port, &pin)) {
    return;
  }
  GPIO_PinModeSet(port, pin, gpioModeDisabled, 0);
}

void opendisplay_display_park_pins(void)
{
  const struct DisplayConfig *d = display_cfg();

  if (d == nullptr) {
    return;
  }
  CMU_ClockEnable(cmuClock_GPIO, true);
  display_park_signal_pin(d->cs_pin);
  display_park_signal_pin(d->data_pin);
  display_park_signal_pin(d->clk_pin);
  display_park_signal_pin(d->dc_pin);
  display_park_signal_pin(d->reset_pin);
  display_park_signal_pin(d->busy_pin);
}

static bool s_rail_on;

static bool display_power_switch(bool on)
{
  const struct GlobalConfig *cfg = opendisplay_get_global_config();
  GPIO_Port_TypeDef port;
  uint8_t pin;
  if (cfg == nullptr) {
    return false;
  }
  CMU_ClockEnable(cmuClock_GPIO, true);
  if (!on) {
    opendisplay_display_park_pins();
  }
  /* 0xFF is the contract's documented "no rail to switch". Substituting a pin drives whatever
   * that pad is wired to on a board that never asked for a rail. */
  if (cfg->system_config.pwr_pin == GPIO_PIN_UNUSED) {
    return false;
  }
  if (!decode_pin(cfg->system_config.pwr_pin, &port, &pin)) {
    return false;
  }
  const bool active_low = (cfg->system_config.device_flags & OD_DEVICE_FLAG_PWR_PIN_ACTIVE_LOW) != 0u;
  GPIO_PinModeSet(port, pin, gpioModePushPull, on != active_low ? 1u : 0u);
  const bool rising = on && !s_rail_on;
  s_rail_on = on;
  return rising;
}

static uint32_t rail_settle_ms(void)
{
  return od_config_rail_settle_ms(&opendisplay_get_global_config()->system_config);
}

static void display_power_set(bool on)
{
  if (on) opendisplay_ble_boot_screen_try();
  /* Charged once per switch-on, so an always-on rail never pays it. */
  if (display_power_switch(on)) od_epd_io_silabs_delay_ms(rail_settle_ms());
}

void opendisplay_display_power_off(void)
{
  display_power_set(false);
}

typedef struct {
  char c;
  uint8_t col[5];
} Glyph5x7;

static const Glyph5x7 s_font5x7[] = {
  { ' ', { 0, 0, 0, 0, 0 } },       { '.', { 0, 0, 0x40, 0, 0 } }, { ':', { 0, 0x24, 0, 0, 0 } },
  { '0', { 0x3E, 0x51, 0x49, 0x45, 0x3E } },
  { '1', { 0x00, 0x42, 0x7F, 0x40, 0x00 } }, { '2', { 0x62, 0x51, 0x49, 0x49, 0x46 } },
  { '3', { 0x22, 0x49, 0x49, 0x49, 0x36 } }, { '4', { 0x18, 0x14, 0x12, 0x7F, 0x10 } },
  { '5', { 0x2F, 0x49, 0x49, 0x49, 0x31 } }, { '6', { 0x3E, 0x49, 0x49, 0x49, 0x32 } },
  { '7', { 0x01, 0x71, 0x09, 0x05, 0x03 } }, { '8', { 0x36, 0x49, 0x49, 0x49, 0x36 } },
  { '9', { 0x26, 0x49, 0x49, 0x49, 0x3E } }, { 'A', { 0x7E, 0x11, 0x11, 0x11, 0x7E } },
  { 'B', { 0x7F, 0x49, 0x49, 0x49, 0x36 } }, { 'C', { 0x3E, 0x41, 0x41, 0x41, 0x22 } },
  { 'D', { 0x7F, 0x41, 0x41, 0x22, 0x1C } }, { 'E', { 0x7F, 0x49, 0x49, 0x49, 0x41 } },
  { 'F', { 0x7F, 0x09, 0x09, 0x09, 0x01 } }, { 'G', { 0x3E, 0x41, 0x49, 0x49, 0x7A } },
  { 'I', { 0x00, 0x41, 0x7F, 0x41, 0x00 } }, { 'L', { 0x7F, 0x40, 0x40, 0x40, 0x40 } },
  { 'N', { 0x7F, 0x02, 0x0C, 0x10, 0x7F } }, { 'O', { 0x3E, 0x41, 0x41, 0x41, 0x3E } },
  { 'P', { 0x7F, 0x09, 0x09, 0x09, 0x06 } }, { 'R', { 0x7F, 0x09, 0x19, 0x29, 0x46 } },
  { 'S', { 0x26, 0x49, 0x49, 0x49, 0x32 } }, { 'W', { 0x3F, 0x40, 0x38, 0x40, 0x3F } },
  { 'Y', { 0x07, 0x08, 0x70, 0x08, 0x07 } },
  /* the setup screen family's words (SECURITY_V2 7.8), upper case only */
  { 'H', { 0x7F, 0x08, 0x08, 0x08, 0x7F } }, { 'K', { 0x7F, 0x08, 0x14, 0x22, 0x41 } },
  { 'M', { 0x7F, 0x02, 0x04, 0x02, 0x7F } }, { 'T', { 0x01, 0x01, 0x7F, 0x01, 0x01 } },
  { 'U', { 0x3F, 0x40, 0x40, 0x40, 0x3F } }, { ',', { 0x00, 0x50, 0x30, 0x00, 0x00 } },
  { '?', { 0x02, 0x01, 0x51, 0x09, 0x06 } },
  /* the build ID's dirty marker */
  { '+', { 0x08, 0x08, 0x3E, 0x08, 0x08 } },
};

static const uint8_t *glyph5x7(char c)
{
  unsigned i;
  if (c >= 'a' && c <= 'z') {
    c = (char)(c - 'a' + 'A');   /* the font is upper case: "Open" draws as "OPEN" */
  }
  for (i = 0; i < (sizeof(s_font5x7) / sizeof(s_font5x7[0])); i++) {
    if (s_font5x7[i].c == c) {
      return s_font5x7[i].col;
    }
  }
  return s_font5x7[0].col;
}

static void set_pixel_row(uint8_t *row, int x, int bits_per_pixel)
{
  if (bits_per_pixel == 4) {
    row[x >> 1] &= (uint8_t)~(0xF0u >> ((unsigned)(x & 1) * 4u));
  } else if (bits_per_pixel == 2) {
    row[x >> 2] &= (uint8_t)~(0xC0u >> ((unsigned)(x & 3) * 2u));
  } else {
    row[x >> 3] &= (uint8_t)~(0x80u >> ((unsigned)x & 7u));
  }
}

/* row_2bpp holds grey levels (0 black .. 3 white); level_to_code is od_cfg_gray4_code_map's. */
static void make_gray4_plane_row(uint8_t *plane_row, const uint8_t *row_2bpp,
                                 int plane_pitch, uint16_t width, int bit_select,
                                 const uint8_t level_to_code[4])
{
  memset(plane_row, 0x00, (size_t)plane_pitch);
  for (uint16_t x = 0; x < width; x++) {
    uint8_t code = level_to_code[(row_2bpp[x >> 2] >> (6 - ((x & 3u) << 1))) & 0x03u];
    if (((code >> bit_select) & 0x01u) != 0u) {
      plane_row[x >> 3] |= (uint8_t)(0x80u >> (x & 7u));
    }
  }
}

static void draw_text_row(uint8_t *row, int y, int x0, int y0, const char *s, int scale, int bits_per_pixel,
                          int w, int h, int rotation, bool mirror_x)
{
  int cursor = x0;
  const char *p;
  if (s == nullptr || scale <= 0 || (rotation == 0 && (y < y0 || y >= y0 + 7 * scale))) {
    return;   /* most rows do not touch this line at all */
  }
  for (p = s; *p != '\0'; p++) {
    const uint8_t *g = glyph5x7(*p);
    int col, gy, sx;
    for (col = 0; col < 5; col++) {
      for (gy = 0; gy < 7; gy++) {
        int py, px;
        if (((g[col] >> gy) & 1u) == 0u) {
          continue;
        }
        px = cursor + col * scale;
        py = y0 + gy * scale;
        /* Rotate the scaled glyph cell into panel coordinates before clipping to this row. */
        if (rotation & 1) {
          int tmp = px;
          px = py;
          py = tmp;
        }
        if ((rotation == 1 || rotation == 2) != mirror_x) px = w - px - scale;
        if (rotation >= 2) py = h - py - scale;
        if (y < py || y >= py + scale) {
          continue;
        }
        for (sx = 0; sx < scale; sx++) {
          int rx = px + sx;
          if (rx >= 0 && rx < w) {
            set_pixel_row(row, rx, bits_per_pixel);
          }
        }
      }
    }
    cursor += 6 * scale;
  }
}

static uint16_t text_width_px(const char *s, int scale)
{
  if (s == nullptr || scale <= 0) {
    return 0u;
  }
  return (uint16_t)(strlen(s) * (size_t)(6 * scale));
}

/* Boot rendering is intentionally target-local. It is not direct-stream authority and it
 * retains the BG22 renderer's fixed 256-byte row workspace and silent failure policy. */
static int boot_bits_per_pixel(uint8_t color_scheme)
{
  switch (color_scheme) {
    case OD_COLOR_SCHEME_BWGBRY:
    case OD_COLOR_SCHEME_GRAY16:
      return 4;
    case OD_COLOR_SCHEME_BWRY:
    case OD_COLOR_SCHEME_GRAY4:
      return 2;
    case OD_COLOR_SCHEME_MONO:
    case OD_COLOR_SCHEME_BWR:
    case OD_COLOR_SCHEME_BWY:
    case OD_COLOR_SCHEME_SEVEN_COLOR:
      return 1;
    default:
      return 0;
  }
}

static int boot_line_step(int scale)
{
  return scale * 10;
}

/* One screen: up to 6 text lines (the `big` one at a larger scale) and an optional QR. Shared by
 * the normal boot screen and the setup family (SECURITY_V2 7.8), whose content comes from
 * od_setup_content_build(); only the layout is target-local. */
#define BOOT_LINES_MAX OD_SETUP_LINES_MAX
#define BOOT_NO_BIG    0xFFu

struct boot_layout {
  int scale[BOOT_LINES_MAX];
  int x[BOOT_LINES_MAX];
  int y[BOOT_LINES_MAX];
  bool show[BOOT_LINES_MAX];
  int module_px, qr_px, qr_x, qr_y;   /* module_px 0: no QR */
};

static int line_scale(unsigned i, unsigned big, int s, int big_s)
{
  return i == big ? big_s : s;
}

/* Height (no gap under the last line) and widest width of the shown lines. */
static void boot_block(const char *const *lines, unsigned n, const bool *show, unsigned big, int s,
                       int big_s, int *h_out, int *w_out)
{
  int h = 0, w = 0, last = 0;
  for (unsigned i = 0; i < n; i++) {
    if (!show[i]) {
      continue;
    }
    int si = line_scale(i, big, s, big_s);
    int tw = (int)text_width_px(lines[i], si);
    h += boot_line_step(si);
    last = si;
    if (tw > w) {
      w = tw;
    }
  }
  *h_out = h - 3 * last;
  *w_out = w;
}

/* Place the shown lines centred in [x0, x0 + area_w), from y0 down. */
static void boot_place(struct boot_layout *L, const char *const *lines, unsigned n, const bool *show,
                       unsigned big, int s, int big_s, int x0, int area_w, int y0)
{
  int y = y0;
  for (unsigned i = 0; i < n; i++) {
    if (!show[i]) {
      continue;
    }
    int si = line_scale(i, big, s, big_s);
    int x = x0 + (area_w - (int)text_width_px(lines[i], si)) / 2;
    L->scale[i] = si;
    L->x[i] = x < 0 ? 0 : x;
    L->y[i] = y;
    L->show[i] = true;
    y += boot_line_step(si);
  }
}

/* qr_first: the reduced setup layout -- the QR at its largest module, text only where it still
 * fits. Otherwise the text scale is tried from 2 down with the QR beside or below it. */
static bool boot_layout(uint16_t w, uint16_t h, const char *const *lines, unsigned n, unsigned big,
                        int qr_modules, bool qr_first, bool warning, struct boot_layout *L,
                        bool claim = false)
{
  bool show[BOOT_LINES_MAX];
  int min_dim = (int)(w < h ? w : h);

  memset(L, 0, sizeof *L);
  for (unsigned i = 0; i < BOOT_LINES_MAX; i++) {
    show[i] = i < n;
  }
  /* A standalone claim line has no surrounding text or QR to reserve space for. */
  if (claim) {
    int scale = w / text_width_px(lines[0], 1);
    if (scale > h / 9) scale = h / 9;
    if (scale > 32) scale = 32;
    boot_place(L, lines, n, show, big, scale, scale, 0, w, (h - 7 * scale) / 2);
    return scale > 0;
  }
  for (int s = (w >= 400u && h >= 300u && !qr_first) ? 2 : 1; s >= 1; s--) {
    int pad = (warning ? 4 : 6) * s;
    int big_s = s;
    int block_h, max_w;
    if (big != BOOT_NO_BIG) {
      int by_w = ((int)w - 2 * pad) / (int)(6u * strlen(lines[big]));
      int by_h = (int)h / 30;
      big_s = by_w < by_h ? by_w : by_h;
      if (big_s > 4 * s) {
        big_s = 4 * s;
      }
      if (big_s < s) {
        big_s = s;
      }
    }
    boot_block(lines, n, show, big, s, big_s, &block_h, &max_w);
    if (qr_modules == 0) {
      if (max_w <= (int)w - 2 * pad && block_h <= (int)h - 2 * pad) {
        boot_place(L, lines, n, show, big, s, big_s, 0, (int)w, ((int)h - block_h) / 2);
        return true;
      }
      continue;
    }
    int module_px = (qr_first ? min_dim : min_dim - 2 * pad) / qr_modules;
    if (module_px > 6) {
      module_px = 6;
    }
    for (; module_px >= 1; module_px--) {
      int qr_px = module_px * qr_modules;
      int side = qr_first ? 0 : pad;
      L->module_px = module_px;
      L->qr_px = qr_px;
      if ((int)w - qr_px - side >= max_w + 2 * pad && (int)h >= block_h + 2 * pad &&
          (int)h >= qr_px + 2 * side) {
        /* text left, QR right */
        L->qr_x = (int)w - side - qr_px;
        L->qr_y = ((int)h - qr_px) / 2;
        boot_place(L, lines, n, show, big, s, big_s, 0, L->qr_x, ((int)h - block_h) / 2);
        return true;
      }
      if ((int)h - qr_px - side >= block_h + 2 * pad && (int)w >= max_w + 2 * pad &&
          (int)w >= qr_px + 2 * side) {
        /* text above, QR below */
        L->qr_x = ((int)w - qr_px) / 2;
        L->qr_y = (int)h - side - qr_px;
        boot_place(L, lines, n, show, big, s, big_s, 0, (int)w, (L->qr_y - block_h) / 2);
        return true;
      }
      if (qr_first) {
        break;      /* the module is fixed: the text goes instead */
      }
    }
  }
  if (warning) return false;
  if (qr_modules != 0) {
    /* Nothing fits beside it: the QR alone. */
    int module_px = min_dim / qr_modules;
    if (module_px > 6) {
      module_px = 6;
    }
    if (module_px < 1) {
      return false;
    }
    memset(L, 0, sizeof *L);
    L->module_px = module_px;
    L->qr_px = module_px * qr_modules;
    L->qr_x = ((int)w - L->qr_px) / 2;
    L->qr_y = ((int)h - L->qr_px) / 2;
    return true;
  }
  if (big == BOOT_NO_BIG) {
    return false;
  }
  /* The code wins: the digits alone, at the largest scale that fits. */
  int big_s = ((int)w - 12) / (int)(6u * strlen(lines[big]));
  if (big_s < 1) {
    return false;
  }
  if (big_s > (int)h / 10) {
    big_s = (int)h / 10 > 0 ? (int)h / 10 : 1;
  }
  L->scale[big] = big_s;
  L->x[big] = ((int)w - (int)text_width_px(lines[big], big_s)) / 2;
  L->y[big] = ((int)h - 7 * big_s) / 2;
  L->show[big] = true;
  return true;
}

#if OD_EPD_WITH_ASYNC
static struct {
    od_epd_t *epd;
    const DisplayConfig *display;
    struct od_claim_epd_guard guard;
    uint64_t ready_at;
    uint32_t config_id;
    enum od_bc_panel_job job;
    uint32_t code;
    uint16_t y;
    uint8_t plane, codes[4];
    bool initialized;
    QRCode qr;
} claim;
#endif

static uint8_t s_boot_row[256];

struct screen_rows {
  int bits, pitch, plane_pitch;
  uint8_t white;
};

static bool screen_prepare(const DisplayConfig *dc, bool claim, screen_rows *r)
{
  const int w = dc->pixel_width;
  const uint8_t scheme = dc->color_scheme;
  const bool seven = claim && scheme == OD_COLOR_SCHEME_SEVEN_COLOR;
  r->bits = seven ? 4 : boot_bits_per_pixel(scheme);
  r->pitch = (w * r->bits + 7) / 8;
  r->plane_pitch = (w + 7) / 8;
  r->white = scheme == OD_COLOR_SCHEME_BWRY ? 0x55u :
             (scheme == OD_COLOR_SCHEME_BWGBRY || seven) ? 0x11u : 0xFFu;
  const int used = r->pitch + (scheme == OD_COLOR_SCHEME_GRAY4 ? r->plane_pitch : 0);
  return r->bits && (size_t)used <= sizeof s_boot_row;
}

static uint8_t *screen_row(const DisplayConfig *dc, const screen_rows &r, int y, int pass,
                           const uint8_t *gray4_codes, const struct boot_layout &L,
                           const char *const *lines, unsigned n, QRCode *qr, int rotation)
{
  const int w = dc->pixel_width;
  const bool mirror_x = dc->frame_scan & OD_FRAME_SCAN_MIRROR_X;
  if (dc->frame_scan & OD_FRAME_SCAN_MIRROR_Y) y = dc->pixel_height - 1 - y;
  if (pass && od_boot_has_blank_second_plane(dc->color_scheme)) {
    memset(s_boot_row, 0, r.pitch);
    return s_boot_row;
  }
  memset(s_boot_row, r.white, r.pitch);
  /* Repacked rows have zero pad bits before any plane inversion. */
  if (mirror_x || (dc->plane_invert & (1u << pass)))
    s_boot_row[r.pitch - 1] &= (uint8_t)(0xffu << (8 * r.pitch - w * r.bits));
  for (unsigned i = 0; i < n; i++) {
    if (L.show[i]) {
      draw_text_row(s_boot_row, y, L.x[i], L.y[i], lines[i], L.scale[i], r.bits,
                    w, dc->pixel_height, rotation, mirror_x);
    }
  }
  if (qr && L.module_px > 0 && y >= L.qr_y && y < L.qr_y + L.qr_px) {
    int qy_qr = (y - L.qr_y) / L.module_px - 4;
    for (int mx = 0; mx < qr->size + 8; mx++) {
      int qx_qr = mx - 4;
      if (qx_qr < 0 || qy_qr < 0 || qx_qr >= qr->size || qy_qr >= qr->size ||
          !qrcode_getModule(qr, (uint8_t)qx_qr, (uint8_t)qy_qr)) {
        continue;
      }
      for (int sx = 0; sx < L.module_px; sx++) {
        int px = L.qr_x + mx * L.module_px + sx;
        if (px >= 0 && px < w) {
          set_pixel_row(s_boot_row, mirror_x ? w - 1 - px : px, r.bits);
        }
      }
    }
  }
  if (dc->color_scheme == OD_COLOR_SCHEME_GRAY4 && gray4_codes) {
    uint8_t *plane_row = s_boot_row + r.pitch;
    make_gray4_plane_row(plane_row, s_boot_row, r.plane_pitch, w, pass, gray4_codes);
    return plane_row;
  }
  return s_boot_row;
}

/* Local screens stream one complete row at a time. Reject mappings requiring
 * a different traversal or repacking before taking ownership of the panel. */
static bool screen_supported(const DisplayConfig *d)
{
  od_color_frame_layout_t layout;
  return od_color_frame_layout(d, d->color_scheme, &layout) == OD_COLOR_OK &&
         layout.parts == 1 && !layout.pixel_pack && !layout.row_order &&
         !(layout.scan & ~(OD_FRAME_SCAN_MIRROR_X | OD_FRAME_SCAN_MIRROR_Y));
}

static int screen_planes(const DisplayConfig *d)
{
  return d->color_scheme == OD_COLOR_SCHEME_GRAY4 ||
         od_boot_has_blank_second_plane(d->color_scheme) ? 2 : 1;
}

static bool screen_write(const DisplayConfig *d, unsigned plane, uint8_t *row, unsigned pitch)
{
  if (d->plane_invert & (1u << plane)) {
    for (unsigned i = 0; i < pitch; ++i) row[i] ^= 0xff;
  }
  return od_epd_shim_write(row, pitch);
}

static bool screen_qr(QRCode *qr, const char *url)
{
  static uint8_t qr_buf[256];
  const uint16_t size = qrcode_getBufferSize(6u);

  return size != 0u && size <= sizeof(qr_buf) &&
         qrcode_initText(qr, qr_buf, 6u, ECC_MEDIUM, url) == 0;
}

static bool render_screen(const struct DisplayConfig *dc, const char *const *lines, unsigned n,
                          unsigned big, const char *url, bool qr_first, bool warning = false)
{
  struct boot_layout L;
  QRCode qr;
  int qr_modules = 0;
  const uint16_t w = dc->pixel_width;
  const uint16_t h = dc->pixel_height;

  if (url != nullptr) {
    if (!screen_qr(&qr, url)) {
      return false;
    }
    qr_modules = (int)qr.size + 8;
  }
  if (!boot_layout(w, h, lines, n, big, qr_modules, qr_first, warning, &L)) return false;

  screen_rows rows;
  if (!screen_prepare(dc, false, &rows)) return false;
  const bool gray = dc->color_scheme == OD_COLOR_SCHEME_GRAY4;
  uint8_t codes[4] = { 3u, 1u, 2u, 0u };
  if (gray) od_cfg_gray4_code_map(dc->instance_number, dc->panel_ic_type, codes);
  const int passes = screen_planes(dc);
  for (int pass = 0; pass < passes; pass++) {
    if (pass && !od_epd_shim_next_plane()) return false;
    for (int y = 0; y < h; y++) {
      uint8_t *row = screen_row(dc, rows, y, pass, codes, L, lines, n, &qr, 0);
      if (!screen_write(dc, pass, row, gray ? rows.plane_pitch : rows.pitch)) return false;
    }
  }
  return true;
}

static void fw_version(uint8_t *major, uint8_t *minor, uint8_t *patch)
{
  uint16_t ver = opendisplay_ble_get_app_version();
  *major = (uint8_t)((ver >> 8) & 0xFFu);
  *minor = (uint8_t)(ver & 0xFFu);
  *patch = (uint8_t)opendisplay_ble_get_app_version_patch();
}

/* What the boot screen says. Carries the key when it is shown: wipe it after use. */
struct boot_text {
  const char *lines[5];
  char url[OD_BOOT_URL_SIZE];
  char name_line[16];
  char fw_line[20];
  char k1[17], k2[17];
};

static bool boot_text_build(const struct GlobalConfig *cfg, struct boot_text *t)
{
  uint32_t last3;
  char key_hex[OD_BOOT_KEY_HEX_SIZE];
  uint8_t key[OD_BOOT_KEY_SIZE];
  enum od_boot_key_state key_state;
  bool url_ok;
  uint8_t major, minor, patch;

  if (cfg == nullptr || cfg->display_count == 0u) {
    return false;
  }
  last3 = (uint32_t)(SYSTEM_GetUnique() & 0xFFFFFFu);
  /* SECURITY_V2 10.7: the same policy the other targets get through od_boot_screen_render();
   * key[] is K_dev only when SHOWN and zeros otherwise, so the two hex lines and the QR payload
   * always agree. Wiped before anything can return. */
  key_state = od_boot_screen_key(key);
  url_ok = od_boot_url_build(cfg->displays[0].legacy_tag_type, last3,
                             key_state == OD_BOOT_KEY_SHOWN ? key : nullptr,
                             cfg->manufacturer_data.manufacturer_id, t->url, sizeof(t->url));
  od_boot_format_key_display(key_state, key, key_hex);
  memset(key, 0, sizeof key);
  memcpy(t->k1, key_hex, 16u);
  t->k1[16] = '\0';
  memcpy(t->k2, key_hex + 16, 16u);
  t->k2[16] = '\0';
  memset(key_hex, 0, sizeof key_hex);
  if (!url_ok) {
    return false;
  }
  t->name_line[0] = 'O';
  t->name_line[1] = 'D';
  *od_fmt_hex(&t->name_line[2], last3, 6u) = '\0';
  /* "FW:S M.m.p" plus the short build ID: at most OD_BOOT_FW_LINE_REDUCED_MAX characters. The
   * font draws the ID's a-f as A-F. */
  fw_version(&major, &minor, &patch);
  od_boot_format_fw_line(false, 'S', major, minor, patch, od_boot_app_build_id(), t->fw_line,
                         sizeof t->fw_line);
  t->lines[0] = "OPENDISPLAY.ORG";
  t->lines[1] = t->name_line;
  t->lines[2] = t->fw_line;
  t->lines[3] = t->k1;
  t->lines[4] = t->k2;
  return true;
}

static bool render_boot_screen(const struct GlobalConfig *cfg)
{
  struct boot_text t;
  const bool ok = boot_text_build(cfg, &t) &&
                  render_screen(&cfg->displays[0], t.lines, 5u, BOOT_NO_BIG, t.url, false);

  memset(&t, 0, sizeof t);
  return ok;
}

/* --- CMD_SPI_RAW session ---------------------------------------------------------------------
 *
 * The rail and transfer ownership live here, as they do for every other path; the adapter-level
 * operations go through od_epd_shim_raw_*, which is the only translation unit allowed to see the
 * adapter (od_epd_shim.h explains why).
 */
static bool s_spi_raw_open;

extern "C" bool opendisplay_display_spi_raw_is_open(void)
{
  return s_spi_raw_open;
}

extern "C" int opendisplay_display_spi_raw_open(bool run_panel_init)
{
  const struct DisplayConfig *d = display_cfg();

  displayed_etag_forget();
#if OD_CAP_SLIDESHOW
  od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
#endif

  if (d == nullptr) {
    return -OD_ERR_SPI_RAW_NO_CONFIG;
  }
  /* NO PANEL TABLE: without drive packets there is no init sequence, no pin sense and no
   * colour map, so there is nothing to bring up. Same test the boot screen uses. */
  if (!od_epd_shim_available(d)) {
    return -OD_ERR_SPI_RAW_NO_CONFIG;
  }
  /* A raw session and a direct write share one panel object, so raw TAKES OWNERSHIP rather
   * than interleaving with a transfer in flight. Re-opening an existing session is also an
   * abort: it is the documented way to get back to a known state. */
  opendisplay_display_abort();
  s_spi_raw_open = false;

  display_power_set(true);
  if (!od_epd_shim_raw_begin(d->instance_number, d->rotation,
                             d->dc_pin, d->reset_pin, d->busy_pin, d->cs_pin,
                             d->data_pin, d->clk_pin, run_panel_init)) {
    display_power_set(false);
    return -OD_ERR_SPI_RAW_PANEL;
  }
  s_spi_raw_open = true;
  return 0;
}

extern "C" int opendisplay_display_spi_raw_cmd(const uint8_t *data, uint16_t len)
{
  if (!s_spi_raw_open) {
    return -OD_ERR_SPI_RAW_NOT_OPEN;
  }
  if (data == nullptr || len == 0u) {
    return -OD_ERR_SPI_RAW_BAD_ARGS;
  }
  od_epd_shim_raw_cmd(data[0], len > 1u ? &data[1] : nullptr, (uint32_t)(len - 1u));
  return 0;
}

extern "C" int opendisplay_display_spi_raw_data(const uint8_t *data, uint16_t len)
{
  if (!s_spi_raw_open) {
    return -OD_ERR_SPI_RAW_NOT_OPEN;
  }
  if (data == nullptr || len == 0u) {
    return -OD_ERR_SPI_RAW_BAD_ARGS;
  }
  od_epd_shim_raw_data(data, (uint32_t)len);
  return 0;
}

extern "C" int opendisplay_display_spi_raw_busy(uint32_t timeout_ms, uint16_t *elapsed_ms_out,
                                                bool *still_busy_out)
{
  if (!s_spi_raw_open) {
    return -OD_ERR_SPI_RAW_NOT_OPEN;
  }
  /* Clamped to the driver's own refresh ceiling. A two-byte wire field cannot exceed 65535
   * anyway, so this only bites if the field widens. */
  if (timeout_ms > 90000u) {
    timeout_ms = 90000u;
  }
  od_epd_shim_raw_busy(timeout_ms, elapsed_ms_out, still_busy_out);
  return 0;
}

extern "C" int opendisplay_display_spi_raw_reset(uint8_t hold_ms)
{
  if (!s_spi_raw_open) {
    return -OD_ERR_SPI_RAW_NOT_OPEN;
  }
  /* Clamped per the protocol: 0 would not be a pulse, and a long hold from a one-byte field
   * is more likely a mistake than a request. */
  if (hold_ms < 1u) {
    hold_ms = 1u;
  } else if (hold_ms > 50u) {
    hold_ms = 50u;
  }
  return od_epd_shim_raw_reset(hold_ms) ? 0 : -OD_ERR_SPI_RAW_PANEL;
}

extern "C" void opendisplay_display_spi_raw_close(void)
{
  if (!s_spi_raw_open) {
    return;
  }
  s_spi_raw_open = false;
  od_epd_shim_sleep();
  display_power_set(false);
}

extern "C" void opendisplay_display_abort(void)
{
  /* A raw session is torn down HERE because abort is also the transport's fail-safe path
   * (opendisplay_pipe_reset_transport), which is what gives the protocol's "a BLE disconnect
   * force-closes the session" without a second hook in the connection-closed handler.
   *
   * Leaving the flag set would be worse than leaking the rail: the rail goes down below either
   * way, so a surviving session would accept the next CMD and clock bytes at an unpowered
   * panel. No recursion -- close() does not call abort(). */
  if (s_spi_raw_open) {
    opendisplay_display_spi_raw_close();
  }
  if (s_xfer_app.mode == XFER_APP_STORE) {
    od_store_abort();
    od_flash_store_sleep();
  }
  if (s_xfer_app.panel_up) {
    od_epd_shim_sleep();
  }
  display_power_set(false);
  memset(&s_xfer_app, 0, sizeof(s_xfer_app));
}

static bool xfer_app_write_full(uint32_t stream_offset, od_span_t data)
{
  uint32_t off = 0u;

  if (stream_offset > s_xfer_app.geometry.total_bytes
      || data.n > s_xfer_app.geometry.total_bytes - stream_offset) {
    return false;
  }

  if (s_xfer_app.mode == XFER_APP_STORE) {
    /* Sequential by construction: od_imgstore streams and keeps no buffer, so it cannot
     * honour an out-of-order chunk. The transfer layer delivers in order; refusing a gap is
     * better than programming one image's bytes at another's offset. */
    return od_store_write(data.p, (uint32_t)data.n);
  }

  while (off < data.n) {
    const uint32_t logical = stream_offset + off;
    uint32_t chunk = (uint32_t)data.n - off;

    if (s_xfer_app.geometry.layout == OD_COLOR_LAYOUT_CONTROLLER_PLANES) {
      const uint8_t plane = logical < s_xfer_app.geometry.part_bytes[0] ? 0u : 1u;
      const uint32_t plane_end = plane == 0u ? s_xfer_app.geometry.part_bytes[0]
                                             : s_xfer_app.geometry.total_bytes;
      if (s_xfer_app.current_plane != plane) {
        /* The drive sequence decides where the second plane goes, so this is "advance to the
         * next image marker" rather than "address plane 1". A sequence declaring only one
         * refuses, instead of silently writing both planes into the same place. */
        if ((logical != 0u && logical != s_xfer_app.geometry.part_bytes[0])
            || !od_epd_shim_next_plane()) {
          return false;
        }
        s_xfer_app.current_plane = plane;
      }
      if (chunk > plane_end - logical) {
        chunk = plane_end - logical;
      }
    }
    /* A chunk must not straddle a pass boundary: the bytes after it belong to a frame that is
     * not on the panel yet. Clamp first, advance below. */
    if (s_xfer_app.mode == XFER_APP_DRIVE && s_xfer_app.frame_bytes > 0u) {
      const uint32_t boundary = (uint32_t)(s_xfer_app.drive_pass + 1u) * s_xfer_app.frame_bytes;
      if (logical < boundary && chunk > boundary - logical) {
        chunk = boundary - logical;
      }
    }
    if (!od_epd_shim_write(data.p + off, chunk)) {
      return false;
    }
    off += chunk;

    /* FRAME BOUNDARY IS PASS BOUNDARY. One pass is a whole refresh, not a plane: finish runs
     * the panel's own waveform and BLOCKS for it -- 20.6 s for the 2.9in's first 16-colour pass
     * -- then the next pass re-runs the mode's init with its own LUT. Blocking here is also the
     * flow control: the host cannot usefully send pass N+1 until pass N is off the glass, so a
     * late ACK on whichever chunk lands on the boundary is the signal. */
    if (s_xfer_app.mode == XFER_APP_DRIVE && s_xfer_app.frame_bytes > 0u
        && s_xfer_app.drive_pass + 1u < s_xfer_app.drive_passes
        && stream_offset + off >= (uint32_t)(s_xfer_app.drive_pass + 1u)
                                  * s_xfer_app.frame_bytes) {
      od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
      if (!od_epd_shim_finish()) {
        OD_DIAG("[OD] drive pass %u refresh failed\r\n", (unsigned)s_xfer_app.drive_pass);
        return false;
      }
      s_xfer_app.drive_pass++;
      s_xfer_app.current_plane = 0u;
      /* The rail stays up across passes. The 16-colour behaviour was characterised with power
       * held for all three, and a drop between them would re-run the panel's power-on reset. */
      if (!od_epd_shim_begin_pass(s_xfer_app.drive_pass)) {
        return false;
      }
      OD_DIAG("[OD] drive pass %u/%u\r\n", (unsigned)s_xfer_app.drive_pass + 1u,
             (unsigned)s_xfer_app.drive_passes);
    }
  }
  return true;
}

const struct DisplayConfig *opendisplay_display_config(void)
{
  return display_cfg();
}

void opendisplay_display_power(bool on)
{
  display_power_set(on);
}

bool opendisplay_display_drive_adopt(const od_color_geometry_t *geometry, uint8_t passes,
                                     uint8_t mode, bool compressed,
                                     const uint8_t *payload, uint16_t payload_len)
{
  uint64_t total;

  (void)mode;

  if (geometry == nullptr || geometry->total_bytes == 0u || passes == 0u) {
    return false;
  }
  total = (uint64_t)geometry->total_bytes * passes;
  if (total > UINT32_MAX) {
    return false;
  }
  /* A COMPRESSED stream declares its uncompressed length, and passes*frame is the ONLY value
   * this device will accept -- a host that got the pass count wrong is told so at START rather
   * than after it has streamed a frame and a half. */
  if (compressed) {
    uint32_t declared;
    if (payload == nullptr || payload_len < 4u) {
      return false;
    }
    declared = (uint32_t)payload[0] | ((uint32_t)payload[1] << 8)
             | ((uint32_t)payload[2] << 16) | ((uint32_t)payload[3] << 24);
    if (declared != (uint32_t)total) {
      OD_DIAG("[OD] drive declared %lu != passes*frame %lu\r\n",
             (unsigned long)declared, (unsigned long)total);
      return false;
    }
  }

  memset(&s_xfer_app, 0, sizeof(s_xfer_app));
  s_xfer_app.mode = XFER_APP_DRIVE;
  s_xfer_app.geometry = *geometry;
  s_xfer_app.geometry.total_bytes = (uint32_t)total;
  s_xfer_app.frame_bytes = geometry->total_bytes;
  s_xfer_app.drive_passes = passes;
  s_xfer_app.drive_pass = 0u;
  s_xfer_app.panel_up = true;
  return true;
}

bool opendisplay_display_drive_stream_info(od_color_geometry_t *geometry_out,
                                           uint32_t *expected_out)
{
  if (s_xfer_app.mode != XFER_APP_DRIVE) {
    return false;
  }
  if (geometry_out != nullptr) {
    *geometry_out = s_xfer_app.geometry;
  }
  if (expected_out != nullptr) {
    *expected_out = s_xfer_app.geometry.total_bytes;
  }
  return true;
}

static bool render_setup_screen(const struct GlobalConfig *cfg, enum od_setup_screen kind,
                                uint32_t code)
{
  static struct od_setup_content c;   /* static: ~150 B off a 2.7 kB stack */
  const struct DisplayConfig *dc;
  uint8_t major, minor, patch;
  bool full;

  if (cfg == nullptr || cfg->display_count == 0u) {
    return false;
  }
  dc = &cfg->displays[0];
  full = dc->pixel_width >= 400u && dc->pixel_height >= 300u;
  fw_version(&major, &minor, &patch);
  if (!od_setup_content_build(kind, full, code, (uint32_t)(SYSTEM_GetUnique() & 0xFFFFFFu),
                              OD_IDENT_TARGET_SILABS, major, minor, patch,
                              cfg->manufacturer_data.simple_config_driver_index,
                              cfg->manufacturer_data.simple_config_display_index,
                              cfg->manufacturer_data.simple_config_power_index, &c)) {
    return false;
  }
  const bool warning = kind == OD_SETUP_SCREEN_RESET && code != 0u;
  return render_screen(dc, c.line, c.n, c.big, c.qr ? c.url : nullptr, !full && !warning, warning);
}

/* One mode-0 pass for the boot or setup screen. Report failure if the pass could not start,
 * rendering failed, or the refresh tail latched a bus fault. */
static bool boot_pass(const struct DisplayConfig *d, enum od_setup_screen kind, uint32_t code)
{
  bool ok;

#if OD_EPD_WITH_ASYNC && OD_CAP_BLE_CLAIM
  if (claim.epd) return false;
#endif
  if (od_xfer_owns_hardware() || s_xfer_app.mode != XFER_APP_IDLE || !screen_supported(d)) return false;
  displayed_etag_forget();

  /* NO PANEL TABLE, so a device with no drive packets has no boot screen. That is the normal
   * state straight after an OTA, so a failed attempt must NOT latch: the config-reload path
   * calls this again so that writing drive packets brings the boot screen up without a power
   * cycle. Say so, since an undriven panel looks exactly like one driven white. */
  if (!od_epd_shim_available(d)) {
    OD_DIAG("[OD] boot screen: no drive packets; will retry after the next config write\r\n");
    return false;
  }
  display_power_set(true);
  /* Mode 0 by convention is the plain full refresh. */
  if (!od_epd_shim_begin(d->instance_number, 0u, d->rotation,
                         d->dc_pin, d->reset_pin, d->busy_pin, d->cs_pin,
                         d->data_pin, d->clk_pin)) {
    OD_DIAG("[OD] boot screen: mode 0 unavailable; will retry after the next config write\r\n");
    display_power_set(false);
    return false;
  }
  ok = kind == OD_SETUP_SCREEN_NORMAL ? render_boot_screen(opendisplay_get_global_config())
                                      : render_setup_screen(opendisplay_get_global_config(), kind, code);
  if (!ok) {
    OD_DIAG("[OD] boot screen render failed; skipping refresh\r\n");
  } else {
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
    /* BUSY can time out after the refresh command has reached the panel. */
    ok = od_epd_shim_finish() || !od_epd_io_silabs()->faulted();
  }
  od_epd_shim_sleep();
  display_power_set(false);
  return ok;
}

static void boot_screen_set(bool applied)
{
  s_boot_applied = applied;
  opendisplay_ble_boot_screen_due(!applied);
}

extern "C" void opendisplay_display_boot_apply(void)
{
  const struct DisplayConfig *d = display_cfg();
  s_key_redraw = false;
  if (s_boot_applied || d == nullptr) {
    return;
  }
  /* Latch only once the panel has really been driven, so a later config write cannot redraw
   * the boot screen over a user's image. */
  if (boot_pass(d, OD_SETUP_SCREEN_NORMAL, 0u)) {
    boot_screen_set(true);
  }
}

extern "C" void opendisplay_display_boot_skip(void)
{
  s_boot_applied = display_cfg() != nullptr;
}

/* A config write is ACKed before its redraw: the ACK is only QUEUED when the handler returns,
 * and a 20-35 s refresh run inline would hold it past the host's 5 s bound, so a successful
 * write would report as a timeout. The request is serviced from the loop, and only with no link
 * open and advertising paused (od_link_policy.h): the refresh does not run the Bluetooth host. */
static struct od_panel_defer s_boot_defer;

/* SECURITY_V2 7.8 / FACTORY_RESET.md 4 (od_claim_app.h). A drawn setup screen also latches the
 * boot screen, so a config write in claim mode does not paint the normal screen over it.
 *
 * The draw blocks the loop like the boot screen does. With no link open (SETUP, RESET),
 * connectable advertising is held off for its duration so no peer opens a link into the stalled
 * host (od_link_policy.h). The CODE screen is drawn for the claimant on its open link, which
 * waits for it by design (SECURITY_V2 7.8); a pause already owned by the boot-screen deferral is
 * left to it. */
extern "C" bool od_claim_app_draw(enum od_setup_screen kind, uint32_t code)
{
  const struct DisplayConfig *d = display_cfg();
  bool paused = false;
  bool ok;

  if (d == nullptr || kind == OD_SETUP_SCREEN_NORMAL) {
    return false;
  }
  if (opendisplay_pipe_connection() == 0xFFu && !od_panel_defer_adv_paused(&s_boot_defer)) {
    opendisplay_ble_set_connectable(false);
    paused = true;
  }
  ok = boot_pass(d, kind, code);
  if (paused) {
    opendisplay_ble_set_connectable(true);
  }
  if (!ok) {
    return false;
  }
  boot_screen_set(true);
  return true;
}

extern "C" void opendisplay_display_boot_request(void)
{
  if (!s_boot_applied) {
    od_panel_defer_request(&s_boot_defer);
  }
}

/* SECURITY_V2 10.7 (od_sec2_app.h): the key lines went stale, so the NORMAL boot screen is drawn
 * again over whatever the panel shows. Like every BG22 boot pass it waits for the link to close
 * (s_boot_defer): the refresh blocks the Bluetooth host. */
extern "C" void od_sec2_app_key_screen_changed(void)
{
  if (od_claim_mode_active()) {
    return;
  }
  boot_screen_set(false);
  s_key_redraw = true;
  od_panel_defer_request(&s_boot_defer);
}

/* A drawn picture takes the place of a boot screen that is still due, but not of that redraw. */
static void boot_screen_replaced(void)
{
  if (!s_key_redraw) {
    boot_screen_set(true);
  }
}

extern "C" void od_xfer_app_prepare_start(void)
{
  if (s_xfer_app.mode != XFER_APP_IDLE) {
    opendisplay_display_abort();
  }
}

extern "C" bool od_xfer_app_panel_info(od_xfer_panel_info_t *out)
{
  const struct DisplayConfig *d = display_cfg();

  if (out == nullptr || d == nullptr) {
    return false;
  }
  memset(out, 0, sizeof(*out));
  /* No drive packets: every upload start NACKs needs-migration before the panel is touched. */
  out->needs_migration = !od_epd_shim_available(d);
  out->compression_ok = (d->transmission_modes & (OD_TRANSMISSION_MODE_STREAMING_DECOMPRESSION | OD_TRANSMISSION_MODE_ZIP)) != 0u;
  if (od_color_display_geometry(d, d->color_scheme,
                               &out->geometry) != OD_COLOR_OK && !out->needs_migration) {
    return false;
  }
  out->width = d->pixel_width;
  out->height = d->pixel_height;
  out->partial_enabled = false;
  return true;
}

/* The panel is up in mode 0: stream a full frame of `geometry` through xfer_app_write_full,
 * which owns the plane split. Shared by a 0x0070 upload and a draw from a stored slot. */
static void xfer_app_adopt_full(const od_color_geometry_t *geometry)
{
  s_xfer_app.mode = XFER_APP_FULL;
  s_xfer_app.geometry = *geometry;
  s_xfer_app.current_plane = geometry->initial_plane == OD_COLOR_PLANE_0 ? 0u : 1u;
  s_xfer_app.panel_up = true;
}

extern "C" bool od_xfer_app_begin_store(uint8_t slot, const od_color_geometry_t *geometry,
                             bool was_protected)
{
    (void)was_protected;
  const struct DisplayConfig *d = display_cfg();

  if (d == nullptr) {
    return false;
  }
  od_flash_store_wake();
  if (!od_store_begin(slot, d->pixel_width, d->pixel_height, d->color_scheme,
                      1u, geometry->total_bytes)) {
    od_flash_store_sleep();
    return false;
  }
  s_xfer_app.mode = XFER_APP_STORE;
  s_xfer_app.geometry = *geometry;
  return true;
}

extern "C" bool od_action_app_display_busy(void)
{
  // Refresh and action service run synchronously on the same loop.
  return s_pending_slot >= 0 || s_boot_defer.pending;
}

bool opendisplay_display_slot_pending(void)
{
  return s_pending_slot >= 0;
}

extern "C" void od_action_app_invalidate(bool reset_slideshow)
{
  s_pending_slot = -1;
  if (reset_slideshow) {
    od_slideshow_reset();
  }
}

extern "C" bool opendisplay_display_config_busy(void)
{
  // Deferred boot draws run only after the link closes and read the config then.
  return od_xfer_owns_hardware() || od_store_storing() || s_xfer_app.mode != XFER_APP_IDLE ||
         s_pending_slot >= 0;
}

extern "C" bool od_xfer_app_begin_full(const od_color_geometry_t *geometry)
{
  const struct DisplayConfig *d = display_cfg();

  displayed_etag_forget();

  if (d == nullptr || geometry == nullptr || geometry->total_bytes == 0u
      || geometry->layout == OD_COLOR_LAYOUT_SPLIT_HALVES) {
    return false;
  }
  /* A device with no drive packets cannot be driven at all now -- there is no built-in panel
   * table left to fall back to. Refusing here is what makes that visible as a failed upload
   * rather than as a panel that stays blank after a successful one. */
  if (!od_epd_shim_available(d)) {
    return false;
  }

  memset(&s_xfer_app, 0, sizeof(s_xfer_app));

  display_power_set(true);
  /* Mode 0 by convention is the plain full refresh. */
  if (!od_epd_shim_begin(d->instance_number, 0u, d->rotation,
                         d->dc_pin, d->reset_pin, d->busy_pin, d->cs_pin,
                         d->data_pin, d->clk_pin)) {
    if (od_epd_shim_last_rc() == OD_EPD_RC_BUSY) {
      od_xfer_app_note_start_error(OD_ERR_PANEL_BUSY);
    }
    display_power_set(false);
    return false;
  }
  xfer_app_adopt_full(geometry);
  return true;
}

/* Both full-frame shapes stream through the same write and refresh: an ordinary 0x0070 upload
 * (FULL) and a config-declared multi-pass mode (DRIVE), which differs only in advancing the
 * pass at each frame boundary inside xfer_app_write_full. */
static bool xfer_app_streaming(void)
{
  return s_xfer_app.mode != XFER_APP_IDLE;
}

extern "C" uint32_t od_xfer_app_write(uint32_t stream_offset, od_span_t data)
{
  if (!od_span_valid(data) || data.n == 0u || data.n > UINT32_MAX
      || !xfer_app_streaming()) {
    return 0u;
  }
  if (xfer_app_write_full(stream_offset, data)) {
    return (uint32_t)data.n;
  }
#if OD_CAP_DRIVE_WRITE
  if (s_xfer_app.mode == XFER_APP_DRIVE) {
    od_xfer_note_drive_write_error(OD_ERR_DRIVE_RUNTIME);
  }
#endif
  return 0u;
}

extern "C" od_mut_span_t od_xfer_app_inflate_scratch(void)
{
  return od_mut_span_make(s_decompression_chunk, OPENDISPLAY_DECOMPRESSION_CHUNK_SIZE);
}

extern "C" void od_xfer_app_abort(od_xfer_abort_reason_t reason)
{
  (void)reason;
  opendisplay_display_abort();
}

extern "C" od_xfer_barrier_t od_xfer_app_before_refresh(const od_reply_t *owner)
{
  const uint32_t deadline = od_xfer_app_now_ms() + OD_REFRESH_TX_TIMEOUT_MS;
  return owner != nullptr
      && opendisplay_pipe_flush_before_refresh(owner->tag, deadline)
      ? OD_XFER_BARRIER_PROCEED : OD_XFER_BARRIER_ABORT;
}

extern "C" void od_xfer_app_barrier_abort(const od_reply_t *owner)
{
  opendisplay_display_abort();
  if (owner != nullptr) {
    opendisplay_pipe_abort_xfer_barrier(owner->tag);
  }
}

extern "C" bool od_xfer_app_refresh(uint8_t mode, bool *completed)
{
  if (completed == nullptr || !xfer_app_streaming()) {
    return false;
  }
  if (s_xfer_app.mode == XFER_APP_STORE) {
    uint32_t digest = 0u;
    const bool stored = od_store_finish(&digest);
    od_flash_store_sleep();
    memset(&s_xfer_app, 0, sizeof(s_xfer_app));
    *completed = stored;
    return true;
  }
  if (!s_xfer_app.panel_up) {
    return false;
  }
  /* `mode` is not consulted: which waveform runs was fixed when the drive mode was selected
   * at begin, and a refresh-mode byte cannot retarget it mid-transfer. finishPass runs the
   * sequence tail -- power-on, refresh opcode, BUSY wait -- so there is no separate refresh
   * call and no wait loop here. */
  (void)mode;
  od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
  const int rc = od_epd_shim_finish_rc();
  if (s_xfer_app.mode == XFER_APP_DRIVE && rc != OD_EPD_RC_OK && rc != OD_EPD_RC_BUSY) {
    return false;  // Transfer abort owns panel cleanup on an execution fault.
  }
  od_epd_shim_sleep();
  display_power_set(false);
  memset(&s_xfer_app, 0, sizeof(s_xfer_app));
  *completed = rc == OD_EPD_RC_OK;
  if (*completed) {
    boot_screen_replaced();
  }
  return true;
}

extern "C" uint32_t od_xfer_app_now_ms(void)
{
  return od_hal_uptime_ms();
}

/* ------------------------------------------------------------------- displayed etag (2.5) --- */

/* The id of the frame the glass shows, for CMD_DRIVE_WRITE_START's ETAG check. RAM only, so a
 * reboot (which draws the boot screen) leaves 0; every draw that is not an od_xfer transfer
 * forgets it below, and 0x0072 END sets it after a completed refresh. */
static uint32_t s_displayed_etag;

static void displayed_etag_forget(void)
{
  s_displayed_etag = 0u;
}

extern "C" uint32_t od_xfer_app_displayed_etag(void)
{
  return s_displayed_etag;
}

extern "C" void od_xfer_app_set_displayed_etag(uint32_t etag)
{
  s_displayed_etag = etag;
}

/* ------------------------------------------------------------- display from a stored slot --- */

extern "C" bool od_display_from_slot_arm(uint8_t index)
{
  const struct DisplayConfig *d = display_cfg();
  od_store_slot_t slot;

  if (d == nullptr || s_xfer_app.mode != XFER_APP_IDLE || s_spi_raw_open) {
    return false;
  }
  od_flash_store_wake();
  const bool valid = od_store_slot(index, &slot) && slot.state == OD_SLOT_VALID;
  od_flash_store_sleep();
  if (!valid) {
    return false;
  }
  /* A stored plane set is only meaningful for the panel it was rendered for. Refusing a
   * mismatch here is the difference between "that slot is for another panel" and a frame that
   * renders as noise and looks like a broken driver. */
  if (slot.width != d->pixel_width || slot.height != d->pixel_height ||
      slot.colour_scheme != d->color_scheme) {
    return false;
  }
  displayed_etag_forget();
  if (s_pending_slot >= 0) {
    od_action_slot_done(od_hal_uptime_ms());
  }
  s_pending_slot = (int16_t)index;
  return true;
}

static void display_slot(uint8_t index);

/* Let the transport drain replies before the refresh can block the application loop. */
extern "C" void opendisplay_display_service(void)
{
  switch (od_panel_defer_poll(&s_boot_defer, opendisplay_pipe_connection() != 0xFFu,
                              od_txq_depth() != 0u || od_xfer_active())) {
  case OD_PANEL_DEFER_PAUSE_ADV:
    opendisplay_ble_set_connectable(false);
    return;
  case OD_PANEL_DEFER_RUN:
    opendisplay_display_boot_apply();
    if (od_panel_defer_done(&s_boot_defer)) {
      opendisplay_ble_set_connectable(true);
    }
    break;
  case OD_PANEL_DEFER_IDLE:
  case OD_PANEL_DEFER_WAIT:
    break;
  }
  if (s_pending_slot < 0 || s_spi_raw_open) {
    return;
  }
  if (opendisplay_pipe_connection() != 0xFFu) {
    (void)opendisplay_pipe_flush_before_refresh(opendisplay_pipe_connection_tag(),
                                               od_hal_uptime_ms() + OD_REFRESH_TX_TIMEOUT_MS);
  }
  if (s_pending_slot < 0 || s_spi_raw_open) {
    return;
  }
  const uint8_t index = (uint8_t)s_pending_slot;
  s_pending_slot = -1;

  /* A transfer that started meanwhile replaces the draw, and an upload to a slot owns the flash. */
  if (s_xfer_app.mode == XFER_APP_IDLE) {
    od_flash_store_wake();
    display_slot(index);
    od_flash_store_sleep();
  }
  od_action_slot_done(od_hal_uptime_ms());
}

static void display_slot(uint8_t index)
{
  const struct DisplayConfig *d = display_cfg();
  od_store_slot_t slot;
  od_color_geometry_t geometry;
  if (d == nullptr || !od_store_slot(index, &slot) || slot.state != OD_SLOT_VALID) {
    return;
  }
  /* The stored bytes are a 0x0070 frame for this panel, planes included; the arm already
   * checked width, height and scheme. */
  if (od_color_display_geometry(d, d->color_scheme, &geometry)
          != OD_COLOR_OK
      || geometry.layout == OD_COLOR_LAYOUT_SPLIT_HALVES
      || geometry.total_bytes != slot.payload_len) {
    return;
  }

  display_power_set(true);
  if (!od_epd_shim_begin(d->instance_number, 0u, d->rotation,
                         d->dc_pin, d->reset_pin, d->busy_pin, d->cs_pin,
                         d->data_pin, d->clk_pin)) {
    display_power_set(false);
    return;
  }
  od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
  xfer_app_adopt_full(&geometry);
  /* Streamed in the same 256-byte steps the transport uses, through the same plane split. The
   * decompression scratch is reused as the read buffer: this path owns the panel, so no
   * transfer can be in flight competing for it, and a second buffer is RAM this part does not
   * have. */
  uint32_t off = 0u;
  bool ok = true;
  while (off < slot.payload_len && ok) {
    uint32_t n = slot.payload_len - off;
    if (n > OPENDISPLAY_DECOMPRESSION_CHUNK_SIZE) {
      n = OPENDISPLAY_DECOMPRESSION_CHUNK_SIZE;
    }
    ok = od_store_read(index, off, s_decompression_chunk, n)
      && xfer_app_write_full(off, od_span_make(s_decompression_chunk, n));
    off += n;
    od_claim_mode_tick_wait();
  }
  if (ok && od_epd_shim_finish()) {
    od_slideshow_note_refresh(true, index, slot.digest);
    boot_screen_replaced();
  }
  od_epd_shim_sleep();
  display_power_set(false);
  memset(&s_xfer_app, 0, sizeof(s_xfer_app));
}

#if OD_EPD_WITH_ASYNC
const struct od_config *od_claim_app_screen(struct od_boot_bufs *bufs, bool *busy, bool *native)
{
    // An ordinary boot draw waits for disconnect. Claim can replace it on the config link.
    *busy = claim.epd || s_spi_raw_open || s_key_redraw || opendisplay_display_config_busy();
    *native = false;
    bufs->row = s_boot_row;
    bufs->row_len = sizeof s_boot_row;
    return opendisplay_get_global_config();
}

unsigned od_claim_app_row(const DisplayConfig *d, enum od_bc_panel_job job,
                          uint32_t code, uint16_t y, uint8_t plane, const uint8_t codes[4])
{
    const int rot = d->rotation;
    const uint16_t w = rot & 1 ? d->pixel_height : d->pixel_width;
    const uint16_t h = rot & 1 ? d->pixel_width : d->pixel_height;
    screen_rows rows;
    if (rot > 3 || w < 66 || h < 9 || y >= d->pixel_height ||
        job < OD_BC_CLEAR || job > OD_BC_CODE || code > 999999 ||
        !screen_prepare(d, true, &rows)) return 0;

    char digits[] = "000 000";
    const char *text = digits;
    for (int i = 6; i >= 0; --i) {
        if (i == 3) continue;
        digits[i] = (char)('0' + code % 10);
        code /= 10;
    }
    struct boot_layout layout = {};
    const unsigned n = job == OD_BC_CLEAR ? 0 : 1;
    if (n && !boot_layout(w, h, &text, n, 0, 0, false, false, &layout, true)) return 0;
    screen_row(d, rows, y, plane, codes, layout, &text, n, nullptr, rot);
    return rows.pitch;
}

/* The claim ends with the boot screen, or with white on a panel too small for its QR: the code must
 * go. The texts are built again for every row: RAM is short. */
static unsigned claim_boot_row(const DisplayConfig *d, uint16_t y, uint8_t plane,
                               const uint8_t codes[4])
{
    screen_rows rows;
    struct boot_layout layout;
    struct boot_text t;
    const bool ok = screen_prepare(d, true, &rows) &&
                    boot_text_build(opendisplay_get_global_config(), &t) &&
                    boot_layout(d->pixel_width, d->pixel_height, t.lines, 5u, BOOT_NO_BIG,
                                claim.qr.size + 8, false, false, &layout);
    if (ok) screen_row(d, rows, y, plane, codes, layout, t.lines, 5u, &claim.qr, 0);
    memset(&t, 0, sizeof t);
    return ok ? rows.pitch : od_claim_app_row(d, OD_BC_CLEAR, 0, y, plane, codes);
}

static bool claim_boot_qr(void)
{
    struct boot_text t;
    const bool ok = boot_text_build(opendisplay_get_global_config(), &t) &&
                    screen_qr(&claim.qr, t.url);
    memset(&t, 0, sizeof t);
    return ok;
}

static od_epd_t *claim_inspect(struct od_bc_snapshot *s, uint32_t *drain_ms)
{
    struct od_boot_bufs bufs;
    bool busy, native;
    const od_config *cfg = od_claim_app_screen(&bufs, &busy, &native);
    s->busy |= busy;
    s->configured = cfg && cfg->display_count;
    if (s->busy || !s->configured) return nullptr;
    const DisplayConfig *d = &cfg->displays[0];
    if (!screen_supported(d) || !od_claim_app_row(d, OD_BC_CLEAR, 0, 0, 0, nullptr)) return nullptr;
    od_epd_t *epd = od_claim_app_select(d);
    unsigned settle = cfg->system_config.pwr_pin == GPIO_PIN_UNUSED ? 0 : OD_CONFIG_RAIL_SETTLE_MAX_MS;
    if (!epd || (epd->desc->busy_usable && !od_epd_io_silabs_pin_valid(d->busy_pin)) ||
        !od_claim_epd_check(epd, d, screen_planes(d), settle, drain_ms)) return nullptr;
    return epd;
}

void od_claim_app_panel_snapshot(struct od_bc_snapshot *s)
{
    s->drawable = claim_inspect(s, nullptr) != nullptr;
    s->config_id = od_config_store_generation();
}

od_epd_t *od_claim_epd_prepare(enum od_bc_panel_job job, uint32_t code)
{
    struct od_bc_snapshot s = {};
    if (claim.epd || job < OD_BC_CLEAR || job > OD_BC_RESTORE_RETRY || code > 999999) return nullptr;
    if (job >= OD_BC_RESTORE && !claim_boot_qr()) return nullptr;
    claim.epd = claim_inspect(&s, &claim.guard.drain_ms);
    if (!claim.epd) return nullptr;
    claim.display = display_cfg();
    if (claim.display->color_scheme == OD_COLOR_SCHEME_GRAY4)
        od_cfg_gray4_code_map(claim.display->instance_number, claim.display->panel_ic_type, claim.codes);
    claim.config_id = od_config_store_generation();
    claim.job = job;
    claim.code = code;
    if (job == OD_BC_CODE) {
        // The code must leave the panel: the boot screen is due until OD_BC_RESTORE is drawn.
        boot_screen_set(false);
        od_panel_defer_request(&s_boot_defer);
    }
    displayed_etag_forget();
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
    od_claim_app_screen_lock(true);
    if (display_power_switch(true)) claim.ready_at = od_claim_app_now_ms() + rail_settle_ms();
    return claim.epd;
}

int od_claim_app_power_poll(void)
{
    if (claim.config_id != od_config_store_generation()) return OD_EPD_RC_STALE;
    if (od_claim_app_now_ms() < claim.ready_at) return OD_EPD_RC_WAIT;
    claim.initialized = od_claim_app_power_up(claim.display);
    return claim.initialized ? OD_EPD_RC_OK : OD_EPD_RC_IO;
}

enum od_claim_chunk od_claim_epd_emit(od_epd_t *epd, uint8_t pass)
{
    if (pass || !epd || epd != claim.epd) return OD_CLAIM_IO_ERROR;
    const DisplayConfig *d = claim.display;
    unsigned pitch = claim.job >= OD_BC_RESTORE
        ? claim_boot_row(d, claim.y, claim.plane, claim.codes)
        : od_claim_app_row(d, claim.job, claim.code, claim.y, claim.plane, claim.codes);
    if (!pitch) return OD_CLAIM_IO_ERROR;
    uint8_t *row = s_boot_row;
    if (d->color_scheme == OD_COLOR_SCHEME_GRAY4) {
        row += pitch;
        pitch = (d->pixel_width + 7u) / 8u;
    }
    if (!screen_write(d, claim.plane, row, pitch)) return OD_CLAIM_IO_ERROR;
    if (++claim.y < d->pixel_height) return OD_CLAIM_MORE;
    claim.y = 0;
    return ++claim.plane < screen_planes(d) ? OD_CLAIM_NEXT_PLANE : OD_CLAIM_END_PASS;
}

bool od_claim_epd_retired(bool aborting, uint64_t deadline, bool *ok, uint64_t *completed)
{
    if (!claim.epd) return false;
    if (claim.initialized) {
        if (!od_claim_epd_isolated(claim.epd, &claim.guard, aborting, deadline, ok, completed))
            return false;
    } else {
        *completed = od_claim_app_now_ms();
        *ok = false;
    }
    display_power_set(false);
    memset(s_boot_row, 0, sizeof s_boot_row);
    if (*ok && s_boot_defer.pending && !s_key_redraw &&
        (claim.job == OD_BC_RESTORE || claim.job == OD_BC_RESTORE_RETRY)) {
        boot_screen_set(true);
        s_boot_defer.pending = false;
        if (od_panel_defer_done(&s_boot_defer)) opendisplay_ble_set_connectable(true);
    }
    od_claim_app_screen_lock(false);
    claim = {};
    return true;
}
#endif
