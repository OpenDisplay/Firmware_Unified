/* drive_cmd: the shared CMD_DRIVE_WRITE_START (0x0085) and CMD_SPI_RAW (0x0084) handlers, over
 * the real od_epd_cfg / od_epd / od_xfer below them and a fake target seam above the panel.
 *
 * Asserts the exact reply bytes of every ACK and NACK, that every refusal after the panel came
 * up takes it down again, and which refusals reach the bus at all. BG22 keeps its own 0x0085
 * handler (targets/efr32bg22-slc/od_cmd_drive.c), covered by silabs_fault_test; this is the
 * Nordic / ESP32 one. Links the BG22-profile archive because that is the one host build with
 * OD_CAP_DRIVE_WRITE and OD_CAP_SPI_RAW set; the handlers have no BG22-specific code.
 */
#include "od_check.h"
#include "drive_fixture.h"

#include "od_caps.h"
#include "od_cfg_index.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_drive_app.h"
#include "od_epd.h"
#include "od_epd_cfg.h"
#include "od_epd_lut.h"
#include "od_inflate_app.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_config_store.h"
#include "od_spi_raw_app.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "od_zlib_inflate.h"
#include "opendisplay_protocol.h"

typedef char drive_cap_on[(OD_CAP_DRIVE_WRITE && OD_CAP_SPI_RAW) ? 1 : -1];

/* ------------------------------------------------------------------------ reply capture -- */

static uint8_t  g_rep[16];
static uint16_t g_rep_n;
static unsigned g_replies;

od_txq_status_t od_reply(od_tx_reservation_t *r, const od_reply_t *rp, const uint8_t *frame,
                         uint16_t len)
{
    (void)r; (void)rp;
    g_replies++;
    g_rep_n = len < sizeof g_rep ? len : (uint16_t)sizeof g_rep;
    memcpy(g_rep, frame, g_rep_n);
    return OD_TXQ_OK;
}
od_txq_status_t od_reply_plain(od_tx_reservation_t *r, const od_reply_t *rp,
                               const uint8_t *frame, uint16_t len)
{
    return od_reply(r, rp, frame, len);
}

/* No session in this fixture, so a refusal is the plaintext reply. */
od_txq_status_t od_reply_refusal(od_tx_reservation_t *r, const od_reply_t *rp,
                                 const uint8_t *frame, uint16_t len)
{
    return od_reply_plain(r, rp, frame, len);
}

static bool reply_is(const uint8_t *want, uint16_t n)
{
    return g_rep_n == n && memcmp(g_rep, want, n) == 0;
}

/* --------------------------------------------------------------------- target seam fake -- */

static struct DisplayConfig g_disp;
static bool g_have_disp = true;
static bool g_up;
static unsigned g_ups, g_downs, g_aborts;
static int8_t g_temp = OD_DRIVE_TEMP_UNKNOWN;
static bool g_stuck_busy;
static od_epd_cfg_stream_t g_stream;
static bool g_streaming;
static const od_epd_cfg_bus_t *g_drive_bus = &FX_BUS;

const struct DisplayConfig *od_drive_app_display(void) { return g_have_disp ? &g_disp : NULL; }
const od_epd_cfg_bus_t *od_drive_app_bus(void) { return g_drive_bus; }
void od_drive_app_abort(void)
{
    g_aborts++;
    if (g_up && g_streaming) {
        od_epd_cfg_sleep();
    }
    g_streaming = false;
    g_up = false;
}
bool od_drive_app_panel_up(const struct DisplayConfig *d)
{
    (void)d;
    g_ups++;
    g_up = true;
    fx_busy_level = (int)od_epd_cfg_busy_idle_level();
    fx_busy_release_after = g_stuck_busy ? 1000000u : 0u;
    return true;
}
void od_drive_app_panel_down(void) { g_downs++; g_up = false; }
bool od_drive_app_adopt(const od_color_geometry_t *frame, uint8_t passes, bool compressed,
                        od_span_t tail)
{
    g_streaming = od_epd_cfg_stream_init(&g_stream, frame, passes, compressed, tail.p,
                                         (uint16_t)tail.n);
    return g_streaming;
}
int8_t od_drive_app_temp_c(void) { return g_temp; }
static bool g_panel_busy;
bool od_drive_app_panel_busy(void) { return g_panel_busy; }

#if OD_DRIVE_NATIVE
/* A built-in controller (0xB3): it draws MONO and GRAY16 with waveforms 0..7. */
static bool g_native;
static unsigned g_native_adopts;
static uint8_t g_native_scheme = 0xEEu, g_native_wave = 0xEEu, g_native_clear = 0xEEu;
static uint32_t g_native_bytes;
bool od_drive_app_native(void) { return g_native; }
bool od_drive_app_native_accepts(uint8_t scheme, uint8_t waveform)
{
    return (scheme == OD_COLOR_SCHEME_MONO || scheme == OD_COLOR_SCHEME_GRAY16) &&
           (waveform <= 7u || waveform == OD_DRIVE_NATIVE_LOAD_STATE);
}
/* g_state_valid: the controller's record matches the glass. g_state_known: it can take a prior
 * (load-state mode). Which modes need the record is the config's FAST flag. */
static bool g_state_valid = true, g_state_known = true;
bool od_drive_app_native_ready(uint8_t *waveform, bool needs_record, bool prior_claimed,
                               bool may_substitute)
{
    if (!needs_record || g_state_valid) {
        return true;
    }
    if (!may_substitute || (prior_claimed && g_state_known)) {
        return false;
    }
    *waveform = 2u;
    return true;
}
static bool g_native_has_rect;
static od_drive_rect_t g_native_rect;
static bool g_native_has_list;
static od_drive_rect_list_t g_native_list;
bool od_drive_app_native_adopt(const od_color_geometry_t *frame, uint8_t scheme, uint8_t clear,
                               uint8_t waveform, const od_drive_rect_t *rect,
                               const od_drive_rect_list_t *list)
{
    g_native_adopts++;
    g_native_scheme = scheme;
    g_native_wave = waveform;
    g_native_clear = clear;
    g_native_bytes = frame->total_bytes;
    g_native_has_rect = rect != NULL;
    if (rect != NULL) {
        g_native_rect = *rect;
    }
    g_native_has_list = list != NULL;
    if (list != NULL) {
        g_native_list = *list;
    }
    return true;
}
#endif

/* od_xfer's target seam: DATA lands in the drive stream, as on Nordic; on a built-in controller
 * it lands in the controller, which takes no more than the adopted frame. */
void od_inflate_app_reset(uint32_t expected) { od_zlib_stream_reset(expected); }
od_zlib_status_t od_inflate_app_push(od_span_t input, bool final)
{ return od_zlib_stream_push(input.p, input.n, final); }
od_zlib_status_t od_inflate_app_poll(uint8_t *out, size_t cap, size_t *produced)
{ return od_zlib_stream_poll(out, cap, produced); }
const char *od_inflate_app_error(void) { return od_zlib_stream_error(); }
uint32_t od_inflate_app_output_count(void) { return od_zlib_stream_output_count(); }
bool od_xfer_app_panel_info(od_xfer_panel_info_t *out)
{
    return od_color_display_geometry(&g_disp, g_disp.color_scheme, &out->geometry) == OD_COLOR_OK;
}
void od_xfer_app_prepare_start(void) {}
bool od_xfer_app_begin_full(const od_color_geometry_t *g)
{
    return od_epd_cfg_load_for_drive(&g_disp, g_drive_bus) &&
           od_epd_cfg_select(0u, NULL) && od_drive_app_panel_up(&g_disp) &&
           od_epd_cfg_begin_pass(0u) && od_drive_app_adopt(g, 1u, false, od_span_none());
}
uint32_t od_xfer_app_write(uint32_t o, od_span_t d)
{
#if OD_DRIVE_NATIVE
    if (g_native) {
        return (uint64_t)o + d.n <= g_native_bytes ? (uint32_t)d.n : 0u;
    }
#endif
    if (!g_streaming || !od_epd_cfg_stream_write(&g_stream, o, d.p, d.n, NULL)) {
        od_xfer_note_drive_write_error(g_stream.write_error);
        return 0u;
    }
    return (uint32_t)d.n;
}
od_mut_span_t od_xfer_app_inflate_scratch(void)
{
    static uint8_t scratch[64];

    return od_mut_span_make(scratch, sizeof scratch);
}
void od_xfer_app_abort(od_xfer_abort_reason_t reason) { (void)reason; od_drive_app_abort(); }
od_xfer_barrier_t od_xfer_app_before_refresh(const od_reply_t *o)
{
    (void)o;
    CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DIRECT_WRITE_END_ACK }, 2u));
    return OD_XFER_BARRIER_PROCEED;
}
void od_xfer_app_barrier_abort(const od_reply_t *o) { (void)o; }
bool od_xfer_app_refresh(uint8_t m, bool *c)
{
    (void)m;
    *c = od_epd_cfg_finish();
    if (!*c && od_epd_cfg_last_rc() != OD_EPD_RC_BUSY) {
        od_xfer_note_refresh_fault();
    }
    od_epd_cfg_sleep();
    g_streaming = false;
    od_drive_app_panel_down();
    return true;
}
uint32_t od_xfer_app_now_ms(void) { return 0u; }
static uint32_t g_displayed_etag;
uint32_t od_xfer_app_displayed_etag(void) { return g_displayed_etag; }
void od_xfer_app_set_displayed_etag(uint32_t etag) { g_displayed_etag = etag; }

/* SPI_RAW's seam, as Nordic and ESP32 implement it over od_epd_cfg. */
static bool g_raw_open;
int opendisplay_display_spi_raw_open(bool run_panel_init)
{
    const struct DisplayConfig *d = od_drive_app_display();

    od_drive_app_abort();
    g_raw_open = false;
    if (d == NULL || !od_epd_cfg_load(d, &FX_BUS)) {
        return -OD_ERR_SPI_RAW_NO_CONFIG;
    }
    if (!od_drive_app_panel_up(d)) {
        return -OD_ERR_SPI_RAW_PANEL;
    }
    if (run_panel_init && (!od_epd_cfg_select(0u, NULL) || !od_epd_cfg_begin_pass(0u))) {
        od_drive_app_panel_down();
        return -OD_ERR_SPI_RAW_PANEL;
    }
    if (run_panel_init) {
        od_epd_cfg_raw_detach();
    }
    g_raw_open = true;
    return 0;
}
int opendisplay_display_spi_raw_cmd(const uint8_t *data, uint16_t len)
{
    if (!g_raw_open) return -OD_ERR_SPI_RAW_NOT_OPEN;
    if (data == NULL || len == 0u) return -OD_ERR_SPI_RAW_BAD_ARGS;
    od_epd_cfg_raw_cmd(data, len);
    return 0;
}
int opendisplay_display_spi_raw_data(const uint8_t *data, uint16_t len)
{
    if (!g_raw_open) return -OD_ERR_SPI_RAW_NOT_OPEN;
    if (data == NULL || len == 0u) return -OD_ERR_SPI_RAW_BAD_ARGS;
    od_epd_cfg_raw_data(data, len);
    return 0;
}
int opendisplay_display_spi_raw_busy(uint32_t timeout_ms, uint16_t *elapsed, bool *still)
{
    if (!g_raw_open) return -OD_ERR_SPI_RAW_NOT_OPEN;
    od_epd_cfg_raw_busy(timeout_ms, elapsed, still);
    return 0;
}
int opendisplay_display_spi_raw_reset(uint8_t hold_ms)
{
    if (!g_raw_open) return -OD_ERR_SPI_RAW_NOT_OPEN;
    od_epd_cfg_raw_reset(hold_ms);
    return 0;
}
void opendisplay_display_spi_raw_close(void)
{
    if (g_raw_open) od_drive_app_panel_down();
    g_raw_open = false;
}
bool opendisplay_display_spi_raw_is_open(void) { return g_raw_open; }

/* GPIO seam: pin 7 stands in for a pin the target protects. Records the last call so a test
 * can see that the handler passed pin and mode through untouched. */
static uint8_t g_gpio_pin = 0xFFu, g_gpio_mode = 0xFFu;
int opendisplay_display_spi_raw_gpio(uint8_t pin, uint8_t mode, uint8_t *level_out)
{
    if (pin == 7u) return -OD_ERR_SPI_RAW_BAD_ARGS;
    g_gpio_pin = pin;
    g_gpio_mode = mode;
    *level_out = (mode == OD_SPI_RAW_GPIO_OUT_HIGH || mode == OD_SPI_RAW_GPIO_IN_PULLUP) ? 1u : 0u;
    return 0;
}

/* ------------------------------------------------------------------------------ helpers -- */

static od_tx_reservation_t g_res;

static od_cmd_result_t start(const uint8_t *b, size_t n)
{
    od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, &g_res,
                                       (uint16_t)(n + 2u), false);
    g_rep_n = 0u;
    fx_bus_clear();
    fx_busy_level = 1;
    return od_cmd_app_drive_write_start(&ctx, od_span_make(b, n));
}

static od_cmd_result_t raw(const uint8_t *b, size_t n)
{
    od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, &g_res,
                                       (uint16_t)(n + 2u), false);
    g_rep_n = 0u;
    return od_cmd_app_spi_raw(&ctx, od_span_make(b, n));
}

static uint8_t g_b[700];
static bool g_with_sleep;   /* store_cfg: give the panel a sleep sequence [2][0x07][0xA5] END */
static bool g_with_multi;   /* store_cfg: add mode 4 "multi" */

/* 16x4 MONO display 0 with modes: 0 "full" [10..30 REJECT], 1 "cold" [-20..0 SUBSTITUTE],
 * 2 "pins" (SET_PIN: unsupported by FX_BUS), 3 "busy" (waits on BUSY before the image), and with
 * g_with_multi 4 "multi" (3 passes, [25..30] SUBSTITUTE, a Spectra colour mode's shape). */
