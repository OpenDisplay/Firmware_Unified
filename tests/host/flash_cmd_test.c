/* Slot-command replies over the raw store and each target's flash hooks. */
#include "od_cmd_test_ctx.h"
#include "od_check.h"

#include <string.h>

#include "od_cmd_app.h"
#include "od_flash_app.h"
#include "od_flash_nor.h"
#include "od_hal_time.h"
#include "od_imgstore.h"
#include "od_reply.h"
#include "od_store.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#if OD_TEST_NORDIC
#include "od_boot_render_gate.h"
#include "od_cmd_flash.h"
#include "od_display.h"
#include "od_epd_spi.h"
#include "od_log.h"
#include "od_watchdog_app.h"
#include "od_zephyr_compat.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "opendisplay_ble.h"
#include "opendisplay_display.h"
#include "opendisplay_config_parser.h"
#include "opendisplay_touch.h"
#endif

#define STORE_BYTES (33u * OD_NOR_SECTOR_SIZE)

static uint8_t s_nor[STORE_BYTES];
static bool s_awake;
static uint32_t s_fail_read = UINT32_MAX;
static unsigned s_wakes, s_sleeps;
static uint8_t s_reply[3u + 32u * 6u];
static uint16_t s_reply_len;
static unsigned s_reply_calls;
static od_txq_status_t s_reply_status = OD_TXQ_OK;

od_txq_status_t od_reply(od_tx_reservation_t *r, const od_reply_t *rp,
                         const uint8_t *frame, uint16_t len)
{
    (void)r;
    (void)rp;
    ++s_reply_calls;
    s_reply_len = len;
    CHECK(len <= sizeof s_reply);
    if (len <= sizeof s_reply) {
        memcpy(s_reply, frame, len);
    }
    return s_reply_status;
}

bool od_flash_nor_init(const od_hal_spi_pins_t *pins, od_flash_nor_info_t *out)
{
    (void)pins;
    *out = (od_flash_nor_info_t){ .size_bytes = STORE_BYTES, .present = true };
    s_awake = true;
    return true;
}

void od_flash_nor_deinit(void) { s_awake = false; }

bool od_flash_nor_read(uint32_t addr, uint8_t *dst, uint32_t len)
{
    if (!s_awake || addr == s_fail_read || addr >= sizeof s_nor || len > sizeof s_nor - addr) {
        return false;
    }
    memcpy(dst, &s_nor[addr], len);
    return true;
}

bool od_flash_nor_erase_sector_sync(uint32_t addr, uint32_t timeout_ms)
{
    (void)timeout_ms;
    if (!s_awake || addr >= sizeof s_nor || addr % OD_NOR_SECTOR_SIZE != 0u) {
        return false;
    }
    memset(&s_nor[addr], 0xFF, OD_NOR_SECTOR_SIZE);
    return true;
}

bool od_flash_nor_program_page_sync(uint32_t addr, const uint8_t *src, uint32_t len,
                                    uint32_t timeout_ms)
{
    (void)timeout_ms;
    if (!s_awake || addr >= sizeof s_nor || len > OD_NOR_PAGE_SIZE - addr % OD_NOR_PAGE_SIZE) {
        return false;
    }
    for (uint32_t i = 0u; i < len; ++i) {
        s_nor[addr + i] &= src[i];
    }
    return true;
}

void _od_log(int level, const char *fmt, ...) { (void)level; (void)fmt; }

#if OD_TEST_NORDIC
static const struct od_config s_cfg = {
    .loaded = true,
    .display_count = 1,
    .displays = {{ .pixel_width = 8u, .pixel_height = 2u, .color_scheme = OD_COLOR_SCHEME_MONO }},
};
static const uint8_t s_frame[] = { 0xA5, 0x27 };
static bool s_panel_active, s_panel_write_fail;
static unsigned s_refreshes;

