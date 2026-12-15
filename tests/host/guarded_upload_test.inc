/* Command gates, SEC2 replies, transfer and raw NOR over injected target policy. */
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_config_store.h"
#include "od_drive_app.h"
#include "od_flash_app.h"
#include "od_gate.h"
#include "od_inflate_app.h"
#include "od_pipe.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_slideshow.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "od_zlib_inflate.h"
#include "sec2_client.h"
#include "session_fake.h"

#if OD_IMGSTORE_GROUPS
#include "od_named_store.h"
#endif

static const od_reply_t UPLOAD_OWNER = { OD_ORIGIN_BLE, 7u };
static const od_reply_t UPLOAD_OTHER = { OD_ORIGIN_BLE, 8u };
static const od_reply_t UPLOAD_LAN = { OD_ORIGIN_LAN_TLS, 7u };
static struct sec2c upload_client;
static struct od_sec2_claim_mode upload_claim_mode;
static uint32_t upload_now, upload_etag;
static bool upload_radio_live, upload_compression, upload_no_reservation;
static unsigned upload_panel_calls, upload_store_calls, upload_wakes, upload_app_aborts;
static od_xfer_abort_reason_t upload_last_abort;
static uint8_t upload_scratch[129];
static struct {
    od_reply_t owner;
    uint16_t size;
    uint8_t bytes[OD_TX_FRAME_MAX];
} upload_replies[12];
static unsigned upload_reply_count, upload_pop;

uint32_t od_sec2_app_now_ms(void) { return upload_now; }
void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, UID, 8u); }
uint8_t od_sec2_app_dflags(void) { return 0u; }
const struct SecurityConfig *od_sec2_app_security(void) { return &g_sec; }
void od_sec2_app_claim_mode(struct od_sec2_claim_mode *out) { *out = upload_claim_mode; }
void od_sec2_app_claim_event(enum od_sec2_claim_event ev, uint32_t arg) { (void)ev; (void)arg; }
bool od_sec2_app_scrub(void) { return false; }
void od_sec2_app_rest_sync(void) { }

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    (void)origin;
    (void)tag;
    return upload_radio_live;
}

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag,
                                    const uint8_t *frame, uint16_t len)
{
    if (upload_reply_count >= sizeof upload_replies / sizeof upload_replies[0]) {
        CHECK(false);
        return OD_RADIO_RETRY;
    }
    upload_replies[upload_reply_count].owner = (od_reply_t){ origin, tag };
    upload_replies[upload_reply_count].size = len;
    memcpy(upload_replies[upload_reply_count].bytes, frame, len);
    ++upload_reply_count;
    return OD_RADIO_SENT;
}

bool sec2c_radio_pop(uint8_t *buf, uint16_t *len)
{
    if (upload_pop >= upload_reply_count) return false;
    *len = upload_replies[upload_pop].size;
    memcpy(buf, upload_replies[upload_pop++].bytes, *len);
    return true;
}

void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{
    (void)rp;
    (void)len;
    (void)why;
}

void od_flash_store_wake(void) { ++upload_wakes; }
void od_flash_store_sleep(void) { }
bool od_display_from_slot_arm(uint8_t index) { (void)index; return false; }

bool od_xfer_app_begin_store(uint8_t slot, const od_color_geometry_t *geometry)
{
    ++upload_store_calls;
    return od_store_begin(slot, 16u, 2u, OD_COLOR_SCHEME_MONO, 1u, geometry->total_bytes);
}

const struct DisplayConfig *od_drive_app_display(void) { ++upload_panel_calls; return NULL; }
const od_epd_cfg_bus_t *od_drive_app_bus(void) { return NULL; }
bool od_drive_app_panel_busy(void) { return false; }
void od_drive_app_abort(void) { ++upload_panel_calls; }
bool od_drive_app_panel_up(const struct DisplayConfig *cfg)
{ (void)cfg; ++upload_panel_calls; return false; }
void od_drive_app_panel_down(void) { ++upload_panel_calls; }
int8_t od_drive_app_temp_c(void) { ++upload_panel_calls; return OD_DRIVE_TEMP_UNKNOWN; }
bool od_drive_app_adopt(const od_color_geometry_t *g, uint8_t p, bool compressed, od_span_t tail)
{ (void)g; (void)p; (void)compressed; (void)tail; ++upload_panel_calls; return false; }

