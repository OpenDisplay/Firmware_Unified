/* Slot-command replies over the raw store and each target's flash hooks. */
#include "od_cmd_test_ctx.h"
#include "od_check.h"

#include <string.h>

#include "od_cmd_app.h"
#include "od_cmd_flash.h"
#include "od_flash_app.h"
#include "od_flash_nor.h"
#include "od_hal_time.h"
#include "od_imgstore.h"
#include "od_reply.h"
#include "od_store.h"
#include "od_slideshow.h"
#include "od_config_asm.h"
#include "od_pipe.h"
#include "od_sec2.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "od_zlib_pump.h"
#include "od_config_read.h"
#include "opendisplay_ble.h"
#include "opendisplay_display.h"
#include "opendisplay_pipe.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#if OD_TEST_NORDIC
#ifdef CONFIG_OD_CARRIER_NOR
#include "od_carrier_nor.h"
static unsigned carrier_aborts;
void od_carrier_nor_request_abort(void) { ++carrier_aborts; }
#endif
#include "od_board.h"
#include "od_ble_claim_epd.h"
#include "opendisplay_buzzer.h"
#include "opendisplay_led.h"
#include "od_boot_render_gate.h"
#include "od_claim_mode.h"
#include "od_claim_app.h"
#include "od_rxq.h"
#include "od_nfc.h"
#include "od_display.h"
#include "od_epd_cfg.h"
#include "od_epd_nordic.h"
#include "od_epd_spi.h"
#include "od_gpio.h"
#include "od_log.h"
#include "od_spi_raw_app.h"
#include "od_watchdog_app.h"
#include "od_zephyr_compat.h"
#include "opendisplay_config_parser.h"
#include "opendisplay_touch.h"
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
#include "od_action_app.h"
#include "od_action.h"
#include "od_action_nordic.h"
#include "od_settings.h"
#include <zephyr/kernel.h>
#include "od_drive_app.h"
#include "od_store_nordic.h"
#endif
#endif

#define STORE_BYTES (33u * OD_NOR_SECTOR_SIZE)

static uint8_t s_nor[512u * OD_NOR_SECTOR_SIZE];
static bool s_awake;
static uint32_t s_fail_read = UINT32_MAX;
static uint32_t s_fail_erase = UINT32_MAX;
static uint32_t s_capacity = STORE_BYTES;
#if !OD_TEST_NORDIC
static unsigned s_fail_program;          /* countdown to the failing program, zero disables */
static bool s_program_before_failure;
static uint8_t s_nor_cs;
static struct od_config s_cfg;
#endif
static unsigned s_wakes, s_sleeps;
#if OD_CAP_STORE_INVENTORY
static unsigned s_erase_attempts, s_program_attempts;
#endif
enum { LIST_BYTES = 3u + OD_FLASH_MAX_SLOTS * 6u };
static uint8_t s_reply[LIST_BYTES + OD_SEC2_D2H_OVERHEAD];
static uint16_t s_reply_len;
static unsigned s_reply_calls;
static bool s_live = true;
static bool s_sealed;    /* claimed, with the owner's live session */
static bool s_claimed;   /* claimed, whatever the session */
static bool s_locked;
#if OD_CAP_STORE_WRITE
static bool s_session_expired;   /* the session outlived its lifetime; the pump has not run */
static unsigned s_seals_to_last;  /* nonzero: that many seals until the last counter value */
#endif
static uint16_t s_mtu = 247u;
static unsigned s_dropped;
static unsigned s_saves, s_reloads;
#if OD_TEST_NORDIC
static bool s_radio_retry;
static const uint8_t s_frame[] = { 0xA5, 0x27 };
static unsigned s_payload_reads, s_panel_starts;
#if OD_CAP_STORE_WRITE
static bool s_disconnect_at_barrier, s_claim_at_barrier;
static bool s_hold_completion;
static uint8_t s_lost_end_ack;
#endif
#else
static bool s_barrier_blocks;
#endif
static bool s_check_store_before_ack;
#if OD_CAP_PIPE
static bool s_cancel_before_pipe_commit;
static bool s_lose_start_reply;
static bool s_store_open_at_reply;
static uint8_t s_pipe_replies[3][2];
static uint16_t s_pipe_reply_lengths[3];
#endif

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    (void)origin;
    (void)tag;
#if OD_CAP_PIPE
    if (s_lose_start_reply) {
        s_store_open_at_reply = od_store_storing();
        return false;
    }
#endif
    return s_live;
}

void od_txq_app_dropped(const od_reply_t *owner, uint16_t len, od_radio_result_t why)
{
    (void)owner;
    (void)len;
    CHECK(why == OD_RADIO_ERROR);
    ++s_dropped;
}

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag,
                                  const uint8_t *frame, uint16_t len)
{
    (void)origin;
    (void)tag;
#if OD_TEST_NORDIC
#if OD_CAP_STORE_WRITE
    if (s_hold_completion && len == OD_SEC2_D2H_OVERHEAD + 2u &&
        frame[OD_SEC2_D2H_OVERHEAD] == RESP_ACK) {
        const uint8_t opcode = frame[OD_SEC2_D2H_OVERHEAD + 1u];
        if (opcode == RESP_DIRECT_WRITE_END_ACK || opcode == CMD_PIPE_WRITE_END) {
            CHECK(s_lost_end_ack == 0u);
            s_lost_end_ack = opcode;
            return OD_RADIO_SENT; /* Accepted by the radio, lost before client delivery. */
        }
        if (opcode == RESP_DIRECT_WRITE_REFRESH_SUCCESS) {
            return OD_RADIO_RETRY;
        }
    }
#endif
    if (s_radio_retry) {
        return OD_RADIO_RETRY;
    }
#endif
    if (len > s_mtu - 3u) {
        return OD_RADIO_ERROR;
    }
    ++s_reply_calls;
    s_reply_len = len;
#if OD_CAP_PIPE
    if (s_reply_calls <= 3u && len >= 2u) {
        memcpy(s_pipe_replies[s_reply_calls - 1u], frame, 2u);
        s_pipe_reply_lengths[s_reply_calls - 1u] = len;
    }
    if (s_cancel_before_pipe_commit && frame[0] == RESP_ACK && frame[1] == 0x82u) {
        od_xfer_app_abort(OD_XFER_ABORT_RESET);
    }
#endif
    CHECK(len <= sizeof s_reply);
    memcpy(s_reply, frame, len);
    if (s_check_store_before_ack && frame[0] == RESP_ACK &&
        (frame[1] == RESP_DIRECT_WRITE_START_ACK || frame[1] == 0x80u)) {
        CHECK(od_store_storing());
    }
    return OD_RADIO_SENT;
}

bool od_sec2_owner_pending(void) { return false; }

enum od_sec2_state od_sec2_state(void)
{
    if (s_locked) {
        return OD_SEC2_LOCKED;
    }
    return s_sealed || s_claimed ? OD_SEC2_CLAIMED : OD_SEC2_UNCLAIMED;
}

bool od_sec2_session_live(const od_reply_t *owner)
{
    (void)owner;
#if OD_CAP_STORE_WRITE
    if (s_session_expired) {
        return false;
    }
#endif
    return s_sealed;
}

/* The record-layer fixture exposes the inner frame after checking its actual wire budget. */
enum od_sec2_seal od_sec2_seal(od_span_t plaintext, uint8_t *out, size_t cap,
                             uint16_t *out_len)
{
    *out_len = (uint16_t)(plaintext.n + OD_SEC2_D2H_OVERHEAD);
    CHECK(*out_len <= cap);
    memset(out, 0, *out_len);
    out[0] = OD_SEC2_SEALED_STATUS;
    memcpy(out + OD_SEC2_D2H_OVERHEAD, plaintext.p, plaintext.n);
#if OD_CAP_STORE_WRITE
    if (s_seals_to_last != 0u && --s_seals_to_last == 0u) {
        s_session_expired = true;    /* sealing with the last counter value ends the session */
    }
#endif
    return OD_SEC2_SEAL_OK;
}

static od_cmd_result_t run(od_cmd_result_t (*handler)(const od_cmd_ctx_t *, od_span_t),
                           const od_reply_t *owner, od_span_t body)
{
    od_tx_reservation_t reservation;

    CHECK(od_txq_reserve((handler == od_pipe_end || handler == od_pipe_data) ? 3u : 2u, &reservation) == OD_TXQ_OK);
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(*owner, &reservation, (uint16_t)(body.n + 2u), s_sealed);
    const od_cmd_result_t result = handler(&ctx, body);

    od_txq_release(&reservation);
    (void)od_txq_process();
    return result;
}

bool saveConfig(uint8_t *data, uint32_t len)
{
    (void)data;
    (void)len;
    ++s_saves;
    return true;
}
bool clearStoredConfig(void) { ++s_saves; return true; }
void opendisplay_ble_reload_config_from_nvm(void) { ++s_reloads; }

#if !OD_TEST_NORDIC
void od_zlib_pump_reset(uint32_t len) { (void)len; }
od_zlib_pump_status_t od_zlib_pump_push(od_span_t in, bool final, od_mut_span_t scratch,
                                      od_zlib_sink_fn sink, void *context)
{
    (void)in;
    (void)final;
    (void)scratch;
    (void)sink;
    (void)context;
    CHECK(false);
    return OD_ZLIB_PUMP_ERROR;
}
#endif

#if OD_TEST_NORDIC
static unsigned disconnects, cancels, pumps;
static bool installing;
void od_config_read_cancel(void) { ++cancels; }
void od_nfc_reset(void) { ++cancels; }

static void test_claim_writes(void)
{
    const uint8_t claim[16] = {0, CMD_BLE_CLAIM_V2, OD_BLE_CLAIM_KIND_START, 0x80, 1};
    const uint8_t auth[86] = {0, CMD_SEC_AUTH, OD_SEC2_AUTH_HELLO, 0x80, 2, 86};
    uint32_t tag = od_pipe_conn_gen();

    CASE("the first connection after boot carries a live, non-zero tag");
    CHECK(tag != 0u);

    CASE("each driver value reaches the queue intact on the current generation");
    CHECK(!opendisplay_pipe_on_write(auth, sizeof auth, tag + 1));
    CHECK(opendisplay_pipe_on_write(claim, sizeof claim, tag));
    CHECK(opendisplay_pipe_on_write(auth, sizeof auth, tag));
    const od_rxq_item_t *item = od_rxq_peek();
    CHECK(item && item->tag == tag && item->len == sizeof claim &&
          !memcmp(item->data, claim, sizeof claim));
    od_rxq_consume();
    item = od_rxq_peek();
    CHECK(item && item->tag == tag && item->len == sizeof auth &&
          !memcmp(item->data, auth, sizeof auth));
    od_claim_app_revoke();
    CHECK(!od_rxq_pending() && cancels == 2 && !disconnects);

    CASE("revocation during dispatch leaves the first post-revoke write queued");
    CHECK(opendisplay_pipe_on_write(auth, sizeof auth, tag));
    installing = true;
    opendisplay_pipe_process();
    installing = false;
    CHECK(od_rxq_depth() == 1 && cancels == 4 && pumps == 1);
    (void)od_rxq_reset();
    opendisplay_pipe_process();
    CHECK(pumps == 2);
}

void od_sec2_disconnect(void) { ++disconnects; }
#else
void od_core_reset(void)
{
    od_xfer_reset();
    od_txq_reset();
}
#endif

