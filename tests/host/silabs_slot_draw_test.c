/* targets/efr32bg22-slc/opendisplay_display.cpp: a draw from a stored image slot (0x004B).
 *
 * The slot holds exactly the 0x0070 byte stream for this panel. On a two-plane scheme (BWR,
 * BWY, GRAY4: OD_COLOR_LAYOUT_CONTROLLER_PLANES) that stream is plane 0 then plane 1, and the
 * panel needs the shim to advance to the second image marker between them, or plane 1 lands
 * after plane 0's data command and the glass shows the wrong image under a success ACK. The
 * fakes below record where each byte went; the panel shim, the image store and the target
 * glue are fakes, the display file is the production one. */

#include "fake_silabs.h"
#include "app.h"
#include "od_action.h"
#include "od_cmd_test_ctx.h"
#include "od_cmd_app.h"
#include "od_store.h"
#include "od_action_app.h"
#include "od_slideshow.h"
#include "od_xfer_internal.h"
#include "opendisplay_ble.h"
#include "opendisplay_display.h"
#include "od_epd_io_silabs.h"
#include "od_epd.h"
#include "od_epd_shim.h"
#include "od_imgstore.h"
#include "od_color.h"
#include "od_claim_app.h"
#include "od_config_store.h"
#include "od_cmd_flash.h"
#include "od_sec2_app.h"
#include "od_txq.h"
#include "od_xfer_app.h"
#include "opendisplay_constants.h"
#include "opendisplay_pipe.h"
#include "opendisplay_runtime.h"
#include "sl_main_init.h"
#include "sl_power_manager.h"

#include <stdio.h>
#include <string.h>

static unsigned s_checks, s_failures, s_slot_done;
static unsigned s_adv_pauses, s_adv_resumes;
static bool s_screen_due = true;    /* what a start after a brown-out goes by */
static bool s_tried;                /* the next drawing has been counted */
extern bool fake_silabs_slot_arm_on_action;
extern unsigned fake_silabs_slot_timer_starts;

void opendisplay_ble_set_connectable(bool connectable)
{
    if (connectable) {
        ++s_adv_resumes;
    } else {
        ++s_adv_pauses;
    }
}

void opendisplay_ble_boot_screen_due(bool due) { s_screen_due = due; }
void opendisplay_ble_boot_screen_try(void) { s_tried = true; }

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

static const char *s_build_id = "";

const char *od_boot_app_build_id(void) { return s_build_id; }

/* ---- the configured panel ---- */

static struct GlobalConfig s_cfg;

const struct GlobalConfig *opendisplay_get_global_config(void) { return &s_cfg; }

/* ---- panel shim fake: bytes per plane, in order ---- */

#define MAX_STREAM 4096u
static uint8_t s_plane_bytes[2][129u * 64u];
static uint32_t s_plane_len[2];
static unsigned s_plane;            /* 0 = first image marker, 1 = second */
static unsigned s_next_plane_calls, s_finish_calls, s_begin_calls;
static bool s_in_pass;
static bool s_fail_finish;
static bool s_fault_on_finish;
static bool s_bus_faulted;
static bool s_fail_write;
static bool s_fail_raw_begin;

static bool panel_faulted(void) { return s_bus_faulted; }

const od_epd_io_t *od_epd_io_silabs(void)
{
    static const od_epd_io_t io = { .faulted = panel_faulted };
    return &io;
}

