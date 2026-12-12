/* targets/efr32bg22-slc/opendisplay_display.cpp: a draw from a stored image slot (0x004B).
 *
 * The slot holds exactly the 0x0070 byte stream for this panel. On a two-plane scheme (BWR,
 * BWY, GRAY4: OD_COLOR_LAYOUT_CONTROLLER_PLANES) that stream is plane 0 then plane 1, and the
 * panel needs the shim to advance to the second image marker between them, or plane 1 lands
 * after plane 0's data command and the glass shows the wrong image under a success ACK. The
 * fakes below record where each byte went; the panel shim, the image store and the target
 * glue are fakes, the display file is the production one. */

#include "od_action.h"
#include "od_cmd_test_ctx.h"
#include "od_cmd_app.h"
#include "od_store.h"
#include "od_xfer_internal.h"
#include "opendisplay_display.h"
#include "od_epd_shim.h"
#include "od_imgstore.h"
#include "od_color.h"
#include "od_cmd_flash.h"
#include "od_txq.h"
#include "od_xfer_app.h"
#include "opendisplay_constants.h"
#include "opendisplay_runtime.h"

#include <stdio.h>
#include <string.h>

static unsigned s_checks, s_failures, s_slot_done;

void od_action_slot_done(uint32_t now_ms)
{
    (void)now_ms;
    ++s_slot_done;
}

static void check(int condition, const char *what)
{
    ++s_checks;
    if (!condition) {
        ++s_failures;
        printf("FAIL: %s\n", what);
    }
}

/* ---- the configured panel ---- */

static struct GlobalConfig s_cfg;

const struct GlobalConfig *opendisplay_get_global_config(void) { return &s_cfg; }

/* ---- panel shim fake: bytes per plane, in order ---- */

#define MAX_STREAM 4096u
static uint8_t s_plane_bytes[2][MAX_STREAM];
static uint32_t s_plane_len[2];
static unsigned s_plane;            /* 0 = first image marker, 1 = second */
static unsigned s_next_plane_calls, s_finish_calls, s_begin_calls;
static bool s_in_pass;

bool od_epd_shim_available(const struct DisplayConfig *d) { (void)d; return true; }
bool od_epd_shim_begin(uint8_t display_instance, uint8_t mode_index, uint8_t rotation_quarters,
                       uint8_t dc, uint8_t reset, uint8_t busy, uint8_t cs, uint8_t data,
                       uint8_t clk)
{
    (void)display_instance; (void)mode_index; (void)rotation_quarters; (void)dc; (void)reset;
    (void)busy; (void)cs; (void)data; (void)clk;
    ++s_begin_calls;
    s_plane = 0u;
    s_in_pass = true;
    return true;
}
bool od_epd_shim_write(const uint8_t *data, uint32_t len)
{
    if (!s_in_pass || s_plane_len[s_plane] + len > MAX_STREAM) {
        return false;
    }
    memcpy(&s_plane_bytes[s_plane][s_plane_len[s_plane]], data, len);
    s_plane_len[s_plane] += len;
    return true;
}
bool od_epd_shim_next_plane(void)
{
    ++s_next_plane_calls;
    if (s_plane != 0u) {
        return false;               /* the sequence declares two image markers */
    }
    s_plane = 1u;
    return true;
}
bool od_epd_shim_finish(void) { ++s_finish_calls; s_in_pass = false; return true; }
void od_epd_shim_sleep(void) { s_in_pass = false; }
bool od_epd_shim_drive_begin(uint8_t display_instance, uint8_t mode_index,
                             uint8_t rotation_quarters, uint8_t dc, uint8_t reset, uint8_t busy,
                             uint8_t cs, uint8_t data, uint8_t clk, od_epd_shim_mode_t *mode_out)
{
    (void)display_instance; (void)mode_index; (void)rotation_quarters; (void)dc; (void)reset;
    (void)busy; (void)cs; (void)data; (void)clk; (void)mode_out;
    return false;
}
bool od_epd_shim_reselect(uint8_t mode_index, od_epd_shim_mode_t *mode_out)
{
    (void)mode_index; (void)mode_out;
    return false;
}
bool od_epd_shim_begin_pass(uint8_t pass) { (void)pass; return false; }
int od_epd_shim_last_rc(void) { return 0; }
bool od_epd_shim_raw_begin(uint8_t display_instance, uint8_t rotation_quarters, uint8_t dc,
                           uint8_t reset, uint8_t busy, uint8_t cs, uint8_t data, uint8_t clk,
                           bool run_panel_init)
{
    (void)display_instance; (void)rotation_quarters; (void)dc; (void)reset; (void)busy;
    (void)cs; (void)data; (void)clk; (void)run_panel_init;
    return false;
}
void od_epd_shim_raw_cmd(uint8_t cmd, const uint8_t *data, uint32_t len)
{
    (void)cmd; (void)data; (void)len;
}
void od_epd_shim_raw_data(const uint8_t *data, uint32_t len) { (void)data; (void)len; }
void od_epd_shim_raw_busy(uint32_t timeout_ms, uint16_t *elapsed_ms_out, bool *still_busy_out)
{
    (void)timeout_ms; (void)elapsed_ms_out; (void)still_busy_out;
}
bool od_epd_shim_raw_reset(uint8_t hold_ms) { (void)hold_ms; return false; }