void od_inflate_app_reset(uint32_t expected) { od_zlib_stream_reset(expected); }
od_zlib_status_t od_inflate_app_push(od_span_t input, bool final)
{ return od_zlib_stream_push(input.p, input.n, final); }
od_zlib_status_t od_inflate_app_poll(uint8_t *out, size_t cap, size_t *produced)
{ return od_zlib_stream_poll(out, cap, produced); }
const char *od_inflate_app_error(void) { return od_zlib_stream_error(); }
uint32_t od_inflate_app_output_count(void) { return od_zlib_stream_output_count(); }

bool od_xfer_app_panel_info(od_xfer_panel_info_t *out)
{
    ++upload_panel_calls;
    *out = (od_xfer_panel_info_t){ .width = 16u, .height = 2u, .compression_ok = upload_compression };
    return od_color_direct_geometry(OD_COLOR_SCHEME_MONO, out->width, out->height,
                                    &out->geometry) == OD_COLOR_OK;
}

void od_xfer_app_prepare_start(void) { ++upload_panel_calls; }
bool od_xfer_app_begin_full(const od_color_geometry_t *geometry)
{ (void)geometry; ++upload_panel_calls; return true; }
bool od_xfer_app_begin_partial(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint32_t p)
{ (void)x; (void)y; (void)w; (void)h; (void)p; ++upload_panel_calls; return false; }
uint32_t od_xfer_app_write(uint32_t offset, od_span_t data)
{ (void)offset; ++upload_panel_calls; return (uint32_t)data.n; }
od_mut_span_t od_xfer_app_inflate_scratch(void)
{ return od_mut_span_make(upload_scratch, sizeof upload_scratch); }
void od_xfer_app_abort(od_xfer_abort_reason_t reason)
{
    ++upload_panel_calls;
    ++upload_app_aborts;
    upload_last_abort = reason;
    od_store_abort();
}
od_xfer_barrier_t od_xfer_app_before_refresh(const od_reply_t *owner)
{ (void)owner; ++upload_panel_calls; return OD_XFER_BARRIER_PROCEED; }
void od_xfer_app_barrier_abort(const od_reply_t *owner) { (void)owner; ++upload_panel_calls; }
bool od_xfer_app_refresh(uint8_t mode, bool *completed)
{ (void)mode; ++upload_panel_calls; *completed = true; return true; }
uint32_t od_xfer_app_displayed_etag(void) { return upload_etag; }
void od_xfer_app_set_displayed_etag(uint32_t etag) { upload_etag = etag; ++upload_panel_calls; }
uint32_t od_xfer_app_now_ms(void) { return upload_now; }
#if OD_IMGSTORE_GROUPS
static od_imgstore_group_t upload_group;
static od_named_mode_status_t upload_mode_status;
static od_epd_cfg_view_t upload_view;
static bool upload_busy, upload_writable, upload_fits, upload_pixels_ok, upload_barrier_ok;
static bool upload_disconnect_in_barrier, upload_disconnect_in_commit, upload_after_barrier;
static bool upload_replace_session, upload_disconnect_in_adopt;
static uint8_t upload_probe_result;
static unsigned upload_probes, upload_barriers;

static void upload_service(void)
{
    if (upload_disconnect_in_adopt) {
        upload_disconnect_in_adopt = false;
        upload_radio_live = false;
        od_sec2_disconnect();
        od_cmd_flash_drop_closed_ble_arm(UPLOAD_OTHER.tag);
        od_xfer_reset();
    }
    if (upload_after_barrier && upload_disconnect_in_commit) {
        upload_disconnect_in_commit = false;
        upload_radio_live = false;
        od_sec2_disconnect();
        od_cmd_flash_drop_closed_ble_arm(UPLOAD_OTHER.tag);
        od_xfer_reset();
        if (upload_replace_session) {
            (void)od_txq_process();
            upload_reply_count = upload_pop = 0u;
            upload_radio_live = true;
            CHECK(sec2c_auth(&upload_client, &UPLOAD_OWNER) == 0);
            upload_reply_count = upload_pop = 0u;
        }
    }
}