bool od_epd_shim_available(const struct DisplayConfig *d) { (void)d; return true; }
bool od_epd_shim_begin(uint8_t display_instance, uint8_t mode_index, uint8_t rotation_quarters,
                       uint8_t dc, uint8_t reset, uint8_t busy, uint8_t cs, uint8_t data,
                       uint8_t clk)
{
    (void)display_instance; (void)mode_index; (void)rotation_quarters; (void)dc; (void)reset;
    (void)busy; (void)cs; (void)data; (void)clk;
    ++s_begin_calls;
    check(s_tried, "a drawing is counted before it begins");
    s_tried = false;
    s_plane = 0u;
    s_in_pass = true;
    s_bus_faulted = false;
    return true;
}
bool od_epd_shim_write(const uint8_t *data, uint32_t len)
{
    if (s_fail_write || !s_in_pass || s_plane_len[s_plane] + len > sizeof s_plane_bytes[0]) {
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
bool od_epd_shim_finish(void)
{
    ++s_finish_calls;
    s_in_pass = false;
    s_bus_faulted = s_fault_on_finish;
    return !s_fail_finish && !s_bus_faulted;
}
int od_epd_shim_finish_rc(void)
{
    return od_epd_shim_finish() ? OD_EPD_RC_OK : OD_EPD_RC_IO;
}
void od_epd_shim_sleep(void) { s_in_pass = false; }
bool od_epd_shim_drive_begin(uint8_t display_instance, uint8_t mode_index,
                             uint8_t rotation_quarters, uint8_t dc, uint8_t reset, uint8_t busy,
                             uint8_t cs, uint8_t data, uint8_t clk)
{
    (void)display_instance; (void)mode_index; (void)rotation_quarters; (void)dc; (void)reset;
    (void)busy; (void)cs; (void)data; (void)clk;
    return false;
}
bool od_epd_shim_begin_pass(uint8_t pass)
{
    (void)pass;
    s_in_pass = true;
    return true;
}
int od_epd_shim_last_rc(void) { return 0; }
bool od_epd_shim_raw_begin(uint8_t display_instance, uint8_t rotation_quarters, uint8_t dc,
                           uint8_t reset, uint8_t busy, uint8_t cs, uint8_t data, uint8_t clk,
                           bool run_panel_init)
{
    (void)display_instance; (void)rotation_quarters; (void)dc; (void)reset; (void)busy;
    (void)cs; (void)data; (void)clk; (void)run_panel_init;
    return !s_fail_raw_begin;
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

/* ---- NOR power state ---- */

static bool s_nor_open, s_nor_awake;
static unsigned s_nor_missed;       /* store accesses that found the chip asleep or the bus closed */

int od_hal_spi_open(const od_hal_spi_pins_t *pins)
{
    check(pins->cs == s_cfg.flash_configs[0].cs_pin, "the hooks open the configured NOR");
    s_nor_open = true;
    return OD_HAL_SPI_OK;
}
void od_hal_spi_close(void) { s_nor_open = false; }
int od_hal_spi_xfer(const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
    (void)rx;
    check(s_nor_open && tx_len == 1u && rx_len == 0u && (*tx == 0xABu || *tx == 0xB9u),
          "the hooks send only release and power-down");
    s_nor_awake = *tx == 0xABu;
    return OD_HAL_SPI_OK;
}
void od_hal_delay_us(uint32_t us) { (void)us; }

static void nor_access(void) { s_nor_missed += !s_nor_open || !s_nor_awake; }

/* ---- image store fake ---- */

static uint8_t s_stored[MAX_STREAM];
static od_imgstore_slot_t s_slot;
static uint8_t s_slot_index;
static bool s_slot1_valid;
static uint8_t s_read_index;
static bool s_fail_payload;
static unsigned s_store_lookups;
static bool s_erase_part_ok;
static unsigned s_erase_part_calls;

uint8_t od_imgstore_playable(od_mut_span_t mask)
{
    nor_access();
    ++s_store_lookups;
    mask.p[0] = s_slot.state == OD_SLOT_VALID ? (uint8_t)(1u << s_slot_index) : 0u;
    return 6u;
}

bool od_imgstore_slot(uint8_t index, od_imgstore_slot_t *out)
{
    nor_access();
    ++s_store_lookups;
    if (index != s_slot_index && !(s_slot1_valid && index == 1u)) {
        return false;
    }
    *out = s_slot;
    return true;
}
bool od_imgstore_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len)
{
    nor_access();
    if ((index != s_slot_index && !(s_slot1_valid && index == 1u)) ||
        offset > s_slot.payload_len || len > s_slot.payload_len - offset) {
        return false;
    }
    s_read_index = index;
    if (s_fail_payload && offset != 0u) {
        return false;
    }
    memcpy(dst, &s_stored[offset], len);
    return true;
}

static uint8_t s_upload[MAX_STREAM];
static uint32_t s_upload_len;
static bool s_upload_active;
static uint8_t s_upload_index;

const od_imgstore_info_t *od_imgstore_status(void)
{
    static const od_imgstore_info_t info = { .mounted = true, .slot_count = 6u };
    return &info;
}

/* As the raw store: a mounted chip is awake on an open bus. */
bool od_imgstore_mount(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
                       uint32_t slot_payload_max)
{
    (void)identity_crc;
    (void)slot_payload_max;
    s_nor_awake = true;
    return od_hal_spi_open(pins) == OD_HAL_SPI_OK;
}
void od_imgstore_unmount(void) { check(false, "the mount succeeds"); }

bool od_imgstore_storing(void) { return s_upload_active; }
bool od_imgstore_erase(uint8_t index)
{
    nor_access();
    if (index != s_slot_index) {
        return false;
    }
    s_slot.state = OD_SLOT_FREE;
    od_slideshow_slot_changed(index);
    return true;
}
bool od_imgstore_erase_all(void) { return false; }

bool od_imgstore_erase_part(const od_hal_spi_pins_t *pins)
{
    ++s_erase_part_calls;
    check(pins->cs == s_cfg.flash_configs[0].cs_pin, "erase uses the configured NOR pins");
    check(od_slideshow_cursor() == OD_SLIDESHOW_NONE, "cursor is cleared before part erase");
    if (s_erase_part_ok) {
        s_slot.state = OD_SLOT_FREE;
    }
    return s_erase_part_ok;
}

bool od_imgstore_begin(uint8_t index, uint16_t w, uint16_t h, uint8_t scheme,
                       uint8_t passes, uint32_t payload_len)
{
    nor_access();
    s_upload_len = 0u;
    s_upload_index = index;
    s_upload_active = (index == 1u || index == s_slot_index) && w == s_slot.width && h == s_slot.height
                      && scheme == s_slot.colour_scheme && passes == 1u
                      && payload_len == s_slot.payload_len;
    return s_upload_active;
}

bool od_imgstore_write(const uint8_t *data, uint32_t len)
{
    nor_access();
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
    nor_access();
    const bool complete = s_upload_active && s_upload_len == s_slot.payload_len;
    s_upload_active = false;
    if (complete && s_upload_index == s_slot_index) {
        memcpy(s_stored, s_upload, s_upload_len);
        s_slot.state = OD_SLOT_VALID;
        ++s_slot.digest;
        od_slideshow_slot_changed(s_upload_index);
    }
    return complete;
}

void od_imgstore_abort(void)
{
    nor_access();
    s_upload_active = false;
}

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

static void test_slideshow_raw_session(void)
{
    const uint8_t effects[] = {
        OD_ACTION_EFF_DISPLAY_NEXT, OD_ACTION_EFF_DISPLAY_SHUFFLE, OD_ACTION_EFF_DISPLAY_PREV
    };
    set_panel(OD_COLOR_SCHEME_MONO, 8u, 2u);
    (void)store_frame(OD_COLOR_SCHEME_MONO, 8u, 2u);
    for (unsigned i = 0u; i < sizeof effects; ++i) {
        const bool prev = effects[i] == OD_ACTION_EFF_DISPLAY_PREV;
        s_slot1_valid = prev;
        od_slideshow_reset();
        od_slideshow_note_slot(1u);
        check(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT), "NEXT queues slot 0");
        opendisplay_display_service();
        check(od_slideshow_panel_slot() == 0u, "slot 0 is on the panel");
        check(opendisplay_display_spi_raw_open(false) == 0, "host opens raw SPI");
        check(!od_action_app_display_busy(), "raw SPI alone allows actions to start");
        check(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE, "raw OPEN forgets the panel slot");
        const unsigned lookups = s_store_lookups;
        check(!od_slideshow_step(effects[i]), "raw SPI blocks the slideshow step");
        check(!od_display_from_slot_arm(0u), "raw SPI blocks DISPLAY_SLOT");
        check(s_store_lookups == lookups && od_slideshow_cursor() == 0u &&
              !opendisplay_display_slot_pending(), "raw SPI prevents candidate lookup and queueing");
        od_action_app_invalidate(false);
        opendisplay_display_spi_raw_close();
        check(od_slideshow_step(effects[i]), "slideshow can queue after raw CLOSE");
        check(od_slideshow_cursor() == (prev ? 1u : 0u), "raw OPEN preserves cursor and PREV history");
        od_action_app_invalidate(false);
    }
    s_slot1_valid = false;

    od_slideshow_note_slot(0u);
    draw_slot0();
    s_cfg.display_count = 0u;
    check(opendisplay_display_spi_raw_open(false) == -(int)OD_ERR_SPI_RAW_NO_CONFIG &&
          od_slideshow_panel_slot() == OD_SLIDESHOW_NONE, "a refused raw OPEN forgets panel identity");
    s_cfg.display_count = 1u;

    const unsigned pauses = s_adv_pauses, resumes = s_adv_resumes;
    od_sec2_app_key_screen_changed();
    opendisplay_display_service();
    check(s_adv_pauses == pauses + 1u, "the deferred boot screen pauses advertising");
    sl_bt_msg_t open = { .header = sl_bt_evt_connection_opened_id };
    open.data.evt_connection_opened.connection = 7u;
    opendisplay_pipe_handle_gatt_event(&open);
    check(od_display_from_slot_arm(0u), "queue a draw before raw OPEN");
    check(opendisplay_display_spi_raw_open(false) == 0, "raw SPI takes the panel");
    const unsigned begins = s_begin_calls, reports = fake_silabs_resource_calls;
    opendisplay_display_service();
    check(s_begin_calls == begins && opendisplay_display_slot_pending() &&
          fake_silabs_resource_calls == reports, "the queued draw waits without flushing during raw SPI");

    opendisplay_pipe_on_connection_closed();
    check(!opendisplay_display_spi_raw_is_open(), "disconnect closes the raw session");
    opendisplay_display_service();
    check(s_adv_pauses == pauses + 2u && s_begin_calls == begins,
          "the boot screen pauses advertising again after the disconnect");
    opendisplay_display_service();
    check(s_begin_calls == begins + 2u && !opendisplay_display_slot_pending() &&
          s_adv_resumes == resumes + 1u, "the boot screen and slot run and advertising resumes");
    od_slideshow_reset();
}

static void test_slot_payload_read_failure(void)
{
    set_panel(OD_COLOR_SCHEME_MONO, 200u, 40u);
    (void)store_frame(OD_COLOR_SCHEME_MONO, 200u, 40u);
    od_slideshow_note_slot(0u);
    draw_slot0();
    check(od_slideshow_panel_slot() == 0u, "slot 0 is on the panel before the read failure");

    s_plane_len[0] = 0u;
    s_fail_payload = true;
    draw_slot0();
    s_fail_payload = false;
    check(s_plane_len[0] > 0u && s_plane_len[0] < s_slot.payload_len && s_finish_calls == 1u,
          "a partial payload reaches controller RAM without a second refresh");
    check(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE && od_slideshow_cursor() == 0u,
          "the failed draw clears panel identity and keeps the cursor");
    check(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT), "NEXT retries the sole playable slot");
    od_action_app_invalidate(true);
}