/* ---- image store fake: one valid slot ---- */

static uint8_t s_stored[MAX_STREAM];
static od_imgstore_slot_t s_slot;

bool od_imgstore_slot(uint8_t index, od_imgstore_slot_t *out)
{
    if (index != 0u) {
        return false;
    }
    *out = s_slot;
    return true;
}
bool od_imgstore_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len)
{
    if (index != 0u || offset > s_slot.payload_len || len > s_slot.payload_len - offset) {
        return false;
    }
    memcpy(dst, &s_stored[offset], len);
    return true;
}

static uint8_t s_upload[MAX_STREAM];
static uint32_t s_upload_len;
static bool s_upload_active;

const od_imgstore_info_t *od_imgstore_status(void)
{
    static const od_imgstore_info_t info = { .mounted = true, .slot_count = 2u };
    return &info;
}

bool od_imgstore_storing(void) { return s_upload_active; }
bool od_imgstore_erase(uint8_t index) { (void)index; return false; }
bool od_imgstore_erase_all(void) { return false; }

bool od_imgstore_begin(uint8_t index, uint16_t w, uint16_t h, uint8_t scheme,
                       uint8_t passes, uint32_t payload_len)
{
    s_upload_len = 0u;
    s_upload_active = index == 1u && w == s_slot.width && h == s_slot.height
                      && scheme == s_slot.colour_scheme && passes == 1u
                      && payload_len == s_slot.payload_len;
    return s_upload_active;
}

bool od_imgstore_write(const uint8_t *data, uint32_t len)
{
    if (!s_upload_active || len > sizeof s_upload - s_upload_len) {
        return false;
    }
    memcpy(s_upload + s_upload_len, data, len);
    s_upload_len += len;
    return true;
}

bool od_imgstore_finish(uint32_t *digest_out)
{
    (void)digest_out;
    const bool complete = s_upload_active && s_upload_len == s_slot.payload_len;
    s_upload_active = false;
    return complete;
}

void od_imgstore_abort(void) { s_upload_active = false; }

/* ---- the scenario ---- */

static void set_panel(uint8_t scheme, uint16_t w, uint16_t h)
{
    memset(&s_cfg, 0, sizeof s_cfg);
    s_cfg.display_count = 1u;
    s_cfg.displays[0].pixel_width = w;
    s_cfg.displays[0].pixel_height = h;
    s_cfg.displays[0].color_scheme = scheme;
    s_cfg.system_config.pwr_pin = GPIO_PIN_UNUSED;
}

static uint32_t store_frame(uint8_t scheme, uint16_t w, uint16_t h)
{
    od_color_geometry_t g;

    if (od_color_direct_geometry(scheme, w, h, &g) != OD_COLOR_OK || g.total_bytes > MAX_STREAM) {
        return 0u;
    }
    for (uint32_t i = 0u; i < g.total_bytes; ++i) {
        s_stored[i] = (uint8_t)(i * 7u + 3u);
    }
    memset(&s_slot, 0, sizeof s_slot);
    s_slot.state = OD_SLOT_VALID;
    s_slot.width = w;
    s_slot.height = h;
    s_slot.colour_scheme = scheme;
    s_slot.payload_len = g.total_bytes;
    memset(s_plane_len, 0, sizeof s_plane_len);
    s_next_plane_calls = s_finish_calls = s_begin_calls = 0u;
    return g.layout == OD_COLOR_LAYOUT_CONTROLLER_PLANES ? g.part_bytes[0] : 0u;
}