static void store_cfg(bool with_drive)
{
    static const uint8_t seq_ok[] = { 1, 0x12, 0, 3, 2, 0x22, 0xF7, 0, 1 };
    static const uint8_t seq_pin[] = { 0, 6, 0, 1, 0, 3 };
    static const uint8_t seq_busy[] = { 1, 0x12, 0, 1, 0, 3 };
    static const uint8_t panel[18] = { 0, 0x01, 0x01, 0x64, 0x00, 0, 0, 0, 1, 2, 3, 0, 5,
                                       2, 0x07, 0xA5, 0, 0 };
    fx_cfg_t c;

    g_disp = fx_display(0u, 16u, 4u, 0u);
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &g_disp);
    if (with_drive) {
        fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, panel, g_with_sleep ? 18u : 13u);
        const struct { const char *name; int8_t lo, hi; uint8_t pol, passes; const uint8_t *s;
                       uint16_t n; }
        m[] = {
            { "full", 10, 30, OD_DRIVE_TEMP_REJECT, 1u, seq_ok, sizeof seq_ok },
            { "cold", -20, 0, OD_DRIVE_TEMP_SUBSTITUTE, 1u, seq_ok, sizeof seq_ok },
            { "pins", 0, 0, 0, 1u, seq_pin, sizeof seq_pin },
            { "busy", 0, 0, 0, 1u, seq_busy, sizeof seq_busy },
            { "multi", 25, 30, OD_DRIVE_TEMP_SUBSTITUTE, 3u, seq_ok, sizeof seq_ok },
        };
        for (uint8_t i = 0; i < (g_with_multi ? 5u : 4u); i++) {
            memset(g_b, 0, 37u);
            g_b[1] = i;
            strncpy((char *)&g_b[2], m[i].name, 12u);
            g_b[14] = 0xFFu;
            g_b[15] = m[i].passes;
            g_b[16] = (uint8_t)m[i].lo;
            g_b[17] = (uint8_t)m[i].hi;
            g_b[18] = m[i].pol;
            memset(&g_b[19], 0xFF, 8u);
            g_b[35] = (uint8_t)m[i].n;
            memcpy(&g_b[37], m[i].s, m[i].n);
            fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, g_b, 37u + m[i].n);
        }
    }
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
}

#define NACK(err, mode) ((const uint8_t[]){ RESP_NACK, RESP_DRIVE_WRITE_START, (err), (mode) }), 4u

/* A v1 0xAE tail at `at`: [1][flags][budget 0][scrub none][hold none][held_k none][rect_align].
 * Returns its length, 0 for flags 0xFF (no tail). */
static uint16_t put_tail(uint8_t *at, uint8_t flags, uint8_t align)
{
    if (flags == 0xFFu) {
        return 0u;
    }
    at[0] = 1u;
    at[1] = flags;
    at[2] = 0u;
    at[3] = 0xFFu;
    at[4] = 0u;
    at[5] = 0xFFu;
    at[6] = align;
    return 7u;
}

#define AREA OD_DRIVE_MODE_FLAG_AREA
#define FAST OD_DRIVE_MODE_FLAG_FAST

/* [mode][0][flags][0][0][old_etag:4 BE][x][y][w][h] (LE u16). */
static size_t rect_start(uint8_t *b, uint8_t mode, uint8_t flags, uint32_t etag, uint16_t x,
                         uint16_t y, uint16_t w, uint16_t h)
{
    size_t n = 0u;

    b[n++] = mode;
    b[n++] = 0u;
    b[n++] = flags;
    b[n++] = 0u;
    b[n++] = 0u;
    if ((flags & DRIVE_WRITE_FLAG_ETAG) != 0u) {
        b[n++] = (uint8_t)(etag >> 24);
        b[n++] = (uint8_t)(etag >> 16);
        b[n++] = (uint8_t)(etag >> 8);
        b[n++] = (uint8_t)etag;
    }
    if ((flags & DRIVE_WRITE_FLAG_RECT) != 0u) {
        const uint16_t v[4] = { x, y, w, h };
        for (unsigned i = 0; i < 4u; i++) {
            b[n++] = (uint8_t)v[i];
            b[n++] = (uint8_t)(v[i] >> 8);
        }
    }
    return n;
}
#define RECT_CLAIM (DRIVE_WRITE_FLAG_ETAG | DRIVE_WRITE_FLAG_RECT)
#define LIST_CLAIM (RECT_CLAIM | DRIVE_WRITE_FLAG_RECT_LIST)

/* rect_start with `box` as the RECT field, then [count] and `count` rectangles of `r` (LE u16). */
static size_t list_start(uint8_t *b, uint8_t mode, uint8_t flags, uint32_t etag,
                         const uint16_t box[4], uint8_t count, const uint16_t (*r)[4])
{
    size_t n = rect_start(b, mode, flags, etag, box[0], box[1], box[2], box[3]);

    b[n++] = count;
    for (unsigned i = 0; i < count; i++) {
        for (unsigned k = 0; k < 4u; k++) {
            b[n++] = (uint8_t)r[i][k];
            b[n++] = (uint8_t)(r[i][k] >> 8);
        }
    }
    return n;
}

/* -------------------------------------------------------------------------------- tests -- */

static void test_start_args(void)
{
    store_cfg(true);

    CASE("short body: BAD_ARGS, mode byte 0");
    {
        const uint8_t b[4] = { 1, 0, 0, 0 };
        CHECK(start(b, sizeof b) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 0u)));
        CHECK(start(NULL, 0u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 0u)));
    }
    CASE("reserved bytes non-zero: BAD_ARGS echoing the mode");
    {
        const uint8_t b1[5] = { 2, 0, 0, 1, 0 };
        const uint8_t b2[5] = { 2, 0, 0, 0, 0x80 };
        CHECK(start(b1, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 2u)));
        CHECK(start(b2, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 2u)));
    }
    CASE("PIPELINED: UNSUPPORTED before anything is touched");
    {
        const unsigned ups = g_ups, aborts = g_aborts;
        const uint8_t b[5] = { 0, 0, DRIVE_WRITE_FLAG_PIPELINED, 0, 0 };
        CHECK(start(b, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, 0u)));
        CHECK(g_ups == ups && g_aborts == aborts && fx_cmd_count == 0u);
    }
    CASE("no display configured: NO_CONFIG");
    {
        const uint8_t b[5] = { 0, 0, 0, 0, 0 };
        g_have_disp = false;
        CHECK(start(b, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_NO_CONFIG, 0u)));
        g_have_disp = true;
    }
    CASE("a 2.x config without drive packets: NO_CONFIG, the panel never powered");
    {
        const uint8_t b[5] = { 0, 0, 0, 0, 0 };
        store_cfg(false);
        const unsigned ups = g_ups;
        CHECK(start(b, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_NO_CONFIG, 0u)));
        CHECK(g_ups == ups && fx_cmd_count == 0u && !od_xfer_active());
        store_cfg(true);
    }
    CASE("a mode past the declared ones: BAD_MODE echoing it");
    {
        const uint8_t b[5] = { 4, 0, 0, 0, 0 };
        CHECK(start(b, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_MODE, 4u)));
        CHECK(!g_up);
    }
}

static void test_start_temperature(void)
{
    const uint8_t b0[5] = { 0, 0, 0, 0, 0 };
    const uint8_t b1[5] = { 1, 0, 0, 0, 0 };

    store_cfg(true);
    CASE("REJECT out of window: TEMP_RANGE before power-up");
    g_temp = 31;
    {
        const unsigned ups = g_ups;
        CHECK(start(b0, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_TEMP_RANGE, 0u)));
        CHECK(g_ups == ups);
    }
    CASE("REJECT at the inclusive edge: ACK [00 85 mode passes temp]");
    g_temp = 30;
    CHECK(start(b0, 5u) == OD_CMD_OK);
    CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DRIVE_WRITE_START, 0u, 1u, 30u }, 5u));
    CHECK(g_up && od_xfer_active());

    CASE("SUBSTITUTE: the ACK names the mode actually run, the NACK would name the request");
    g_temp = 20;
    CHECK(start(b1, 5u) == OD_CMD_OK);
    CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DRIVE_WRITE_START, 0u, 1u, 20u }, 5u));
    g_temp = -5;
    CHECK(start(b1, 5u) == OD_CMD_OK);
    CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DRIVE_WRITE_START, 1u, 1u, 0xFBu }, 5u));
    g_temp = 50;
    /* SUBSTITUTE falls back to mode 0 only. Mode 2 declares no window ([0,0], covers
     * everything) and is NOT a substitute; mode 0 does not cover 50 C, so TEMP_RANGE. A NACK
     * echoes the requested mode; only an ACK reports a substitution. */
    CHECK(start(b1, 5u) == OD_CMD_NACK &&
          reply_is(NACK(OD_ERR_DRIVE_TEMP_RANGE, 1u)));
    CHECK(!g_up);

    CASE("no reading: policy skipped, ACK temp byte 0x7F");
    g_temp = OD_DRIVE_TEMP_UNKNOWN;
    CHECK(start(b0, 5u) == OD_CMD_OK);
    CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DRIVE_WRITE_START, 0u, 1u, 0x7Fu }, 5u));
}

/* A compressed START declares passes * frame of the mode it asks for. When SUBSTITUTE swaps in
 * mode 0 with fewer passes, that stream cannot become mode 0's: the device says it would have
 * substituted (TEMP_RANGE naming mode 0) instead of BAD_SIZE naming the request, before any panel
 * I/O. An uncompressed START, which declares no size, is still ACKed with mode 0. */
static void test_start_substitute_compressed(void)
{
    /* 16x4 MONO: one frame is 8 bytes, mode 4 declares 3 passes = 24. */
    const uint8_t c24[5 + 4] = { 4, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 24, 0, 0, 0 };
    const uint8_t c8[5 + 4] = { 4, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 8, 0, 0, 0 };
    const uint8_t c17[5 + 4] = { 4, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 17, 0, 0, 0 };
    const uint8_t plain[5] = { 4, 0, 0, 0, 0 };

    g_with_multi = true;
    store_cfg(true);

    CASE("compressed multi-pass START substituted: TEMP_RANGE naming mode 0, nothing driven");
    g_temp = 21;
    {
        const unsigned ups = g_ups;
        CHECK(start(c24, sizeof c24) == OD_CMD_NACK &&
              reply_is(NACK(OD_ERR_DRIVE_TEMP_RANGE, 0u)));
        CHECK(g_ups == ups && !g_up && fx_cmd_count == 0u && !od_xfer_active());
    }
    CASE("the same START uncompressed (py-opendisplay's retry): ACK naming mode 0, 1 pass");
    CHECK(start(plain, sizeof plain) == OD_CMD_OK);
    CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DRIVE_WRITE_START, 0u, 1u, 21u }, 5u));
    od_xfer_reset();
    od_drive_app_abort();

    CASE("compressed and sized for mode 0: ACK naming mode 0, the stream is mode 0's");
    CHECK(start(c8, sizeof c8) == OD_CMD_OK);
    CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DRIVE_WRITE_START, 0u, 1u, 21u }, 5u));
    CHECK(od_xfer_active() && g_stream.total_bytes == 8u);
    od_xfer_reset();
    od_drive_app_abort();

    CASE("compressed and sized for neither mode: BAD_SIZE naming the request");
    CHECK(start(c17, sizeof c17) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_SIZE, 4u)));
    CHECK(!g_up && !od_xfer_active());

    CASE("inside the window: the compressed 3-pass START is ACKed as asked");
    g_temp = 27;
    CHECK(start(c24, sizeof c24) == OD_CMD_OK);
    CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DRIVE_WRITE_START, 4u, 3u, 27u }, 5u));
    CHECK(g_stream.total_bytes == 24u);
    od_xfer_reset();
    od_drive_app_abort();

    CASE("mode 0 does not cover the reading either: TEMP_RANGE naming the request");
    g_temp = 50;
    CHECK(start(c24, sizeof c24) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_TEMP_RANGE, 4u)));
    CHECK(!g_up);

    g_temp = OD_DRIVE_TEMP_UNKNOWN;
    g_with_multi = false;
    store_cfg(true);
}

static void test_start_panel_failures(void)
{
    const uint8_t ok[5] = { 0, 0, 0, 0, 0 };
    const uint8_t bad[5] = { 2, 0, 0, 0, 0 };

    store_cfg(true);
    g_temp = OD_DRIVE_TEMP_UNKNOWN;

    CASE("DRIVE-NACK-ZOMBIE: a refused START ends the active transfer with its panel");
    CHECK(start(ok, 5u) == OD_CMD_OK && od_xfer_active() && g_streaming);
    CHECK(start(bad, 5u) == OD_CMD_NACK);
    CHECK(!g_up && !g_streaming);         /* drive_begin()'s od_drive_app_abort() ran */
    /* The app abort does not touch od_xfer, so drive_begin() resets it alongside; otherwise
     * the old transfer stays active with no panel and defers the display service. */
    CHECK(!od_xfer_active());

    CASE("a START refused before the panel is touched (reserved bytes) leaves the transfer");
    CHECK(start(ok, 5u) == OD_CMD_OK && od_xfer_active() && g_streaming);
    {
        const uint8_t rsv[5] = { 0, 0, 0, 1, 0 };
        CHECK(start(rsv, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 0u)));
    }
    CHECK(od_xfer_active() && g_streaming);

    CASE("an accepted START replaces the active transfer");
    CHECK(start(ok, 5u) == OD_CMD_OK && od_xfer_active() && g_streaming);
    od_xfer_reset();

    CASE("an escape this bus cannot run: SEQ_UNSUPPORTED, refused before any I/O, panel down");
    {
        const uint8_t b[5] = { 2, 0, 0, 0, 0 };
        CHECK(start(b, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 2u)));
        CHECK(!g_up && fx_cmd_count == 0u && fx_reset_count == 0u && !od_xfer_active());
    }
    CASE("BUSY never releasing in pass 0: PANEL_BUSY, panel down, config writes not held");
    {
        const uint8_t b[5] = { 3, 0, 0, 0, 0 };
        static uint8_t ws[OD_CONFIG_STORE_MAX_RECORD];
        const uint8_t payload[3] = { 0, 0, 1 };
        g_stuck_busy = true;
        const od_cmd_result_t r = start(b, 5u);
        g_stuck_busy = false;
        CHECK(r == OD_CMD_NACK && !g_up && !od_xfer_active());
        CHECK(reply_is(NACK(OD_ERR_DRIVE_PANEL_BUSY, 3u)));
        CHECK(od_config_store_save(ws, sizeof ws, payload, sizeof payload) == OD_CONFIG_STORE_OK);
        store_cfg(true);
    }
    CASE("BUSY never releasing after the reset: the controller gets its sleep sequence once");
    {
        const uint8_t b[5] = { 3, 0, 0, 0, 0 };
        g_with_sleep = true;
        store_cfg(true);
        fx_bus_clear();
        g_stuck_busy = true;
        const od_cmd_result_t r = start(b, 5u);
        g_stuck_busy = false;
        CHECK(r == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_PANEL_BUSY, 3u)));
        const char *slp = strstr(fx_trace, "C 07\nD a5\n");
        CHECK(fx_reset_count == 1u && slp != NULL);
        CHECK(slp == NULL || strstr(slp + 1, "C 07") == NULL);
        CHECK(!g_up && !od_xfer_active());
        g_with_sleep = false;
        store_cfg(true);
    }
    CASE("panel driven from another thread: PANEL_BUSY, nothing aborted, loaded or raised");
    {
        const uint8_t b[5] = { 0, 0, 0, 0, 0 };
        unsigned aborts, ups;

        CHECK(start(b, 5u) == OD_CMD_OK && od_xfer_active());
        aborts = g_aborts;
        ups = g_ups;
        fx_cmd_count = 0u;
        fx_reset_count = 0u;
        g_panel_busy = true;
        const od_cmd_result_t r = start(b, 5u);
        g_panel_busy = false;
        CHECK(r == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_PANEL_BUSY, 0u)));
        CHECK(g_aborts == aborts && g_ups == ups && od_xfer_active());
        CHECK(fx_cmd_count == 0u && fx_reset_count == 0u);
        od_xfer_reset();
    }
}

