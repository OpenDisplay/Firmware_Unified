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

const struct DisplayConfig *od_drive_app_display(void) { return g_have_disp ? &g_disp : NULL; }
const od_epd_cfg_bus_t *od_drive_app_bus(void) { return &FX_BUS; }
void od_drive_app_abort(void)
{
    g_aborts++;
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
bool od_xfer_app_panel_info(od_xfer_panel_info_t *out) { (void)out; return false; }
void od_xfer_app_prepare_start(void) {}
bool od_xfer_app_begin_full(const od_color_geometry_t *g) { (void)g; return false; }
uint32_t od_xfer_app_write(uint32_t o, od_span_t d)
{
#if OD_DRIVE_NATIVE
    if (g_native) {
        return (uint64_t)o + d.n <= g_native_bytes ? (uint32_t)d.n : 0u;
    }
#endif
    if (!g_streaming || !od_epd_cfg_stream_write(&g_stream, o, d.p, d.n, NULL)) {
        return 0u;
    }
    return (uint32_t)d.n;
}
od_mut_span_t od_xfer_app_inflate_scratch(void) { return od_mut_span_none(); }
void od_xfer_app_abort(od_xfer_abort_reason_t reason) { (void)reason; od_drive_app_abort(); }
od_xfer_barrier_t od_xfer_app_before_refresh(const od_reply_t *o)
{ (void)o; return OD_XFER_BARRIER_ABORT; }
void od_xfer_app_barrier_abort(const od_reply_t *o) { (void)o; }
bool od_xfer_app_refresh(uint8_t m, bool *c) { (void)m; (void)c; return false; }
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

/* 16x4 MONO display 0 with modes: 0 "full" [10..30 REJECT], 1 "cold" [-20..0 SUBSTITUTE],
 * 2 "pins" (SET_PIN: unsupported by FX_BUS), 3 "busy" (waits on BUSY before the image). */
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
        const struct { const char *name; int8_t lo, hi; uint8_t pol; const uint8_t *s; uint16_t n; }
        m[] = {
            { "full", 10, 30, OD_DRIVE_TEMP_REJECT, seq_ok, sizeof seq_ok },
            { "cold", -20, 0, OD_DRIVE_TEMP_SUBSTITUTE, seq_ok, sizeof seq_ok },
            { "pins", 0, 0, 0, seq_pin, sizeof seq_pin },
            { "busy", 0, 0, 0, seq_busy, sizeof seq_busy },
        };
        for (uint8_t i = 0; i < 4u; i++) {
            memset(g_b, 0, 37u);
            g_b[1] = i;
            strncpy((char *)&g_b[2], m[i].name, 12u);
            g_b[14] = 0xFFu;
            g_b[15] = 1u;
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

#define RNACK(err, sub, diag) ((const uint8_t[]){ RESP_NACK, RESP_SPI_RAW, (err), (sub), (diag) }), 5u
#define RACK(sub) ((const uint8_t[]){ RESP_ACK, RESP_SPI_RAW, (sub) }), 3u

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
    CASE("flag bits 6-7 are still reserved: BAD_ARGS");
    {
        const uint8_t b6[5] = { 0, 0, 0x40, 0, 0 };
        const uint8_t b7[5] = { 0, 0, 0x80, 0, 0 };
        CHECK(start(b6, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 0u)));
        CHECK(start(b7, 5u) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 0u)));
    }
    od_drive_app_abort();
    od_xfer_reset();
}

#if OD_DRIVE_NATIVE
/* 16x4 MONO display 0 on a built-in controller: no 0xB1, modes with no sequence whose
 * lut_slot[0] is the waveform. 0 "gc16" (inherit, wave 2, AREA), 1 "gray" (GRAY16, wave 3,
 * FAST, align 2), 2 "warm" (wave 1, [25..30] SUBSTITUTE, FAST), 3 "seq" (carries a sequence),
 * 4 "bwr" (BWR), 5 "wave9" (waveform 9), 6 "du" (wave 1, FAST), 7 "load" (load-state),
 * 8 "notail" (wave 1, no tail: needs no record), 9 "clean" (wave 2 after clear 0, AREA),
 * 10 "clearload" (clear load-state), 11 "loadclear" (load-state after clear 2). */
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
        }
        /* The box itself is checked as a RECT. */
        {
            static const uint16_t off[4] = { 0u, 0u, 18u, 4u };
            g_displayed_etag = 0x11223344u;
            n = list_start(b, 1u, LIST_CLAIM, 0x11223344u, off, 1u, gray);
            CHECK(start(b, n) == OD_CMD_NACK && reply_is(NACK(OD_ERR_DRIVE_BAD_ARGS, 1u)));
        }
        CHECK(g_native_adopts == adopts);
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

int main(void)
{
#if OD_DRIVE_NATIVE
    test_native();
    test_native_rect_list();
#endif
    test_start_args();
    test_start_temperature();
    test_start_panel_failures();
    test_start_sizes();
    test_start_etag();
    test_start_rect();
    test_start_rect_list_refused();
    test_spi_raw();
    printf("drive_cmd: %u known bugs\n", fx_xfail_count);
#if OD_DRIVE_NATIVE
    return OD_CHECK_REPORT_NONEMPTY("drive_cmd_native", 60);
#else
    return OD_CHECK_REPORT_NONEMPTY("drive_cmd", 60);
#endif
}