static void draw_slot0(void)
{
    check(od_display_from_slot_arm(0u), "slot 0 is armed");
    check(opendisplay_display_config_busy(), "queued draw holds config commits busy");
    opendisplay_display_service();
}

static void test_two_plane_slot_draw(uint8_t scheme, const char *name)
{
    /* 200 x 40 at 1 bpp: 1000 B per plane, so plane 1 starts inside a 256-byte read. */
    set_panel(scheme, 200u, 40u);
    const uint32_t plane = store_frame(scheme, 200u, 40u);

    check(plane == 1000u, name);
    draw_slot0();
    check(s_begin_calls == 1u && s_finish_calls == 1u, "one panel pass, refreshed once");
    check(s_next_plane_calls == 1u, "the shim advances to the second image marker once");
    check(s_plane_len[0] == plane && s_plane_len[1] == plane, "each plane gets its own bytes");
    check(memcmp(s_plane_bytes[0], s_stored, plane) == 0, "plane 0 is the first half");
    check(memcmp(s_plane_bytes[1], s_stored + plane, plane) == 0, "plane 1 is the second half");
}

static void test_single_plane_slot_draw_unchanged(void)
{
    /* BWRY: packed rows, one plane -- the case hardware verified on 2026-11-13. */
    set_panel(OD_COLOR_SCHEME_BWRY, 200u, 40u);
    (void)store_frame(OD_COLOR_SCHEME_BWRY, 200u, 40u);
    draw_slot0();
    check(s_next_plane_calls == 0u, "a single-plane frame never advances the plane");
    check(s_plane_len[0] == s_slot.payload_len && s_plane_len[1] == 0u,
          "a single-plane frame is streamed whole");
    check(memcmp(s_plane_bytes[0], s_stored, s_slot.payload_len) == 0,
          "a single-plane frame is streamed byte for byte");
    check(s_finish_calls == 1u, "a single-plane frame is refreshed once");
}

static void test_slot_draw_leaves_display_idle(void)
{
    set_panel(OD_COLOR_SCHEME_BWR, 200u, 40u);
    (void)store_frame(OD_COLOR_SCHEME_BWR, 200u, 40u);
    draw_slot0();
    /* A second arm is only accepted when the transfer state was put back to idle. */
    check(od_display_from_slot_arm(0u), "the display is idle again after a slot draw");
    opendisplay_display_service();
}

static void test_slot_draw_preserves_preload(void)
{
    set_panel(OD_COLOR_SCHEME_BWR, 200u, 40u);
    (void)store_frame(OD_COLOR_SCHEME_BWR, 200u, 40u);

    od_tx_reservation_t reservation;
    const od_reply_t rp = { .origin = OD_ORIGIN_LAN_PLAIN };
    od_cmd_ctx_t ctx = od_test_cmd_ctx(rp, &reservation, 0u, false);
    const uint8_t target = 1u;
    const uint8_t source = 0u;
    const bool reserved = od_txq_reserve(2u, &reservation) == OD_TXQ_OK;
    check(reserved, "reserve PRELOAD and DISPLAY replies");
    if (!reserved) {
        return;
    }
    check(od_cmd_app_flash_preload(&ctx, od_span_make(&target, 1u)) == OD_CMD_OK,
          "PRELOAD arms slot 1");
    check(od_cmd_app_flash_display(&ctx, od_span_make(&source, 1u)) == OD_CMD_OK,
          "DISPLAY queues slot 0");
    check(od_txq_process() == 2u, "drain replies before slot replay");
    opendisplay_display_service();
    check(s_begin_calls == 1u && s_finish_calls == 1u && s_plane_len[0] == 1000u,
          "slot 0 goes to the panel");
    od_color_geometry_t geometry;
    bool complete = false;
    check(od_color_direct_geometry(OD_COLOR_SCHEME_BWR, 200u, 40u, &geometry) == OD_COLOR_OK,
          "upload geometry");
    check(od_xfer_app_begin_store((uint8_t)od_cmd_flash_take_arm(&ctx.rp), &geometry) && s_upload_active, "upload opens slot 1");
    check(od_xfer_app_write(0u, od_span_make(s_stored, s_slot.payload_len)) == s_slot.payload_len,
          "upload writes to slot 1");
    check(od_xfer_app_refresh(0u, &complete) && complete, "upload commits slot 1");
    check(s_begin_calls == 1u && s_finish_calls == 1u &&
          memcmp(s_upload, s_stored, s_slot.payload_len) == 0, "upload bypasses the panel");
}