static void test_start_sizes(void)
{
    store_cfg(true);
    g_temp = OD_DRIVE_TEMP_UNKNOWN;

    CASE("uncompressed inline first bytes are accepted and stream into pass 0");
    {
        uint8_t b[5 + 8] = { 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
        CHECK(start(b, sizeof b) == OD_CMD_OK && od_xfer_active());
    }
    CASE("uncompressed inline bytes past the whole frame: BAD_SIZE, panel down");
    {
        uint8_t b[5 + 9] = { 0, 0, 0, 0, 0 };   /* 16x4 MONO frame = 8 bytes */
        CHECK(start(b, sizeof b) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_SIZE, 0u)));
        CHECK(!g_up && !od_xfer_active());
    }
    CASE("compressed, declared length != passes*frame: BAD_SIZE, panel down");
    {
        uint8_t b[5 + 4] = { 0, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 9, 0, 0, 0 };
        CHECK(start(b, sizeof b) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_SIZE, 0u)));
        CHECK(!g_up && !od_xfer_active());
    }
    CASE("compressed without the 4-byte length: BAD_SIZE");
    {
        uint8_t b[5 + 3] = { 0, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 8, 0, 0 };
        CHECK(start(b, sizeof b) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_SIZE, 0u)));
        CHECK(!g_up);
    }
    CASE("compressed with the right length and no stream bytes yet: ACK");
    {
        uint8_t b[5 + 4] = { 0, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 8, 0, 0, 0 };
        CHECK(start(b, sizeof b) == OD_CMD_OK && od_xfer_active());
    }
    CASE("a second START while one is active replaces it (abort first)");
    {
        const unsigned aborts = g_aborts;
        const uint8_t b[5] = { 0, 0, 0, 0, 0 };
        CHECK(start(b, 5u) == OD_CMD_OK && g_aborts > aborts);
    }
    od_xfer_reset();
    od_drive_app_abort();

    CASE("INLINE_LUT with inline_len 0: BAD_ARGS before anything is touched");
    {
        const uint8_t b[5] = { 0, 0, DRIVE_WRITE_FLAG_INLINE_LUT, 0, 0 };
        const unsigned ups = g_ups;
        CHECK(start(b, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 0u)));
        CHECK(g_ups == ups);
    }
#if OD_EPD_LUT_CACHE == 0
    CASE("INLINE_LUT on a build without the LUT cache: UNSUPPORTED, panel never raised");
    {
        const uint8_t b[5] = { 0, 0, DRIVE_WRITE_FLAG_INLINE_LUT, 0x20, 0x03 };
        const unsigned ups = g_ups;
        fx_bus_clear();
        CHECK(start(b, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, 0u)));
        CHECK(g_ups == ups && fx_reset_count == 0u && !od_xfer_active());
    }
#endif
}

static bool g_fault_reset;
static int g_fault_cmd = -1;
static int g_busy_cmd = -1;

static void runtime_reset(uint32_t ms)
{
    fx_bus_reset(ms);
    fx_bus_fault = g_fault_reset;
}

static void runtime_cmd(uint8_t cmd)
{
    fx_bus_cmd(cmd);
    if (cmd == g_fault_cmd) {
        fx_bus_fault = true;
    }
    if (cmd == g_busy_cmd) {
        fx_busy_release_after = 1000000u;
    }
}

static bool refuse_runtime_pin(uint8_t pin, uint8_t value)
{
    (void)pin;
    (void)value;
    return false;
}

static void store_runtime_cfg(od_span_t seq, uint8_t passes, uint8_t family, uint8_t lut_len)
{
    const uint8_t panel[] = { 0, 0x01, 0x01, 10, 0, 0, 0, 0, 1, 2, 3, 0, 5,
                              2, 0x07, 0xA5, 0, 0, 1, 0, 0, 0, 0, 0, 0, family };
    uint8_t mode[64] = {
        [14] = 0xFF, [15] = passes, [19] = 0u, [20] = 1u, [35] = (uint8_t)seq.n,
    };
    uint8_t lut[12] = { 0 };
    fx_cfg_t c;

    g_disp = fx_display(0u, 16u, 4u, OD_COLOR_SCHEME_MONO);
    g_disp.aux_pin_1 = 6u;
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &g_disp);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, panel, sizeof panel);
    memcpy(mode + sizeof(struct DisplayModeHead), seq.p, seq.n);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, mode, sizeof(struct DisplayModeHead) + seq.n);
    mode[1] = 1u;
    mode[16] = 50u;
    mode[17] = 60u;
    mode[18] = OD_DRIVE_TEMP_SUBSTITUTE;
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, mode, sizeof(struct DisplayModeHead) + seq.n);
    if (lut_len != 0u) {
        const uint16_t crc = od_lut_crc16(0xFFFFu, lut + 4u, lut_len);

        lut[2] = (uint8_t)crc;
        lut[3] = (uint8_t)(crc >> 8);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_LUT, lut, 4u + lut_len);
    }
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
}

static od_cmd_result_t drive_data(od_span_t bytes)
{
    const od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, &g_res,
                                             (uint16_t)(bytes.n + 2u), false);
    return od_xfer_data(&ctx, bytes);
}

static od_cmd_result_t drive_end(bool commit_etag)
{
    const uint8_t body[] = { 0, 0x12, 0x34, 0x56, 0x78 };
    const od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, &g_res,
                                             sizeof body + 2u, false);

    return od_xfer_end(&ctx, commit_etag ? od_span_make(body, sizeof body) : od_span_none());
}

/* One final uncompressed DEFLATE block, with its zlib header and Adler-32 tail. */
static size_t stored_zlib(uint8_t *out, od_span_t plain)
{
    uint32_t a = 1u;
    uint32_t b = 0u;

    out[0] = 0x18u;
    out[1] = 0x19u;
    out[2] = 0x01u;
    out[3] = (uint8_t)plain.n;
    out[4] = 0u;
    out[5] = (uint8_t)~out[3];
    out[6] = 0xFFu;
    memcpy(out + 7u, plain.p, plain.n);
    for (size_t i = 0; i < plain.n; ++i) {
        a = (a + plain.p[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    out[7u + plain.n] = (uint8_t)(b >> 8);
    out[8u + plain.n] = (uint8_t)b;
    out[9u + plain.n] = (uint8_t)(a >> 8);
    out[10u + plain.n] = (uint8_t)a;
    return 11u + plain.n;
}

static void test_runtime_failures(void)
{
    const uint8_t seq[] = { 1, 0x12, 0, OD_SEQ_ESC_IMAGE, 1, 0x22, 0, OD_SEQ_ESC_BUSY };
    const uint8_t pin_seq[] = { 1, 0x12, 0, OD_SEQ_ESC_SET_PIN, 0, 1, 0, OD_SEQ_ESC_IMAGE };
    const uint8_t lut_seq[] = { 0, OD_SEQ_ESC_LUT, 0, OD_SEQ_ESC_IMAGE };
    const uint8_t request[] = { 0, 0, 0, 0, 0 };
    const uint8_t substitute[] = { 1, 0, 0, 0, 0 };
    const uint8_t frame[16] = { 0 };
    uint8_t compressed[64] = { 0, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, sizeof frame };
    const size_t zn = stored_zlib(compressed + 9u, od_span_make(frame, sizeof frame));
    od_epd_cfg_bus_t bus = FX_BUS;

    bus.reset = runtime_reset;
    bus.cmd = runtime_cmd;
    bus.pin_write = refuse_runtime_pin;
    g_drive_bus = &bus;
    g_temp = 21;
    store_runtime_cfg(od_span_make(seq, sizeof seq), 1u, 0u, 0u);

    CASE("a fault on the first reset ends a substituted START without any later clocks");
    g_displayed_etag = 0xAABBCCDDu;
    g_fault_reset = true;
    CHECK(start(substitute, sizeof substitute) == OD_CMD_NACK);
    CHECK(reply_is(NACK(OD_ERR_DRIVE_RUNTIME, 1u)));
    CHECK(fx_reset_count == 1u && fx_cmd_count == 0u && !g_up && !od_xfer_active());
    CHECK(g_displayed_etag == 0u);
    g_fault_reset = false;

    CASE("a validated pin operation can fail during execution, with one sleep sequence");
    store_runtime_cfg(od_span_make(pin_seq, sizeof pin_seq), 1u, 0u, 0u);
    CHECK(start(request, sizeof request) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_RUNTIME, 0u)));
    CHECK(fx_reset_count == 1u && fx_cmd_count == 2u && strstr(fx_trace, "C 12\nC 07\n") != NULL);
    CHECK(!g_up && !od_xfer_active());

    CASE("a short configured LUT header is refused before reset");
    store_runtime_cfg(od_span_make(lut_seq, sizeof lut_seq), 1u, 0u, 6u);
    CHECK(start(request, sizeof request) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_NO_CONFIG, 0u)));
    CHECK(fx_reset_count == 0u && fx_cmd_count == 0u && !g_up);

    CASE("a short configured header with a valid CRC is NO_CONFIG even for a family LUT");
    store_runtime_cfg(od_span_make(lut_seq, sizeof lut_seq), 1u, OD_LUT_FAMILY_JD_BWRY, 6u);
    CHECK(start(request, sizeof request) == OD_CMD_NACK);
    CHECK(reply_is(NACK(OD_ERR_DRIVE_NO_CONFIG, 0u)));
    CHECK(fx_reset_count == 0u && fx_cmd_count == 0u && !g_up);

    CASE("a missing LUT on a panel without family lint fails after reset");
    store_runtime_cfg(od_span_make(lut_seq, sizeof lut_seq), 1u, 0u, 0u);
    CHECK(start(request, sizeof request) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_RUNTIME, 0u)));
    CHECK(fx_reset_count == 1u && fx_cmd_count == 1u && !g_up);

    CASE("an absent family LUT is a preflight refusal with no requested pass operations");
    store_runtime_cfg(od_span_make(lut_seq, sizeof lut_seq), 1u, OD_LUT_FAMILY_JD_BWRY, 0u);
    CHECK(start(request, sizeof request) == OD_CMD_NACK);
    CHECK(reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 0u)));
    CHECK(fx_reset_count == 0u && fx_cmd_count == 0u && !g_up);

    CASE("compressed START reaches an intermediate BUSY timeout and replies with runtime");
    store_runtime_cfg(od_span_make(seq, sizeof seq), 2u, 0u, 0u);
    g_busy_cmd = 0x22;
    CHECK(start(compressed, 9u + zn) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_RUNTIME, 0u)));
    CHECK(fx_reset_count == 1u && !g_up && !od_xfer_active());

    CASE("the same intermediate timeout during DATA ends the drive with a two-byte NACK");
    CHECK(start(compressed, 9u) == OD_CMD_OK);
    CHECK(drive_data(od_span_make(compressed + 9u, zn)) == OD_CMD_NACK);
    CHECK(reply_is((const uint8_t[]){ RESP_NACK, RESP_DIRECT_WRITE_DATA_ACK }, 2u));
    CHECK(fx_reset_count == 1u && !g_up && !od_xfer_active());
    g_busy_cmd = -1;

    CASE("fault-free full-frame retry runs both passes and commits the END etag after ACK");
    CHECK(start(compressed, 9u + zn) == OD_CMD_OK && od_xfer_active() && fx_reset_count == 2u);
    unsigned replies = g_replies;
    CHECK(drive_end(true) == OD_CMD_OK && g_replies == replies + 2u);
    CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DIRECT_WRITE_REFRESH_SUCCESS }, 2u));
    CHECK(g_displayed_etag == 0x12345678u && !g_up && !od_xfer_active());

    CASE("a missing later LUT ends a compressed START or DATA at the pass boundary");
    store_runtime_cfg(od_span_make(lut_seq, sizeof lut_seq), 2u, 0u, 8u);
    CHECK(start(compressed, 9u + zn) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_RUNTIME, 0u)));
    CHECK(fx_reset_count == 2u && !g_up && !od_xfer_active());
    CHECK(start(compressed, 9u) == OD_CMD_OK);
    CHECK(drive_data(od_span_make(compressed + 9u, zn)) == OD_CMD_NACK);
    CHECK(reply_is((const uint8_t[]){ RESP_NACK, RESP_DIRECT_WRITE_DATA_ACK }, 2u));
    CHECK(!g_up && !od_xfer_active());

    CASE("the final drive refresh timeout follows the data-complete ACK");
    store_runtime_cfg(od_span_make(seq, sizeof seq), 1u, 0u, 0u);
    CHECK(start(request, sizeof request) == OD_CMD_OK);
    CHECK(drive_data(od_span_make(frame, 8u)) == OD_CMD_OK);
    g_busy_cmd = 0x22;
    replies = g_replies;
    CHECK(drive_end(true) == OD_CMD_OK && g_replies == replies + 2u);
    CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DIRECT_WRITE_REFRESH_TIMEOUT }, 2u));
    CHECK(!g_up && !od_xfer_active() && g_displayed_etag == 0u);
    g_busy_cmd = -1;

    CASE("a final drive bus fault NACKs after the data-complete ACK and suppresses sleep");
    CHECK(start(request, sizeof request) == OD_CMD_OK);
    CHECK(drive_data(od_span_make(frame, 8u)) == OD_CMD_OK);
    g_fault_cmd = 0x22;
    replies = g_replies;
    CHECK(drive_end(true) == OD_CMD_NACK && g_replies == replies + 2u);
    CHECK(reply_is((const uint8_t[]){ RESP_NACK, RESP_DIRECT_WRITE_END_ACK }, 2u));
    CHECK(fx_cmd_count == 2u && !g_up && !od_xfer_active() && g_displayed_etag == 0u);

    CASE("the same final bus fault through Direct keeps the existing timeout reply");
    const od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, &g_res, 2u, false);
    fx_bus_clear();
    g_displayed_etag = 0xAABBCCDDu;
    CHECK(od_xfer_direct_start(&ctx, od_span_none()) == OD_CMD_OK);
    CHECK(drive_data(od_span_make(frame, 8u)) == OD_CMD_OK);
    CHECK(drive_end(false) == OD_CMD_OK);
    CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DIRECT_WRITE_REFRESH_TIMEOUT }, 2u));
    CHECK(!g_up && !od_xfer_active() && g_displayed_etag == 0xAABBCCDDu);
    od_xfer_reset();
    CHECK(g_displayed_etag == 0xAABBCCDDu);
    g_fault_cmd = -1;
    g_drive_bus = &FX_BUS;
    g_temp = OD_DRIVE_TEMP_UNKNOWN;
}