/* The boot screen waits for the link to close. A picture drawn until then takes its place, but
 * not the place of the redraw that shows a changed key. */
static void test_picture_replaces_boot_screen(void)
{
    static const struct { bool upload, key; } cases[] = {
        { false, false }, { true, true }, { true, false }, { false, true },
    };
    const struct DisplayConfig *d = &s_cfg.displays[0];
    sl_bt_msg_t open = { .header = sl_bt_evt_connection_opened_id };
    od_color_geometry_t g;

    set_panel(OD_COLOR_SCHEME_MONO, 200u, 40u);
    (void)store_frame(OD_COLOR_SCHEME_MONO, 200u, 40u);
    check(od_color_display_geometry(d, d->color_scheme, &g) == OD_COLOR_OK, "panel geometry");
    open.data.evt_connection_opened.connection = 7u;
    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        bool shown = false;

        opendisplay_pipe_handle_gatt_event(&open);
        if (cases[i].key) {
            od_sec2_app_key_screen_changed();
        } else {
            opendisplay_display_boot_request();
        }
        if (cases[i].upload) {
            check(od_xfer_app_begin_full(&g) &&
                  od_xfer_app_write(0u, od_span_make(s_stored, g.total_bytes)) == g.total_bytes &&
                  od_xfer_app_refresh(0u, &shown) && shown, "an upload is shown");
        } else {
            draw_slot0();
        }
        opendisplay_pipe_on_connection_closed();
        check(s_screen_due == cases[i].key, "a brown-out brings the boot screen only for a key");

        const unsigned begins = s_begin_calls;
        s_fault_on_finish = true;       /* the boot screen stays due for the next case */
        opendisplay_display_service();
        opendisplay_display_service();
        s_fault_on_finish = false;
        check(s_begin_calls == begins + (cases[i].key ? 1u : 0u),
              cases[i].key ? "a changed key is shown over a new picture"
                           : "the boot screen does not cover a new picture");
    }
}

/* A start after a brown-out leaves the boot screen out. A config write later must not draw it over
 * the picture. A tag that had no settings at that start shows it with its first ones. */