bool od_named_app_busy(void) { return upload_busy; }
bool od_named_app_writable(bool named) { (void)named; return upload_writable; }
od_epd_cfg_view_t od_named_app_view(void) { return upload_view; }
od_named_mode_status_t od_named_app_mode(uint8_t mode, od_epd_cfg_view_t view, uint32_t generation,
                                        od_named_mode_t *out)
{
    (void)view;
    CHECK(generation == od_config_store_generation());
    if (mode != upload_group.mode) return OD_NAMED_MODE_ABSENT;
    if (upload_mode_status == OD_NAMED_MODE_OK) {
        *out = (od_named_mode_t){ .group = upload_group, .compression = upload_compression };
    }
    return upload_mode_status;
}

bool od_named_app_fits(const od_imgstore_group_t *group, bool compressed)
{
    (void)compressed;
    CHECK(group->mode == upload_group.mode);
    return upload_fits;
}

uint8_t od_named_app_request_binding(const od_reply_t *owner, uint32_t generation)
{
    CHECK(od_reply_same(owner, &UPLOAD_OWNER));
    CHECK(generation == od_config_store_generation());
    ++upload_probes;
    return upload_probe_result;
}

bool od_named_app_pixels(const od_imgstore_group_t *group, uint8_t pass, uint32_t pass_offset,
                         od_span_t bytes)
{
    CHECK(pass < group->passes && pass_offset < group->frame_bytes &&
          bytes.n <= group->frame_bytes - pass_offset);
    return upload_pixels_ok;
}

bool od_named_app_before_commit(const od_reply_t *owner)
{
    CHECK(od_reply_same(owner, &UPLOAD_OWNER) || od_reply_same(owner, &UPLOAD_LAN));
    ++upload_barriers;
    if (upload_disconnect_in_barrier) {
        upload_radio_live = false;
        od_sec2_disconnect();
        od_xfer_reset();
    }
    upload_after_barrier = true;
    return upload_barrier_ok;
}
#endif

static void upload_setup(bool claimed)
{
    od_xfer_reset();
    od_pipe_reset_state();
    od_cmd_flash_clear_arm(&UPLOAD_OWNER);
    od_cmd_flash_clear_arm(&UPLOAD_OTHER);
    od_cmd_flash_clear_arm(&UPLOAD_LAN);
    od_imgstore_unmount();
#if OD_IMGSTORE_GROUPS
    group_setup();
    upload_group = group_description(0x5au);
    upload_mode_status = OD_NAMED_MODE_OK;
    upload_view = OD_EPD_CFG_VIEW_DEFAULT;
    upload_busy = upload_after_barrier = upload_disconnect_in_commit = false;
    upload_disconnect_in_barrier = upload_replace_session = upload_disconnect_in_adopt = false;
    upload_writable = upload_fits = upload_pixels_ok = upload_barrier_ok = true;
    upload_probe_result = 1u;
    upload_probes = upload_barriers = 0u;
#else
    sim_power_on(64u * 1024u, 0x10u);
    CHECK(od_imgstore_mount(&PINS, GEOM, PAYLOAD_MAX));
#endif
    fake_reset();
    sec_init(0u);
    od_txq_reset();
    upload_now = 1000u;
    upload_claim_mode = (struct od_sec2_claim_mode){0};
    upload_radio_live = upload_compression = true;
    upload_no_reservation = false;
    upload_etag = 0x91b36ce3u;
    upload_panel_calls = upload_store_calls = upload_reply_count = upload_pop = upload_wakes = 0u;
    upload_app_aborts = 0u;
    CHECK(od_sec2_boot(claimed ? &g_sec : NULL) ==
          (claimed ? OD_SEC2_CLAIMED : OD_SEC2_UNCLAIMED));
    sec2c_init(&upload_client, MASTER, UID);
    if (claimed) CHECK(sec2c_auth(&upload_client, &UPLOAD_OWNER) == 0);
    upload_reply_count = upload_pop = 0u;
}