#if OD_EPD_LUT_CACHE > 0
static void test_runtime_inline_lut(void)
{
    const uint8_t seq[] = { 1, 0x12, 0, OD_SEQ_ESC_LUT, 0, OD_SEQ_ESC_IMAGE };
    uint8_t prefix[] = { 2, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    uint8_t req[48] = { 0, 0, DRIVE_WRITE_FLAG_COMPRESSED | DRIVE_WRITE_FLAG_INLINE_LUT,
                        sizeof prefix, 0, sizeof prefix + 8u };
    const uint16_t crc = od_lut_crc16(0xFFFFu, prefix + 5u, 7u);
    od_epd_cfg_bus_t bus = FX_BUS;
    size_t zn;

    bus.reset = runtime_reset;
    g_drive_bus = &bus;
    store_runtime_cfg(od_span_make(seq, sizeof seq), 1u, 0u, 6u);

    CASE("a bad inline table CRC refuses the prefix before pass 0 I/O");
    zn = stored_zlib(req + 9u, od_span_make(prefix, sizeof prefix));
    CHECK(start(req, 9u + zn) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_SIZE, 0u)));
    CHECK(fx_reset_count == 0u && fx_cmd_count == 1u && strstr(fx_trace, "C 07\n") != NULL && !g_up);

    CASE("valid prefix followed by a short configured LUT header preserves NO_CONFIG");
    prefix[3] = (uint8_t)crc;
    prefix[4] = (uint8_t)(crc >> 8);
    /* Leave the zlib checksum for DATA so START contains a valid partial stream. */
    zn = stored_zlib(req + 9u, od_span_make(prefix, sizeof prefix)) - 4u;
    CHECK(start(req, 9u + zn) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_NO_CONFIG, 0u)));
    CHECK(fx_reset_count == 0u && fx_cmd_count == 1u && strstr(fx_trace, "C 07\n") != NULL && !g_up);

    /* Zlib stream for inline slot 2 with 535 zero bytes passing JD_BWRY lint, then one frame. */
    const uint8_t family_req[] = {
        0, 0, DRIVE_WRITE_FLAG_COMPRESSED | DRIVE_WRITE_FLAG_INLINE_LUT, 0x1C, 0x02,
        0x24, 0x02, 0, 0, 0x18, 0x95, 0x63, 0x12, 0x67, 0x3A, 0xCE, 0xC7,
        0x30, 0x0A, 0x46, 0x01, 0x6E, 0x00, 0x00, 0x01, 0x5A, 0x00, 0xF1,
    };
    CASE("a valid family prefix defers pass 0, then a short configured header gives NO_CONFIG");
    store_runtime_cfg(od_span_make(seq, sizeof seq), 1u, OD_LUT_FAMILY_JD_BWRY, 6u);
    CHECK(start(family_req, 9u) == OD_CMD_OK && od_xfer_active() && fx_reset_count == 0u);
    CHECK(start(family_req, sizeof family_req) == OD_CMD_NACK);
    CHECK(reply_is(NACK(OD_ERR_DRIVE_NO_CONFIG, 0u)));
    CHECK(fx_reset_count == 0u && !g_up && !od_xfer_active());

    CASE("a valid family prefix still refuses an absent configured LUT with SEQ_UNSUPPORTED");
    store_runtime_cfg(od_span_make(seq, sizeof seq), 1u, OD_LUT_FAMILY_JD_BWRY, 0u);
    CHECK(start(family_req, sizeof family_req) == OD_CMD_NACK);
    CHECK(reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 0u)));
    CHECK(fx_reset_count == 0u && !g_up && !od_xfer_active());

    CASE("valid prefix followed by pass-0 BUSY preserves PANEL_BUSY and clears the etag");
    store_runtime_cfg(od_span_make(seq, sizeof seq), 1u, 0u, 8u);
    g_stuck_busy = true;
    g_displayed_etag = 0xAABBCCDDu;
    CHECK(start(req, 9u + zn) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_PANEL_BUSY, 0u)));
    CHECK(fx_reset_count == 1u && !g_up && g_displayed_etag == 0u);
    g_stuck_busy = false;

    CASE("a fault opening pass 0 after a valid prefix has the runtime START reply");
    g_fault_reset = true;
    CHECK(start(req, 9u + zn) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_RUNTIME, 0u)));
    CHECK(fx_reset_count == 1u && fx_cmd_count == 0u && !g_up && !od_xfer_active());

    CASE("a fault opening deferred pass 0 in DATA NACKs DATA and terminates the transfer");
    CHECK(start(req, 9u) == OD_CMD_OK && fx_reset_count == 0u && od_xfer_active());
    CHECK(drive_data(od_span_make(req + 9u, zn)) == OD_CMD_NACK);
    CHECK(reply_is((const uint8_t[]){ RESP_NACK, RESP_DIRECT_WRITE_DATA_ACK }, 2u));
    CHECK(fx_reset_count == 1u && fx_cmd_count == 0u && !g_up && !od_xfer_active());
    g_fault_reset = false;
    g_drive_bus = &FX_BUS;
}
#endif

#define RNACK(err, sub, diag) ((const uint8_t[]){ RESP_NACK, RESP_SPI_RAW, (err), (sub), (diag) }), 5u
#define RACK(sub) ((const uint8_t[]){ RESP_ACK, RESP_SPI_RAW, (sub) }), 3u

#if OD_CAP_STORE_WRITE
/* A qualified STORE upload bound elsewhere: drive and SPI raw keep off the panel path. */
static bool g_store_write_bound;
bool od_store_write_active(void) { return g_store_write_bound; }
enum od_sec2_state od_sec2_state(void) { return OD_SEC2_CLAIMED; }
/* No transfer is ever bound to a store here, so the transfer plane never routes to it. */
uint32_t od_store_write_data(od_span_t data) { (void)data; CHECK(false); return 0u; }
bool od_store_write_commit(void) { CHECK(false); return false; }
bool od_store_write_owner_current(void) { CHECK(false); return false; }
od_txq_status_t od_reply_or_drop(od_tx_reservation_t *r, const od_reply_t *rp,
                                 const uint8_t *frame, uint16_t len)
{
    (void)r; (void)rp; (void)frame; (void)len;
    CHECK(false);
    return OD_TXQ_INVARIANT;
}
void od_store_write_release(void) { CHECK(false); }

static void test_store_write_bound(void)
{
    const uint8_t E = DRIVE_WRITE_FLAG_ETAG;

    store_cfg(true);
    g_temp = OD_DRIVE_TEMP_UNKNOWN;
    g_store_write_bound = true;

    CASE("a bound STORE upload takes precedence over a mismatched claim and clears the etag");
    {
        const uint8_t mismatch[9] = { 0, 0, E, 0, 0, 0x55, 0x66, 0x77, 0x88 };
        const unsigned ups = g_ups;
        g_displayed_etag = 0x11223344u;
        CHECK(start(mismatch, sizeof mismatch) == OD_CMD_NACK &&
              reply_is(NACK(OD_ERR_DRIVE_PANEL_BUSY, 0u)));
        CHECK(g_displayed_etag == 0u && g_ups == ups && fx_cmd_count == 0u);
        CHECK(!od_xfer_active());
    }
    CASE("an unclaimed live START also clears the etag on STORE contention");
    {
        const uint8_t full[5] = { 1, 0, 0, 0, 0 };
        g_displayed_etag = 0x11223344u;
        CHECK(start(full, sizeof full) == OD_CMD_NACK &&
              reply_is(NACK(OD_ERR_DRIVE_PANEL_BUSY, 1u)));
        CHECK(g_displayed_etag == 0u && od_store_write_active());
    }
    CASE("a malformed START during a STORE upload preserves the etag");
    {
        const uint8_t cut[7] = { 0, 0, E, 0, 0, 0x11, 0x22 };
        g_displayed_etag = 0x11223344u;
        CHECK(start(cut, sizeof cut) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 0u)));
        CHECK(g_displayed_etag == 0x11223344u);
    }
    CASE("a bound STORE upload refuses SPI raw OPEN");
    {
        const uint8_t b[1] = { SPI_RAW_SUB_OPEN };
        CHECK(raw(b, 1u) == OD_CMD_NACK);
        CHECK(g_rep_n == 5u && g_rep[2] == OD_ERR_SPI_RAW_PANEL && g_rep[3] == SPI_RAW_SUB_OPEN);
        CHECK(!opendisplay_display_spi_raw_is_open());
    }
    g_store_write_bound = false;
    g_displayed_etag = 0u;
}
#endif