od_frame_outcome_t od_dispatch_frame(const od_reply_t *owner, od_span_t frame)
{
#if OD_TEST_NORDIC
    if (installing) {
        CHECK(pumps == 0);
        od_claim_app_revoke();
        CHECK(opendisplay_pipe_on_write(frame.p, frame.n, owner->tag));
        return OD_FRAME_AUTH_CONTROL;
    }
#endif
    (void)owner;
    (void)frame;
    CHECK(false);
    return OD_FRAME_UNKNOWN_OPCODE;
}

void opendisplay_ble_stamp_activity(void) { }
#if OD_TEST_NORDIC
uint64_t od_claim_app_now_ms(void) { return 0u; }
void od_claim_app_rebase(uint32_t instance, uint64_t released) { (void)instance; (void)released; }
od_txq_status_t od_config_read_pump(void) { return OD_TXQ_OK; }
void od_sec2_pump(void) { ++pumps; }
void od_claim_mode_tick_wait(void) { }
bool od_claim_mode_before_picture(void) { return true; }
bool opendisplay_ble_advertising_settling(void) { return false; }
void od_epd_nordic_delay_ms(uint32_t ms) { (void)ms; }
#else
const struct od_config *opendisplay_get_global_config(void) { return &s_cfg; }
void opendisplay_display_abort(void) { od_xfer_app_abort(OD_XFER_ABORT_RESET); }
void opendisplay_ble_health_served(void) { }

static void open_silabs_link(void)
{
    sl_bt_msg_t event = { .header = sl_bt_evt_connection_opened_id };
    event.data.evt_connection_opened.connection = 7u;
    opendisplay_pipe_handle_gatt_event(&event);
}
#endif

bool od_flash_nor_init(const od_hal_spi_pins_t *pins, od_flash_nor_info_t *out)
{
#if OD_TEST_NORDIC
    (void)pins;
#else
    s_nor_cs = pins->cs;
#endif
    *out = (od_flash_nor_info_t){ .size_bytes = s_capacity, .present = true };
    s_awake = true;
    return true;
}

#if OD_STORE_LEGACY_OWNER && !OD_CAP_STORE_ADOPT
void od_sec2_app_uid(uint8_t uid[8]) { memset(uid, 0x41, 8u); }
const od_flash_nor_info_t *od_flash_nor_info(void)
{
    static od_flash_nor_info_t info;
    info = (od_flash_nor_info_t){ 0x85u, 0x60u, 0x15u, s_capacity, true };
    return &info;
}
#endif

void od_flash_nor_deinit(void) { s_awake = false; }

bool od_flash_nor_read(uint32_t addr, uint8_t *dst, uint32_t len)
{
    if (!s_awake || addr == s_fail_read || addr >= sizeof s_nor || len > sizeof s_nor - addr) {
        return false;
    }
#if OD_TEST_NORDIC
    if (len == sizeof s_frame) {
        ++s_payload_reads;
    }
#endif
    memcpy(dst, &s_nor[addr], len);
    return true;
}

bool od_flash_nor_erase_sector_sync(uint32_t addr, uint32_t timeout_ms)
{
    (void)timeout_ms;
#if OD_CAP_STORE_INVENTORY
    ++s_erase_attempts;
#endif
    if (s_check_store_before_ack) {
        CHECK(od_txq_depth() == 0u);
    }
    if (!s_awake || addr == s_fail_erase || addr >= s_capacity || addr % OD_NOR_SECTOR_SIZE != 0u) {
        return false;
    }
    memset(&s_nor[addr], 0xFF, OD_NOR_SECTOR_SIZE);
    return true;
}

bool od_flash_nor_program_page_sync(uint32_t addr, const uint8_t *src, uint32_t len,
                                    uint32_t timeout_ms)
{
    (void)timeout_ms;
#if OD_CAP_STORE_INVENTORY
    ++s_program_attempts;
#endif
    if (!s_awake || addr >= sizeof s_nor || len > OD_NOR_PAGE_SIZE - addr % OD_NOR_PAGE_SIZE) {
        return false;
    }
#if !OD_TEST_NORDIC
    const bool fail = s_fail_program != 0u && --s_fail_program == 0u;
    if (fail && !s_program_before_failure) {
        return false;
    }
#endif
    for (uint32_t i = 0u; i < len; ++i) {
        s_nor[addr + i] &= src[i];
    }
#if !OD_TEST_NORDIC
    return !fail;
#else
    return true;
#endif
}

void _od_log(int level, const char *fmt, ...) { (void)level; (void)fmt; }

#if OD_TEST_NORDIC
static struct od_config s_cfg = {
    .loaded = true,
    .display_count = 1,
    .displays = {{ .pixel_width = 8u, .pixel_height = 2u, .color_scheme = OD_COLOR_SCHEME_MONO }},
};
static bool s_panel_active, s_panel_write_fail, s_raw_spi_active;
static unsigned s_refreshes, s_raw_sleeps, s_claim_refreshes;
static uint32_t s_now_ms;

const struct od_config *opendisplay_get_global_config(void) { return &s_cfg; }
#endif
int od_hal_spi_open(const od_hal_spi_pins_t *pins) { (void)pins; return OD_HAL_SPI_OK; }
void od_hal_spi_close(void) { }
int od_hal_spi_xfer(const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
#if OD_STORE_LEGACY_OWNER && !OD_CAP_STORE_ADOPT
    if (*tx == 0x9Fu && rx_len == 3u) {
        memcpy(rx, (uint8_t[]){ 0x85u, 0x60u, 0x15u }, 3u);
        return OD_HAL_SPI_OK;
    }
    if (*tx == 0x4Bu && rx_len == 16u) {
        memset(rx, 0x5a, 16u);
        return OD_HAL_SPI_OK;
    }
#endif
    (void)rx;
    CHECK(tx_len == 1u && rx_len == 0u);
    CHECK(*tx == 0xABu || *tx == 0xB9u);
    s_awake = *tx == 0xABu;
    s_wakes += s_awake;
    s_sleeps += !s_awake;
    return OD_HAL_SPI_OK;
}
void od_hal_delay_us(uint32_t us) { (void)us; }
#if OD_TEST_NORDIC
void od_msleep(int32_t ms)
{
    (void)ms;
#if OD_CAP_STORE_WRITE
    /* The END barrier's wait: the link drops there and cleanup waits for the next pump. */
    if (s_disconnect_at_barrier) {
        s_live = false;
        opendisplay_pipe_on_connection_closed();
    }
    if (s_claim_at_barrier) {
        s_locked = true;
    }
#endif
}
bool od_boot_render_gate_busy(void) { return false; }
void od_gpio_park(uint8_t pin) { (void)pin; }
void od_gpio_configure_output(uint8_t pin, bool high) { (void)pin; (void)high; }
void od_gpio_configure_input(uint8_t pin, bool up, bool down)
{ (void)pin; (void)up; (void)down; }
void od_board_prepare_epd_rail(void) { }
bool od_board_epd_requires_cold_cycle(void) { return false; }
void od_epd_cfg_sleep(void) { ++s_raw_sleeps; }
const od_epd_cfg_bus_t *od_epd_nordic_bus(void)
{
    static const od_epd_cfg_bus_t bus = {0};
    return &bus;
}
void od_epd_nordic_claim_pins(const struct DisplayConfig *d) { (void)d; }
bool od_epd_cfg_load(const struct DisplayConfig *d, const od_epd_cfg_bus_t *bus)
{
    return d == &s_cfg.displays[0] && bus == od_epd_nordic_bus();
}
bool od_epd_cfg_select(uint8_t mode, od_epd_cfg_mode_t *out)
{ (void)mode; (void)out; CHECK(false); return false; }
bool od_epd_cfg_begin_pass(uint8_t pass) { (void)pass; CHECK(false); return false; }
void od_epd_cfg_raw_detach(void) { CHECK(false); }
#if OD_CAP_STORE_WRITE
/* The SPI raw handler is linked to show OPEN refused while an upload is bound; no raw I/O runs. */
void od_epd_cfg_raw_cmd(const uint8_t *data, uint16_t len) { (void)data; (void)len; CHECK(false); }
void od_epd_cfg_raw_data(const uint8_t *data, uint16_t len) { (void)data; (void)len; CHECK(false); }
void od_epd_cfg_raw_busy(uint32_t timeout_ms, uint16_t *elapsed_ms_out, bool *still_busy_out)
{ (void)timeout_ms; (void)elapsed_ms_out; (void)still_busy_out; CHECK(false); }
void od_epd_cfg_raw_reset(uint8_t hold_ms) { (void)hold_ms; CHECK(false); }
uint8_t od_epd_desc_diag(void) { return 0u; }
#endif
int od_epd_cfg_last_rc(void) { return 0; }
bool od_display_partial_available(void) { return false; }
od_display_rc_t od_display_begin_partial(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                                         uint32_t plane_bytes)
{
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    (void)plane_bytes;
    CHECK(false);
    return OD_DISPLAY_OK;
}
bool od_display_needs_migration(void) { return false; }
bool od_display_active(void) { return s_panel_active; }
od_display_rc_t od_display_begin_full(const od_color_geometry_t *geometry)
{
    CHECK(geometry->total_bytes == sizeof s_frame && !s_raw_spi_active);
    ++s_panel_starts;
    s_panel_active = true;
    return OD_DISPLAY_OK;
}
bool od_display_write(uint32_t off, const uint8_t *data, size_t len)
{
    CHECK(off == 0u && len == sizeof s_frame);
    CHECK(len == sizeof s_frame && memcmp(data, s_frame, len) == 0);
    return !s_panel_write_fail;
}
bool od_display_refresh(uint8_t mode)
{
    CHECK(mode == 0u && s_panel_active);
    ++s_refreshes;
    s_panel_active = false;
    return true;
}
void od_display_abort(void) { s_panel_active = false; }
bool od_epd_spi_init(uint8_t mosi_cfg, uint8_t sck_cfg)
{
    (void)mosi_cfg;
    (void)sck_cfg;
    CHECK(!s_raw_spi_active);
    s_raw_spi_active = true;
    return true;
}
void od_epd_spi_deinit(void) { s_raw_spi_active = false; }
bool od_epd_spi_faulted(void) { return false; }
bool od_epd_spi_fault_reset(void) { return true; }
bool od_epd_busy_timed_out(void) { return false; }
void od_epd_busy_timeout_clear(void) { }
void opendisplay_touch_resume_after_refresh(void) { }
void od_watchdog_app_phase(uint8_t phase) { (void)phase; }
bool od_watchdog_app_safe_mode(void) { return false; }
uint32_t od_hal_uptime_ms(void) { return s_now_ms; }
void od_cmd_flush_before_refresh(void) { (void)od_txq_process(); }
od_txq_status_t od_cmd_reply(const od_cmd_ctx_t *ctx, const uint8_t *frame, uint16_t len)
{
    return od_reply(ctx->r, &ctx->rp, frame, len);
}
od_txq_status_t od_cmd_reply_refusal(const od_cmd_ctx_t *ctx, const uint8_t *frame, uint16_t len)
{
    return od_reply_refusal(ctx->r, &ctx->rp, frame, len);
}
const struct SecurityConfig *od_get_parsed_security(void) { return NULL; }
od_display_rc_t od_display_boot(const struct od_config *cfg,
                                const struct od_boot_bufs *bufs)
{
    (void)cfg;
    (void)bufs;
    CHECK(false);
    return OD_DISPLAY_OK;
}
od_display_rc_t od_display_setup_screen(const struct od_config *cfg, enum od_setup_screen kind,
                                        uint32_t code, const struct od_boot_bufs *bufs)
{
    CHECK(cfg == &s_cfg && kind == OD_SETUP_SCREEN_CODE && code == 123456u && bufs != NULL);
    ++s_claim_refreshes;
    return OD_DISPLAY_OK;
}
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
static struct k_timer *timers[3];
static unsigned timer_count, writes;
static bool pins[4], script_running, boot_replaced;