static void test_skipped_boot_screen(void)
{
    set_panel(OD_COLOR_SCHEME_MONO, 200u, 40u);
    for (unsigned settings = 2u; settings-- > 0u;) {
        const unsigned begins = s_begin_calls;

        s_cfg.display_count = (uint8_t)settings;
        opendisplay_display_boot_skip();
        s_cfg.display_count = 1u;
        opendisplay_display_boot_request();
        opendisplay_display_service();
        opendisplay_display_service();
        check(s_begin_calls == begins + (settings ? 0u : 1u),
              settings ? "a skipped boot screen does not cover the picture later"
                       : "the first settings bring the boot screen");
    }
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
    check(od_xfer_app_begin_store((uint8_t)od_cmd_flash_take_arm(&ctx.rp), &geometry, false) && s_upload_active, "upload opens slot 1");
    check(od_xfer_app_write(0u, od_span_make(s_stored, s_slot.payload_len)) == s_slot.payload_len,
          "upload writes to slot 1");
    check(od_xfer_app_refresh(0u, &complete) && complete, "upload commits slot 1");
    check(s_begin_calls == 1u && s_finish_calls == 1u &&
          memcmp(s_upload, s_stored, s_slot.payload_len) == 0, "upload bypasses the panel");
}

static bool nor_asleep(void) { return !s_nor_awake && !s_nor_open; }

/* The NOR draws standby current while it is awake, so it sleeps between any two uses. */
static void test_nor_sleeps_between_uses(void)
{
    const uint8_t effects[] = {
        OD_ACTION_EFF_DISPLAY_NEXT, OD_ACTION_EFF_DISPLAY_PREV, OD_ACTION_EFF_DISPLAY_SHUFFLE
    };
    od_color_geometry_t g;
    od_tx_reservation_t reservation;
    const od_reply_t owner = { .origin = OD_ORIGIN_LAN_PLAIN };
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(owner, &reservation, 0u, false);
    const uint8_t slot = 0u;
    bool stored = false;

    set_panel(OD_COLOR_SCHEME_MONO, 200u, 40u);
    s_cfg.flash_config_count = 1u;
    s_cfg.flash_configs[0] = (struct FlashConfig){
        .flash_ic_type = OD_FLASH_IC_AUTO, .flags = OD_FLASH_FLAG_ENABLED, .cs_pin = 7u,
    };
    (void)store_frame(OD_COLOR_SCHEME_MONO, 200u, 40u);
    check(od_color_display_geometry(&s_cfg.displays[0], OD_COLOR_SCHEME_MONO, &g) == OD_COLOR_OK,
          "panel geometry");
    s_nor_missed = 0u;

    od_flash_store_mount(&s_cfg);
    check(nor_asleep(), "the NOR sleeps after the mount");

    check(od_display_from_slot_arm(0u) && nor_asleep(), "the NOR sleeps while a draw is queued");
    opendisplay_display_service();
    check(s_finish_calls == 1u && nor_asleep(), "the NOR sleeps after a slot draw");
    s_fail_payload = true;
    draw_slot0();
    s_fail_payload = false;
    check(s_finish_calls == 1u && nor_asleep(), "the NOR sleeps after a failed slot draw");

    check(!od_xfer_app_begin_store(3u, &g, false) && nor_asleep(),
          "the NOR sleeps after a refused upload");
    check(od_xfer_app_begin_store(1u, &g, false) && !nor_asleep(), "an upload keeps the NOR awake");
    check(od_xfer_app_write(0u, od_span_make(s_stored, g.total_bytes)) == g.total_bytes &&
          od_xfer_app_refresh(0u, &stored) && stored && nor_asleep(),
          "the NOR sleeps after a stored upload");
    check(od_xfer_app_begin_store(1u, &g, false), "open another upload");
    od_xfer_app_abort(OD_XFER_ABORT_RESET);
    check(!od_store_storing() && nor_asleep(), "the NOR sleeps after an aborted upload");
    check(od_display_from_slot_arm(0u) && od_xfer_app_begin_store(1u, &g, false),
          "an upload starts while a draw is queued");
    opendisplay_display_service();
    check(!nor_asleep() && s_finish_calls == 1u, "the dropped draw leaves the NOR to the upload");
    od_xfer_app_abort(OD_XFER_ABORT_RESET);

    od_slideshow_reset();
    s_slot1_valid = true;
    od_slideshow_note_slot(1u);
    for (unsigned i = 0u; i < sizeof effects; ++i) {
        check(od_slideshow_step(effects[i]) && nor_asleep(), "the NOR sleeps after a slideshow step");
        opendisplay_display_service();
        check(nor_asleep(), "the NOR sleeps after a slideshow draw");
    }
    s_slot1_valid = false;

    check(od_txq_reserve(2u, &reservation) == OD_TXQ_OK, "reserve LIST and ERASE replies");
    check(od_cmd_app_flash_list(&ctx, od_span_make(NULL, 0u)) == OD_CMD_OK && nor_asleep(),
          "the NOR sleeps after LIST");
    check(od_cmd_app_flash_erase(&ctx, od_span_make(&slot, 1u)) == OD_CMD_OK && nor_asleep(),
          "the NOR sleeps after ERASE");
    (void)od_txq_process();

    check(s_nor_missed == 0u, "every store access finds the NOR awake");
    od_action_app_invalidate(true);
}

static void send_slot_command(uint8_t opcode, uint8_t slot)
{
    sl_bt_msg_t evt = { .header = sl_bt_evt_gatt_server_attribute_value_id };
    sl_bt_evt_gatt_server_attribute_value_t *write = &evt.data.evt_gatt_server_attribute_value;
    write->attribute = opendisplay_pipe_characteristic();
    write->att_opcode = sl_bt_gatt_write_command;
    write->value.len = 3u;
    write->value.data[1] = opcode;
    write->value.data[2] = slot;
    opendisplay_pipe_handle_gatt_event(&evt);
}

enum slot_flush_case {
    SLOT_BACKPRESSURE, SLOT_STACK_BACKLOG, SLOT_TIMEOUT, SLOT_LINK_LOSS,
    SLOT_REPLACED, SLOT_ERASED, SLOT_INVALIDATED, SLOT_RAW_OPEN, SLOT_RAW_ERASED, SLOT_RAW_REFUSED,
    SLOT_NO_REPORT, SLOT_LOCAL
};
static enum slot_flush_case s_flush_case;