static void test_spi_raw(void)
{
    store_cfg(true);

    CASE("empty body: 5-byte NACK, sub 0xFF");
    CHECK(raw(NULL, 0u) == OD_CMD_NACK);
    CHECK(g_rep_n == 5u && g_rep[0] == RESP_NACK && g_rep[1] == RESP_SPI_RAW &&
          g_rep[2] == OD_ERR_SPI_RAW_BAD_ARGS && g_rep[3] == 0xFFu);

    CASE("CMD before OPEN: NOT_OPEN");
    {
        const uint8_t b[2] = { SPI_RAW_SUB_CMD, 0x12 };
        CHECK(raw(b, 2u) == OD_CMD_NACK);
        CHECK(g_rep_n == 5u && g_rep[2] == OD_ERR_SPI_RAW_NOT_OPEN && g_rep[3] == SPI_RAW_SUB_CMD);
    }
    CASE("CLOSE when not open is an ACK");
    {
        const uint8_t b[1] = { SPI_RAW_SUB_CLOSE };
        CHECK(raw(b, 1u) == OD_CMD_OK && reply_is(RACK(SPI_RAW_SUB_CLOSE)));
    }
    CASE("unknown sub-opcode");
    {
        const uint8_t b[1] = { 0x40 };
        CHECK(raw(b, 1u) == OD_CMD_NACK && g_rep[2] == OD_ERR_SPI_RAW_UNKNOWN_SUB && g_rep[3] == 0x40);
    }
    CASE("OPEN on a 2.x config: NO_CONFIG, diag byte = load stage 2 (no panel) | packet count");
    {
        const uint8_t b[1] = { SPI_RAW_SUB_OPEN };
        store_cfg(false);
        CHECK(raw(b, 1u) == OD_CMD_NACK);
        CHECK(g_rep_n == 5u && g_rep[2] == OD_ERR_SPI_RAW_NO_CONFIG && g_rep[3] == 0u);
        CHECK((g_rep[4] >> 5) == 2u && (g_rep[4] & 0x1Fu) == (uint8_t)od_cfg_index_count());
        CHECK(!g_up);
        store_cfg(true);
    }
    CASE("OPEN (no init), CMD, DATA, DATA_NOACK, BUSY, RESET, CLOSE");
    {
        const uint8_t open[1] = { SPI_RAW_SUB_OPEN };
        const uint8_t cmd[3] = { SPI_RAW_SUB_CMD, 0x10, 0xAA };
        const uint8_t data[3] = { SPI_RAW_SUB_DATA, 0x01, 0x02 };
        const uint8_t noack[2] = { SPI_RAW_SUB_DATA_NOACK, 0x03 };
        const uint8_t busy[3] = { SPI_RAW_SUB_BUSY, 0x64, 0x00 };
        const uint8_t busy_short[2] = { SPI_RAW_SUB_BUSY, 0x64 };
        const uint8_t rst[1] = { SPI_RAW_SUB_RESET };
        const uint8_t close[1] = { SPI_RAW_SUB_CLOSE };
        const uint8_t empty_cmd[1] = { SPI_RAW_SUB_CMD };

        fx_bus_clear();
        CHECK(raw(open, 1u) == OD_CMD_OK && reply_is(RACK(SPI_RAW_SUB_OPEN)));
        CHECK(fx_cmd_count == 0u && fx_reset_count == 0u);      /* nothing clocked out */
        CHECK(raw(cmd, 3u) == OD_CMD_OK && reply_is(RACK(SPI_RAW_SUB_CMD)));
        CHECK(raw(data, 3u) == OD_CMD_OK && reply_is(RACK(SPI_RAW_SUB_DATA)));
        const unsigned before = g_replies;
        CHECK(raw(noack, 2u) == OD_CMD_OK && g_replies == before);
        CHECK(strstr(fx_trace, "C 10\nD aa\nD 01 02\nD 03\n") != NULL);
        fx_busy_level = 1;
        fx_busy_release_after = 3u;
        CHECK(raw(busy, 3u) == OD_CMD_OK);
        CHECK(g_rep_n == 6u && g_rep[0] == RESP_ACK && g_rep[2] == SPI_RAW_SUB_BUSY &&
              g_rep[5] == 0u);
        CHECK(raw(busy_short, 2u) == OD_CMD_NACK && g_rep[2] == OD_ERR_SPI_RAW_BAD_ARGS);
        CHECK(raw(empty_cmd, 1u) == OD_CMD_NACK && g_rep[2] == OD_ERR_SPI_RAW_BAD_ARGS);
        CHECK(raw(rst, 1u) == OD_CMD_OK && strstr(fx_trace, "R 10") != NULL);
        CHECK(raw(close, 1u) == OD_CMD_OK && !g_raw_open && !g_up);
    }
    CASE("OPEN with PANEL_INIT runs mode 0 up to the image marker");
    {
        const uint8_t open[2] = { SPI_RAW_SUB_OPEN, SPI_RAW_OPEN_FLAG_PANEL_INIT };
        fx_bus_clear();
        CHECK(raw(open, 2u) == OD_CMD_OK && fx_reset_count == 1u);
        CHECK(strstr(fx_trace, "C 12") != NULL && strstr(fx_trace, "C 22") == NULL);
        opendisplay_display_spi_raw_close();
    }
    CASE("an open PANEL_INIT session does not hold config writes");
    {
        const uint8_t open[2] = { SPI_RAW_SUB_OPEN, SPI_RAW_OPEN_FLAG_PANEL_INIT };
        static uint8_t ws[OD_CONFIG_STORE_MAX_RECORD];
        const uint8_t payload[3] = { 0, 0, 1 };
        CHECK(raw(open, 2u) == OD_CMD_OK && g_raw_open);
        CHECK(od_config_store_save(ws, sizeof ws, payload, sizeof payload) == OD_CONFIG_STORE_OK);
        opendisplay_display_spi_raw_close();
        store_cfg(true);
    }
    CASE("a config write during a pass: BUSY, and the NACK byte says so once");
    {
        static uint8_t ws[OD_CONFIG_STORE_MAX_RECORD];
        const uint8_t payload[3] = { 0, 0, 1 };
        od_config_store_hold_writes(true);
        CHECK(od_config_store_save(ws, sizeof ws, payload, sizeof payload) == OD_CONFIG_STORE_BUSY);
        CHECK(od_config_store_save_error() == OD_ERR_CONFIG_WRITE_BUSY);
        CHECK(od_config_store_save_error() == OD_ERR_CONFIG_WRITE_FAILED);
        od_config_store_hold_writes(false);
        CHECK(od_config_store_save(ws, sizeof ws, payload, 99999u) == OD_CONFIG_STORE_TOO_BIG);
        CHECK(od_config_store_save_error() == OD_ERR_CONFIG_WRITE_FAILED);
        store_cfg(true);
    }
    CASE("GPIO: no session needed; reply carries pin and level");
    {
        const uint8_t hi[3] = { SPI_RAW_SUB_GPIO, 21u, OD_SPI_RAW_GPIO_OUT_HIGH };
        const uint8_t rd[3] = { SPI_RAW_SUB_GPIO, 1u, OD_SPI_RAW_GPIO_READ };
        CHECK(!g_raw_open);
        CHECK(raw(hi, 3u) == OD_CMD_OK);
        CHECK(reply_is(((const uint8_t[]){ RESP_ACK, RESP_SPI_RAW, SPI_RAW_SUB_GPIO, 21u, 1u }), 5u));
        CHECK(g_gpio_pin == 21u && g_gpio_mode == OD_SPI_RAW_GPIO_OUT_HIGH);
        CHECK(raw(rd, 3u) == OD_CMD_OK);
        CHECK(reply_is(((const uint8_t[]){ RESP_ACK, RESP_SPI_RAW, SPI_RAW_SUB_GPIO, 1u, 0u }), 5u));
        CHECK(!g_raw_open && !g_up);
    }
    CASE("GPIO: short args and an unknown mode are BAD_ARGS before the seam");
    {
        const uint8_t shrt[2] = { SPI_RAW_SUB_GPIO, 3u };
        const uint8_t mode[3] = { SPI_RAW_SUB_GPIO, 3u, OD_SPI_RAW_GPIO_OUT_HIGH + 1u };
        g_gpio_pin = 0xFFu;
        CHECK(raw(shrt, 2u) == OD_CMD_NACK && g_rep_n == 5u &&
              g_rep[2] == OD_ERR_SPI_RAW_BAD_ARGS && g_rep[3] == SPI_RAW_SUB_GPIO);
        CHECK(raw(mode, 3u) == OD_CMD_NACK && g_rep[2] == OD_ERR_SPI_RAW_BAD_ARGS);
        CHECK(g_gpio_pin == 0xFFu);
    }
    CASE("GPIO: a pin the target refuses is NACKed with its error");
    {
        const uint8_t b[3] = { SPI_RAW_SUB_GPIO, 7u, OD_SPI_RAW_GPIO_OUT_LOW };
        CHECK(raw(b, 3u) == OD_CMD_NACK && g_rep_n == 5u &&
              g_rep[2] == OD_ERR_SPI_RAW_BAD_ARGS && g_rep[3] == SPI_RAW_SUB_GPIO);
    }
    CASE("N1: OPEN ends an upload in flight");
    {
        const uint8_t ok[5] = { 0, 0, 0, 0, 0 };
        const uint8_t open[1] = { SPI_RAW_SUB_OPEN };
        g_temp = 20;
        CHECK(start(ok, 5u) == OD_CMD_OK && od_xfer_active());
        CHECK(raw(open, 1u) == OD_CMD_OK && reply_is(RACK(SPI_RAW_SUB_OPEN)));
        CHECK(!od_xfer_active());
        opendisplay_display_spi_raw_close();
        g_temp = OD_DRIVE_TEMP_UNKNOWN;
    }
}

/* Protocol 2.5: flags ETAG carries old_etag (BE) after the header; checked before panel I/O. */
static void test_start_etag(void)
{
    const uint8_t E = DRIVE_WRITE_FLAG_ETAG;

    store_cfg(true);
    g_temp = OD_DRIVE_TEMP_UNKNOWN;

    CASE("ETAG with old_etag cut short: BAD_ARGS, the panel never powered");
    {
        const uint8_t b[7] = { 0, 0, E, 0, 0, 0x11, 0x22 };
        const unsigned ups = g_ups;
        g_displayed_etag = 0x11223344u;
        CHECK(start(b, sizeof b) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 0u)));
        CHECK(g_ups == ups && fx_cmd_count == 0u);
    }
    CASE("ETAG mismatch: ETAG_MISMATCH echoing the mode, panel untouched, displayed etag 0");
    {
        const uint8_t b[9] = { 0, 0, E, 0, 0, 0x55, 0x66, 0x77, 0x88 };
        const unsigned ups = g_ups;
        g_displayed_etag = 0x11223344u;
        CHECK(start(b, sizeof b) == OD_CMD_NACK &&
              reply_is(NACK(OD_ERR_DRIVE_ETAG_MISMATCH, 0u)));
        CHECK(g_ups == ups && fx_cmd_count == 0u);
        CHECK(g_displayed_etag == 0u);
    }
    CASE("ETAG after a reboot (displayed etag 0) never matches a host prior");
    {
        const uint8_t b[9] = { 0, 0, E, 0, 0, 0x11, 0x22, 0x33, 0x44 };
        g_displayed_etag = 0u;
        CHECK(start(b, sizeof b) == OD_CMD_NACK &&
              reply_is(NACK(OD_ERR_DRIVE_ETAG_MISMATCH, 0u)));
    }
    CASE("ETAG match: ACK, the old_etag is not stream data, displayed etag cleared");
    {
        const uint8_t b[9] = { 0, 0, E, 0, 0, 0x11, 0x22, 0x33, 0x44 };
        g_displayed_etag = 0x11223344u;
        CHECK(start(b, sizeof b) == OD_CMD_OK);
        CHECK(reply_is((const uint8_t[]){ RESP_ACK, RESP_DRIVE_WRITE_START, 0u, 1u, 0x7Fu }, 5u));
        CHECK(g_up && od_xfer_active());
        CHECK(g_displayed_etag == 0u);
    }
    CASE("ETAG old_etag 0 claims nothing: ACK whatever is displayed");
    {
        const uint8_t b[9] = { 0, 0, E, 0, 0, 0, 0, 0, 0 };
        g_displayed_etag = 0xCAFEF00Du;
        CHECK(start(b, sizeof b) == OD_CMD_OK);
        CHECK(g_displayed_etag == 0u);
    }
    CASE("no ETAG flag: ACK, and the accepted write still clears the displayed etag");
    {
        const uint8_t b[5] = { 0, 0, 0, 0, 0 };
        g_displayed_etag = 0xCAFEF00Du;
        CHECK(start(b, sizeof b) == OD_CMD_OK);
        CHECK(g_displayed_etag == 0u);
    }
    CASE("reserved flag bits 4-7: BAD_ARGS before anything is touched");
    {
        const uint8_t b[5] = { 0, 0, 0x10, 0, 0 };
        const unsigned ups = g_ups;
        g_displayed_etag = 0x11223344u;
        CHECK(start(b, sizeof b) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 0u)));
        CHECK(g_ups == ups && g_displayed_etag == 0x11223344u);
    }
}

/* 16x4 MONO display 0, sequence modes with tails: 0 "full" (AREA, no WINDOW step), 1 "area"
 * (AREA, WINDOW 0x44 [x0/8][x1/8]), 2 "fast" (FAST: WINDOW, old plane to 0x26, new to 0x24),
 * 3 "multi" (AREA, two passes), 4 "plain" (WINDOW, no tail), 5 "fast2" (FAST, two passes),
 * 6 "hot" (AREA, [40..50] SUBSTITUTE), 7 "zseq" (below), 8 "slice" (AREA, WINDOW, the frame in
 * IMAGE_SLICE halves, as a dual-controller panel sends it). */
static void store_rect_cfg(void)
{
    static const uint8_t seq_nowin[] = { 1, 0x24, 0, 3, 1, 0x20, 0, 1 };
    static const uint8_t seq_area[] = { 0, 0x0C, 3, 0, 0x44, 1, 0x08, 1, 0x09,
                                        1, 0x24, 0, 3, 1, 0x20, 0, 1 };
    static const uint8_t seq_fast[] = { 0, 0x0C, 3, 0, 0x44, 1, 0x08, 1, 0x09,
                                        1, 0x26, 0, 7, 0, 2,
                                        0, 0x0C, 3, 0, 0x44, 1, 0x08, 1, 0x09,
                                        1, 0x24, 0, 7, 1, 2, 1, 0x20, 0, 1 };
    static const uint8_t seq_slice[] = { 0, 0x0C, 3, 0, 0x44, 1, 0x08, 1, 0x09,
                                         1, 0x24, 0, 7, 0, 2, 0, 7, 1, 2, 1, 0x20, 0, 1 };
    static const uint8_t panel[13] = { 0, 0x01, 0x01, 0x64, 0x00, 0, 0, 0, 1, 2, 3, 0, 7 };
    const struct { const char *name; uint8_t passes; int8_t lo, hi; uint8_t pol;
                   const uint8_t *s; uint16_t n; uint8_t flags; }
    m[] = {
        { "full", 1u, 0, 0, 0, seq_nowin, sizeof seq_nowin, AREA },
        { "area", 1u, 0, 0, 0, seq_area, sizeof seq_area, AREA },
        { "fast", 1u, 0, 0, 0, seq_fast, sizeof seq_fast, FAST },
        { "multi", 2u, 0, 0, 0, seq_area, sizeof seq_area, AREA },
        { "plain", 1u, 0, 0, 0, seq_area, sizeof seq_area, 0xFFu },
        { "fast2", 2u, 0, 0, 0, seq_fast, sizeof seq_fast, FAST },
        { "hot", 1u, 40, 50, OD_DRIVE_TEMP_SUBSTITUTE, seq_area, sizeof seq_area, AREA },
        { "slice", 1u, 0, 0, 0, seq_slice, sizeof seq_slice, AREA },
    };
    fx_cfg_t c;

    g_disp = fx_display(0u, 16u, 4u, 0u);
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &g_disp);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, panel, sizeof panel);
    for (uint8_t i = 0; i < (uint8_t)(sizeof m / sizeof m[0]); i++) {
        uint16_t n;

        memset(g_b, 0, sizeof g_b);
        g_b[1] = i < 7u ? i : (uint8_t)(i + 1u);
        strncpy((char *)&g_b[2], m[i].name, 12u);
        g_b[14] = 0xFFu;
        g_b[15] = m[i].passes;
        g_b[16] = (uint8_t)m[i].lo;
        g_b[17] = (uint8_t)m[i].hi;
        g_b[18] = m[i].pol;
        memset(&g_b[19], 0xFF, 8u);
        g_b[35] = (uint8_t)m[i].n;
        memcpy(&g_b[37], m[i].s, m[i].n);
        n = (uint16_t)(37u + m[i].n);
        n = (uint16_t)(n + put_tail(&g_b[n], m[i].flags, 0u));
        fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, g_b, n);
    }
    /* 7 "zseq": a compressed sequence (seq_len bit 15) of 3 stored bytes, then a FAST tail with
     * rect_align 16. Read only through od_drive_mode_ext. */
    memset(g_b, 0, sizeof g_b);
    g_b[1] = 7u;
    strncpy((char *)&g_b[2], "zseq", 12u);
    g_b[14] = 0xFFu;
    g_b[15] = 1u;
    memset(&g_b[19], 0xFF, 8u);
    g_b[35] = 3u;
    g_b[36] = 0x80u;
    g_b[37] = 0x03u;
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, g_b, (uint16_t)(40u + put_tail(&g_b[40], FAST, 16u)));
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
}

static void test_candidate_escapes(void)
{
    static const uint8_t panel[] = { 0, 1, 1, 100, 0, 0, 0, 0, 1, 2, 3, 0, 0 };
    static const uint8_t plain[] = { 1, 0x10, 0, 3, 0, 0 };
    static const uint8_t pixel[] = { 0, 0x0E, 0, 3, 0, 0, 1, 0x10, 0, 3, 0, 0 };
    static const uint8_t temp[] = { 1, 0x10, 0, 3, 0, 0x0F, 0xE6, 1, 10, 0xE8, 0xEE };
    static const struct { const uint8_t *seq; uint8_t len; } modes[] = {
        { plain, sizeof plain }, { pixel, sizeof pixel }, { temp, sizeof temp },
    };
    fx_cfg_t c;

    g_disp = fx_display(0u, 16u, 4u, OD_COLOR_SCHEME_MONO);
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &g_disp);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, panel, sizeof panel);
    for (uint8_t i = 0u; i < 3u; i++) {
        memset(g_b, 0, 37u);
        g_b[1] = i;
        g_b[14] = 0xFFu;
        g_b[15] = 1u;
        memset(&g_b[19], 0xFF, 8u);
        g_b[35] = modes[i].len;
        memcpy(&g_b[37], modes[i].seq, modes[i].len);
        const uint16_t tail = put_tail(&g_b[37u + modes[i].len], AREA, 0u);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, g_b, 37u + modes[i].len + tail);
    }
    fx_cfg_finish(&c);
    fx_cfg_store(&c);