static bool settings_full;
bool od_settings_claim_fits(void) { return !settings_full; }
bool od_action_busy(void) { return script_running; }
void od_action_nordic_picture_drawn(void) { boot_replaced = true; }

void k_timer_init(struct k_timer *timer, void (*expire)(struct k_timer *), void (*stop)(struct k_timer *))
{
    CHECK(!stop && timer_count < 3);
    timer->expire = expire;
    timers[timer_count++] = timer;
}
void k_timer_start(struct k_timer *timer, uint32_t delay, uint32_t period)
{
    CHECK(delay && !period);
    timer->armed = true;
}
void k_timer_stop(struct k_timer *timer) { timer->armed = false; }
void od_gpio_write(uint8_t pin, bool high)
{
    CHECK(pin < sizeof pins / sizeof *pins);
    if (pin < sizeof pins / sizeof *pins) pins[pin] = high;
    ++writes;
}

static struct od_bc_snapshot claim_snapshot(void)
{
    struct od_boot_bufs bufs;
    struct od_bc_snapshot snapshot = {.configured = true, .drawable = true};
    bool native;

    od_claim_app_screen(&bufs, &snapshot.busy, &native);
    return snapshot;
}

static void test_claim_outputs(void)
{
    struct od_bc_controller controller = {0};
    const struct od_bc_link link = {1, 1};
    const uint8_t pattern[12] = {1, 0xe0, 0x11, [10] = 0xff};
    const uint8_t melody[] = {0, 1, 1, 1, 120, 2};

    s_cfg.led_count = s_cfg.passive_buzzer_count = 1;
    s_cfg.leds[0] = (struct LedConfig){.led_1_r = 1, .led_2_g = OD_PIN_UNUSED,
                                     .led_3_b = OD_PIN_UNUSED, .led_flags = 1};
    s_cfg.passive_buzzers[0] = (struct BuzzerConfig){.drive_pin = 2, .enable_pin = 3};
    opendisplay_led_init();
    opendisplay_buzzer_init();
    CHECK(opendisplay_led_activate(0, pattern, sizeof pattern) == 0);
    CHECK(opendisplay_buzzer_activate(melody, sizeof melody) == 0);
    CHECK(timer_count == 3 && timers[0]->armed && timers[1]->armed && timers[2]->armed);
    CHECK(pins[2] && !pins[3]);

    CASE("status and refused START preserve standalone effects");
    unsigned before = writes;
    CHECK(od_bc_eligibility(&controller, claim_snapshot(), 100).reason == OD_BC_ELIGIBLE);
    settings_full = true;
    CHECK(od_bc_start(&controller, claim_snapshot(), link, 100).reason == OD_BC_BUSY);
    CHECK(!controller.active && !controller.budget.count && writes == before);
    settings_full = false;
    script_running = true;
    CHECK(od_bc_start(&controller, claim_snapshot(), link, 100).reason == OD_BC_BUSY);
    CHECK(!controller.active && !controller.budget.count && writes == before);
    CHECK(opendisplay_led_running() && opendisplay_buzzer_running());
    CHECK(timers[0]->armed && timers[1]->armed && timers[2]->armed);

    CASE("accepted START stops the pattern, step timer, tone and active-low enable");
    script_running = false;
    CHECK(od_bc_start(&controller, claim_snapshot(), link, 100).reason == OD_BC_ELIGIBLE);
    od_claim_app_reserve(&controller);
    CHECK(controller.budget.count == 1 && od_claim_app_reserved(&controller));
    CHECK(!opendisplay_led_running() && !opendisplay_buzzer_running());
    CHECK(!timers[0]->armed && !timers[1]->armed && !timers[2]->armed);
    CHECK(pins[1] && !pins[2] && pins[3]);

    CASE("late callbacks cannot restart output through cleanup or release");
    before = writes;
    controller.challenge.phase = OD_BC_CLEANUP;
    settings_full = true;
    CHECK(!claim_snapshot().busy);
    settings_full = false;
    for (unsigned i = 0; i < timer_count; ++i) timers[i]->expire(timers[i]);
    CHECK(opendisplay_ble_claim_reserved() && writes == before);
    od_claim_app_reserve(NULL);
    opendisplay_led_process();
    opendisplay_buzzer_process();
    CHECK(!opendisplay_ble_claim_reserved() && writes == before);
    CHECK(!timers[0]->armed && !timers[1]->armed && !timers[2]->armed);
    s_cfg.led_count = s_cfg.passive_buzzer_count = 0;
}

/* The qualified build's store adapter, reduced to what od_flash_store_mount() asks of it. */
static bool s_keep_answer;
static unsigned s_keep_calls, s_nordic_mounts;
static uint32_t s_keep_identity, s_keep_frame, s_mount_identity, s_mount_frame;
static bool s_adopt_answer;

bool od_store_nordic_keep(uint32_t identity_crc, uint32_t frame_bytes)
{
    ++s_keep_calls;
    s_keep_identity = identity_crc;
    s_keep_frame = frame_bytes;
    return s_keep_answer;
}
bool od_store_nordic_mount(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
                           uint32_t frame_bytes)
{
    ++s_nordic_mounts;
    s_mount_identity = identity_crc;
    s_mount_frame = frame_bytes;
    return od_imgstore_mount(pins, identity_crc, frame_bytes);
}
void od_store_nordic_reload(uint32_t identity_crc, uint32_t frame_bytes)
{
    (void)identity_crc;
    (void)frame_bytes;
}
bool od_store_nordic_module_parked(void) { return false; }
bool od_store_nordic_module_unpark(void) { return false; }
bool od_display_adopt_drive(const od_color_geometry_t *frame, uint8_t passes, bool compressed,
                            od_span_t tail)
{
    (void)frame;
    (void)passes;
    (void)compressed;
    (void)tail;
    return s_adopt_answer;
}
/* The firmware links od_cmd_action.c; these answer as the production stubs do. */
od_cmd_result_t od_cmd_app_action_info(const od_cmd_ctx_t *ctx, od_span_t body)
{
    const uint8_t r[2] = { RESP_NACK, 0x4Cu };
    (void)body;
    (void)od_reply(ctx->r, &ctx->rp, r, sizeof r);
    return OD_CMD_NACK;
}
od_cmd_result_t od_cmd_app_action_fire(const od_cmd_ctx_t *ctx, od_span_t body)
{
    const uint8_t r[2] = { RESP_NACK, 0x4Du };
    (void)body;
    (void)od_reply(ctx->r, &ctx->rp, r, sizeof r);
    return OD_CMD_NACK;
}
#endif
#else
/* BG22's actual display and upload path is exercised by silabs_slot_draw. */
bool od_display_from_slot_arm(uint8_t index)
{
    return index == 5u;
}
static struct od_config_asm s_assembler;
static bool s_draw;
struct od_config_asm *opendisplay_config_assembler(void) { return &s_assembler; }
bool opendisplay_display_config_busy(void) { return od_xfer_active() || od_store_storing(); }
void od_xfer_app_prepare_start(void) { }
bool od_xfer_app_panel_info(od_xfer_panel_info_t *out)
{
    return od_color_direct_geometry(OD_COLOR_SCHEME_MONO, 8u, 2u, &out->geometry) == OD_COLOR_OK;
}
bool od_xfer_app_begin_full(const od_color_geometry_t *geometry)
{
    CHECK(geometry->total_bytes == 2u);
    s_draw = true;
    return true;
}
bool od_xfer_app_begin_store(uint8_t slot, const od_color_geometry_t *geometry,
                             bool was_protected)
{
#if OD_CAP_STORE_ADOPT
    if (!od_cmd_flash_owner_allows(od_store_adopt_app_legacy_mark(false), was_protected)) {
        return false;
    }
#else
    (void)was_protected;
#endif
    return od_store_begin(slot, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, geometry->total_bytes);
}
uint32_t od_xfer_app_write(uint32_t offset, od_span_t data)
{
    (void)offset;
    return s_draw || od_store_write(data.p, (uint32_t)data.n) ? (uint32_t)data.n : 0u;
}
od_mut_span_t od_xfer_app_inflate_scratch(void) { return od_mut_span_make(NULL, 0u); }
void od_xfer_app_abort(od_xfer_abort_reason_t reason)
{
    (void)reason;
    od_store_abort();
    s_draw = false;
}
od_xfer_barrier_t od_xfer_app_before_refresh(const od_reply_t *owner)
{
    (void)owner;
    (void)od_txq_process();
    return s_barrier_blocks ? OD_XFER_BARRIER_ABORT : OD_XFER_BARRIER_PROCEED;
}
void od_xfer_app_barrier_abort(const od_reply_t *owner) { (void)owner; od_store_abort(); }
bool od_xfer_app_refresh(uint8_t mode, bool *completed)
{
    (void)mode;
    if (od_store_storing()) {
        od_xfer_note_refresh_stored();
        *completed = od_store_finish(NULL);
    } else {
        *completed = s_draw;
        s_draw = false;
    }
    return true;
}
uint32_t od_xfer_app_now_ms(void) { return 0u; }
uint32_t od_xfer_app_displayed_etag(void) { return 0u; }
void od_xfer_app_set_displayed_etag(uint32_t etag) { (void)etag; }
#endif

#define EXPECT(handler, body, result, ...)                                      \
    do {                                                                        \
        const uint8_t expected[] = { __VA_ARGS__ };                              \
        s_reply_calls = 0u;                                                      \
        CHECK(run(handler, &rp, body) == (result));                                  \
        CHECK(s_reply_calls == 1u && s_reply_len == sizeof expected &&           \
              memcmp(s_reply, expected, sizeof expected) == 0);                  \
    } while (0)