const struct od_config *opendisplay_get_global_config(void) { return &s_cfg; }
int od_hal_spi_open(const od_hal_spi_pins_t *pins) { (void)pins; return OD_HAL_SPI_OK; }
void od_hal_spi_close(void) { }
int od_hal_spi_xfer(const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
    (void)rx;
    CHECK(tx_len == 1u && rx_len == 0u);
    CHECK(*tx == 0xABu || *tx == 0xB9u);
    s_awake = *tx == 0xABu;
    s_wakes += s_awake;
    s_sleeps += !s_awake;
    return OD_HAL_SPI_OK;
}
void od_hal_delay_us(uint32_t us) { (void)us; }
void od_msleep(int32_t ms) { (void)ms; }
bool od_boot_render_gate_busy(void) { return false; }
bool od_display_needs_migration(void) { return false; }
bool od_display_active(void) { return s_panel_active; }
od_display_rc_t od_display_begin_full(const od_color_geometry_t *geometry)
{
    CHECK(geometry->total_bytes == sizeof s_frame);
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
void od_epd_spi_deinit(void) { }
bool od_epd_spi_faulted(void) { return false; }
bool od_epd_spi_fault_reset(void) { return true; }
void opendisplay_touch_resume_after_refresh(void) { }
void od_watchdog_app_phase(uint8_t phase) { (void)phase; }
bool od_watchdog_app_safe_mode(void) { return false; }
bool od_xfer_active(void) { return false; }
uint16_t od_txq_depth(void) { return 0u; }
void od_xfer_note_refresh_stored(void) { }
void od_xfer_app_note_start_error(uint8_t error) { (void)error; }
const struct SecurityConfig *od_get_parsed_security(void) { return NULL; }
od_display_rc_t od_display_boot(const struct od_config *cfg, const struct SecurityConfig *sec,
                                const struct od_boot_bufs *bufs)
{
    (void)cfg;
    (void)sec;
    (void)bufs;
    CHECK(false);
    return OD_DISPLAY_OK;
}
#else
/* BG22's actual display and upload path is exercised by silabs_slot_draw. */
bool od_display_from_slot_arm(uint8_t index)
{
    return index == 5u;
}
#endif

#define EXPECT(handler, body, result, ...)                                      \
    do {                                                                        \
        const uint8_t expected[] = { __VA_ARGS__ };                              \
        s_reply_calls = 0u;                                                      \
        CHECK(handler(&ctx, body) == (result));                                  \
        CHECK(s_reply_calls == 1u && s_reply_len == sizeof expected &&           \
              memcmp(s_reply, expected, sizeof expected) == 0);                  \
    } while (0)

int main(void)
{
    const od_reply_t rp = { 0 };
    od_cmd_ctx_t ctx = od_test_cmd_ctx(rp, NULL, 0u, false);
    uint8_t index = 3u;
    const od_span_t operand = od_span_make(&index, 1u);
    const od_span_t empty = od_span_make(NULL, 0u);
    const od_span_t invalid = od_span_make(NULL, 1u);
    uint8_t consumed = 0u;

    memset(s_nor, 0xFF, sizeof s_nor);
#if OD_TEST_NORDIC
    od_flash_store_mount();
#else
    const od_hal_spi_pins_t pins = { 0 };
    CHECK(od_imgstore_mount(&pins, 0u, 2u));
#endif
    CHECK(od_store_status()->slot_count == 32u);

    CASE("mounted INFO and full LIST ignore trailing bytes");
    EXPECT(od_cmd_app_flash_info, operand, OD_CMD_OK, 0, 0x47, 1, 32, 0, 0x10, 0, 0, 0, 0x10, 2, 0);
    CHECK(od_cmd_app_flash_list(&ctx, empty) == OD_CMD_OK && s_reply_len == sizeof s_reply);
    CHECK(s_reply[0] == 0 && s_reply[1] == 0x48 && s_reply[2] == 32u);
    for (uint8_t i = 0; i < 32u; ++i) {
        const uint8_t record[] = { i, 0xFF, 0, 0, 0, 0 };
        CHECK(memcmp(&s_reply[3u + i * sizeof record], record, sizeof record) == 0);
    }
    uint8_t full_list[sizeof s_reply];
    memcpy(full_list, s_reply, sizeof full_list);
    index = 32u;
    CHECK(od_cmd_app_flash_list(&ctx, operand) == OD_CMD_OK);
    CHECK(s_reply_len == sizeof full_list && memcmp(s_reply, full_list, sizeof full_list) == 0);
    s_fail_read = 2u * OD_NOR_SECTOR_SIZE;
    EXPECT(od_cmd_app_flash_list, operand, OD_CMD_OK, 0, 0x48, 1, 0, 0xFF, 0, 0, 0, 0);
    s_fail_read = UINT32_MAX;

    CASE("short or invalid operands, invalid index, and erase-all");
    EXPECT(od_cmd_app_flash_erase, empty, OD_CMD_NACK, 0xFF, 0x49);
    EXPECT(od_cmd_app_flash_preload, empty, OD_CMD_NACK, 0xFF, 0x4A);
    EXPECT(od_cmd_app_flash_display, empty, OD_CMD_NACK, 0xFF, 0x4B);
    EXPECT(od_cmd_app_flash_erase, invalid, OD_CMD_NACK, 0xFF, 0x49);
    EXPECT(od_cmd_app_flash_preload, invalid, OD_CMD_NACK, 0xFF, 0x4A);
    EXPECT(od_cmd_app_flash_display, invalid, OD_CMD_NACK, 0xFF, 0x4B);
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49, 32);
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_NACK, 0xFF, 0x4A);
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_NACK, 0xFF, 0x4B, 32);
    index = 0xFFu;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_OK, 0, 0x49, 0xFF);
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_NACK, 0xFF, 0x4A);
    index = 3u;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_OK, 0, 0x49, 3);

    CASE("LIST and ERASE refuse a stored upload without disturbing the transaction");
    od_flash_store_wake();
    CHECK(od_store_begin(3u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, 2u));
    const unsigned wakes = s_wakes, sleeps = s_sleeps;
    EXPECT(od_cmd_app_flash_info, empty, OD_CMD_OK, 0, 0x47, 1, 32, 0, 0x10, 0, 0, 0, 0x10, 2, 0);
    EXPECT(od_cmd_app_flash_list, empty, OD_CMD_NACK, 0xFF, 0x48);
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49, 3);
    index = 0xFFu;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49, 0xFF);
    CHECK(s_wakes == wakes && s_sleeps == sleeps && s_awake);
    od_store_abort();
    od_flash_store_sleep();
    CHECK(!od_store_storing());

    CASE("PRELOAD replaces the arm on success, preserves it on failure, and is consumed once");
    index = 2u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 2);
    index = 3u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 3);
    index = 0xFFu;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_NACK, 0xFF, 0x4A);
    CHECK(od_cmd_flash_take_arm(&consumed) && consumed == 3u);
    CHECK(!od_cmd_flash_take_arm(&consumed));

    CASE("DISPLAY preserves the armed slot for the next upload");
    const uint8_t frame[] = { 0xA5, 0x27 };
    od_flash_store_wake();
    CHECK(od_store_begin(5u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    CHECK(od_store_write(frame, sizeof frame) && od_store_finish(NULL));
    od_flash_store_sleep();
    CHECK(od_cmd_app_flash_list(&ctx, empty) == OD_CMD_OK && s_reply_len == sizeof s_reply);
    const uint8_t valid_record[] = { 5u, 0xFCu, 0x38u, 0xEFu, 0xA3u, 0x37u };
    CHECK(memcmp(&s_reply[3u + 5u * sizeof valid_record], valid_record, sizeof valid_record) == 0);
    index = 3u;
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_OK, 0, 0x4A, 3);
    index = 5u;
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
#if OD_TEST_NORDIC
    EXPECT(od_cmd_app_action_info, empty, OD_CMD_NACK, 0xFF, 0x4C);
    EXPECT(od_cmd_app_action_fire, empty, OD_CMD_NACK, 0xFF, 0x4D);
    CHECK(s_refreshes == 0u);
    opendisplay_display_service();
    CHECK(s_refreshes == 1u && !s_awake);
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_OK, 0, 0x4B, 5);
    s_panel_write_fail = true;
    opendisplay_display_service();
    CHECK(s_refreshes == 1u && !s_awake && !s_panel_active);
    od_color_geometry_t geometry;
    bool completed = false;
    CHECK(od_color_direct_geometry(OD_COLOR_SCHEME_MONO, 8u, 2u, &geometry) == OD_COLOR_OK);
    CHECK(od_xfer_app_begin_full(&geometry) && od_store_storing());
    CHECK(od_xfer_app_write(0u, od_span_make(frame, sizeof frame)) == sizeof frame);
    CHECK(od_xfer_app_refresh(0u, &completed) && completed && !od_store_storing());
    od_flash_store_wake();
    uint8_t stored[sizeof frame];
    CHECK(od_store_read(3u, 0u, stored, sizeof stored) && memcmp(stored, frame, sizeof frame) == 0);
    od_flash_store_sleep();
#else
    CHECK(od_cmd_flash_take_arm(&consumed) && consumed == 3u);
#endif

    CASE("unmounted INFO clears cached geometry");
    od_imgstore_unmount();
    CHECK(!od_store_status()->mounted && od_store_status()->slot_count == 32u);
    EXPECT(od_cmd_app_flash_info, empty, OD_CMD_OK, 0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    EXPECT(od_cmd_app_flash_list, empty, OD_CMD_NACK, 0xFF, 0x48);
    index = 3u;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49, 3);
    EXPECT(od_cmd_app_flash_preload, operand, OD_CMD_NACK, 0xFF, 0x4A);
    EXPECT(od_cmd_app_flash_display, operand, OD_CMD_NACK, 0xFF, 0x4B, 3);
    s_reply_status = OD_TXQ_GONE;
    EXPECT(od_cmd_app_flash_info, empty, OD_CMD_NACK, 0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);

    return OD_CHECK_REPORT("flash commands");
}