static void test_slot_completion(void)
{
    set_panel(OD_COLOR_SCHEME_BWR, 200u, 40u);
    (void)store_frame(OD_COLOR_SCHEME_BWR, 200u, 40u);
    const unsigned done = s_slot_done;
    check(od_display_from_slot_arm(0u), "queue a slot");
    check(od_display_from_slot_arm(0u) && s_slot_done == done + 1u,
          "replacing a queued slot completes the previous request");
    opendisplay_display_abort();
    check(opendisplay_display_config_busy() && s_slot_done == done + 1u,
          "transport abort preserves the queued slot");
    opendisplay_display_service();
    check(s_finish_calls == 1u && s_slot_done == done + 2u,
          "the retained slot completes after refresh");
    check(od_display_from_slot_arm(0u), "queue a slot before it becomes invalid");
    s_slot.state = OD_SLOT_FREE;
    opendisplay_display_service();
    check(s_finish_calls == 1u && s_slot_done == done + 3u,
          "a failure before refresh still completes the request");
}

static unsigned s_config_saves;

bool saveConfig(uint8_t *data, uint32_t len)
{
    (void)data;
    (void)len;
    ++s_config_saves;
    return true;
}

void opendisplay_ble_reload_config_from_nvm(void) { }

static void check_config_write(od_cmd_result_t expected, const char *what)
{
    od_tx_reservation_t reservation;
    const od_reply_t owner = { .origin = OD_ORIGIN_LAN_PLAIN };
    const uint8_t config = 1u;
    const bool reserved = od_txq_reserve(1u, &reservation) == OD_TXQ_OK;

    check(reserved, "reserve config write reply");
    if (reserved) {
        const od_cmd_ctx_t ctx = od_test_cmd_ctx(owner, &reservation, sizeof config + 2u, false);
        const unsigned saves = s_config_saves;
        check(od_cmd_app_config_write(&ctx, od_span_make(&config, sizeof config)) == expected, what);
        check(s_config_saves == saves + (expected == OD_CMD_OK), "config persistence matches verdict");
        od_txq_release(&reservation);
        (void)od_txq_process();
    }
}

static void test_config_commit_busy(void)
{
    set_panel(OD_COLOR_SCHEME_MONO, 8u, 2u);
    (void)store_frame(OD_COLOR_SCHEME_MONO, 8u, 2u);

    opendisplay_display_boot_request();
    check_config_write(OD_CMD_OK, "a deferred boot draw allows a config commit");

    /* These are the shared state transitions used by PIPE START and a DATA NACK. */
    const od_reply_t owner = { .origin = OD_ORIGIN_BLE };
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(owner, NULL, 0u, false);
    check(od_xfer_pipe_arm_full(&ctx, s_slot.payload_len, false) == OD_XFER_START_OK,
          "arm a shared frame transfer");
    check_config_write(OD_CMD_NACK, "an active frame transfer blocks a config commit");
    od_xfer_pipe_enter_fatal();
    check(od_xfer_active() && !od_xfer_owns_hardware(), "fatal transfer has released the hardware");
    check_config_write(OD_CMD_OK, "a fatal transfer allows a config commit");
    od_xfer_reset();

    check(od_store_begin(1u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, s_slot.payload_len),
          "open a store transaction");
    check_config_write(OD_CMD_NACK, "a store transaction blocks a config commit");
    od_store_abort();

    check(od_display_from_slot_arm(0u), "queue a slot draw");
    check_config_write(OD_CMD_NACK, "a queued slot draw blocks a config commit");
}

int main(void)
{
    test_two_plane_slot_draw(OD_COLOR_SCHEME_BWR, "BWR is two 1000-byte planes");
    test_two_plane_slot_draw(OD_COLOR_SCHEME_BWY, "BWY is two 1000-byte planes");
    test_two_plane_slot_draw(OD_COLOR_SCHEME_GRAY4, "GRAY4 is two 1000-byte planes");
    test_single_plane_slot_draw_unchanged();
    test_slot_draw_leaves_display_idle();
    test_slot_draw_preserves_preload();
    test_slot_completion();
    test_config_commit_busy();

    printf("silabs slot draw: %u checks, %u failures\n", s_checks, s_failures);
    return s_failures == 0u ? 0 : 1;
}