static void test_list_digests(od_reply_t rp, const od_hal_spi_pins_t *pins)
{
    const uint8_t frame[] = { 0xA5u, 0x27u };
    const uint8_t digest_bytes[] = { 0x38u, 0xEFu, 0xA3u, 0x37u };

    CHECK(od_imgstore_mount(pins, 2u, sizeof frame));
    const od_store_info_t *store = od_store_status();
    const uint8_t index = store->slot_count - 1u;
    const od_span_t operand = od_span_make(&index, 1u);
    uint8_t *const header = &s_nor[OD_NOR_SECTOR_SIZE + index * store->slot_stride];

    CASE("LIST reports the committed CRC for VALID");
    CHECK(od_store_begin(index, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    CHECK(od_store_write(frame, sizeof frame));
    CHECK(od_store_finish(NULL));
    EXPECT(od_cmd_app_flash_list, operand, OD_CMD_OK, 0, 0x48, 1,
           index, 0xFC, 0x38, 0xEF, 0xA3, 0x37);

#if !OD_TEST_NORDIC
    CASE("a full BG22 LIST includes the last slot digest");
    CHECK(run(od_cmd_app_flash_list, &rp, od_span_make(NULL, 0u)) == OD_CMD_OK);
    CHECK(s_reply_len == 3u + 8u * 6u && s_reply[2] == 8u &&
          memcmp(&s_reply[s_reply_len - sizeof digest_bytes], digest_bytes, sizeof digest_bytes) == 0);
#endif

    CASE("LIST reports zero for FREE with programmed digest bytes");
    header[4] = OD_SLOT_FREE;
    EXPECT(od_cmd_app_flash_list, operand, OD_CMD_OK, 0, 0x48, 1,
           index, 0xFF, 0, 0, 0, 0);

#if OD_TEST_NORDIC
    CASE("LIST reports the WRITING digest after a bit-torn write-once commit");
    header[4] = OD_SLOT_WRITING;
    EXPECT(od_cmd_app_flash_list, operand, OD_CMD_OK, 0, 0x48, 1,
           index, 0xFE, 0xFF, 0xFF, 0xFF, 0xFF);
#else
    for (unsigned fail_program = 1u; fail_program <= 2u; ++fail_program) {
        CASE(fail_program == 1u ? "LIST after power loss between digest and VALID programs" :
                                  "LIST after the VALID program fails");
        CHECK(od_store_begin(index, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
        CHECK(od_store_write(frame, sizeof frame));
        s_fail_program = fail_program;
        s_program_before_failure = fail_program == 1u;
        CHECK(!od_store_finish(NULL) && s_fail_program == 0u);
        if (s_program_before_failure) {
            od_imgstore_unmount();
            CHECK(od_imgstore_mount(pins, 2u, sizeof frame));
        }
        CHECK(memcmp(&header[16], digest_bytes, sizeof digest_bytes) == 0);
        EXPECT(od_cmd_app_flash_list, operand, OD_CMD_OK, 0, 0x48, 1,
               index, 0xFE, 0xFF, 0xFF, 0xFF, 0xFF);
    }
#endif
    CHECK(memcmp(&header[16], digest_bytes, sizeof digest_bytes) == 0);
    od_imgstore_unmount();
}

#if !OD_TEST_NORDIC
static void test_nor_config_selection(od_reply_t rp)
{
    s_cfg = (struct od_config){
        .loaded = true,
        .display_count = 1u,
        .displays = {{ .pixel_width = 8u, .pixel_height = 2u, .color_scheme = OD_COLOR_SCHEME_MONO }},
        .flash_config_count = 2u,
        .flash_configs = {
            { .instance_number = 1u, .flags = OD_FLASH_FLAG_ENABLED, .cs_pin = 0x20u },
            { .instance_number = 0u, .flags = OD_FLASH_FLAG_ENABLED, .cs_pin = 0x21u },
        },
    };

    CASE("BG22 raw store mount uses the lowest NOR instance");
    od_flash_store_mount(&s_cfg);
    CHECK(od_store_status()->mounted && s_nor_cs == 0x21u);

    CASE("BG22 NOR sleeps after the mount and is awake between the hooks");
    od_store_slot_t slot;
    CHECK(!s_awake && !od_store_slot(0u, &slot));
    od_flash_store_wake();
    CHECK(s_awake && od_store_slot(0u, &slot) && slot.state == OD_SLOT_FREE);
    od_flash_store_sleep();
    CHECK(!s_awake);

    CASE("BG22 LIST and ERASE refused during a stored upload leave the NOR awake for it");
    const uint8_t frame[] = { 0xA5u, 0x27u }, erase_all = 0xFFu;
    od_flash_store_wake();
    CHECK(od_store_begin(0u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    EXPECT(od_cmd_app_flash_list, od_span_make(NULL, 0u), OD_CMD_NACK, 0xFF, 0x48);
    EXPECT(od_cmd_app_flash_erase, od_span_make(&erase_all, 1u), OD_CMD_NACK, 0xFF, 0x49);
    CHECK(od_store_write(frame, sizeof frame) && od_store_finish(NULL));
    od_flash_store_sleep();

    CASE("BG22 NOR without a mounted store is not woken");
    od_imgstore_unmount();
    od_flash_store_wake();
    CHECK(!s_awake);

    CASE("BG22 whole-part erase uses the lowest NOR instance");
    s_nor_cs = 0u;
    CHECK(opendisplay_ble_erase_images());
    CHECK(s_nor_cs == 0x21u);

    CASE("BG22 raw store skips NOR access on a conflicting tie");
    s_cfg.flash_configs[0].instance_number = 0u;
    s_nor_cs = 0u;
    od_flash_store_mount(&s_cfg);
    CHECK(!od_store_status()->mounted && s_nor_cs == 0u);
    CHECK(!opendisplay_ble_erase_images());
    CHECK(s_nor_cs == 0u);

    CASE("BG22 whole-part erase succeeds as a no-op without a NOR record");
    s_cfg.flash_config_count = 0u;
    s_nor_cs = 0u;
    CHECK(opendisplay_ble_erase_images());
    CHECK(s_nor_cs == 0u);
}
#endif

#if OD_TEST_NORDIC
/* A panel with two controllers takes its frame as a left and a right half. */
static void test_split_frame_upload(od_reply_t rp)
{
    struct DisplayConfig *d = &s_cfg.displays[0];
    const struct DisplayConfig whole = *d;
    const uint8_t pipe_start[] = { PIPE_VERSION, 0u, 1u, 1u, 244u, 0u, 2u, 0u, 0u, 0u };
    const uint8_t pipe_data[] = { 0u, 0xA5u, 0x27u };
    const unsigned refreshes = s_refreshes;

    /* Two halves of 8x1: as many bytes as s_frame. */
    d->pixel_width = 16u;
    d->pixel_height = 1u;
    d->frame_split = OD_FRAME_SPLIT_HALVES;
    d->cs_pin_2 = 0xFFu;

    CASE("a split frame uploads through 0x0070 like any other");
    EXPECT(od_xfer_direct_start, od_span_none(), OD_CMD_OK, 0, 0x70);
    EXPECT(od_xfer_data, od_span_make(s_frame, sizeof s_frame), OD_CMD_OK, 0, 0x71);
    CHECK(run(od_xfer_end, &rp, od_span_none()) == OD_CMD_OK);
    CHECK(s_refreshes == refreshes + 1u && !od_xfer_active());

    CASE("a split frame uploads through PIPE like any other");
    CHECK(run(od_pipe_start, &rp, od_span_make(pipe_start, sizeof pipe_start)) == OD_CMD_OK);
    CHECK(run(od_pipe_data, &rp, od_span_make(pipe_data, sizeof pipe_data)) == OD_CMD_OK);
    CHECK(s_refreshes == refreshes + 2u && !od_xfer_active());

    CASE("a split frame goes into the picture memory like any other");
    const uint8_t slot = 3u;
    uint8_t stored[sizeof s_frame];
    EXPECT(od_cmd_app_flash_preload, od_span_make(&slot, 1u), OD_CMD_OK, 0, 0x4A, 3);
    EXPECT(od_xfer_direct_start, od_span_none(), OD_CMD_OK, 0, 0x70);
    CHECK(od_store_storing());
    EXPECT(od_xfer_data, od_span_make(s_frame, sizeof s_frame), OD_CMD_OK, 0, 0x71);
    CHECK(run(od_xfer_end, &rp, od_span_none()) == OD_CMD_OK && !od_store_storing());
    od_flash_store_wake();
    CHECK(od_store_read(slot, 0u, stored, sizeof stored) && memcmp(stored, s_frame, sizeof stored) == 0);
    od_flash_store_sleep();
    CHECK(s_refreshes == refreshes + 2u);

    CASE("a panel with a second chip select keeps the clear refusal");
    d->cs_pin_2 = (uint8_t)(d->cs_pin + 1u);
    CHECK(run(od_xfer_direct_start, &rp, od_span_none()) != OD_CMD_OK && !od_xfer_active());
    CHECK(run(od_pipe_start, &rp, od_span_make(pipe_start, sizeof pipe_start)) != OD_CMD_OK && !od_xfer_active());
    CHECK(s_refreshes == refreshes + 2u);

    *d = whole;
}
#endif

#if OD_CAP_STORE_INVENTORY
#include "flash_cmd_store_test.inc"
#endif

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
/* Every way a queued FLASH_DISPLAY ends reports exactly one completion to the action runner, so
 * a TIMER waiting on the draw restarts once; and a config write that keeps the layout skips the
 * remount. */
static void test_action_wiring(od_reply_t rp)
{
    const uint8_t frame[] = { 0xA5, 0x27 };
    uint8_t index = 5u;
    const od_span_t operand = od_span_make(&index, 1u);
    const od_color_geometry_t *unused_frame = NULL;
    unsigned done, refreshes;

    CASE("a config write that keeps the layout skips the remount and keeps the mounted store");
    od_imgstore_unmount();
    s_capacity = STORE_BYTES;
    memset(s_nor, 0xFF, sizeof s_nor);
    s_keep_answer = false;
    s_keep_calls = s_nordic_mounts = 0u;
    od_flash_store_mount();
    CHECK(s_keep_calls == 1u && s_nordic_mounts == 1u && od_store_status()->mounted);
    CHECK(s_keep_identity == s_mount_identity && s_keep_frame == s_mount_frame &&
          s_mount_frame == sizeof frame);
    od_flash_store_wake();
    CHECK(od_store_begin(5u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    CHECK(od_store_write(frame, sizeof frame) && od_store_finish(NULL));
    od_flash_store_sleep();
    s_keep_answer = true;
    od_flash_store_mount();
    CHECK(s_keep_calls == 2u && s_nordic_mounts == 1u && od_store_status()->mounted && !s_awake);
    s_keep_answer = false;
    od_flash_store_mount();
    CHECK(s_keep_calls == 3u && s_nordic_mounts == 2u && od_store_status()->mounted);

    CASE("a queued slot drawn: one completion, the busy view clears, the glass is noted, a held BOOT "
         "is dropped");
    od_slideshow_restore(5u);
    done = s_display_completions;
    refreshes = s_refreshes;
    CHECK(!od_action_app_display_busy());
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    CHECK(od_action_app_display_busy() && s_display_completions == done);
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes + 1u && s_display_completions == done + 1u && boot_replaced);
    CHECK(!od_action_app_display_busy() && od_slideshow_panel_slot() == 5u);
    opendisplay_display_service();
    CHECK(s_display_completions == done + 1u);

    CASE("a queued slot whose panel write fails: one completion, the glass is not noted");
    boot_replaced = false;
    od_slideshow_restore(5u);
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    s_panel_write_fail = true;
    opendisplay_display_service();
    s_panel_write_fail = false;
    CHECK(s_refreshes == refreshes + 1u && s_display_completions == done + 2u);
    CHECK(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE && !boot_replaced);

    CASE("a queued slot replaced by another: the first completes on replacement");
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    CHECK(s_display_completions == done + 3u);
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes + 2u && s_display_completions == done + 4u);

    CASE("a queued slot superseded by the claim screen: one completion, nothing drawn");
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    s_claim_refreshes = 0u;
    CHECK(od_claim_app_draw(OD_SETUP_SCREEN_CODE, 123456u) && s_claim_refreshes == 1u);
    CHECK(s_display_completions == done + 5u && !od_action_app_display_busy());
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes + 2u && s_display_completions == done + 5u);

    CASE("a queued slot superseded by an upload start: one completion, nothing drawn");
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    od_xfer_app_prepare_start();
    CHECK(s_display_completions == done + 6u && !od_action_app_display_busy());
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes + 2u && s_display_completions == done + 6u);

    CASE("a queued slot superseded by an adopted drive: one completion; a refused one keeps it");
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    s_adopt_answer = false;
    CHECK(!od_drive_app_adopt(unused_frame, 1u, false, od_span_make(NULL, 0u)));
    CHECK(s_display_completions == done + 6u && od_action_app_display_busy());
    s_adopt_answer = true;
    CHECK(od_drive_app_adopt(unused_frame, 1u, false, od_span_make(NULL, 0u)));
    s_adopt_answer = false;
    CHECK(s_display_completions == done + 7u && !od_action_app_display_busy());
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes + 2u && s_display_completions == done + 7u);

    CASE("invalidation drops a queued slot without a completion; a reset forgets the slideshow");
    od_slideshow_restore(5u);
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    od_action_app_invalidate(false);
    CHECK(s_display_completions == done + 7u && !od_action_app_display_busy());
    CHECK(od_slideshow_cursor() == 5u);
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes + 2u);
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    od_action_app_invalidate(true);
    CHECK(s_display_completions == done + 7u && !od_action_app_display_busy());
    CHECK(od_slideshow_cursor() == OD_SLIDESHOW_NONE);
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes + 2u);
}
#endif

#if OD_IMGSTORE_GROUPS
#include "od_named_store_diag.h"
#include "od_raw_recovery.h"

bool od_named_app_busy(void) { return false; }
bool od_named_app_writable(void) { return true; }
bool od_named_app_store_snapshot(od_named_store_snapshot_t *out)
{
    *out = (od_named_store_snapshot_t){ .info = *od_store_status(), .indexed = true };
    return true;
}

static bool s_raw_owned;
bool od_raw_app_acquire(void)
{
    CHECK(!s_raw_owned);
    s_raw_owned = true;
    return true;
}

void od_raw_app_release(void)
{
    CHECK(s_raw_owned);
    s_raw_owned = false;
}

void od_raw_app_service(void) { CHECK(s_raw_owned); }

od_raw_media_t od_raw_app_probe(void)
{
    CHECK(s_raw_owned);
    return (od_raw_media_t){ .proof = OD_RAW_MEDIA_IDENTIFIED, .medium = 1u, .continuity = 1u,
                             .length = s_capacity, .capacity = s_capacity };
}

bool od_raw_app_read(uint32_t address, od_mut_span_t bytes)
{
    return s_raw_owned && od_flash_nor_read(address, bytes.p, (uint32_t)bytes.n);
}

bool od_raw_app_erase_sector(uint32_t address)
{
    return s_raw_owned && od_flash_nor_erase_sector_sync(address, 400u);
}

bool od_raw_app_program_page(uint32_t address, od_span_t bytes)
{
    return s_raw_owned && od_flash_nor_program_page_sync(address, bytes.p, (uint32_t)bytes.n, 20u);
}
#endif

int main(int argc, char **argv)
{
    od_reply_t rp = { .origin = OD_ORIGIN_BLE };
    uint8_t index = 3u;
    const od_span_t operand = od_span_make(&index, 1u);
    const od_span_t empty = od_span_make(NULL, 0u);
    const od_span_t invalid = od_span_make(NULL, 1u);
    const od_hal_spi_pins_t pins = { 0 };

#if OD_CAP_STORE_INITIALIZE
    if (argc == 2 && strcmp(argv[1], "--initialize-capacity") == 0) {
        rp.tag = od_pipe_conn_gen();
        test_initialize_capacity(rp);
        return OD_CHECK_REPORT("INITIALIZE binding capacity");
    }
#endif
#if OD_TEST_NORDIC
    test_claim_writes();
#if OD_EPD_WITH_ASYNC
    test_claim_outputs();
#endif
#endif
    if (argc != 1) {
        fprintf(stderr, "Unexpected argument: %s\n", argv[1]);
        return 1;
    }

    memset(s_nor, 0xFF, sizeof s_nor);
#if OD_TEST_NORDIC
    rp.tag = od_pipe_conn_gen();
    od_flash_store_mount();
#else
    open_silabs_link();
    rp.tag = opendisplay_pipe_connection_tag();
    CHECK(od_imgstore_mount(&pins, 0u, 2u));
#endif
#if OD_IMGSTORE_GROUPS
    CHECK(od_store_registry_init(&s_inventory_registry, s_inventory_bindings,
                                sizeof s_inventory_bindings / sizeof s_inventory_bindings[0], 2u));
    test_store_write(rp);
    return OD_CHECK_REPORT("grouped store writes");
#endif
    const uint8_t initial_count = OD_TEST_NORDIC ? 32u : 8u;
    const uint16_t initial_list_bytes = 3u + 6u * initial_count;
    CHECK(od_store_status()->slot_count == initial_count);

    CASE("mounted INFO and full LIST ignore trailing bytes");
    EXPECT(od_cmd_app_flash_info, operand, OD_CMD_OK, 0, 0x47, 1, initial_count, 0, 0x10, 0, 0, 0, 0x10, 2, 0);
    CHECK(run(od_cmd_app_flash_list, &rp, empty) == OD_CMD_OK && s_reply_len == initial_list_bytes);
    CHECK(s_reply[0] == 0 && s_reply[1] == 0x48 && s_reply[2] == initial_count);
    for (uint8_t i = 0; i < initial_count; ++i) {
        const uint8_t record[] = { i, 0xFF, 0, 0, 0, 0 };
        CHECK(memcmp(&s_reply[3u + i * sizeof record], record, sizeof record) == 0);
    }
    uint8_t full_list[LIST_BYTES];
    memcpy(full_list, s_reply, initial_list_bytes);
    index = 0u;
    CHECK(run(od_cmd_app_flash_list, &rp, operand) == OD_CMD_OK);
    CHECK(s_reply_len == initial_list_bytes && memcmp(s_reply, full_list, initial_list_bytes) == 0);
    index = initial_count / 2u;
    CHECK(run(od_cmd_app_flash_list, &rp, operand) == OD_CMD_OK);
    CHECK(s_reply_len == 3u + 6u * index && s_reply[2] == index && s_reply[3] == index &&
          s_reply[s_reply_len - 6u] == initial_count - 1u);
    index = initial_count;
    EXPECT(od_cmd_app_flash_list, operand, OD_CMD_OK, 0, 0x48, 0);
    index = 0u;
    s_fail_read = 2u * OD_NOR_SECTOR_SIZE;
    EXPECT(od_cmd_app_flash_list, operand, OD_CMD_OK, 0, 0x48, 1, 0, 0xFF, 0, 0, 0, 0);
    s_fail_read = UINT32_MAX;

    CASE("short or invalid operands, invalid index, and erase-all");
    index = initial_count;
    EXPECT(od_cmd_app_flash_erase, empty, OD_CMD_NACK, 0xFF, 0x49);
    EXPECT(od_cmd_app_flash_preload, empty, OD_CMD_NACK, 0xFF, 0x4A);
    EXPECT(od_cmd_app_flash_display, empty, OD_CMD_NACK, 0xFF, 0x4B);
    EXPECT(od_cmd_app_flash_erase, invalid, OD_CMD_NACK, 0xFF, 0x49);
    EXPECT(od_cmd_app_flash_preload, invalid, OD_CMD_NACK, 0xFF, 0x4A);
    EXPECT(od_cmd_app_flash_display, invalid, OD_CMD_NACK, 0xFF, 0x4B);
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49);
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_NACK, 0xFF, 0x4A);
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_NACK, 0xFF, 0x4B);
    index = 0xFFu;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_OK, 0, 0x49, 0xFF);
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A);
    index = 3u;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_OK, 0, 0x49, 3);

    CASE("LIST and ERASE refuse a stored upload without disturbing the transaction");
    od_flash_store_wake();
    CHECK(od_store_begin(3u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, 2u));
    const unsigned wakes = s_wakes, sleeps = s_sleeps;
    EXPECT(od_cmd_app_flash_info, empty, OD_CMD_OK, 0, 0x47, 1, initial_count, 0, 0x10, 0, 0, 0, 0x10, 2, 0);
    EXPECT(od_cmd_app_flash_list, empty, OD_CMD_NACK, 0xFF, 0x48);
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49);
    index = 0xFFu;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49);
    CHECK(s_wakes == wakes && s_sleeps == sleeps && s_awake);
    od_store_abort();
    od_flash_store_sleep();
    CHECK(!od_store_storing());

    CASE("PRELOAD replaces the arm on success, preserves it on failure, and is consumed once");
    index = 2u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 2);
    index = 3u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 3);
    index = 0xF0u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_NACK, 0xFF, 0x4A);
    CHECK(od_cmd_flash_take_arm(&rp) == 3);
    CHECK(od_cmd_flash_take_arm(&rp) == OD_FLASH_ARM_NONE);

    CASE("DISPLAY preserves the armed slot for the next upload");
    const uint8_t frame[] = { 0xA5, 0x27 };
    od_flash_store_wake();
    CHECK(od_store_begin(5u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    CHECK(od_store_write(frame, sizeof frame) && od_store_finish(NULL));
    od_flash_store_sleep();
    CHECK(run(od_cmd_app_flash_list, &rp, empty) == OD_CMD_OK && s_reply_len == initial_list_bytes);
    const uint8_t valid_record[] = { 5u, 0xFCu, 0x38u, 0xEFu, 0xA3u, 0x37u };
    CHECK(memcmp(&s_reply[3u + 5u * sizeof valid_record], valid_record, sizeof valid_record) == 0);
    index = 3u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 3);
    index = 5u;
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
#if OD_TEST_NORDIC
    EXPECT(od_cmd_app_action_info, empty, OD_CMD_NACK, 0xFF, 0x4C);
    EXPECT(od_cmd_app_action_fire, empty, OD_CMD_NACK, 0xFF, 0x4D);
    CHECK(s_refreshes == 0u && opendisplay_display_config_busy());
    EXPECT(od_cmd_app_config_clear, empty, OD_CMD_NACK, 0xFF, 0x45, 1, 0);
    opendisplay_display_service();
    CHECK(s_refreshes == 1u && !s_awake);
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    s_panel_write_fail = true;
    opendisplay_display_service();
    s_panel_write_fail = false;
    CHECK(s_refreshes == 1u && !s_awake && !s_panel_active);
    od_color_geometry_t geometry;
    bool completed = false;
    CHECK(od_color_direct_geometry(OD_COLOR_SCHEME_MONO, 8u, 2u, &geometry) == OD_COLOR_OK);
    CHECK(od_xfer_app_begin_store((uint8_t)od_cmd_flash_take_arm(&rp), &geometry, false) && od_store_storing());
    CHECK(od_xfer_app_write(0u, od_span_make(frame, sizeof frame)) == sizeof frame);
    CHECK(od_xfer_app_refresh(0u, &completed) && completed && !od_store_storing());
    od_flash_store_wake();
    uint8_t stored[sizeof frame];
    CHECK(od_store_read(3u, 0u, stored, sizeof stored) && memcmp(stored, frame, sizeof frame) == 0);
    od_flash_store_sleep();
#else
    CHECK(od_cmd_flash_take_arm(&rp) == 3);
#endif

#if OD_TEST_NORDIC
#if OD_CAP_STORE_WRITE
    CASE("a slot draw during a bound store upload is refused and leaves the flash awake");
    const od_color_geometry_t no_geometry = { 0 };
    od_flash_store_wake();
    od_xfer_adopt_store(&rp, &no_geometry, false, false);
    CHECK(s_awake && !od_display_from_slot_arm(5u) && s_awake);
    od_xfer_reset();
    od_flash_store_sleep();
    CHECK(!s_awake);
#endif

    CASE("DISPLAY waits for the queued reply before drawing");
    const unsigned reads_before_draw = s_payload_reads;
    const unsigned starts_before_draw = s_panel_starts;
    const unsigned refreshes_before_draw = s_refreshes;
    index = 5u;
    s_reply_calls = 0u;
    s_radio_retry = true;
    CHECK(run(od_cmd_app_flash_display, &rp, operand) == OD_CMD_OK);
    for (unsigned pass = 0u; pass < 2u; ++pass) {
        CHECK(od_txq_process() == 0u);
        opendisplay_display_service();
        CHECK(od_txq_depth() == 1u && s_reply_calls == 0u);
        CHECK(opendisplay_display_config_busy() && !s_panel_active && !s_awake);
        CHECK(s_payload_reads == reads_before_draw && s_panel_starts == starts_before_draw &&
              s_refreshes == refreshes_before_draw);
    }

    s_radio_retry = false;
    CHECK(od_txq_process() == 1u && od_txq_depth() == 0u);
    const uint8_t display_reply[] = { 0x00u, 0x4Bu, 5u };
    CHECK(s_reply_calls == 1u && s_reply_len == sizeof display_reply &&
          memcmp(s_reply, display_reply, sizeof display_reply) == 0);
    CHECK(opendisplay_display_config_busy() && !s_panel_active);
    CHECK(s_payload_reads == reads_before_draw && s_panel_starts == starts_before_draw &&
          s_refreshes == refreshes_before_draw);

    opendisplay_display_service();
    CHECK(!opendisplay_display_config_busy() && s_refreshes == refreshes_before_draw + 1u);
    opendisplay_display_service();
    CHECK(s_payload_reads == reads_before_draw + 1u && s_panel_starts == starts_before_draw + 1u &&
          s_refreshes == refreshes_before_draw + 1u && !s_panel_active && !s_awake);
    CHECK(od_txq_depth() == 0u && od_txq_process() == 0u && s_reply_calls == 1u);

#ifdef CONFIG_OD_CARRIER_NOR
    CASE("only the loop requests the carrier abort on disconnect");
    const unsigned before_close = carrier_aborts;
    s_live = false;
    opendisplay_pipe_on_connection_closed();
    CHECK(carrier_aborts == before_close);
    opendisplay_pipe_process();
    CHECK(carrier_aborts == before_close + 1u);
    s_live = true;
    rp.tag = od_pipe_conn_gen();
#endif

    CASE("XIAO draws an acknowledged ordinary slot after disconnect");
    const unsigned refreshes_before_disconnect = s_refreshes;
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    s_live = false;
    opendisplay_pipe_on_connection_closed();
    opendisplay_pipe_process();
    opendisplay_display_service();
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes_before_disconnect + 1u && !s_awake && !s_panel_active);
    s_live = true;
    rp.tag = od_pipe_conn_gen();

    CASE("XIAO defers an acknowledged slot during raw SPI and resumes on disconnect");
    const unsigned refreshes_before_raw = s_refreshes;
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    CHECK(!od_xfer_active());
    CHECK(opendisplay_display_spi_raw_open(false) == 0 && s_raw_spi_active);
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes_before_raw && s_raw_spi_active);
    const unsigned sleeps_before_raw_close = s_raw_sleeps;
    s_live = false;
    opendisplay_pipe_on_connection_closed();
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes_before_raw && s_raw_spi_active);
    CHECK(s_raw_sleeps == sleeps_before_raw_close);
    opendisplay_pipe_process();
    CHECK(!s_raw_spi_active && s_raw_sleeps == sleeps_before_raw_close + 1u);
    opendisplay_display_service();
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes_before_raw + 1u && !s_awake && !s_panel_active);
    s_live = true;
    rp.tag = od_pipe_conn_gen();

    CASE("XIAO claim code supersedes an acknowledged ordinary slot");
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    const unsigned refreshes_before_claim = s_refreshes;
    const unsigned reads_before_claim = s_payload_reads;
    CHECK(od_claim_app_draw(OD_SETUP_SCREEN_CODE, 123456u) && s_claim_refreshes == 1u);
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes_before_claim && s_payload_reads == reads_before_claim);
    CHECK(!opendisplay_display_config_busy());

    CASE("XIAO refuses DISPLAY under raw SPI without waking NOR");
    CHECK(opendisplay_display_spi_raw_open(false) == 0 && s_raw_spi_active);
    const unsigned wakes_before_raw_refusal = s_wakes;
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_NACK, 0xFF, 0x4B);
    CHECK(s_wakes == wakes_before_raw_refusal);
    opendisplay_display_spi_raw_close();

    CASE("XIAO keeps queued DISPLAY after a Direct START refused before panel preparation");
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    CHECK(opendisplay_display_spi_raw_open(false) == 0 && s_raw_spi_active);
    EXPECT(od_cmd_app_config_write, operand, OD_CMD_NACK, 0xFF, 0x41, 1, 0);
    EXPECT(od_cmd_app_config_clear, empty, OD_CMD_NACK, 0xFF, 0x45, 1, 0);
    EXPECT(od_xfer_direct_start, operand, OD_CMD_NACK, 0xFF, 0x70);
    CHECK(s_raw_spi_active && !od_xfer_active() && s_saves == 0u && s_reloads == 0u);
    opendisplay_display_spi_raw_close();
    CHECK(opendisplay_display_config_busy());
    const unsigned refreshes_before_refused_start = s_refreshes;
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes_before_refused_start + 1u && !opendisplay_display_config_busy());

    CASE("XIAO accepted Direct START closes raw SPI and supersedes queued DISPLAY");
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    CHECK(opendisplay_display_spi_raw_open(false) == 0 && s_raw_spi_active);
    EXPECT(od_xfer_direct_start, empty, OD_CMD_OK, 0, 0x70);
    CHECK(!s_raw_spi_active && od_xfer_active() && s_panel_active);
    od_xfer_replace_active();
    const unsigned refreshes_before_replacement = s_refreshes;
    const unsigned reads_before_replacement = s_payload_reads;
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes_before_replacement && s_payload_reads == reads_before_replacement);
    CHECK(!opendisplay_display_config_busy() && !s_panel_active);

    CASE("XIAO accepted PIPE START supersedes queued DISPLAY");
    const uint8_t queued_pipe_start[] = { PIPE_VERSION, 0u, 1u, 1u, 244u, 0u, 2u, 0u, 0u, 0u };
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    CHECK(run(od_pipe_start, &rp, od_span_make(queued_pipe_start, sizeof queued_pipe_start)) == OD_CMD_OK);
    CHECK(od_xfer_active());
    od_xfer_replace_active();
    opendisplay_display_service();
    CHECK(s_refreshes == refreshes_before_replacement && s_payload_reads == reads_before_replacement);
    CHECK(!opendisplay_display_config_busy() && !s_panel_active);

    test_split_frame_upload(rp);

    CASE("XIAO drops a deferred DISPLAY if the stored image changed");
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    CHECK(opendisplay_display_spi_raw_open(false) == 0 && s_raw_spi_active);
    const uint8_t replacement[] = { 0x5A, 0x72 };
    od_flash_store_wake();
    CHECK(od_store_begin(index, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof replacement));
    CHECK(od_store_write(replacement, sizeof replacement) && od_store_finish(NULL));
    od_flash_store_sleep();
    opendisplay_display_spi_raw_close();
    const unsigned reads_before_recheck = s_payload_reads;
    const unsigned refreshes_before_recheck = s_refreshes;
    opendisplay_display_service();
    CHECK(s_payload_reads == reads_before_recheck && s_refreshes == refreshes_before_recheck);
    CHECK(!opendisplay_display_config_busy() && !s_awake && !s_panel_active);