static void advance_slot_flush(void)
{
    check(s_begin_calls == 0u && opendisplay_display_slot_pending(),
          "the slot stays queued while the BLE stack runs");
    if (s_flush_case == SLOT_TIMEOUT) {
        return;
    }
    fake_silabs_run_hook = NULL;
    if (s_flush_case == SLOT_BACKPRESSURE) {
        fake_silabs_notify_status = SL_STATUS_OK;
        return;
    }
    /* A lost link can fail the status query before its BGAPI close event is delivered. */
    fake_silabs_resource_script[1].status =
        s_flush_case == SLOT_LINK_LOSS ? SL_STATUS_FAIL : SL_STATUS_OK;
    fake_silabs_resource_script_n = 2u;

    /* Inject changes before the barrier returns to exercise the post-barrier slot checks. */
    if (s_flush_case == SLOT_REPLACED) {
        send_slot_command(CMD_FLASH_DISPLAY, 1u);
    } else if (s_flush_case == SLOT_ERASED) {
        send_slot_command(CMD_FLASH_ERASE, 0u);
    } else if (s_flush_case == SLOT_INVALIDATED) {
        od_action_app_invalidate(false);
    } else if (s_flush_case == SLOT_RAW_OPEN || s_flush_case == SLOT_RAW_ERASED ||
               s_flush_case == SLOT_RAW_REFUSED) {
        s_fail_raw_begin = s_flush_case == SLOT_RAW_REFUSED;
        const int expected = s_fail_raw_begin ? -OD_ERR_SPI_RAW_PANEL : 0;
        check(opendisplay_display_spi_raw_open(false) == expected, "raw OPEN during the TX flush");
        s_fail_raw_begin = false;
    }
}

static void test_slot_draw_waits_for_display_reply(void)
{
    static const struct {
        enum slot_flush_case scenario;
        unsigned runs, reports, acks, draws;
    } cases[] = {
        { SLOT_BACKPRESSURE,  1u, 1u, 1u, 1u },
        { SLOT_STACK_BACKLOG, 1u, 2u, 1u, 1u },
        { SLOT_TIMEOUT,       2u, 3u, 1u, 1u },
        { SLOT_LINK_LOSS,     1u, 2u, 1u, 1u },
        { SLOT_REPLACED,      1u, 2u, 2u, 1u },
        { SLOT_ERASED,        1u, 2u, 2u, 0u },
        { SLOT_INVALIDATED,   1u, 2u, 1u, 0u },
        { SLOT_RAW_OPEN,      1u, 2u, 1u, 0u },
        { SLOT_RAW_ERASED,    1u, 2u, 1u, 0u },
        { SLOT_RAW_REFUSED,   1u, 2u, 1u, 1u },
        { SLOT_NO_REPORT,     0u, 0u, 1u, 1u },
        { SLOT_LOCAL,         0u, 1u, 0u, 1u },
    };

    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        s_flush_case = cases[i].scenario;
        set_panel(OD_COLOR_SCHEME_MONO, 8u, 2u);
        (void)store_frame(OD_COLOR_SCHEME_MONO, 8u, 2u);
        s_slot1_valid = s_flush_case == SLOT_REPLACED;
        s_read_index = 0xFFu;

        fake_silabs_bgapi_reset();
        opendisplay_pipe_set_characteristic(0x1234u);
        opendisplay_pipe_set_tx_report_available(s_flush_case != SLOT_NO_REPORT);
        sl_bt_msg_t open = { .header = sl_bt_evt_connection_opened_id };
        open.data.evt_connection_opened.connection = 7u;
        opendisplay_pipe_handle_gatt_event(&open);

        const bool backpressure = s_flush_case == SLOT_BACKPRESSURE;
        if (backpressure) {
            fake_silabs_notify_status = SL_STATUS_NO_MORE_RESOURCE;
        } else if (cases[i].runs != 0u) {
            fake_silabs_resource_script[0] =
                (struct fake_silabs_resource_result){ SL_STATUS_OK, 0u, 1u, 3u };
            fake_silabs_resource_script_n = 1u;
        }
        fake_silabs_run_advance_ms = 1000u;
        fake_silabs_run_hook = advance_slot_flush;
        if (s_flush_case == SLOT_LOCAL) {
            check(od_display_from_slot_arm(0u), "a local draw can run with a client connected");
        } else {
            send_slot_command(CMD_FLASH_DISPLAY, 0u);
        }
        check(opendisplay_display_slot_pending() && od_txq_depth() == (backpressure ? 1u : 0u),
              "the draw is queued with the expected firmware TX backlog");

        const bool raw_open = s_flush_case == SLOT_RAW_OPEN || s_flush_case == SLOT_RAW_ERASED;
        if (raw_open || s_flush_case == SLOT_RAW_REFUSED) {
            app_init_bt();
            fake_silabs_slot_timer_starts = 0u;
            app_process_action();
            check(app_is_ok_to_sleep() && app_sleep_on_isr_exit() == SL_POWER_MANAGER_IGNORE &&
                  fake_silabs_slot_timer_starts == 0u,
                  "the real superloop schedules no wake after the flush interleaving");
            app_process_action();
            check(app_is_ok_to_sleep() && fake_silabs_slot_timer_starts == 0u,
                  "another loop pass does not schedule polling for a blocked draw");
        } else {
            opendisplay_display_service();
            opendisplay_display_service();
        }
        check(fake_silabs_run_calls == cases[i].runs &&
              fake_silabs_resource_calls == cases[i].reports,
              "the flush advances the stack as needed and respects the deadline");
        check(od_txq_depth() == 0u && fake_silabs_delivered_n == cases[i].acks,
              "the requested command replies reached the fake stack");
        check(s_begin_calls == cases[i].draws && s_finish_calls == cases[i].draws &&
              opendisplay_display_slot_pending() == raw_open,
              "the service consumes the draw unless raw SPI took the panel");
        check(s_read_index == (cases[i].draws == 0u ? 0xFFu :
                              s_flush_case == SLOT_REPLACED ? 1u : 0u),
              "the panel reads the current slot and skips erased or invalidated requests");

        if (raw_open) {
            const bool erased = s_flush_case == SLOT_RAW_ERASED;
            const unsigned done = s_slot_done;
            if (erased) {
                send_slot_command(CMD_FLASH_ERASE, 0u);
                check(s_slot.state != OD_SLOT_VALID && fake_silabs_delivered_n == 2u,
                      "the media can change while raw SPI blocks the accepted draw");
                sl_bt_msg_t close = { .header = sl_bt_evt_connection_closed_id };
                opendisplay_pipe_handle_gatt_event(&close);
                check(opendisplay_pipe_connection() == 0xFFu, "the link has closed");
            } else {
                opendisplay_display_spi_raw_close();
                check(opendisplay_pipe_connection() == 7u, "raw CLOSE leaves the link open");
            }
            check(!opendisplay_display_spi_raw_is_open() && opendisplay_display_slot_pending(),
                  "releasing raw preserves the accepted draw");
            app_process_action();
            app_process_action();
            check(s_begin_calls == (erased ? 0u : 1u) && s_finish_calls == s_begin_calls &&
                  s_read_index == (erased ? 0xFFu : 0u),
                  "the superloop draws only if the slot is still valid");
            check(s_slot_done == done + 1u && !opendisplay_display_slot_pending() &&
                  app_is_ok_to_sleep(), "the superloop completes the job once and sleeps");
        }
        opendisplay_pipe_on_connection_closed();
    }
    s_slot1_valid = false;
    opendisplay_pipe_set_tx_report_available(true);
}