#if OD_CAP_SLIDESHOW
static unsigned upload_observations, upload_refreshes;
void od_slideshow_observe_slot(uint8_t slot, const od_store_slot_t *metadata)
{ (void)slot; (void)metadata; ++upload_observations; }
void od_slideshow_slot_changed(uint8_t slot) { (void)slot; }
void od_slideshow_media_changed(void) { }
void od_slideshow_reset(void) { }
void od_slideshow_note_slot(uint8_t slot) { (void)slot; }
void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest)
{ (void)from_slot; (void)slot; (void)digest; ++upload_refreshes; }
uint8_t od_slideshow_cursor(void) { return OD_SLIDESHOW_NONE; }
#endif

static od_cmd_result_t upload_route(uint16_t opcode, const od_cmd_ctx_t *ctx, od_span_t body)
{
    switch (opcode) {
#if OD_CAP_IMGSTORE
    case CMD_FLASH_PRELOAD: return od_cmd_app_flash_preload(ctx, body);
    case CMD_FLASH_INFO: return od_cmd_app_flash_info(ctx, body);
    case CMD_FLASH_LIST: return od_cmd_app_flash_list(ctx, body);
    case CMD_FLASH_ERASE: return od_cmd_app_flash_erase(ctx, body);
    case CMD_FLASH_DISPLAY: return od_cmd_app_flash_display(ctx, body);
#endif
    case CMD_DRIVE_WRITE_START: return od_cmd_app_drive_write_start(ctx, body);
    case CMD_DIRECT_WRITE_START: return od_xfer_direct_start(ctx, body);
    case CMD_DIRECT_WRITE_DATA: return od_xfer_data(ctx, body);
    case CMD_DIRECT_WRITE_END: return od_xfer_end(ctx, body);
    case CMD_PIPE_WRITE_START: return od_pipe_start(ctx, body);
    default: return OD_CMD_UNKNOWN;
    }
}

static od_cmd_result_t upload_command(uint16_t opcode, const od_reply_t *owner, od_span_t body,
                                      bool sealed)
{
    uint8_t wire[OD_TX_FRAME_MAX], scratch[OD_TX_FRAME_MAX];
    od_tx_reservation_t reservation = {0};
    uint16_t wire_len = (uint16_t)(body.n + 2u);
    upload_reply_count = upload_pop = 0u;
    if (sealed) {
        CHECK(body.n + 2u + OD_SEC2_H2D_MIN <= sizeof wire);
        wire_len = sec2c_seal(&upload_client, opcode, body.p, (uint16_t)body.n, wire);
        body = od_span_make(wire + 2u, wire_len - 2u);
    }
    if (!upload_no_reservation && od_txq_reserve(2u, &reservation) != OD_TXQ_OK) {
        CHECK(false);
        return OD_CMD_NACK;
    }
    od_cmd_result_t result = OD_CMD_NACK;
    const od_gate_result_t gate =
        od_gate_admit(&reservation, owner, opcode, body, scratch, sizeof scratch);
    if (gate.outcome == OD_FRAME_ACCEPTED) {
        const od_cmd_ctx_t ctx = od_test_cmd_ctx(*owner, &reservation, wire_len, gate.sealed);
        result = upload_route(opcode, &ctx, gate.body);
    }
    od_txq_release(&reservation);
    CHECK(od_txq_process() <= 2u);
    for (unsigned i = 0; i < upload_reply_count; ++i) {
        if (upload_replies[i].bytes[0] == OD_SEC2_SEALED_STATUS) {
            uint8_t opened[OD_TX_FRAME_MAX];
            uint16_t size = 0u;
            CHECK(sec2c_open(&upload_client, upload_replies[i].bytes, upload_replies[i].size,
                             opened, &size));
            upload_replies[i].size = size;
            memcpy(upload_replies[i].bytes, opened, size);
        }
    }
    return result;
}