#endif

    CASE("unmounted INFO clears cached geometry");
    od_imgstore_unmount();
    CHECK(!od_store_status()->mounted && od_store_status()->slot_count == initial_count);
    EXPECT(od_cmd_app_flash_info, empty, OD_CMD_OK, 0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    EXPECT(od_cmd_app_flash_list, empty, OD_CMD_NACK, 0xFF, 0x48);
    index = 3u;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49);
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_NACK, 0xFF, 0x4A);
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_NACK, 0xFF, 0x4B);
    index = 0xFFu;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A);

    CASE("format marker, full-size pages, and interrupted reformat");
    s_capacity = sizeof s_nor;
    memset(s_nor, 0xff, sizeof s_nor);
    CHECK(od_imgstore_mount(&pins, 1u, 5000u));
    const uint8_t slot_count = OD_TEST_NORDIC ? OD_FLASH_SLOT_COUNT_MAX : 8u;
    const uint8_t last = slot_count - 1u;
    CHECK(od_store_status()->slot_count == slot_count);
    CHECK(od_store_begin(last, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    CHECK(od_store_write(frame, sizeof frame) && od_store_finish(NULL));
    CHECK(od_imgstore_mount(&pins, 1u, 5000u));
    od_store_slot_t slot;
    CHECK(od_store_slot(last, &slot) && slot.state == OD_SLOT_VALID);
#if !OD_TEST_NORDIC
    CASE("an old 240-slot superblock reformats once to eight slots");
    s_nor[5] = OD_FLASH_SLOT_COUNT_MAX;
    od_imgstore_unmount();
    CHECK(od_imgstore_mount(&pins, 1u, 5000u));
    CHECK(od_store_status()->slot_count == 8u && s_nor[5] == 8u);
    CHECK(od_store_slot(last, &slot) && slot.state == OD_SLOT_FREE);
    CHECK(od_store_begin(last, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    CHECK(od_store_write(frame, sizeof frame) && od_store_finish(NULL));
    od_imgstore_unmount();
    CHECK(od_imgstore_mount(&pins, 1u, 5000u));
    CHECK(od_store_slot(last, &slot) && slot.state == OD_SLOT_VALID);
#endif

    CASE("interrupted reformat clears stale geometry");
    s_nor[4] = 1u;
    s_fail_erase = 3u * OD_NOR_SECTOR_SIZE;
    CHECK(!od_imgstore_mount(&pins, 1u, 5000u));
    CHECK(s_nor[0] == 0xFFu && !od_store_status()->mounted);
    s_fail_erase = UINT32_MAX;
    CHECK(od_imgstore_mount(&pins, 1u, 5000u));
    CHECK(od_store_slot(last, &slot) && slot.state == OD_SLOT_FREE);
    CHECK(od_store_begin(last, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    CHECK(od_store_write(frame, sizeof frame) && od_store_finish(NULL));
    CHECK(od_imgstore_mount(&pins, 2u, 5000u));
    CHECK(od_store_slot(last, &slot) && slot.state == OD_SLOT_FREE);

    for (unsigned start = 0u; start < slot_count; start += OD_FLASH_MAX_SLOTS) {
        index = (uint8_t)start;
        const unsigned remaining = slot_count - start;
        const unsigned count = remaining < OD_FLASH_MAX_SLOTS ? remaining : OD_FLASH_MAX_SLOTS;
        CHECK(run(od_cmd_app_flash_list, &rp, operand) == OD_CMD_OK);
        CHECK(s_reply_len == 3u + 6u * count && s_reply[2] == count);
        CHECK(s_reply[3] == start && s_reply[s_reply_len - 6u] == start + count - 1u);
    }
    index = last - 1u;
    s_fail_read = (1u + 2u * last) * OD_NOR_SECTOR_SIZE;
    CHECK(run(od_cmd_app_flash_list, &rp, operand) == OD_CMD_OK && s_reply[2] == 1u &&
          s_reply[3] == index);
    s_fail_read = UINT32_MAX;
    index = 0xFFu;
    EXPECT(od_cmd_app_flash_list, operand, OD_CMD_OK, 0, 0x48, 0);

#if !OD_TEST_NORDIC
    CASE("raw playable mask includes slot 7 and partial ERASE_ALL resets the cursor");
    od_flash_store_wake();
    CHECK(od_store_begin(last, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    CHECK(od_store_write(frame, sizeof frame) && od_store_finish(NULL));
    uint8_t mask;
    CHECK(od_store_playable(od_mut_span_make(&mask, sizeof mask)) == 8u && mask == 0x80u);
    CHECK(od_store_begin(0u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    CHECK(od_store_write(frame, sizeof frame) && od_store_finish(NULL));
    od_flash_store_sleep();
    od_slideshow_note_slot(0u);
    od_slideshow_note_slot(last);
    s_fail_erase = 3u * OD_NOR_SECTOR_SIZE;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49);
    CHECK(od_slideshow_cursor() == OD_SLIDESHOW_NONE);
    od_flash_store_wake();
    CHECK(od_store_slot(0u, &slot) && slot.state == OD_SLOT_FREE);
    CHECK(od_store_slot(last, &slot) && slot.state == OD_SLOT_VALID);
    s_fail_erase = UINT32_MAX;
    CHECK(od_store_erase(last));
    od_flash_store_sleep();
#endif

    CASE("LIST fits exactly at the ATT MTU with and without SEC2 record overhead");
    for (unsigned sealed = 0; sealed < 2u; ++sealed) {
        s_sealed = sealed != 0u;
        s_mtu = (uint16_t)(initial_list_bytes + 3u + sealed * OD_SEC2_D2H_OVERHEAD);
        index = OD_TEST_NORDIC ? OD_FLASH_MAX_SLOTS : 0u;
        s_reply_calls = 0u;
        CHECK(run(od_cmd_app_flash_list, &rp, operand) == OD_CMD_OK);
        const size_t overhead = sealed * OD_SEC2_D2H_OVERHEAD;
        CHECK(s_reply_calls == 1u && s_reply_len == initial_list_bytes + overhead);
        CHECK(s_reply[overhead] == 0u && s_reply[overhead + 1u] == 0x48u &&
              s_reply[overhead + 2u] == initial_count && s_reply[overhead + 3u] == index);
        const unsigned dropped = s_dropped;
        --s_mtu;
        s_reply_calls = 0u;
        CHECK(run(od_cmd_app_flash_list, &rp, operand) == OD_CMD_OK);
        CHECK(s_reply_calls == 0u && s_dropped == dropped + 1u);

        s_mtu = 247u;
        index = 0xf0u;
        CHECK(run(od_cmd_app_flash_erase, &rp, operand) == OD_CMD_NACK);
        CHECK(s_reply_len == 2u + overhead && s_reply[overhead] == 0xffu &&
              s_reply[overhead + 1u] == 0x49u);
        CHECK(run(od_cmd_app_flash_preload, &rp, operand) == OD_CMD_NACK);
        CHECK(s_reply_len == 2u + overhead && s_reply[overhead] == 0xffu &&
              s_reply[overhead + 1u] == 0x4au);
        CHECK(run(od_cmd_app_flash_display, &rp, operand) == OD_CMD_NACK);
        CHECK(s_reply_len == 2u + overhead && s_reply[overhead] == 0xffu &&
              s_reply[overhead + 1u] == 0x4bu);
    }
    s_sealed = false;

    CASE("config BUSY leaves the transaction and arm intact and ends chunk assembly");
    index = 1u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 1);
    s_check_store_before_ack = true;
    EXPECT(od_xfer_direct_start, empty, OD_CMD_OK, 0, 0x70);
    s_check_store_before_ack = false;
    CHECK(od_store_storing());
    index = 3u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 3);
    EXPECT(od_cmd_app_config_write, operand, OD_CMD_NACK, 0xFF, 0x41, 1, 0);
    EXPECT(od_cmd_app_config_clear, empty, OD_CMD_NACK, 0xFF, 0x45, 1, 0);
    uint8_t chunk[CONFIG_CHUNK_SIZE_WITH_PREFIX] = { CONFIG_CHUNK_SIZE + 1u, 0u };
    const od_span_t staging = od_span_make(chunk, sizeof chunk);
    EXPECT(od_cmd_app_config_write, staging, OD_CMD_OK, 0, 0x41, 0, 0);
    EXPECT(od_cmd_app_config_chunk, operand, OD_CMD_NACK, 0xFF, 0x42, 1, 0);
    CHECK(s_saves == 0u && s_reloads == 0u && od_store_storing());
    EXPECT(od_cmd_app_config_chunk, operand, OD_CMD_NACK, 0xFF, 0x42, 0, 0);
    EXPECT(od_xfer_direct_start, empty, OD_CMD_OK, 0, 0x70);
    const uint8_t excess[] = { 0xa5u, 0x27u, 0xffu };
    EXPECT(od_xfer_data, od_span_make(excess, sizeof excess), OD_CMD_OK, 0, 0x71);
    CHECK(run(od_xfer_end, &rp, empty) == OD_CMD_OK);
    CHECK(s_reply_len == 2u && s_reply[0] == 0u && s_reply[1] == 0x73u);
    CHECK(!od_store_storing() && !opendisplay_display_config_busy());
    od_flash_store_wake();
    CHECK(od_store_slot(3u, &slot) && slot.state == OD_SLOT_VALID && slot.payload_len == 2u);
    od_flash_store_sleep();

    CASE("committed config invalidates the arm and ordinary validation precedes 0x0A");
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 3);
    EXPECT(od_cmd_app_config_write, operand, OD_CMD_OK, 0, 0x41, 0, 0);
    CHECK(s_saves == 1u && s_reloads == 1u);
    EXPECT(od_xfer_direct_start, empty, OD_CMD_NACK, 0xFF, 0x70, 0x0A, 0);
    CHECK(!od_store_storing() && !od_xfer_active());
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 3);
    EXPECT(od_cmd_app_config_clear, empty, OD_CMD_OK, 0, 0x45, 0, 0);
    EXPECT(od_xfer_direct_start, operand, OD_CMD_NACK, 0xFF, 0x70);
    CHECK(od_cmd_flash_take_arm(&rp) == OD_FLASH_ARM_NONE);

    CASE("lost PRELOAD reply, disarm, and ownership by connection instance");
    s_live = false;
    CHECK(run(od_cmd_app_flash_preload, &rp, operand) == OD_CMD_NACK);
    s_live = true;
    index = 0xFFu;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A);
    CHECK(od_cmd_flash_take_arm(&rp) == OD_FLASH_ARM_NONE);
    index = 3u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 3);
    const od_reply_t wrong_origin = { OD_ORIGIN_LAN_TLS, rp.tag };
    CHECK(od_cmd_flash_take_arm(&wrong_origin) == OD_FLASH_ARM_NONE);
    const od_reply_t old_owner = rp;
    opendisplay_pipe_on_connection_closed();
#if OD_TEST_NORDIC
    opendisplay_pipe_process();
    rp.tag = od_pipe_conn_gen();
#else
    CHECK(opendisplay_pipe_connection() == 0xFFu);
    open_silabs_link();
    rp.tag = opendisplay_pipe_connection_tag();
#endif
    CHECK(rp.tag != old_owner.tag);
    CHECK(od_cmd_flash_take_arm(&old_owner) == OD_FLASH_ARM_NONE);
    EXPECT(od_xfer_direct_start, empty, OD_CMD_OK, 0, 0x70);
    CHECK(!od_store_storing());
    od_xfer_replace_active();

    CASE("opening an armed slot fails before ACK and never starts a panel upload");
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 3);
    s_fail_erase = (1u + 2u * 3u) * OD_NOR_SECTOR_SIZE;
    EXPECT(od_xfer_direct_start, empty, OD_CMD_NACK, 0xFF, 0x70, 0x0A, 0);
    CHECK(!od_xfer_active() && !od_store_storing());
    s_fail_erase = UINT32_MAX;

#if OD_CAP_PIPE
    CASE("PIPE classifies before taking an arm or replacing a transfer");
    uint8_t pipe_start[] = { PIPE_VERSION, 0u, 1u, 1u, 244u, 0u, 2u, 0u, 0u, 0u };
    const od_span_t request = od_span_make(pipe_start, sizeof pipe_start);
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 3);
    CHECK(run(od_pipe_start, &rp, request) == OD_CMD_OK && od_store_storing());
    index = 4u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 4);
    CHECK(run(od_pipe_start, &wrong_origin, request) == OD_CMD_NACK && od_store_storing());

    EXPECT(od_pipe_start, od_span_make(pipe_start, 1u), OD_CMD_NACK, 0xFF, 0x80, 1, 0);
    CHECK(!od_xfer_active() && !od_store_storing());
    pipe_start[0] = 99u;
    EXPECT(od_pipe_start, request, OD_CMD_NACK, 0xFF, 0x80, 1, 0);
    pipe_start[0] = PIPE_VERSION;
    CHECK(od_cmd_flash_take_arm(&rp) == 4);

    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 4);
    pipe_start[1] = PIPE_FLAG_PARTIAL;
    EXPECT(od_pipe_start, od_span_make(pipe_start, 2u), OD_CMD_NACK, 0xFF, 0x80, 1, 0);
    CHECK(od_cmd_flash_take_arm(&rp) == 4);
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 4);
    pipe_start[1] = 0x80u;
    EXPECT(od_pipe_start, request, OD_CMD_NACK, 0xFF, 0x80, 2, 0);
    CHECK(od_cmd_flash_take_arm(&rp) == OD_FLASH_ARM_NONE);
    pipe_start[1] = 0u;

    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 4);
    od_cmd_flash_invalidate_arms();
    EXPECT(od_pipe_start, request, OD_CMD_NACK, 0xFF, 0x80, 0x0A, 0);
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 4);
    s_fail_erase = (1u + 2u * 4u) * OD_NOR_SECTOR_SIZE;
    EXPECT(od_pipe_start, request, OD_CMD_NACK, 0xFF, 0x80, 0x0A, 0);
    s_fail_erase = UINT32_MAX;
    CHECK(!od_xfer_active() && !od_store_storing());

    CASE("PIPE START aborts the open store when the ACK cannot be queued");
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 4);
    s_reply_calls = 0u;
    s_lose_start_reply = true;
    CHECK(run(od_pipe_start, &rp, request) == OD_CMD_NACK);
    s_lose_start_reply = false;
    CHECK(s_store_open_at_reply && s_reply_calls == 0u);
    CHECK(!od_xfer_active() && !od_store_storing());

    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 4);
    s_check_store_before_ack = true;
    CHECK(run(od_pipe_start, &rp, request) == OD_CMD_OK && od_store_storing());
    index = 6u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 6);
    CHECK(run(od_pipe_start, &rp, request) == OD_CMD_OK && od_store_storing());
    s_check_store_before_ack = false;
    const uint8_t pipe_data[] = { 0u, 0xa5u, 0x27u };
    s_reply_calls = 0u;
    CHECK(run(od_pipe_data, &rp, od_span_make(pipe_data, sizeof pipe_data)) == OD_CMD_OK);
    CHECK(s_reply_calls == 3u && s_pipe_reply_lengths[1] == 2u && s_pipe_reply_lengths[2] == 2u);
    CHECK(s_pipe_replies[1][0] == RESP_ACK && s_pipe_replies[1][1] == 0x82u);
    CHECK(s_pipe_replies[2][0] == RESP_ACK && s_pipe_replies[2][1] == 0x73u);
    CHECK(!od_store_storing());
    od_flash_store_wake();
    CHECK(od_store_slot(6u, &slot) && slot.state == OD_SLOT_VALID);
    od_flash_store_sleep();

    CASE("compressed stored PIPE waits for END and commits the inflated image");
    /* Sequence zero followed by zlib data with a 512-byte window. */
    const uint8_t compressed_data[] = { 0u, 0x18u, 0x95u, 0x5bu, 0xaau, 0x0eu, 0x00u,
                                       0x01u, 0x73u, 0x00u, 0xcdu };
    const od_span_t compressed = od_span_make(compressed_data, sizeof compressed_data);
    pipe_start[1] = PIPE_FLAG_COMPRESSED;
    index = 7u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 7);
    CHECK(run(od_pipe_start, &rp, request) == OD_CMD_OK);
    s_reply_calls = 0u;
    CHECK(run(od_pipe_data, &rp, compressed) == OD_CMD_OK);
    CHECK(s_reply_calls == 1u && s_reply[0] == RESP_ACK && s_reply[1] == 0x81u);
    CHECK(od_store_storing());
    s_reply_calls = 0u;
    CHECK(run(od_pipe_end, &rp, empty) == OD_CMD_OK);
    CHECK(s_reply_calls == 3u && s_pipe_reply_lengths[1] == 2u && s_pipe_reply_lengths[2] == 2u);
    CHECK(s_pipe_replies[1][0] == RESP_ACK && s_pipe_replies[1][1] == 0x82u);
    CHECK(s_pipe_replies[2][0] == RESP_ACK && s_pipe_replies[2][1] == 0x73u);
    CHECK(!od_store_storing());
    od_flash_store_wake();
    uint8_t inflated[sizeof frame];
    CHECK(od_store_slot(7u, &slot) && slot.state == OD_SLOT_VALID && slot.payload_len == sizeof inflated);
    CHECK(od_store_read(7u, 0u, inflated, sizeof inflated) && memcmp(inflated, frame, sizeof inflated) == 0);
    od_flash_store_sleep();

    CASE("a late PIPE NACK after END ACK leaves the slot invalid");
    index = 8u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 8);
    CHECK(run(od_pipe_start, &rp, request) == OD_CMD_OK);
    CHECK(run(od_pipe_data, &rp, compressed) == OD_CMD_OK);
    s_cancel_before_pipe_commit = true;
    s_reply_calls = 0u;
    CHECK(run(od_pipe_end, &rp, empty) == OD_CMD_NACK);
    CHECK(s_reply_calls == 3u && s_reply_len == 2u && s_reply[0] == 0xFFu && s_reply[1] == 0x82u);
    s_cancel_before_pipe_commit = false;
    od_flash_store_wake();
    CHECK(od_store_slot(8u, &slot) && slot.state != OD_SLOT_VALID);
    od_flash_store_sleep();