static void test_action_draw_requests_wake(void)
{
    set_panel(OD_COLOR_SCHEME_MONO, 8u, 2u);
    (void)store_frame(OD_COLOR_SCHEME_MONO, 8u, 2u);
    app_init_bt();
    fake_silabs_slot_timer_starts = 0u;
    fake_silabs_slot_arm_on_action = true;

    app_process_action();
    check(opendisplay_display_slot_pending() && !opendisplay_display_spi_raw_is_open() &&
          s_begin_calls == 0u, "action service queued a draw after display service ran");
    check(!app_is_ok_to_sleep() && app_sleep_on_isr_exit() == SL_POWER_MANAGER_WAKEUP &&
          fake_silabs_slot_timer_starts == 0u,
          "a runnable draw requests an immediate pass without arming a timer");

    app_process_action();
    check(s_finish_calls == 1u && !opendisplay_display_slot_pending() && app_is_ok_to_sleep(),
          "the requested pass completes the draw and returns to sleep");
}

static void test_slideshow_refresh(void)
{
    s_slot_index = 5u;
    set_panel(OD_COLOR_SCHEME_MONO, 8u, 2u);
    (void)store_frame(OD_COLOR_SCHEME_MONO, 8u, 2u);
    od_slideshow_reset();

    od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT);
    check(od_slideshow_cursor() == 5u, "NEXT queues lone slot 5");
    s_fail_finish = true;
    opendisplay_display_service();
    s_fail_finish = false;
    od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT);
    check(od_action_app_display_busy(), "a failed refresh permits retry");
    opendisplay_display_service();
    od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT);
    check(!od_action_app_display_busy(), "a successful lone slot draw suppresses NEXT");

    od_tx_reservation_t reservation;
    const od_reply_t owner = { .origin = OD_ORIGIN_LAN_PLAIN };
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(owner, &reservation, 0u, false);
    check(od_txq_reserve(1u, &reservation) == OD_TXQ_OK, "reserve PRELOAD reply");
    check(od_cmd_app_flash_preload(&ctx, od_span_make(&s_slot_index, 1u)) == OD_CMD_OK,
          "PRELOAD arms the visible slot");
    (void)od_txq_process();
    od_color_geometry_t geometry;
    bool complete = false;
    const uint8_t replacement[] = { 0xAAu, 0xBBu };
    check(od_color_direct_geometry(OD_COLOR_SCHEME_MONO, 8u, 2u, &geometry) == OD_COLOR_OK,
          "replacement geometry");
    check(od_xfer_app_begin_store((uint8_t)od_cmd_flash_take_arm(&ctx.rp), &geometry, false),
          "upload writes the visible slot");
    check(od_xfer_app_write(0u, od_span_make(replacement, sizeof replacement)) ==
          sizeof replacement, "write replacement pixels");
    check(od_xfer_app_refresh(0u, &complete) && complete, "store the replacement");
    s_plane_len[0] = 0u;
    od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT);
    opendisplay_display_service();
    check(s_plane_len[0] == sizeof replacement &&
          memcmp(s_plane_bytes[0], replacement, sizeof replacement) == 0,
          "NEXT redraws slot 5 with the replacement pixels");

    check(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE),
          "SHUFFLE skips the lone slot while it is on the panel");
    const uint8_t shuffled[] = { 0x12u, 0x34u };
    check(od_store_begin(s_slot_index, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof shuffled) &&
          od_store_write(shuffled, sizeof shuffled) && od_store_finish(NULL),
          "overwrite the visible slot again");
    s_plane_len[0] = 0u;
    check(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE), "SHUFFLE queues the overwritten slot");
    opendisplay_display_service();
    check(s_plane_len[0] == sizeof shuffled &&
          memcmp(s_plane_bytes[0], shuffled, sizeof shuffled) == 0,
          "SHUFFLE draws the new pixels");

    check(od_txq_reserve(1u, &reservation) == OD_TXQ_OK, "reserve ERASE reply");
    check(od_cmd_app_flash_erase(&ctx, od_span_make(&s_slot_index, 1u)) == OD_CMD_OK,
          "erase the visible slot through the flash command");
    (void)od_txq_process();
    check(od_slideshow_cursor() == s_slot_index && !od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE),
          "erase keeps the cursor and leaves no playable slot");
    check(od_store_begin(s_slot_index, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof replacement) &&
          od_store_write(replacement, sizeof replacement) && od_store_finish(NULL),
          "repopulate the erased slot");
    s_plane_len[0] = 0u;
    check(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE), "SHUFFLE queues the repopulated slot");
    opendisplay_display_service();
    check(s_plane_len[0] == sizeof replacement &&
          memcmp(s_plane_bytes[0], replacement, sizeof replacement) == 0,
          "SHUFFLE redraws the repopulated slot");

    check(opendisplay_display_drive_adopt(&geometry, 2u, 0u, false, NULL, 0u),
          "adopt a multi-pass panel transfer");
    s_in_pass = true;
    const unsigned finishes = s_finish_calls;
    check(od_xfer_app_write(0u, od_span_make(replacement, sizeof replacement)) ==
          sizeof replacement && s_finish_calls == finishes + 1u, "first pass refreshed");
    s_fail_write = true;
    check(od_xfer_app_write(sizeof replacement, od_span_make(replacement, sizeof replacement)) ==
          0u, "the second pass fails to stream");
    od_xfer_app_abort(OD_XFER_ABORT_RESET);
    s_fail_write = false;
    od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT);
    check(od_action_app_display_busy(), "partial frame left no panel identity");
    od_action_app_invalidate(false);
    check(!od_action_app_display_busy() && od_slideshow_cursor() == 5u,
          "claim invalidation drops the queued draw and preserves the cursor");
    od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT);
    od_action_app_invalidate(true);
    check(!od_action_app_display_busy() && od_slideshow_cursor() == OD_SLIDESHOW_NONE,
          "reload invalidation drops the queued draw and resets the cursor");
    s_slot_index = 0u;
}