static bool upload_reply_is(unsigned index, const uint8_t *expect, size_t len)
{
    return index < upload_reply_count && upload_replies[index].size == len &&
           memcmp(upload_replies[index].bytes, expect, len) == 0;
}

#define UPLOAD_REPLY(index, ...) \
    CHECK(upload_reply_is((index), (const uint8_t[]){ __VA_ARGS__ }, sizeof((const uint8_t[]){ __VA_ARGS__ })))
#define UPLOAD_COMMAND(op, owner, ...) \
    upload_command((op), (owner), od_span_make((const uint8_t[]){ __VA_ARGS__ }, \
                                              sizeof((const uint8_t[]){ __VA_ARGS__ })), false)

static void test_upload_disabled(void)
{
#if !OD_IMGSTORE_GROUPS
    CASE("disabled upload rejects named PRELOAD and marked START without mutating the ordinary arm");
    upload_setup(false);
    const unsigned before = s_ops;
#if OD_CAP_IMGSTORE
    CHECK(UPLOAD_COMMAND(CMD_FLASH_PRELOAD, &UPLOAD_OWNER, 2u) == OD_CMD_OK);
    UPLOAD_REPLY(0u, 0u, 0x4au, 2u);
    CHECK(UPLOAD_COMMAND(CMD_FLASH_PRELOAD, &UPLOAD_OWNER, 1u, 9u) == OD_CMD_NACK);
    UPLOAD_REPLY(0u, 0xffu, 0x4au);
    CHECK(UPLOAD_COMMAND(CMD_FLASH_PRELOAD, &UPLOAD_OWNER, 0xffu, 9u) == OD_CMD_NACK);
    UPLOAD_REPLY(0u, 0xffu, 0x4au);
#endif
    CHECK(UPLOAD_COMMAND(CMD_DRIVE_WRITE_START, &UPLOAD_OWNER, 9u, 0u, 0x20u, 1u, 3u,
                         0u, 0u, 0u, 0u) == OD_CMD_NACK);
    UPLOAD_REPLY(0u, 0xffu, 0x85u, OD_ERR_DRIVE_BAD_ARGS, 9u);
    CHECK(UPLOAD_COMMAND(CMD_DRIVE_WRITE_START, &UPLOAD_OWNER, 9u, 0u, 0x20u, 0u, 0u,
                         0u, 0u, 0u, 0u) == OD_CMD_NACK);
    UPLOAD_REPLY(0u, 0xffu, 0x85u, OD_ERR_DRIVE_BAD_ARGS, 9u);
#if OD_CAP_IMGSTORE
    CHECK(od_cmd_flash_take_arm(&UPLOAD_OWNER) == 2);
#endif
    CHECK(s_ops == before && upload_panel_calls == 0u && upload_etag == 0x91b36ce3u);
#endif
}

#if OD_IMGSTORE_GROUPS
static size_t marked_body(uint8_t out[13], bool compressed)
{
    out[0] = upload_group.mode;
    out[1] = 0u;
    out[2] = (uint8_t)(DRIVE_WRITE_FLAG_STORE_ONLY | (compressed ? DRIVE_WRITE_FLAG_COMPRESSED : 0u));
    out[3] = upload_group.head;
    out[4] = upload_group.passes;
    if (compressed) group_put32(out + 5u, upload_group.passes * upload_group.frame_bytes);
    group_put32(out + (compressed ? 9u : 5u), upload_group.digest);
    return compressed ? 13u : 9u;
}

static od_cmd_result_t named_start(const od_reply_t *owner, bool compressed, bool sealed)
{
    uint8_t body[13];
    const size_t n = marked_body(body, compressed);
    return upload_command(CMD_DRIVE_WRITE_START, owner, od_span_make(body, n), sealed);
}