#else
    CASE("a barrier refusal after END ACK aborts store completion");
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 3);
    EXPECT(od_xfer_direct_start, empty, OD_CMD_OK, 0, 0x70);
    EXPECT(od_xfer_data, od_span_make(frame, sizeof frame), OD_CMD_OK, 0, 0x71);
    s_barrier_blocks = true;
    EXPECT(od_xfer_end, empty, OD_CMD_NACK, 0, 0x72);
    CHECK(!od_store_storing());
    s_barrier_blocks = false;
#endif

    CASE("reserved operands and application refusal for slot zero");
    index = 0u;
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_NACK, 0xFF, 0x4B);
    od_flash_store_wake();
    CHECK(od_store_begin(0u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49);
    od_store_abort();
    od_flash_store_sleep();
    for (unsigned reserved = 0xF0u; reserved <= 0xFFu; ++reserved) {
        index = (uint8_t)reserved;
        EXPECT(od_cmd_app_flash_display, operand, OD_CMD_NACK, 0xFF, 0x4B);
        if (index != 0xFFu) {
            EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49);
            EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_NACK, 0xFF, 0x4A);
        }
    }

    CASE("header erase and whole-part scrub have distinct coverage");
    s_nor[OD_NOR_SECTOR_SIZE] = 0u;
    s_nor[2u * OD_NOR_SECTOR_SIZE] = 0u;
    s_nor[3u * OD_NOR_SECTOR_SIZE] = 0u;
    s_nor[sizeof s_nor - 1u] = 0u;
    index = 0xFFu;
    s_fail_erase = 3u * OD_NOR_SECTOR_SIZE;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49);
    CHECK(s_nor[OD_NOR_SECTOR_SIZE] == 0xffu && s_nor[3u * OD_NOR_SECTOR_SIZE] == 0u);
    s_fail_erase = UINT32_MAX;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_OK, 0, 0x49, 0xFF);
    CHECK(s_nor[3u * OD_NOR_SECTOR_SIZE] == 0xffu);
    CHECK(s_nor[2u * OD_NOR_SECTOR_SIZE] == 0u && s_nor[sizeof s_nor - 1u] == 0u);
    CHECK(od_imgstore_erase_part(&pins));
    CHECK(!od_store_status()->mounted);
    s_nor[sizeof s_nor - 1u] = 0u;
    CHECK(od_imgstore_erase_part(&pins));
    CHECK(s_nor[0] != 0xFFu && s_nor[2u * OD_NOR_SECTOR_SIZE] == 0xffu &&
          s_nor[sizeof s_nor - 1u] == 0xffu);

    test_list_digests(rp, &pins);