#if OD_EPD_WITH_CANDIDATE_ESC
    CASE("one transformed plane has identical START and DATA replies and frame size");
    const uint8_t frame[8] = { 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5 };
    od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, &g_res, 5u, false);
    g_temp = 11;
    for (uint8_t mode = 0u; mode < 2u; mode++) {
        const uint8_t req[9] = { mode, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 8, 0, 0, 0 };
        const uint8_t ack[] = { RESP_ACK, RESP_DRIVE_WRITE_START, mode, 1u, 11u };
        CHECK(start(req, sizeof req) == OD_CMD_OK && reply_is(ack, sizeof ack));
        const uint8_t data_req[5] = { mode, 0, 0, 0, 0 };
        CHECK(start(data_req, sizeof data_req) == OD_CMD_OK && reply_is(ack, sizeof ack));
        CHECK(g_stream.total_bytes == sizeof frame && g_stream.passes == 1u);
        const uint8_t data_ack[] = { RESP_ACK, RESP_DIRECT_WRITE_DATA_ACK };
        CHECK(od_xfer_data(&ctx, od_span_make(frame, 3u)) == OD_CMD_OK);
        CHECK(reply_is(data_ack, sizeof data_ack));
        CHECK(od_xfer_data(&ctx, od_span_make(frame + 3u, sizeof frame - 3u)) == OD_CMD_OK);
        CHECK(reply_is(data_ack, sizeof data_ack));
        CHECK(fx_data_bytes == sizeof frame * (mode == 0u ? 1u : 2u));
        CHECK(strstr(fx_trace, mode == 0u ? "D a5 a5 a5\n" : "D cc 33 cc 33 cc 33\n") != NULL);
    }
    CASE("PIXEL_XFORM refuses a narrowed RECT before sending any step");
    uint8_t rect[17];
    g_displayed_etag = 0x11223344u;
    size_t n = rect_start(rect, 1u, RECT_CLAIM, g_displayed_etag, 8u, 0u, 8u, 4u);
    CHECK(start(rect, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 1u)));
    CHECK(fx_cmd_count == 0u && fx_reset_count == 0u);
    CASE("PIXEL_XFORM accepts a RECT covering the whole panel");
    g_displayed_etag = 0x11223344u;
    n = rect_start(rect, 1u, RECT_CLAIM, g_displayed_etag, 0u, 0u, 16u, 4u);
    CHECK(start(rect, n) == OD_CMD_OK);
#else
    CASE("both compiled-out escapes give SEQ_UNSUPPORTED with no sequence I/O");
    for (uint8_t mode = 1u; mode < 3u; mode++) {
        const uint8_t req[5] = { mode, 0, 0, 0, 0 };
        CHECK(start(req, sizeof req) == OD_CMD_NACK);
        CHECK(reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, mode)));
        CHECK(fx_cmd_count == 0u && fx_reset_count == 0u && !od_xfer_active());
    }
#endif
    od_xfer_reset();
    od_drive_app_abort();
}

static void test_start_rect(void)
{
    uint8_t b[24];
    size_t n;

    store_rect_cfg();
    g_temp = OD_DRIVE_TEMP_UNKNOWN;
#if OD_EPD_WITH_WINDOW || OD_DRIVE_NATIVE
    CASE("rect: a compressed sequence's tail is found after its stored length");
    {
        od_drive_mode_ext_t x;
        CHECK(od_cfg_index_build() >= 0);
        x = od_drive_mode_ext(0u, 7u);
        CHECK(x.flags == FAST && x.align == 16u);
        x = od_drive_mode_ext(0u, 2u);
        CHECK(x.flags == FAST && x.align == 8u);
    }
#endif
#if !OD_EPD_WITH_WINDOW
    CASE("rect: a build without WINDOW/FILL refuses every rectangle UNSUPPORTED, nothing touched");
    {
        const unsigned ups = g_ups;
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 1u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, 1u)));
        CHECK(g_ups == ups);
    }
    od_drive_app_abort();
    od_xfer_reset();
    return;
#endif

    CASE("rect: AREA mode, claimed: the rectangle frame at the mode's scheme, window programmed");
    {
        const uint8_t ack[5] = { RESP_ACK, RESP_DRIVE_WRITE_START, 1u, 1u, 0x7Fu };
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 1u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_OK && reply_is(ack, 5u));
        CHECK(g_streaming && g_stream.total_bytes == 2u && g_stream.passes == 1u);
        CHECK(strstr(fx_trace, "C 44\nD 01 01\n") != NULL);   /* x0/8 = 1, x1/8 = 15/8 = 1 */
        CHECK(g_displayed_etag == 0u);
    }
    CASE("rect: without a claim (no ETAG, or old_etag 0) is BAD_ARGS, nothing touched");
    {
        const unsigned ups = g_ups;
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 1u, DRIVE_WRITE_FLAG_RECT, 0u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        n = rect_start(b, 1u, RECT_CLAIM, 0u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        CHECK(g_ups == ups && g_displayed_etag == 0x11223344u);
    }
    CASE("rect: a stale claim is ETAG_MISMATCH; a short rectangle BAD_ARGS");
    {
        g_displayed_etag = 0x55667788u;
        n = rect_start(b, 1u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_ETAG_MISMATCH, 1u)));
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 1u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n - 1u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
    }
    CASE("rect: FAST streams old + new planes of the rectangle");
    {
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 2u, RECT_CLAIM, 0x11223344u, 0u, 0u, 16u, 4u);
        CHECK(start(b, n) == OD_CMD_OK && g_stream.total_bytes == 16u);
    }
    CASE("rect: every pass of a multi-pass AREA mode takes the rectangle");
    {
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 3u, RECT_CLAIM, 0x11223344u, 8u, 0u, 8u, 4u);
        CHECK(start(b, n) == OD_CMD_OK && g_stream.passes == 2u && g_stream.total_bytes == 8u);
    }
    CASE("rect: a mode without AREA/FAST, or FAST over two passes: UNSUPPORTED");
    {
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 4u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, 4u)));
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 5u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, 5u)));
    }
    CASE("rect: an AREA mode whose sequence has no WINDOW step: SEQ_UNSUPPORTED");
    {
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 0u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 0u)));
    }
    CASE("rect: a sequence that slices the frame across controllers: SEQ_UNSUPPORTED");
    {
        const uint8_t whole[5] = { 8u, 0u, 0u, 0u, 0u };
        CHECK(start(whole, sizeof whole) == OD_CMD_OK);
        od_drive_app_abort();
        od_xfer_reset();
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 8u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 8u)));
    }
    CASE("rect: off the panel, empty, or off the 8-pixel default alignment: BAD_ARGS");
    {
        const uint16_t bad[][4] = { { 8u, 0u, 16u, 1u }, { 0u, 3u, 8u, 2u }, { 0u, 0u, 0u, 1u },
                                    { 4u, 0u, 8u, 1u }, { 0u, 0u, 12u, 1u } };
        for (unsigned i = 0; i < 5u; i++) {
            g_displayed_etag = 0x11223344u;
            n = rect_start(b, 1u, RECT_CLAIM, 0x11223344u, bad[i][0], bad[i][1], bad[i][2],
                           bad[i][3]);
            CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        }
    }
    CASE("rect: never substituted: out of window with SUBSTITUTE is TEMP_RANGE");
    {
        g_temp = 20;
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 6u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_TEMP_RANGE, 6u)));
        g_temp = OD_DRIVE_TEMP_UNKNOWN;
    }
    CASE("rect: a non-linear frame layout: UNSUPPORTED");
    {
        g_disp.frame_scan = 1u;
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 1u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, 1u)));
        g_disp.frame_scan = 0u;
    }
    CASE("rect: compressed, uncompressed_size follows the rectangle");
    {
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 1u, RECT_CLAIM | DRIVE_WRITE_FLAG_COMPRESSED, 0x11223344u, 8u, 1u, 8u,
                       2u);
        b[n++] = 2u; b[n++] = 0u; b[n++] = 0u; b[n++] = 0u;
        CHECK(start(b, n) == OD_CMD_OK && g_stream.total_bytes == 2u);
    }
    od_drive_app_abort();
    od_xfer_reset();
}

/* RECT_LIST where display 0 is not on a built-in controller (every build here, the native one
 * included): refused before the displayed etag is touched, so the host can fall back. */
static void test_start_rect_list_refused(void)
{
    static const uint16_t box[4] = { 0u, 0u, 16u, 4u };
    static const uint16_t r[2][4] = { { 0u, 0u, 8u, 1u }, { 8u, 2u, 8u, 2u } };
    uint8_t b[64];
    size_t n;

    store_rect_cfg();
    g_temp = OD_DRIVE_TEMP_UNKNOWN;
    CASE("rect list: not on a built-in controller is UNSUPPORTED, nothing touched, etag kept");
    {
        const unsigned ups = g_ups, aborts = g_aborts;
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, box, 2u, r);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, 1u)));
        CHECK(g_ups == ups && g_aborts == aborts && fx_cmd_count == 0u);
        CHECK(g_displayed_etag == 0x11223344u);
#if OD_EPD_WITH_WINDOW
        n = rect_start(b, 1u, RECT_CLAIM, 0x11223344u, 0u, 0u, 16u, 4u);
        CHECK(start(b, n) == OD_CMD_OK);                  /* the fallback: one RECT, same claim */
#endif
    }
    CASE("rect list: without RECT, or RECT without a claim: BAD_ARGS");
    {
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 1u, DRIVE_WRITE_FLAG_ETAG | DRIVE_WRITE_FLAG_RECT_LIST, 0x11223344u,
                       box, 2u, r);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        n = list_start(b, 1u, DRIVE_WRITE_FLAG_RECT | DRIVE_WRITE_FLAG_RECT_LIST, 0u, box, 2u, r);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        n = list_start(b, 1u, LIST_CLAIM, 0u, box, 2u, r);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        CHECK(g_displayed_etag == 0x11223344u);
    }
    CASE("flag bit 7 is still reserved: BAD_ARGS");
    {
        const uint8_t b7[5] = { 0, 0, 0x80, 0, 0 };
        CHECK(start(b7, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 0u)));
    }
#if !OD_IMGSTORE_GROUPS
    CASE("rect list: with STORE_ONLY set, the live parser refuses bit 5 BAD_ARGS, etag kept");
    {
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 1u, LIST_CLAIM | DRIVE_WRITE_FLAG_STORE_ONLY, 0x11223344u, box, 2u, r);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        CHECK(g_displayed_etag == 0x11223344u);
    }
#endif
    od_drive_app_abort();
    od_xfer_reset();
}

#if OD_DRIVE_NATIVE
/* 16x4 MONO display 0 on a built-in controller: no 0xB1, modes with no sequence whose
 * lut_slot[0] is the waveform. 0 "gc16" (inherit, wave 2, AREA), 1 "gray" (GRAY16, wave 3,
 * FAST, align 2), 2 "warm" (wave 1, [25..30] SUBSTITUTE, FAST), 3 "seq" (carries a sequence),
 * 4 "bwr" (BWR), 5 "wave9" (waveform 9), 6 "du" (wave 1, FAST), 7 "load" (load-state),
 * 8 "notail" (wave 1, no tail: needs no record), 9 "clean" (wave 2 after clear 0, AREA),
 * 10 "clearload" (clear load-state), 11 "loadclear" (load-state after clear 2), 12 "gwarm"
 * (GRAY16, wave 3, [25..30] SUBSTITUTE). */
static void store_native_cfg(void)
{
    const struct { const char *name; uint8_t scheme, wave; int8_t lo, hi; uint8_t pol; uint8_t seq;
                   uint8_t flags, align, clear; }
    m[] = {
        { "gc16", 0xFFu, 2u, 0, 0, 0, 0u, AREA, 0u, 0xFFu },
        { "gray", OD_COLOR_SCHEME_GRAY16, 3u, 0, 0, 0, 0u, FAST, 2u, 0xFFu },
        { "warm", 0xFFu, 1u, 25, 30, OD_DRIVE_TEMP_SUBSTITUTE, 0u, FAST, 0u, 0xFFu },
        { "seq", 0xFFu, 1u, 0, 0, 0, 3u, 0xFFu, 0u, 0xFFu },
        { "bwr", OD_COLOR_SCHEME_BWR, 1u, 0, 0, 0, 0u, 0xFFu, 0u, 0xFFu },
        { "wave9", 0xFFu, 9u, 0, 0, 0, 0u, 0xFFu, 0u, 0xFFu },
        { "du", 0xFFu, 1u, 0, 0, 0, 0u, FAST, 0u, 0xFFu },
        { "load", 0xFFu, OD_DRIVE_NATIVE_LOAD_STATE, 0, 0, 0, 0u, 0xFFu, 0u, 0xFFu },
        { "notail", 0xFFu, 1u, 0, 0, 0, 0u, 0xFFu, 0u, 0xFFu },
        { "clean", 0xFFu, 2u, 0, 0, 0, 0u, AREA, 0u, 0u },
        { "clearload", 0xFFu, 2u, 0, 0, 0, 0u, 0xFFu, 0u, OD_DRIVE_NATIVE_LOAD_STATE },
        { "loadclear", 0xFFu, OD_DRIVE_NATIVE_LOAD_STATE, 0, 0, 0, 0u, 0xFFu, 0u, 2u },
        { "gwarm", OD_COLOR_SCHEME_GRAY16, 3u, 25, 30, OD_DRIVE_TEMP_SUBSTITUTE, 0u, 0xFFu, 0u,
          0xFFu },
    };
    fx_cfg_t c;

    g_disp = fx_display(0u, 16u, 4u, 0u);
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &g_disp);
    for (uint8_t i = 0; i < (uint8_t)(sizeof m / sizeof m[0]); i++) {
        uint16_t n = (uint16_t)(37u + m[i].seq);

        memset(g_b, 0, 64u);
        g_b[1] = i;
        strncpy((char *)&g_b[2], m[i].name, 12u);
        g_b[14] = m[i].scheme;
        g_b[15] = 1u;
        g_b[16] = (uint8_t)m[i].lo;
        g_b[17] = (uint8_t)m[i].hi;
        g_b[18] = m[i].pol;
        memset(&g_b[19], 0xFF, 8u);
        g_b[19] = m[i].wave;
        g_b[20] = m[i].clear;
        g_b[35] = m[i].seq;
        n = (uint16_t)(n + put_tail(&g_b[n], m[i].flags, m[i].align));
        fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, g_b, n);
    }
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
}