static void check_no_panel(void)
{
    CHECK(upload_panel_calls == 0u && upload_store_calls == 0u && upload_etag == 0x91b36ce3u);
#if OD_CAP_SLIDESHOW
    CHECK(upload_refreshes == 0u);
#endif
}

static void test_upload_typed_preload_withdrawn(void)
{
    CASE("the two- and three-byte PRELOAD forms are refused and keep the ordinary arm");
    for (unsigned len = 2u; len <= 3u; ++len) {
        upload_setup(false);
        CHECK(UPLOAD_COMMAND(CMD_FLASH_PRELOAD, &UPLOAD_OWNER, 0u) == OD_CMD_OK);
        const unsigned before = s_ops;
        const uint8_t request[] = { upload_group.head, upload_group.mode, 1u };
        CHECK(upload_command(CMD_FLASH_PRELOAD, &UPLOAD_OWNER, od_span_make(request, len), false)
              == OD_CMD_NACK);
        UPLOAD_REPLY(0u, 0xffu, 0x4au);
        CHECK(upload_probes == 0u && s_ops == before);
        CHECK(od_cmd_flash_take_arm(&UPLOAD_OWNER) == 0);
        check_no_panel();
    }

    CASE("with no typed arm a marked START is refused before any media access");
    for (unsigned compressed = 0u; compressed <= 1u; ++compressed) {
        upload_setup(false);
        const unsigned before = s_ops;
        CHECK(named_start(&UPLOAD_OWNER, compressed != 0u, false) == OD_CMD_NACK);
        UPLOAD_REPLY(0u, 0xffu, 0x85u, OD_ERR_DRIVE_STORE_REFUSED, upload_group.mode);
        CHECK(s_ops == before && !od_xfer_active() && !raw_owned);
        check_no_panel();
    }
}

static void test_upload_ordinary_matrix(void)
{
    for (unsigned invalid = 0u; invalid < 2u; ++invalid) {
        CASE("marked refusal and unmarked drive retain the ordinary arm; full Direct spends it");
        upload_setup(false);
        CHECK(UPLOAD_COMMAND(CMD_FLASH_PRELOAD, &UPLOAD_OWNER, 0u) == OD_CMD_OK);
        if (invalid != 0u) od_cmd_flash_invalidate_arms();
        CHECK(named_start(&UPLOAD_OWNER, false, false) == OD_CMD_NACK);
        UPLOAD_REPLY(0u, 0xffu, 0x85u, OD_ERR_DRIVE_STORE_REFUSED, upload_group.mode);
        check_no_panel();
        CHECK(UPLOAD_COMMAND(CMD_DRIVE_WRITE_START, &UPLOAD_OWNER, upload_group.mode, 0u, 0u, 0u, 0u)
              == OD_CMD_NACK);
        UPLOAD_REPLY(0u, 0xffu, 0x85u, OD_ERR_DRIVE_NO_CONFIG, upload_group.mode);
        CHECK(upload_panel_calls != 0u && upload_store_calls == 0u);
        const od_cmd_result_t start =
            upload_command(CMD_DIRECT_WRITE_START, &UPLOAD_OWNER, od_span_none(), false);
        if (invalid != 0u) {
            CHECK(start == OD_CMD_NACK && upload_store_calls == 0u);
            UPLOAD_REPLY(0u, 0xffu, 0x70u, OD_ERR_STORE_FAILED, 0u);
        } else {
            CHECK(start == OD_CMD_OK && upload_store_calls == 1u);
            UPLOAD_REPLY(0u, 0u, 0x70u);
        }
        CHECK(od_cmd_flash_take_arm(&UPLOAD_OWNER) == OD_FLASH_ARM_NONE);
        od_xfer_reset();
    }
}

#include "guarded_upload_detail_test.inc"
#endif

static void test_guarded_upload(void)
{
    test_upload_disabled();
#if OD_IMGSTORE_GROUPS
    test_upload_typed_preload_withdrawn();
    test_upload_ordinary_matrix();
    test_flash_diagnostic_wire();
#endif
    od_imgstore_unmount();
}