#if OD_CAP_STORE_INVENTORY
    test_store_inventory(rp);
#if OD_CAP_STORE_ADOPT
    test_store_adoption(rp, &pins);
    test_sd_adoption(rp);
#endif
#if OD_CAP_STORE_INITIALIZE
    test_store_initialization(rp);
#endif
#if !OD_STORE_ORDERED_NAV
    test_slideshow_sources(rp);
#endif
#if OD_CAP_STORE_WRITE
    test_store_write(rp);
#endif
#if OD_STORE_ORDERED_NAV
    test_ordered_adoption(rp);
#elif OD_CAP_STORE_DISPLAY
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
    s_display_completions = 0u; /* the legacy draws above completed too */
#endif
    test_store_display(rp);
#endif
#if OD_CAP_STORE_ERASE && OD_STORE_ORDERED_NAV
    test_ordered_erase(rp);
#elif OD_CAP_STORE_ERASE
    test_store_erase(rp, &pins);
#endif
#if OD_CAP_STORE_ERASE && OD_CAP_SLIDESHOW
    test_legacy_slot_erase(rp, &pins);
#endif
#endif
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
    test_action_wiring(rp);
#endif
#if !OD_TEST_NORDIC
    test_nor_config_selection(rp);
#endif
#if OD_STORE_LEGACY_OWNER && !OD_CAP_STORE_ADOPT
    CASE("production module honors the qualified mark across mounts");
    od_imgstore_unmount();
    s_capacity = sizeof s_nor;
    memset(s_nor, 0xff, sizeof s_nor);
    od_flash_store_mount();
    od_store_mark_t mark = { .medium = { 0x85u, 0x60u, 0x15u }, .nonce = 19u };
    memset(mark.medium + 6u, 0x5a, 10u);
    od_store_mark_device(mark.device);
    mark.bind = od_store_mark_bind_raw(s_nor, 0u, sizeof s_nor);
    index = 3u;
    for (unsigned mismatch = 0u; mismatch < 3u; ++mismatch) {
        od_store_mark_t other = mark;
        if (mismatch == 0u) ++other.device[0];
        if (mismatch == 1u) ++other.medium[0];
        if (mismatch == 2u) ++other.bind;
        od_store_mark_encode(&other, s_nor + OD_STORE_MARK_PAGE_SIZE);
        od_flash_store_mount();
        CHECK(od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_UNADOPTED);
    }
    od_store_mark_encode(&mark, s_nor + OD_STORE_MARK_PAGE_SIZE);
    for (unsigned failed = 0u; failed < 2u; ++failed) {
        s_fail_read = failed ? OD_STORE_MARK_PAGE_SIZE : UINT32_MAX;
        od_flash_store_mount();
        CHECK(od_store_adopt_app_legacy_mark(false) ==
              (failed ? OD_LEGACY_MARK_UNREADABLE : OD_LEGACY_MARK_ADOPTED));
        s_sealed = false;
        /* A claimed display outside the owner's session, read over LAN. */
        s_claimed = true;
        rp.origin = OD_ORIGIN_LAN_PLAIN;
        EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4a, RESP_AUTH_REQUIRED);
        EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_OK, 0, 0x49, RESP_AUTH_REQUIRED);
        index = 0xffu;
        EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_OK, 0, 0x49, RESP_AUTH_REQUIRED);
        index = 3u;
        /* Its owner over TLS. */
        rp.origin = OD_ORIGIN_LAN_TLS;
        EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_OK, 0, 0x49, 3);
        EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4a, 3);
        CHECK(run(od_xfer_direct_start, &rp, empty) == OD_CMD_OK && od_store_storing());
        od_xfer_replace_active();
        rp.origin = OD_ORIGIN_BLE;
        /* An unclaimed display opens the armed slot. */
        s_claimed = false;
        EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4a, 3);
        CHECK(run(od_xfer_direct_start, &rp, empty) == OD_CMD_OK && od_store_storing());
        od_xfer_replace_active();
        s_claimed = true;
        for (unsigned pipe = 0u; pipe < 2u; ++pipe) {
            const uint8_t request[] = { PIPE_VERSION, 0u, 1u, 1u, 244u, 0u, 2u, 0u, 0u, 0u };
            s_sealed = true;
            CHECK(run(od_cmd_app_flash_preload, &rp, operand) == OD_CMD_OK);
            s_sealed = false;
            CHECK(run(pipe ? od_pipe_start : od_xfer_direct_start, &rp,
                      pipe ? od_span_make(request, sizeof request) : empty) == OD_CMD_NACK);
            CHECK(s_reply[2] == OD_ERR_STORE_FAILED && !od_store_storing());
            s_sealed = true;
            CHECK(run(od_cmd_app_flash_preload, &rp, operand) == OD_CMD_OK);
            CHECK(run(pipe ? od_pipe_start : od_xfer_direct_start, &rp,
                      pipe ? od_span_make(request, sizeof request) : empty) == OD_CMD_OK);
            CHECK(od_store_storing());
            od_xfer_replace_active();
        }
        CHECK(run(od_cmd_app_flash_erase, &rp, operand) == OD_CMD_OK);
        CHECK(s_reply[OD_SEC2_D2H_OVERHEAD + 2u] == index);
        index = 0xffu;
        CHECK(run(od_cmd_app_flash_erase, &rp, operand) == OD_CMD_OK);
        CHECK(s_reply[OD_SEC2_D2H_OVERHEAD + 2u] == index);
        index = 3u;
    }
#endif
    return OD_CHECK_REPORT("flash commands");
}