static void test_native(void)
{
    store_native_cfg();
    g_native = true;
    g_temp = OD_DRIVE_TEMP_UNKNOWN;

    CASE("native: mode 0 inherits MONO, waveform 2, one 8-byte frame, panel never touched");
    {
        const uint8_t b[5] = { 0, 0, 0, 0, 0 };
        const uint8_t ack[5] = { RESP_ACK, RESP_DRIVE_WRITE_START, 0u, 1u, 0x7Fu };
        const unsigned ups = g_ups;
        CHECK(start(b, 5u) == OD_CMD_OK && reply_is(ack, 5u));
        CHECK(g_native_scheme == OD_COLOR_SCHEME_MONO && g_native_wave == 2u);
        CHECK(g_native_bytes == 8u && od_xfer_active());
        CHECK(g_ups == ups && fx_cmd_count == 0u);
    }
    CASE("native: a GRAY16 mode on a MONO config is a 32-byte frame");
    {
        const uint8_t b[5] = { 1, 0, 0, 0, 0 };
        CHECK(start(b, 5u) == OD_CMD_OK);
        CHECK(g_native_scheme == OD_COLOR_SCHEME_GRAY16 && g_native_wave == 3u);
        CHECK(g_native_bytes == 32u);
    }
    CASE("native: out of window with SUBSTITUTE runs mode 0 and says so");
    {
        const uint8_t b[5] = { 2, 0, 0, 0, 0 };
        const uint8_t ack[5] = { RESP_ACK, RESP_DRIVE_WRITE_START, 0u, 1u, 20u };
        g_temp = 20;
        CHECK(start(b, 5u) == OD_CMD_OK && reply_is(ack, 5u));
        CHECK(g_native_wave == 2u);
        g_temp = 27;
        CHECK(start(b, 5u) == OD_CMD_OK && g_native_wave == 1u);
        g_temp = OD_DRIVE_TEMP_UNKNOWN;
    }
    CASE("native: a compressed START sized for a substituted GRAY16 mode names mode 0");
    {
        const uint8_t c32[5 + 4] = { 12, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 32, 0, 0, 0 };
        const uint8_t c8[5 + 4] = { 12, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 8, 0, 0, 0 };
        const uint8_t ack[5] = { RESP_ACK, RESP_DRIVE_WRITE_START, 0u, 1u, 20u };
        const unsigned adopts = g_native_adopts;
        g_temp = 20;
        CHECK(start(c32, sizeof c32) == OD_CMD_NACK &&
              reply_is(NACK(OD_ERR_DRIVE_TEMP_RANGE, 0u)));
        CHECK(g_native_adopts == adopts && !od_xfer_active());
        CHECK(start(c8, sizeof c8) == OD_CMD_OK && reply_is(ack, 5u) && g_native_bytes == 8u);
        g_temp = 27;
        CHECK(start(c32, sizeof c32) == OD_CMD_OK && g_native_bytes == 32u);
        g_temp = OD_DRIVE_TEMP_UNKNOWN;
    }
    CASE("native: a mode with a sequence is SEQ_UNSUPPORTED, an unknown mode BAD_MODE");
    {
        const uint8_t b3[5] = { 3, 0, 0, 0, 0 };
        const uint8_t b9[5] = { 9 + 6, 0, 0, 0, 0 };
        const unsigned adopts = g_native_adopts;
        CHECK(start(b3, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 3u)));
        CHECK(start(b9, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_MODE, 15u)));
        CHECK(g_native_adopts == adopts);
    }
    CASE("native: a scheme or waveform the controller lacks: SEQ_UNSUPPORTED");
    {
        const uint8_t b4[5] = { 4, 0, 0, 0, 0 };
        const uint8_t b5[5] = { 5, 0, 0, 0, 0 };
        CHECK(start(b4, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 4u)));
        CHECK(start(b5, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 5u)));
    }
    CASE("native: INLINE_LUT is UNSUPPORTED");
    {
        const uint8_t b[5] = { 0, 0, DRIVE_WRITE_FLAG_INLINE_LUT, 4, 0 };
        CHECK(start(b, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, 0u)));
    }
    CASE("native: a state-dependent waveform on a controller that knows the glass runs as asked");
    {
        const uint8_t b[5] = { 6, 0, 0, 0, 0 };
        g_state_valid = true;
        CHECK(start(b, 5u) == OD_CMD_OK && g_native_wave == 1u);
    }
    CASE("native: state lost, the host claims a prior: ETAG_MISMATCH asks for it, etag kept");
    {
        const uint8_t b[9] = { 6, 0, DRIVE_WRITE_FLAG_ETAG, 0, 0, 0x11, 0x22, 0x33, 0x44 };
        const unsigned adopts = g_native_adopts;
        g_state_valid = false;
        g_displayed_etag = 0x11223344u;
        CHECK(start(b, sizeof b) == OD_CMD_NACK &&
              reply_is(NACK(OD_ERR_DRIVE_ETAG_MISMATCH, 6u)));
        CHECK(g_native_adopts == adopts && g_displayed_etag == 0x11223344u);
    }
    CASE("native: the prior loads in load-state mode, claimed: accepted, the etag cleared");
    {
        const uint8_t b[9] = { 7, 0, DRIVE_WRITE_FLAG_ETAG, 0, 0, 0x11, 0x22, 0x33, 0x44 };
        CHECK(start(b, sizeof b) == OD_CMD_OK && g_native_wave == OD_DRIVE_NATIVE_LOAD_STATE);
        CHECK(g_native_bytes == 8u && g_displayed_etag == 0u);
    }
    CASE("native: a stale prior is refused at the load-state write too");
    {
        const uint8_t b[9] = { 7, 0, DRIVE_WRITE_FLAG_ETAG, 0, 0, 0x11, 0x22, 0x33, 0x44 };
        const unsigned adopts = g_native_adopts;
        g_displayed_etag = 0x55667788u;
        CHECK(start(b, sizeof b) == OD_CMD_NACK &&
              reply_is(NACK(OD_ERR_DRIVE_ETAG_MISMATCH, 7u)));
        CHECK(g_native_adopts == adopts && g_displayed_etag == 0u);
    }
    CASE("native: a load-state write that claims nothing is accepted");
    {
        const uint8_t b[5] = { 7, 0, 0, 0, 0 };
        CHECK(start(b, 5u) == OD_CMD_OK && g_native_wave == OD_DRIVE_NATIVE_LOAD_STATE);
    }
    CASE("native: state lost, no prior claimed: the full refresh runs instead");
    {
        const uint8_t b[5] = { 6, 0, 0, 0, 0 };
        const uint8_t e0[9] = { 6, 0, DRIVE_WRITE_FLAG_ETAG, 0, 0, 0, 0, 0, 0 };
        CHECK(start(b, 5u) == OD_CMD_OK && g_native_wave == 2u);
        CHECK(start(e0, sizeof e0) == OD_CMD_OK && g_native_wave == 2u);
    }
    CASE("native: state lost on a controller that cannot take a prior: full refresh, even claimed");
    {
        const uint8_t b[9] = { 6, 0, DRIVE_WRITE_FLAG_ETAG, 0, 0, 0x11, 0x22, 0x33, 0x44 };
        g_state_known = false;
        g_displayed_etag = 0x11223344u;
        CHECK(start(b, sizeof b) == OD_CMD_OK && g_native_wave == 2u);
        g_state_known = true;
    }
    CASE("native: a mode the config does not mark FAST needs no record: drawn as asked");
    {
        const uint8_t b[9] = { 8, 0, DRIVE_WRITE_FLAG_ETAG, 0, 0, 0x11, 0x22, 0x33, 0x44 };
        g_displayed_etag = 0x11223344u;
        CHECK(start(b, sizeof b) == OD_CMD_OK && g_native_wave == 1u);
    }
    CASE("native rect: AREA, warm or not, at the display's depth: 1 byte x 2 rows");
    {
        uint8_t r[24];
        const size_t n = rect_start(r, 0u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        g_displayed_etag = 0x11223344u;
        CHECK(start(r, n) == OD_CMD_OK && g_native_wave == 2u && g_native_bytes == 2u);
        CHECK(g_native_has_rect && g_native_rect.x == 8u && g_native_rect.y == 1u &&
              g_native_rect.w == 8u && g_native_rect.h == 2u);
    }
    CASE("native rect: a 16-gray FAST mode, warm, on its 2-pixel alignment: 3 bytes x 1 row");
    {
        uint8_t r[24];
        const size_t n = rect_start(r, 1u, RECT_CLAIM, 0x11223344u, 2u, 3u, 6u, 1u);
        g_state_valid = true;
        g_displayed_etag = 0x11223344u;
        CHECK(start(r, n) == OD_CMD_OK && g_native_scheme == OD_COLOR_SCHEME_GRAY16);
        CHECK(g_native_wave == 3u && g_native_bytes == 3u && g_native_has_rect);
    }
    CASE("native rect: FAST with the record lost asks, even where a whole frame would substitute");
    {
        uint8_t r[24];
        const size_t n = rect_start(r, 6u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        const unsigned adopts = g_native_adopts;
        g_state_valid = false;
        g_displayed_etag = 0x11223344u;
        CHECK(start(r, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_ETAG_MISMATCH, 6u)));
        CHECK(g_displayed_etag == 0x11223344u);
        g_state_known = false;
        CHECK(start(r, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_ETAG_MISMATCH, 6u)));
        CHECK(g_native_adopts == adopts);
        g_state_known = true;
        g_state_valid = true;
    }
    CASE("native rect: SUBSTITUTE out of window is TEMP_RANGE; load-state UNSUPPORTED");
    {
        uint8_t r[24];
        size_t n = rect_start(r, 2u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        g_temp = 20;
        g_displayed_etag = 0x11223344u;
        CHECK(start(r, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_TEMP_RANGE, 2u)));
        g_temp = OD_DRIVE_TEMP_UNKNOWN;
        n = rect_start(r, 7u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        g_displayed_etag = 0x11223344u;
        CHECK(start(r, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, 7u)));
    }
    CASE("native rect: a mode with no flags UNSUPPORTED; off its alignment BAD_ARGS");
    {
        uint8_t r[24];
        size_t n = rect_start(r, 8u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        g_displayed_etag = 0x11223344u;
        CHECK(start(r, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, 8u)));
        n = rect_start(r, 1u, RECT_CLAIM, 0x11223344u, 1u, 0u, 6u, 1u);
        g_displayed_etag = 0x11223344u;
        CHECK(start(r, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
    }
    CASE("native: lut_slot[1] is drawn before lut_slot[0]; none is 0xFF; load-state never pairs");
    {
        uint8_t b[5] = { 0, 0, 0, 0, 0 };
        CHECK(start(b, 5u) == OD_CMD_OK && g_native_wave == 2u && g_native_clear == 0xFFu);
        b[0] = 9u;
        CHECK(start(b, 5u) == OD_CMD_OK && g_native_wave == 2u && g_native_clear == 0u);
        b[0] = 10u;
        CHECK(start(b, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 10u)));
        b[0] = 11u;
        CHECK(start(b, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 11u)));
    }
    CASE("native rect: a two-waveform mode draws both on the rectangle");
    {
        uint8_t r[24];
        const size_t n = rect_start(r, 9u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        g_displayed_etag = 0x11223344u;
        CHECK(start(r, n) == OD_CMD_OK && g_native_wave == 2u && g_native_clear == 0u &&
              g_native_has_rect);
    }
    g_state_valid = true;
    od_drive_app_abort();
    od_xfer_reset();
    g_native = false;
}