static void test_erase_images_resets_slideshow(void)
{
    set_panel(OD_COLOR_SCHEME_MONO, 8u, 2u);
    s_cfg.flash_config_count = 0u;
    check(opendisplay_ble_erase_images() && s_erase_part_calls == 0u,
          "no configured NOR completes without probing");
    s_cfg.flash_config_count = 1u;
    s_cfg.flash_configs[0] = (struct FlashConfig){
        .flash_ic_type = OD_FLASH_IC_AUTO, .flags = OD_FLASH_FLAG_ENABLED, .cs_pin = 7u,
    };

    for (unsigned attempt = 0; attempt < 2u; ++attempt) {
        s_slot_index = 5u;
        (void)store_frame(OD_COLOR_SCHEME_MONO, 8u, 2u);
        od_slideshow_note_slot(4u);
        od_slideshow_note_slot(s_slot_index);
        od_slideshow_note_refresh(true, s_slot_index, s_slot.digest);
        check(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT), "known image suppresses NEXT");
        s_erase_part_ok = attempt != 0u;
        check(opendisplay_ble_erase_images() == s_erase_part_ok, "image erase reports NOR result");
        check(s_erase_part_calls == attempt + 1u, "image erase reaches the NOR");
        check(od_slideshow_cursor() == OD_SLIDESHOW_NONE, "image erase resets slideshow cursor");
        check(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) == !s_erase_part_ok,
              "a surviving image can be queued after an unsuccessful erase");
        opendisplay_display_service();

        s_slot_index = 4u;
        (void)store_frame(OD_COLOR_SCHEME_MONO, 8u, 2u);
        check(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV), "image erase clears PREV history");
    }
    s_slot_index = 0u;
}

static void test_reset_warning(void)
{
    set_panel(OD_COLOR_SCHEME_MONO, 152, 152);
    s_plane_len[0] = 0u;
    s_fail_finish = true;
    check(od_claim_app_draw(OD_SETUP_SCREEN_RESET, 1u),
          "RESET warning preserves the result of a healthy-bus finish failure");
    s_fail_finish = false;
    s_fault_on_finish = true;
    s_plane_len[0] = 0u;
    check(!od_claim_app_draw(OD_SETUP_SCREEN_RESET, 1u),
          "RESET warning reports a latched bus fault");
    s_fault_on_finish = false;
    s_plane_len[0] = 0u;
    check(od_claim_app_draw(OD_SETUP_SCREEN_RESET, 1u), "RESET warning refreshes");
    check(od_config_store_crc32(s_plane_bytes[0], s_plane_len[0]) == 0xB9B97A33u,
          "RESET warning renders on the panel");

    set_panel(OD_COLOR_SCHEME_MONO, 96, 55);
    s_plane_len[0] = s_finish_calls = 0u;
    check(od_claim_app_draw(OD_SETUP_SCREEN_RESET, 0u), "initial RESET fits");
    check(!od_claim_app_draw(OD_SETUP_SCREEN_RESET, 1u), "RESET warning requires text and QR");
    check(s_finish_calls == 1u, "initial RESET stays on the panel");
}

/* The boot screen's version line, "FW:S 3.0.0" plus the short build ID: an ID that does not
 * yield 4 hex characters leaves the line as it was; '+' is drawn, not a blank. */
static uint32_t boot_screen_crc(const char *id, uint8_t *frame)
{
    const unsigned begins = s_begin_calls;

    s_build_id = id;
    s_plane_len[0] = s_plane_len[1] = 0u;
    od_sec2_app_key_screen_changed();
    for (unsigned i = 0u; i < 4u && s_begin_calls == begins; ++i) {
        opendisplay_display_service();
    }
    const struct DisplayConfig *d = &s_cfg.displays[0];
    const unsigned bytes = ((d->pixel_width + 7u) / 8u) * d->pixel_height;
    check(s_begin_calls == begins + 1u && s_plane_len[0] == bytes, "the boot screen is drawn");
    if (frame != NULL) {
        memcpy(frame, s_plane_bytes[0], 19u * 152u);
    }
    return od_config_store_crc32(s_plane_bytes[0], s_plane_len[0]);
}

static void test_wide_boot(void)
{
    set_panel(OD_COLOR_SCHEME_MONO, 1032, 64);
    const unsigned begins = s_begin_calls;
    s_cfg.displays[0].frame_scan = OD_FRAME_SCAN_COLUMN_MAJOR;
    check(!od_claim_app_draw(OD_SETUP_SCREEN_CODE, 1) && s_begin_calls == begins,
          "unsupported boot mapping is rejected before controller setup");
    s_cfg.displays[0].frame_scan = 0;
    (void)boot_screen_crc("", NULL);
    for (unsigned i = 0; i < s_plane_len[0]; ++i) s_plane_bytes[0][i] ^= 0xff;
    const uint32_t inverted = od_config_store_crc32(s_plane_bytes[0], s_plane_len[0]);
    s_cfg.displays[0].plane_invert = OD_PLANE_INVERT_0;
    check(boot_screen_crc("", NULL) == inverted, "the entire 129-byte boot row is inverted");
}

static void check_version_reply(uint16_t mtu, sl_status_t status, const char *id, const char *expected)
{
    fake_silabs_bgapi_reset();
    fake_silabs_att_mtu = mtu;
    fake_silabs_mtu_status = status;
    /* No MTU event: the server must use the stack's current value. */
    sl_bt_msg_t evt = { .header = sl_bt_evt_connection_opened_id };
    evt.data.evt_connection_opened.connection = 7u;
    opendisplay_pipe_handle_gatt_event(&evt);
    evt.header = sl_bt_evt_gatt_server_characteristic_status_id;
    evt.data.evt_gatt_server_characteristic_status = (sl_bt_evt_gatt_server_characteristic_status_t){
        opendisplay_pipe_characteristic(), sl_bt_gatt_server_client_config, sl_bt_gatt_server_notification};
    opendisplay_pipe_handle_gatt_event(&evt);
    const od_reply_t owner = { .origin = OD_ORIGIN_BLE, .tag = opendisplay_pipe_connection_tag() };
    od_tx_reservation_t reservation;
    check(od_txq_reserve(1u, &reservation) == OD_TXQ_OK, "reserve version reply");
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(owner, &reservation, 2u, false);
    s_build_id = id;
    check(od_cmd_app_firmware_version(&ctx, od_span_make(NULL, 0u)) == OD_CMD_OK, "read version");
    od_txq_release(&reservation);
    (void)od_txq_process();
    const struct fake_silabs_sent_frame *f = &fake_silabs_sent[0];
    const size_t n = strlen(expected);
    check(fake_silabs_mtu_connection == 7u && fake_silabs_delivered_n == 1u && f->len == 6u + n &&
          f->data[0] == RESP_ACK && f->data[1] == RESP_FIRMWARE_VERSION &&
          f->data[2] == 3u && f->data[3] == 0u && f->data[4] == n &&
          memcmp(f->data + 5, expected, n) == 0 && f->data[5 + n] == 0u,
          "version reply carries the build ID and patch");
    opendisplay_pipe_on_connection_closed();
    s_build_id = "";
}

static void test_boot_build_id(void)
{
#define SHA40 "a1b2c3d4e5f60718293a4b5c6d7e8f9012345678"
    static uint8_t none[19u * 152u], with_id[19u * 152u];
    unsigned first = 152u, last = 0u;

    check_version_reply(23u, SL_STATUS_OK, "", "bg22-dev");
    check_version_reply(23u, SL_STATUS_OK, "abcdef0", "abcdef0");
    check_version_reply(23u, SL_STATUS_OK, SHA40, "a1b2c3d4e5f607");
    check_version_reply(48u, SL_STATUS_OK, SHA40, "a1b2c3d4e5f60718293a4b5c6d7e8f901234567");
    check_version_reply(49u, SL_STATUS_OK, SHA40, SHA40);
    check_version_reply(247u, SL_STATUS_OK, SHA40 "+", SHA40);
    check_version_reply(247u, SL_STATUS_FAIL, SHA40, "a1b2c3d4e5f607");

    set_panel(OD_COLOR_SCHEME_MONO, 152u, 152u);
    const uint32_t plain = boot_screen_crc("", none);
    check(plain == 0x2112BBF8u, "no ID: the version line is \"FW:S 3.0.0\", as before the ID");
    check(boot_screen_crc("bg22-dev", NULL) == plain, "a non-hex stamp shows no ID");
    check(boot_screen_crc("abc", NULL) == plain, "3 hex characters show no ID");
    const uint32_t id = boot_screen_crc(SHA40, with_id);
    check(id != plain && id == 0x104658D5u, "the ID is drawn: \"FW:S 3.0.0 A1B2C\"");
    const uint32_t dirty = boot_screen_crc(SHA40 "+", NULL);
    check(dirty == 0x7F1A4469u && dirty != boot_screen_crc("a1b2", NULL),
          "the dirty marker is drawn: \"FW:S 3.0.0 A1B2+\"");
    /* The ID changes only the version line's rows: the text block and the QR stay put. */
    for (unsigned y = 0u; y < 152u; ++y) {
        if (memcmp(&none[y * 19u], &with_id[y * 19u], 19u) != 0) {
            first = y < first ? y : first;
            last = y;
        }
    }
    check(first <= last && last - first < 7u, "the ID changes one text line only");
    s_build_id = "";
#undef SHA40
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
    check(od_xfer_frames_may_arrive() && !od_xfer_active() && !od_xfer_owns_hardware(),
          "fatal transfer has released the hardware");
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
    test_picture_replaces_boot_screen();
    test_skipped_boot_screen();
    test_two_plane_slot_draw(OD_COLOR_SCHEME_BWR, "BWR is two 1000-byte planes");
    test_two_plane_slot_draw(OD_COLOR_SCHEME_BWY, "BWY is two 1000-byte planes");
    test_two_plane_slot_draw(OD_COLOR_SCHEME_GRAY4, "GRAY4 is two 1000-byte planes");
    test_single_plane_slot_draw_unchanged();
    test_slot_draw_leaves_display_idle();
    test_slot_draw_preserves_preload();
    test_nor_sleeps_between_uses();
    test_slot_draw_waits_for_display_reply();
    test_action_draw_requests_wake();
    test_slideshow_refresh();
    test_slideshow_raw_session();
    test_slot_payload_read_failure();
    test_erase_images_resets_slideshow();
    test_reset_warning();
    test_boot_build_id();
    test_wide_boot();
    test_slot_completion();
    test_config_commit_busy();

    printf("silabs slot draw: %u checks, %u failures\n", s_checks, s_failures);
    return s_failures == 0u ? 0 : 1;
}