/* RECT_LIST on the built-in controller of store_native_cfg (16x4). */
static void test_native_rect_list(void)
{
    static const uint16_t box[4] = { 0u, 0u, 16u, 4u };
    /* 16-gray, 2-pixel alignment: 2 + 6 + 8 bytes. */
    static const uint16_t gray[3][4] = { { 2u, 0u, 4u, 1u }, { 8u, 1u, 6u, 2u },
                                         { 0u, 3u, 16u, 1u } };
    static const uint16_t mono[2][4] = { { 0u, 0u, 8u, 1u }, { 8u, 2u, 8u, 2u } };
    uint8_t b[200];
    size_t n;

    store_native_cfg();
    g_native = true;
    g_temp = OD_DRIVE_TEMP_UNKNOWN;
    g_state_valid = true;

    CASE("native list: accepted; the target gets the box and the table, the stream their sum");
    {
        const uint8_t ack[5] = { RESP_ACK, RESP_DRIVE_WRITE_START, 1u, 1u, 0x7Fu };
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, box, 3u, gray);
        CHECK(start(b, n) == OD_CMD_OK && reply_is(ack, 5u));
        CHECK(g_native_scheme == OD_COLOR_SCHEME_GRAY16 && g_native_wave == 3u);
        CHECK(g_native_bytes == 16u && g_native_has_rect && g_native_has_list);
        CHECK(g_native_rect.x == 0u && g_native_rect.w == 16u && g_native_rect.h == 4u);
        CHECK(g_native_list.count == 3u);
        for (unsigned i = 0; i < 3u; i++) {
            CHECK(g_native_list.r[i].x == gray[i][0] && g_native_list.r[i].y == gray[i][1] &&
                  g_native_list.r[i].w == gray[i][2] && g_native_list.r[i].h == gray[i][3]);
        }
        CHECK(g_displayed_etag == 0u && od_xfer_active());
    }
    CASE("native list: a 1-bit mode on the 8-pixel default alignment: 1 + 2 bytes");
    {
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 0u, LIST_CLAIM, 0x11223344u, box, 2u, mono);
        CHECK(start(b, n) == OD_CMD_OK && g_native_bytes == 3u && g_native_list.count == 2u);
    }
    CASE("native list: a single RECT still reaches the target without a list");
    {
        g_displayed_etag = 0x11223344u;
        n = rect_start(b, 0u, RECT_CLAIM, 0x11223344u, 8u, 1u, 8u, 2u);
        CHECK(start(b, n) == OD_CMD_OK && g_native_has_rect && !g_native_has_list);
    }
    CASE("native list: the stream is the sum: inline bytes up to it land, one more is BAD_SIZE");
    {
        size_t m;
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, box, 3u, gray);
        memset(&b[n], 0x5A, 17u);
        CHECK(start(b, n + 16u) == OD_CMD_OK);
        g_displayed_etag = 0x11223344u;
        CHECK(start(b, n + 17u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_SIZE, 1u)));
        /* compressed: uncompressed_size follows the table */
        g_displayed_etag = 0x11223344u;
        m = list_start(b, 1u, LIST_CLAIM | DRIVE_WRITE_FLAG_COMPRESSED, 0x11223344u, box, 3u,
                       gray);
        b[m++] = 16u; b[m++] = 0u; b[m++] = 0u; b[m++] = 0u;
        CHECK(start(b, m) == OD_CMD_OK && g_native_bytes == 16u);
    }
    CASE("native list: count 0, count past the maximum, or a table cut short: BAD_ARGS, etag kept");
    {
        static uint16_t many[OD_DRIVE_RECT_LIST_MAX + 1u][4];
        const unsigned adopts = g_native_adopts;
        for (unsigned i = 0; i <= OD_DRIVE_RECT_LIST_MAX; i++) {
            many[i][0] = 0u; many[i][1] = 0u; many[i][2] = 2u; many[i][3] = 1u;
        }
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, box, 0u, gray);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, box,
                       (uint8_t)(OD_DRIVE_RECT_LIST_MAX + 1u), many);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, box, 3u, gray);
        CHECK(start(b, n - 1u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        n = rect_start(b, 1u, LIST_CLAIM, 0x11223344u, 0u, 0u, 16u, 4u);   /* no count byte */
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        CHECK(g_native_adopts == adopts && g_displayed_etag == 0x11223344u);
        n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, box, (uint8_t)OD_DRIVE_RECT_LIST_MAX,
                       many);
        CHECK(start(b, n) == OD_CMD_OK && g_native_list.count == OD_DRIVE_RECT_LIST_MAX);
    }
    CASE("native list: a rectangle outside the box, empty, or off the alignment: BAD_ARGS");
    {
        static const uint16_t inner[4] = { 2u, 1u, 10u, 2u };
        static const uint16_t bad[][4] = {
            { 0u, 1u, 4u, 1u },     /* left of the box */
            { 2u, 0u, 4u, 1u },     /* above it */
            { 8u, 1u, 6u, 1u },     /* past its right edge */
            { 2u, 2u, 4u, 2u },     /* past its bottom */
            { 4u, 1u, 0u, 1u },     /* empty */
            { 4u, 1u, 2u, 0u },
            { 3u, 1u, 4u, 1u },     /* x off the 2-pixel alignment */
            { 4u, 1u, 3u, 1u },     /* w off it */
        };
        const unsigned adopts = g_native_adopts;
        for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            const uint16_t ok_then_bad[2][4] = { { 2u, 1u, 2u, 1u },
                                                 { bad[i][0], bad[i][1], bad[i][2], bad[i][3] } };
            g_displayed_etag = 0x11223344u;
            n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, inner, 2u, ok_then_bad);
            CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
            CHECK(g_displayed_etag == 0x11223344u);
        }
        /* The box itself is checked as a RECT. */
        {
            static const uint16_t off[4] = { 0u, 0u, 18u, 4u };
            g_displayed_etag = 0x11223344u;
            n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, off, 1u, gray);
            CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
            CHECK(g_displayed_etag == 0x11223344u);
        }
        CHECK(g_native_adopts == adopts);
    }
    CASE("native list: a refused member keeps the claim, and one RECT over the box takes it");
    {
        static const uint16_t inner[4] = { 2u, 1u, 10u, 2u };
        static const uint16_t misaligned[2][4] = { { 2u, 1u, 2u, 1u }, { 3u, 1u, 4u, 1u } };
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, inner, 2u, misaligned);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        /* No reset of the etag between the two requests. */
        n = rect_start(b, 1u, RECT_CLAIM, 0x11223344u, 2u, 1u, 10u, 2u);
        CHECK(start(b, n) == OD_CMD_OK && g_native_has_rect && !g_native_has_list);
        CHECK(g_native_rect.x == 2u && g_native_rect.w == 10u && g_native_bytes == 10u);
    }
    CASE("native list: a sequence, load-state or flagless mode, or PIPELINED: UNSUPPORTED");
    {
        const uint8_t modes[3] = { 3u, 7u, 8u };
        const unsigned adopts = g_native_adopts;
        for (unsigned i = 0; i < 3u; i++) {
            g_displayed_etag = 0x11223344u;
            n = list_start(b, modes[i], LIST_CLAIM, 0x11223344u, box, 2u, mono);
            CHECK(start(b, n) == OD_CMD_NACK &&
                  reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, modes[i])));
            CHECK(g_displayed_etag == 0x11223344u);
        }
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 0u, LIST_CLAIM | DRIVE_WRITE_FLAG_PIPELINED, 0x11223344u, box, 2u, mono);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_UNSUPPORTED, 0u)));
        CHECK(g_native_adopts == adopts);
    }
    CASE("native list: as a RECT, never substituted, and FAST with the record lost asks");
    {
        g_temp = 20;
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 2u, LIST_CLAIM, 0x11223344u, box, 2u, mono);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_TEMP_RANGE, 2u)));
        g_temp = OD_DRIVE_TEMP_UNKNOWN;
        g_state_valid = false;
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, box, 3u, gray);
        CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_ETAG_MISMATCH, 1u)));
        CHECK(g_displayed_etag == 0x11223344u);
        g_state_valid = true;
    }
    CASE("native list: a two-waveform mode passes both");
    {
        g_displayed_etag = 0x11223344u;
        n = list_start(b, 9u, LIST_CLAIM, 0x11223344u, box, 2u, mono);
        CHECK(start(b, n) == OD_CMD_OK && g_native_wave == 2u && g_native_clear == 0u &&
              g_native_has_list);
    }
    od_drive_app_abort();
    od_xfer_reset();
    g_native = false;
}
#endif

#if OD_EPD_WITH_PIN_CHECK
static bool pin_supported(od_epd_cfg_spi_pins_t pins, uint8_t escape, uint8_t pin, uint8_t arg)
{
    CHECK(pins.data_pin == g_disp.data_pin && pins.clk_pin == g_disp.clk_pin &&
          pins.cs_pin == g_disp.cs_pin && pins.dc_pin == g_disp.dc_pin);
    if (escape == OD_EPD_ESC_READ_SCRATCH) {
        return pin == pins.data_pin;
    }
    return pin != pins.clk_pin && (pin != pins.data_pin || arg == 2u);
}

static bool accept_pin(od_epd_cfg_spi_pins_t pins, uint8_t escape, uint8_t pin, uint8_t arg)
{
    (void)pins;
    (void)escape;
    (void)pin;
    (void)arg;
    return true;
}

static bool pin_write(uint8_t pin, uint8_t level)
{
    char line[24];

    snprintf(line, sizeof(line), "PIN %u %u", (unsigned)pin, (unsigned)level);
    fx_trace_line(line);
    return true;
}

static bool read_bytes(uint8_t pin, uint8_t *out, uint8_t n)
{
    char line[24];

    snprintf(line, sizeof(line), "READ %u %u", (unsigned)pin, (unsigned)n);
    fx_trace_line(line);
    memset(out, 0, n);
    return true;
}

static bool select_cs(uint8_t which)
{
    return (which == 0u ? g_disp.cs_pin : g_disp.cs_pin_2) != 0xFFu;
}

static void test_pin_check(void)
{
    enum { UNWIRED_MODE = 2, CS_MODE, MODE_COUNT };
    static const uint8_t sequences[][13] = {
        { 2, 0x70, 0xA5, 1, 0x24, 0, OD_EPD_ESC_IMAGE,
          0, OD_EPD_ESC_SET_PIN, OD_SEQ_PINREF_CLK, 1, 1, 0x20 },
        { 2, 0x70, 0xA5, 1, 0x24, 0, OD_EPD_ESC_READ_SCRATCH, OD_SEQ_PINREF_DC, 1,
          0, OD_EPD_ESC_IMAGE, 1, 0x20 },
        { 2, 0x70, 0xA5, 1, 0x24, 0, OD_EPD_ESC_SET_PIN, OD_SEQ_PINREF_AUX_1, 1,
          0, OD_EPD_ESC_IMAGE, 1, 0x20 },
        { 2, 0x70, 0xA5, 1, 0x24, 0, OD_EPD_ESC_CS_SELECT, 0,
          0, OD_EPD_ESC_IMAGE, 0, OD_EPD_SEQ_END },
    };
    const struct {
        struct DisplayPanelHead head;
        uint8_t sleep[9];
    } panel = {
        .head = { .mode_count = MODE_COUNT, .sleep_seq_len = 9 },
        .sleep = { 2, 0x07, 0xA5, 0, OD_EPD_ESC_SET_PIN, OD_SEQ_PINREF_CLK, 2, 0, OD_EPD_SEQ_END },
    };
    const uint8_t unwired_req[] = { UNWIRED_MODE, 0, 0, 0, 0 };
    const uint8_t cs_req[] = { CS_MODE, 0, 0, 0, 0 };
    od_epd_cfg_bus_t bus = FX_BUS;
    fx_cfg_t c;

    g_disp = fx_display(0u, 8u, 4u, OD_COLOR_SCHEME_MONO);
    g_disp.aux_pin_1 = 0xFFu;
    g_disp.cs_pin = 0xFFu;
    g_disp.cs_pin_2 = 7u;
    fx_cfg_begin(&c, OD_CONFIG_VERSION);
    fx_cfg_legacy_head(&c, &g_disp);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, &panel, sizeof(panel));
    for (uint8_t mode = 0; mode < MODE_COUNT; ++mode) {
        const struct DisplayModeHead head = {
            .mode_index = mode, .color_scheme = 0xFFu, .passes = 1u, .lut_slot = { 0xFFu },
            .seq_len = sizeof(sequences[mode]),
        };
        uint8_t body[sizeof(head) + sizeof(sequences[mode])];

        memcpy(body, &head, sizeof(head));
        memcpy(body + sizeof(head), sequences[mode], head.seq_len);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, body, sizeof(body));
    }
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    bus.pin_write = pin_write;
    bus.read_bytes = read_bytes;
    bus.cs_select = select_cs;
    g_drive_bus = &bus;

    for (uint8_t mode = 0; mode < UNWIRED_MODE; ++mode) {
        const uint8_t req[] = { mode, 0, 0, 0, 0 };
        const uint8_t inline_req[] = { mode, 0, DRIVE_WRITE_FLAG_INLINE_LUT, 1, 0 };
        const unsigned ups = g_ups, downs = g_downs;

        CASE("ordinary drive refuses unsupported pin operations before the mode sends any step");
        bus.pin_supported = pin_supported;
        CHECK(start(req, sizeof(req)) == OD_CMD_NACK);
        CHECK(reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, mode)));
        CHECK(fx_trace_n == 0u && g_ups == ups + 1u && g_downs == downs + 1u && !g_up);
        CHECK(start(inline_req, sizeof(inline_req)) == OD_CMD_NACK);
        CHECK(reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, mode)));
        CHECK(fx_trace_n == 0u && g_ups == ups + 1u && g_downs == downs + 1u && !g_up);

        CASE("the same mode runs to the end with an accepting or absent pin check");
        for (unsigned check = 0; check < 2u; ++check) {
            const uint8_t frame[] = { 0x55, 0x55, 0x55, 0x55 };

            bus.pin_supported = check == 0u ? accept_pin : NULL;
            CHECK(start(req, sizeof(req)) == OD_CMD_OK);
            CHECK(od_xfer_app_write(0u, od_span_make(frame, sizeof(frame))) == sizeof(frame));
            CHECK(od_epd_cfg_finish());
            CHECK(strstr(fx_trace, mode == 0u ? "PIN 6 1\nC 20\n" : "READ 3 1\n") != NULL);
            CHECK(strstr(fx_trace, "C 20\n") != NULL);
            od_xfer_reset();
        }
    }

    CASE("an unwired pin is refused before any mode step with an accepting or absent bus check");
    for (unsigned check = 0; check < 2u; ++check) {
        bus.pin_supported = check == 0u ? accept_pin : NULL;
        CHECK(start(unwired_req, sizeof(unwired_req)) == OD_CMD_NACK);
        CHECK(reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, UNWIRED_MODE)));
        CHECK(fx_trace_n == 0u && !g_up && !od_xfer_active());
    }

    CASE("CS_SELECT with an unwired primary CS is refused before any mode step");
    CHECK(start(cs_req, sizeof(cs_req)) == OD_CMD_NACK);
    CHECK(reply_is(NACK(OD_ERR_DRIVE_SEQ_UNSUPPORTED, CS_MODE)));
    CHECK(fx_trace_n == 0u && !g_up && !od_xfer_active());

    CASE("sleep refuses an unsupported pin operation before the first sleep step");
    bus.pin_supported = pin_supported;
    CHECK(od_epd_cfg_load(&g_disp, &bus));
    fx_bus_clear();
    od_epd_cfg_sleep();
    CHECK(fx_trace_n == 0u);
    g_drive_bus = &FX_BUS;
}
#endif

int main(void)
{
#if OD_EPD_WITH_PIN_CHECK
    test_pin_check();
    return OD_CHECK_REPORT("drive_pin_check");
#endif
#if OD_DRIVE_NATIVE
    test_native();
    test_native_rect_list();
#endif
    test_start_args();
    test_start_temperature();
    test_start_substitute_compressed();
    test_start_panel_failures();
    test_start_sizes();
    test_runtime_failures();
#if OD_EPD_LUT_CACHE > 0
    test_runtime_inline_lut();
#endif
    test_start_etag();
    test_start_rect();
    test_candidate_escapes();
    test_start_rect_list_refused();
    test_spi_raw();
#if OD_CAP_STORE_WRITE
    test_store_write_bound();
#endif
    printf("drive_cmd: %u known bugs\n", fx_xfail_count);
#if OD_DRIVE_NATIVE
    return OD_CHECK_REPORT_NONEMPTY("drive_cmd_native", 60);
#else
    return OD_CHECK_REPORT_NONEMPTY("drive_cmd", 60);
#endif
}
