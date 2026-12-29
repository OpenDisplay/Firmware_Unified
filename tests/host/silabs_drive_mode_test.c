#include "em_cmu.h"
#include "em_emu.h"
#include "em_gpio.h"
#include "em_system.h"
#include "drive_fixture.h"
#include "od_check.h"
#include "od_action_app.h"
#include "od_ble_claim_epd.h"
#include "od_boot_payload.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_epd_io_silabs.h"
#include "od_epd_lut.h"
#include "od_epd_shim.h"
#include "od_flash_app.h"
#include "od_hal_radio.h"
#include "od_hal_time.h"
#include "od_pipe.h"
#include "od_sec2_app.h"
#include "od_slideshow.h"
#include "od_store.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "opendisplay_ble.h"
#include "opendisplay_display.h"
#include "opendisplay_pipe.h"

static struct GlobalConfig config;
static unsigned setups, rail_ups;
static bool rail, rail_active_low;
static uint8_t reply[5];
static uint16_t reply_len;
static unsigned reply_count;
static uint8_t first_reply[5];
static unsigned fault_reset;
static int fault_command = -1, busy_command = -1;

enum { POWER_PIN = 7u, CONNECTION_TAG = 1u };

const struct GlobalConfig *opendisplay_get_global_config(void) { return &config; }
float EMU_TemperatureGet(void) { return 25.0f; }
void CMU_ClockEnable(CMU_Clock_TypeDef clock, bool enable) { (void)clock; (void)enable; }
bool claim_entropy(uint8_t *out, uint16_t len) { (void)out; (void)len; return false; }
uint64_t od_claim_app_now_ms(void) { return fx_bus_now(); }
bool od_epd_async_release_cs(void) { return true; }
uint32_t od_hal_uptime_ms(void) { return fx_bus_now(); }
void od_epd_io_silabs_delay_ms(uint32_t ms) { fx_clock_ms += ms; }

/* The production display also owns boot and claim screens. */
uint64_t SYSTEM_GetUnique(void) { return 0x0102030405060708ull; }
uint16_t opendisplay_ble_get_app_version(void) { return 0x0300u; }
uint8_t opendisplay_ble_get_app_version_patch(void) { return 0u; }
const char *od_boot_app_build_id(void) { return ""; }
void opendisplay_ble_set_connectable(bool connectable) { (void)connectable; }
static bool screen_due;     /* what a start after a brown-out goes by */
void opendisplay_ble_boot_screen_due(bool due) { screen_due = due; }
void opendisplay_ble_boot_screen_try(void) {}
uint8_t opendisplay_pipe_connection(void) { return 0u; }
uint32_t od_sec2_app_now_ms(void) { return fx_bus_now(); }
uint8_t od_sec2_app_dflags(void) { return 0u; }
const struct SecurityConfig *od_sec2_app_security(void) { return NULL; }
void od_sec2_app_uid(uint8_t uid[8]) { memset(uid, 0x11, 8u); }

static enum od_boot_key_state boot_key = OD_BOOT_KEY_NOT_SET;
enum od_boot_key_state od_boot_screen_key(uint8_t key[OD_BOOT_KEY_SIZE])
{
    memset(key, boot_key == OD_BOOT_KEY_SHOWN ? 0xA5 : 0, OD_BOOT_KEY_SIZE);
    return boot_key;
}

void GPIO_PinModeSet(GPIO_Port_TypeDef port, uint8_t pin, GPIO_Mode_TypeDef mode, unsigned out)
{
    (void)port;
    const bool on = (out != 0u) != rail_active_low;
    if (pin == POWER_PIN && mode == gpioModePushPull && rail != on) {
        rail = on;
        if (rail) {
            ++rail_ups;
        }
        fx_trace_line(rail ? "UP" : "DOWN");
    }
}

bool opendisplay_pipe_flush_before_refresh(uint32_t tag, uint32_t deadline)
{
    (void)tag;
    (void)deadline;
    (void)od_txq_process();
    CHECK(reply_count == 1u && reply[0] == RESP_ACK && reply[1] == RESP_DIRECT_WRITE_END_ACK);
    fx_trace_line("FLUSH");
    return true;
}

void opendisplay_pipe_abort_xfer_barrier(uint32_t tag) { (void)tag; }
void od_pipe_reset_state(void) { }
int od_cmd_flash_take_arm(const od_reply_t *owner) { (void)owner; return OD_FLASH_ARM_NONE; }
void od_cmd_flash_clear_arm(const od_reply_t *owner) { (void)owner; }
/* The slideshow believes that its picture is on the panel. */
static bool slot_on_panel;
void od_slideshow_note_refresh(bool slot, uint8_t index, uint32_t digest)
{ slot_on_panel = slot; (void)index; (void)digest; }

bool od_store_begin(uint8_t slot, uint16_t w, uint16_t h, uint8_t scheme,
                    uint8_t passes, uint32_t len)
{
    (void)slot; (void)w; (void)h; (void)scheme; (void)passes; (void)len;
    return false;
}
bool od_store_write(const uint8_t *data, uint32_t len) { (void)data; (void)len; return false; }
bool od_store_finish(uint32_t *digest) { (void)digest; return false; }
bool od_store_storing(void) { return false; }
void od_store_abort(void) { }
void od_flash_store_wake(void) { }
void od_flash_store_sleep(void) { }

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    return origin == OD_ORIGIN_BLE && tag == CONNECTION_TAG;
}

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag, const uint8_t *p, uint16_t n)
{
    CHECK(od_hal_radio_tag_is_live(origin, tag));
    CHECK(n <= sizeof reply);
    reply_len = n;
    if (n <= sizeof reply) {
        memcpy(reply, p, n);
        if (reply_count == 0u) {
            memcpy(first_reply, p, n);
        }
    }
    ++reply_count;
    return OD_RADIO_SENT;
}

void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{
    (void)rp;
    (void)len;
    (void)why;
    CHECK(false);
}

void od_epd_io_silabs_setup(uint8_t dc, uint8_t rst, uint8_t busy, uint8_t cs,
                           uint8_t mosi, uint8_t sck, uint32_t speed, bool idle_high)
{
    (void)dc; (void)rst; (void)busy; (void)cs; (void)mosi; (void)sck; (void)speed;
    CHECK(rail && idle_high);
    fx_bus_fault = false;
    ++setups;
    fx_trace_line("SETUP");
}

bool od_epd_io_silabs_set_cs2(uint8_t pin) { (void)pin; return false; }
bool od_epd_io_silabs_pin_valid(uint8_t pin) { return pin != UINT8_MAX; }
bool od_epd_io_silabs_pin(uint8_t pin, uint8_t level) { (void)pin; (void)level; return false; }
bool od_epd_io_silabs_cs_select(uint8_t which) { (void)which; return false; }
bool od_epd_io_silabs_read(uint8_t pin, uint8_t *out, uint8_t n)
{
    (void)pin; (void)out; (void)n;
    return false;
}

static bool busy_level(void) { return fx_bus_busy_read() != 0; }

static void bus_reset(uint32_t ms)
{
    fx_bus_reset(ms);
    fx_bus_fault = fx_reset_count == fault_reset;
}

enum { CLAIM_PLANE_BYTES = 9 * 9, WIDE_BYTES = 129 * 9, SCREEN_PLANE_BYTES = 25 * 200 };
static uint8_t claim_image[2 * SCREEN_PLANE_BYTES];
static bool recording_claim;

static void bus_data(const uint8_t *data, size_t n)
{
    if (recording_claim && fx_data_bytes + n <= sizeof claim_image)
        memcpy(claim_image + fx_data_bytes, data, n);
    fx_bus_data(data, n);
}

static void bus_cmd(uint8_t cmd)
{
    if (recording_claim && cmd == 0x26) {
        const struct DisplayConfig *d = &config.displays[0];
        CHECK(fx_data_bytes == d->pixel_width / 8u * d->pixel_height);
    }
    fx_bus_cmd(cmd);
    if (cmd == fault_command) {
        fx_bus_fault = true;
    }
    if (cmd == busy_command) {
        fx_busy_level = 0;
    }
}

const od_epd_io_t *od_epd_io_silabs(void)
{
    static const od_epd_io_t io = {
        .cmd = bus_cmd, .data = bus_data, .busy_level = busy_level,
        .reset = bus_reset, .delay_ms = fx_bus_delay,
        .faulted = fx_bus_faulted,
    };
    return &io;
}

static void mode(fx_cfg_t *c, uint8_t instance, uint8_t index, uint8_t passes, uint8_t policy)
{
    const uint8_t body[sizeof(struct DisplayModeHead) + 10u] = {
        [0] = instance, [1] = index, [14] = 0xFFu, [15] = passes,
        [16] = policy ? 40u : 0u, [17] = policy ? 50u : 0u, [18] = policy,
        [19] = 0xFFu, [20] = 0xFFu, [35] = 10u,
        [37] = 1, 0x24u + index, 0, OD_EPD_ESC_IMAGE, 1, 0x20, 0, OD_EPD_ESC_BUSY,
               0, OD_EPD_SEQ_END,
    };
    fx_cfg_ext(c, OD_PKT_DISPLAY_MODE, body, sizeof body);
}

static void lut_mode(fx_cfg_t *c, uint8_t index, uint8_t slot, uint8_t passes)
{
    const uint8_t body[sizeof(struct DisplayModeHead) + 10u] = {
        [1] = index, [14] = 0xFFu, [15] = passes, [19] = slot, [20] = 2u, [35] = 10u,
        [37] = 1, 0x32, 0, OD_EPD_ESC_LUT, 0, OD_EPD_ESC_IMAGE, 1, 0x20, 0, OD_EPD_SEQ_END,
    };
    fx_cfg_ext(c, OD_PKT_DISPLAY_MODE, body, sizeof body);
}

static od_cmd_result_t command(od_cmd_result_t (*handler)(const od_cmd_ctx_t *, od_span_t),
                               const uint8_t *body, uint16_t len)
{
    od_tx_reservation_t reservation;
    if (od_txq_reserve(2u, &reservation) != OD_TXQ_OK) {
        CHECK(false);
        return OD_CMD_NACK;
    }
    const od_reply_t owner = { .origin = OD_ORIGIN_BLE, .tag = CONNECTION_TAG };
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(owner, &reservation, len, false);

    reply_len = 0;
    reply_count = 0;
    const od_cmd_result_t result = handler(&ctx, od_span_make(body, len));
    od_txq_release(&reservation);
    (void)od_txq_process();
    return result;
}

od_cmd_result_t grouped_drive_write_start(const od_cmd_ctx_t *ctx, od_span_t body);

static od_cmd_result_t start(const uint8_t *body, uint16_t len)
{
    return command(od_cmd_app_drive_write_start, body, len);
}

static const uint8_t pixels[] = { 0xa5, 0x33, 0x22, 0x11 };
static const uint8_t end_etag[] = { 0, 1, 2, 3, 4 };
static const uint8_t one_pass[] = { 0, 0, 0, 0, 0 };
static const uint8_t two_passes[] = { 3, 0, 0, 0, 0 };
static const uint8_t compressed_start[] = {
    3, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 8, 0, 0, 0,
    0x18, 0x95, 0x63, 0x64, 0x62, 0x66, 0x61, 0x65, 0x63, 0xe7, 0, 0, 0, 0x80, 0, 0x25,
};

static void clear_faults(void)
{
    fx_bus_clear();
    fx_busy_level = 1;
    fault_reset = 0u;
    fault_command = busy_command = -1;
}

static void check_completion(uint8_t status, uint8_t opcode)
{
    CHECK(reply_count == 2u && reply_len == 2u);
    CHECK(first_reply[0] == RESP_ACK && first_reply[1] == RESP_DIRECT_WRITE_END_ACK);
    CHECK(reply[0] == status && reply[1] == opcode);
    CHECK(!rail && !od_xfer_active());
}

static void check_aborted(void)
{
    CHECK(!rail && !od_xfer_active());
    CHECK(od_xfer_app_displayed_etag() == 0u);
    CHECK(!od_epd_shim_write(pixels, sizeof pixels));
}

static void check_start_error(uint8_t error, uint8_t mode_used)
{
    CHECK(reply_count == 1u && reply_len == 4u);
    CHECK(memcmp(reply, (uint8_t[]){ RESP_NACK, RESP_DRIVE_WRITE_START, error, mode_used }, 4u) == 0);
    check_aborted();
}

static void test_start_failures(void)
{
    CASE("a wrong compressed size releases the already-started pass and sleeps once");
    clear_faults();
    CHECK(start((uint8_t[]){ 0, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 8, 0, 0, 0 }, 9u)
          == OD_CMD_NACK);
    check_start_error(OD_ERR_DRIVE_BAD_SIZE, 0u);
    CHECK(fx_reset_count == 1u && fx_cmd_count == 2u && fx_data_bytes == 0u);
    CHECK(strcmp(fx_trace, "UP\nSETUP\nR 10\nC 24\nC 10\nDOWN\n") == 0);
    CHECK(!opendisplay_display_config_busy());

    CASE("pass-0 BUSY is a bring-up refusal and sleep runs once");
    clear_faults();
    fx_busy_level = 0;
    od_xfer_app_set_displayed_etag(7u);
    CHECK(start(one_pass, sizeof one_pass) == OD_CMD_NACK);
    check_start_error(OD_ERR_DRIVE_PANEL_BUSY, 0u);
    CHECK(fx_reset_count == 1u && fx_cmd_count == 1u && strstr(fx_trace, "C 10\nDOWN\n"));

    CASE("START bus fault on the first reset preserves the requested substitution mode");
    clear_faults();
    fault_reset = 1u;
    CHECK(start((uint8_t[]){ 1, 0, 0, 0, 0 }, 5u) == OD_CMD_NACK);
    check_start_error(OD_ERR_DRIVE_RUNTIME, 1u);
    CHECK(fx_reset_count == 1u && fx_cmd_count == 0u && fx_data_bytes == 0u);

    CASE("START inline inflate reaches a BUSY intermediate refresh and never starts pass 1");
    clear_faults();
    busy_command = 0x20;
    CHECK(start(compressed_start, sizeof compressed_start) == OD_CMD_NACK);
    check_start_error(OD_ERR_DRIVE_RUNTIME, 3u);
    CHECK(fx_reset_count == 1u && fx_data_bytes == sizeof pixels);
    CHECK(strstr(fx_trace, "C 10\nDOWN\n"));

    CASE("START inline inflate reaches a fault in deferred pass 1 bring-up");
    clear_faults();
    fault_reset = 2u;
    CHECK(start(compressed_start, sizeof compressed_start) == OD_CMD_NACK);
    check_start_error(OD_ERR_DRIVE_RUNTIME, 3u);
    CHECK(fx_reset_count == 2u && fx_data_bytes == sizeof pixels && fx_cmd_count == 2u);

    CASE("uncompressed inline START data faults while advancing to pass 1");
    clear_faults();
    fault_reset = 2u;
    const uint8_t raw_start[] = { 3, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
    CHECK(start(raw_start, sizeof raw_start) == OD_CMD_NACK);
    check_start_error(OD_ERR_DRIVE_RUNTIME, 3u);
    CHECK(fx_reset_count == 2u && fx_data_bytes == sizeof pixels && fx_cmd_count == 2u);

    CASE("the same deferred pass 1 fault from DATA uses FF 71");
    clear_faults();
    fault_reset = 2u;
    CHECK(start(two_passes, sizeof two_passes) == OD_CMD_OK);
    CHECK(command(od_xfer_data, pixels, sizeof pixels) == OD_CMD_NACK);
    CHECK(reply_count == 1u && reply_len == 2u && reply[0] == RESP_NACK &&
          reply[1] == RESP_DIRECT_WRITE_DATA_ACK);
    CHECK(fx_reset_count == 2u && fx_data_bytes == sizeof pixels && fx_cmd_count == 2u);
    check_aborted();

    CASE("a missing later LUT reached during compressed START is a runtime fault");
    clear_faults();
    uint8_t start_lut[sizeof compressed_start];
    memcpy(start_lut, compressed_start, sizeof start_lut);
    start_lut[0] = 5u;
    CHECK(start(start_lut, sizeof start_lut) == OD_CMD_NACK);
    check_start_error(OD_ERR_DRIVE_RUNTIME, 5u);
    CHECK(fx_reset_count == 2u && fx_data_bytes == 8u + sizeof pixels);
    CHECK(strstr(fx_trace, "C 20\nR 10\nC 32\nC 10\nDOWN\n"));
}

static void test_end_failures(void)
{
    CASE("drive END ACK is flushed before a tail fault, which reports FF 72");
    clear_faults();
    CHECK(start(one_pass, sizeof one_pass) == OD_CMD_OK);
    CHECK(command(od_xfer_data, pixels, sizeof pixels) == OD_CMD_OK);
    fault_command = 0x20;
    CHECK(command(od_xfer_end, end_etag, sizeof end_etag) == OD_CMD_NACK);
    check_completion(RESP_NACK, RESP_DIRECT_WRITE_END_ACK);
    CHECK(strstr(fx_trace, "FLUSH\nC 20\nDOWN\n"));
    check_aborted();

    CASE("drive END without a paused shim pass sends FF 72 after its ACK");
    clear_faults();
    CHECK(start(one_pass, sizeof one_pass) == OD_CMD_OK);
    CHECK(command(od_xfer_data, pixels, sizeof pixels) == OD_CMD_OK);
    /* Drop the panel-side pass without running the transfer's normal DATA abort. */
    fx_bus_fault = true;
    CHECK(!od_epd_shim_write(pixels, sizeof pixels));
    CHECK(rail && od_xfer_active());
    CHECK(command(od_xfer_end, end_etag, sizeof end_etag) == OD_CMD_NACK);
    check_completion(RESP_NACK, RESP_DIRECT_WRITE_END_ACK);
    CHECK(strstr(fx_trace, "FLUSH\nDOWN\n") && fx_cmd_count == 1u);
    check_aborted();

    CASE("drive END ACK is flushed before a final BUSY timeout, which reports 00 74");
    clear_faults();
    CHECK(start(one_pass, sizeof one_pass) == OD_CMD_OK);
    CHECK(command(od_xfer_data, pixels, sizeof pixels) == OD_CMD_OK);
    busy_command = 0x20;
    CHECK(command(od_xfer_end, end_etag, sizeof end_etag) == OD_CMD_OK);
    check_completion(RESP_ACK, RESP_DIRECT_WRITE_REFRESH_TIMEOUT);
    CHECK(strstr(fx_trace, "FLUSH\nC 20\n") && strstr(fx_trace, "C 10\nDOWN\n"));
    check_aborted();

    CASE("Direct END preserves its 00 74 completion on the same tail fault");
    clear_faults();
    CHECK(command(od_xfer_direct_start, NULL, 0u) == OD_CMD_OK);
    CHECK(command(od_xfer_data, pixels, sizeof pixels) == OD_CMD_OK);
    fault_command = 0x20;
    CHECK(command(od_xfer_end, end_etag, sizeof end_etag) == OD_CMD_OK);
    check_completion(RESP_ACK, RESP_DIRECT_WRITE_REFRESH_TIMEOUT);
    CHECK(strstr(fx_trace, "FLUSH\nC 20\nDOWN\n"));
    check_aborted();

    CASE("a new unclaimed multipass write runs both passes and commits its END etag");
    clear_faults();
    CHECK(start(compressed_start, sizeof compressed_start) == OD_CMD_OK);
    CHECK(!od_claim_app_draw(OD_SETUP_SCREEN_CODE, 1));
    struct od_bc_snapshot snapshot = {0};
    od_claim_app_panel_snapshot(&snapshot);
    CHECK(snapshot.busy && !snapshot.drawable && rail);
    CHECK(command(od_xfer_end, end_etag, sizeof end_etag) == OD_CMD_OK);
    check_completion(RESP_ACK, RESP_DIRECT_WRITE_REFRESH_SUCCESS);
    CHECK(fx_reset_count == 2u && fx_data_bytes == 2u * sizeof pixels);
    CHECK(od_xfer_app_displayed_etag() == 0x01020304u);
}

static void test_lut_preflight(void)
{
    fx_cfg_t c;
    const uint8_t panel[sizeof(struct DisplayPanelHead) + OD_PANEL_EXT_V1_LEN] = {
        [2] = 1u,
        [sizeof(struct DisplayPanelHead) + OD_PANEL_EXT_VERSION] = 1u,
        [sizeof(struct DisplayPanelHead) + OD_PANEL_EXT_FAMILY] = OD_LUT_FAMILY_JD_BWRY,
    };
    uint8_t short_lut[] = { 0, 1, 0, 0, 1, 2, 3, 4, 5, 6 };
    const uint16_t crc = od_lut_crc16(0xFFFFu, &short_lut[4], 6u);
    short_lut[2] = (uint8_t)crc;
    short_lut[3] = (uint8_t)(crc >> 8);
    fx_cfg_begin(&c, OD_CONFIG_VERSION);
    fx_cfg_legacy_head(&c, &config.displays[0]);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, panel, sizeof panel);
    mode(&c, 0, 0, 1, OD_DRIVE_TEMP_ADVISORY);
    lut_mode(&c, 4, 1, 1);
    lut_mode(&c, 5, 2, 1);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_LUT, short_lut, sizeof short_lut);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);

    CASE("a valid CRC on a six-byte JD_BWRY LUT still gives NO_CONFIG before pass 0");
    clear_faults();
    CHECK(start((uint8_t[]){ 4, 0, 0, 0, 0 }, 5u) == OD_CMD_NACK);
    check_start_error(OD_ERR_DRIVE_NO_CONFIG, 4u);
    CHECK(fx_reset_count == 0u && fx_cmd_count == 0u);

    CASE("a missing JD_BWRY LUT is still a family preflight refusal");
    clear_faults();
    CHECK(start((uint8_t[]){ 5, 0, 0, 0, 0 }, 5u) == OD_CMD_NACK);
    check_start_error(OD_ERR_DRIVE_SEQ_UNSUPPORTED, 5u);
    CHECK(fx_reset_count == 0u && fx_cmd_count == 0u);

    CASE("BG22 refuses INLINE_LUT before binding the panel");
    clear_faults();
    CHECK(start((uint8_t[]){ 4, 0, DRIVE_WRITE_FLAG_INLINE_LUT, 0, 0, 6, 0 }, 7u) == OD_CMD_NACK);
    check_start_error(OD_ERR_DRIVE_UNSUPPORTED, 4u);
    CHECK(fx_trace_n == 0u);
}

static void test_lut_encoding_match(void)
{
    fx_cfg_t cfg;
    const struct DisplayPanelHead panel = {
        .panel_flags = OD_PANEL_FLAG_BUSY_USABLE | OD_PANEL_FLAG_LUT_SUPPORTED,
        .busy_idle_level = 1u,
    };
    uint8_t compressed[] = {
        0, OD_LUT_SLOT_COMPRESSED, 0, 0, 0x63, 0x60, 0x64, 0x62, 0x66, 0x61, 0x65, 0x03, 0,
    };
    uint8_t plain[] = { 0, 0, 0, 0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
    const size_t header = sizeof(struct DisplayLutHead);
    const uint16_t compressed_crc = od_lut_crc16(0xFFFFu, compressed + header,
                                                  sizeof compressed - header);
    const uint16_t plain_crc = od_lut_crc16(0xFFFFu, plain + header, sizeof plain - header);
    const uint8_t drive[] = { 1, 0, 0, 0, 0 };
    compressed[2] = (uint8_t)compressed_crc;
    compressed[3] = (uint8_t)(compressed_crc >> 8);
    plain[2] = (uint8_t)plain_crc;
    plain[3] = (uint8_t)(plain_crc >> 8);

    fx_cfg_begin(&cfg, OD_CONFIG_VERSION);
    fx_cfg_legacy_head(&cfg, &config.displays[0]);
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_PANEL, &panel, sizeof panel);
    mode(&cfg, 0, 0, 1, OD_DRIVE_TEMP_ADVISORY);
    lut_mode(&cfg, 1, 0, 1);
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_LUT, compressed, sizeof compressed);
    fx_cfg_t compressed_only = cfg;
    fx_cfg_finish(&compressed_only);
    fx_cfg_store(&compressed_only);

    CASE("BG22 live drive refuses a compressed-only slot without sending waveform bytes");
    clear_faults();
    CHECK(start(drive, sizeof drive) == OD_CMD_NACK);
    check_start_error(OD_ERR_DRIVE_RUNTIME, 1u);
    CHECK(fx_cmd_count == 1u && fx_data_bytes == 0u);

    CASE("BG22 live drive sends the later exact plain slot");
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_LUT, plain, sizeof plain);
    fx_cfg_finish(&cfg);
    fx_cfg_store(&cfg);
    clear_faults();
    CHECK(start(drive, sizeof drive) == OD_CMD_OK);
    CHECK(fx_data_bytes == sizeof plain - header);
    CHECK(strstr(fx_trace, "C 32\nD 11 22 33 44 55 66 77\n") != NULL);
    CHECK(command(od_xfer_data, pixels, sizeof pixels) == OD_CMD_OK);
    CHECK(command(od_xfer_end, end_etag, sizeof end_etag) == OD_CMD_OK);
    check_completion(RESP_ACK, RESP_DIRECT_WRITE_REFRESH_SUCCESS);
}

static void claim_panel(uint8_t scheme, bool slices, uint16_t fixed_ms)
{
    fx_cfg_t c;
    uint8_t panel[] = {
        0, OD_PANEL_FLAG_BUSY_USABLE, 1, 100, 0, 0, 0, 2, 0, 3, 1, 1, 4,
        1, 0x10, 0, OD_EPD_SEQ_END,
    };
    if (scheme == OD_COLOR_SCHEME_GRAY4) panel[1] |= OD_PANEL_FLAG_GRAY4_MAP;
    if (fixed_ms) {
        panel[1] = 0;
        panel[5] = (uint8_t)fixed_ms;
        panel[6] = (uint8_t)(fixed_ms >> 8);
    }
    config.displays[0] = fx_display(0, 72, 9, scheme);
    if (scheme == OD_COLOR_SCHEME_MONO) {
        config.displays[0].frame_scan = OD_FRAME_SCAN_MIRROR_X;
        config.displays[0].plane_invert = OD_PLANE_INVERT_0;
    }
    fx_cfg_begin(&c, OD_CONFIG_VERSION);
    fx_cfg_legacy_head(&c, &config.displays[0]);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, panel, sizeof panel);
    if (slices) {
        const uint8_t halves[sizeof(struct DisplayModeHead) + 18u] = {
            [14] = 0xFF, [15] = 1, [19] = 0xFF, [20] = 0xFF, [35] = 18,
            [37] = 1, 0x24, 0, OD_EPD_ESC_IMAGE_SLICE, 0, 2,
                   1, 0x26, 0, OD_EPD_ESC_IMAGE_SLICE, 1, 2,
                   1, 0x20, 0, OD_EPD_ESC_BUSY, 0, OD_EPD_SEQ_END,
        };
        fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, halves, sizeof halves);
    } else if (scheme == OD_COLOR_SCHEME_MONO || scheme == OD_COLOR_SCHEME_BWRY) {
        mode(&c, 0, 0, 1, 0);
    } else {
        const uint8_t two_planes[sizeof(struct DisplayModeHead) + 14u] = {
            [14] = 0xFF, [15] = 1, [19] = 0xFF, [20] = 0xFF, [35] = 14,
            [37] = 1, 0x24, 0, OD_EPD_ESC_IMAGE, 1, 0x26, 0, OD_EPD_ESC_IMAGE,
                   1, 0x20, 0, OD_EPD_ESC_BUSY, 0, OD_EPD_SEQ_END,
        };
        fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, two_planes, sizeof two_planes);
    }
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
}

static void claim_draw(uint64_t generation, enum od_bc_panel_job job, bool cancel)
{
    clear_faults();
    struct od_bc_snapshot snapshot = {0};
    od_claim_app_panel_snapshot(&snapshot);
    CHECK(snapshot.drawable && !rail);
    recording_claim = true;
    busy_command = 0x20;
    const uint32_t started = fx_clock_ms;
    slot_on_panel = true;
    CHECK(od_claim_app_panel_start(generation, job, job == OD_BC_CODE ? 1 : 0, fx_clock_ms + 10000));
    CHECK(!slot_on_panel);
    bool ok = false, done = false;
    uint64_t at;
    CHECK(rail && fx_clock_ms == started && !fx_cmd_count && !fx_reset_count);
    fx_clock_ms += 799;
    CHECK(!od_claim_app_panel_poll(generation, job, &ok, &at));
    CHECK(!fx_cmd_count && !fx_reset_count && !strcmp(fx_trace, "UP\n"));
    const struct DisplayConfig *d = &config.displays[0];
    for (unsigned i = 0; i < 2000 && !done && fx_busy_level; ++i) {
        unsigned bytes = fx_data_bytes;
        ++fx_clock_ms;
        done = od_claim_app_panel_poll(generation, job, &ok, &at);
        CHECK(fx_data_bytes - bytes <= (d->pixel_width + 7u) / 8u);
    }
    CHECK(!done && rail && !fx_busy_level && strstr(fx_trace, "C 20\n"));
    od_color_geometry_t geometry;
    CHECK(od_color_display_geometry(d, d->color_scheme, &geometry) == OD_COLOR_OK);
    CHECK(fx_data_bytes == geometry.total_bytes);
    CHECK((strstr(fx_trace, "C 26\n") != NULL) == (geometry.part_count == 2));
    if (cancel) {
        CHECK(!od_claim_app_panel_drain(generation - 1, job, true));
        CHECK(!od_claim_app_panel_drain(generation, job, true) && rail);
        fx_busy_level = 1;
        CHECK(od_claim_app_panel_drain(generation, job, true));
    } else {
        fx_busy_level = 1;
        for (unsigned i = 0; i < 100 && !done; ++i) {
            ++fx_clock_ms;
            done = od_claim_app_panel_poll(generation, job, &ok, &at);
        }
        CHECK(done && ok && at == fx_clock_ms);
        CHECK(od_claim_app_panel_drain(generation, job, false));
    }
    recording_claim = false;
    struct od_boot_bufs bufs;
    bool busy, native;
    od_claim_app_screen(&bufs, &busy, &native);
    CHECK(!rail && !busy && !native && bufs.row_len == 256);
    CHECK(memcmp(bufs.row, (uint8_t[256]){0}, 256) == 0);
}

static void test_claim_screen(void)
{
    CASE("mirrored inverted clear, cancel during code refresh");
    claim_panel(OD_COLOR_SCHEME_MONO, false, 0);
    claim_draw(1, OD_BC_CLEAR, false);
    CHECK(od_config_store_crc32(claim_image, CLAIM_PLANE_BYTES) == 0x9be58bd8);
    claim_draw(2, OD_BC_CODE, true);
    CHECK(screen_due);
    CHECK(od_config_store_crc32(claim_image, CLAIM_PLANE_BYTES) == 0x268a619a);

    CASE("Gray4 maps black to 10 and white to 01, low plane first");
    claim_panel(OD_COLOR_SCHEME_GRAY4, false, 0);
    claim_draw(4, OD_BC_CODE, false);
    CHECK(od_config_store_crc32(claim_image, CLAIM_PLANE_BYTES) == 0x2939a458);
    CHECK(od_config_store_crc32(claim_image + CLAIM_PLANE_BYTES, CLAIM_PLANE_BYTES) == 0x0d86e576);

    CASE("the spot plane is blank after the black digits");
    claim_panel(OD_COLOR_SCHEME_BWR, false, 0);
    claim_draw(5, OD_BC_CODE, false);
    CHECK(od_config_store_crc32(claim_image, CLAIM_PLANE_BYTES) == 0x2939a458);
    CHECK(memcmp(claim_image + CLAIM_PLANE_BYTES, (uint8_t[CLAIM_PLANE_BYTES]){0}, CLAIM_PLANE_BYTES) == 0);

    CASE("vertical mirroring reverses whole rows on both setup and claim");
    claim_panel(OD_COLOR_SCHEME_MONO, false, 0);
    struct DisplayConfig *d = &config.displays[0];
    d->frame_scan |= OD_FRAME_SCAN_MIRROR_Y;
    claim_draw(6, OD_BC_CODE, false);
    uint8_t expected[CLAIM_PLANE_BYTES];
    for (unsigned y = 0; y < 9; ++y)
        memcpy(expected + 9 * y, claim_image + 9 * (8 - y), 9);
    CHECK(od_config_store_crc32(expected, sizeof expected) == 0x268a619a);
    d->frame_scan = OD_FRAME_SCAN_MIRROR_X;
    clear_faults();
    recording_claim = true;
    CHECK(od_claim_app_draw(OD_SETUP_SCREEN_CODE, 1));
    recording_claim = false;
    CHECK(fx_data_bytes == sizeof expected && !memcmp(expected, claim_image, sizeof expected));
}

static void test_claim_restore(void)
{
    static const uint8_t schemes[] = {
        OD_COLOR_SCHEME_MONO, OD_COLOR_SCHEME_GRAY4, OD_COLOR_SCHEME_BWR,
    };
    static uint8_t boot[2][sizeof claim_image];

    CASE("a claim ends with the boot screen, the key included");
    for (unsigned i = 0; i < 2 * sizeof schemes; ++i) {
        claim_panel(schemes[i / 2], false, 0);
        config.displays[0].pixel_width = config.displays[0].pixel_height = 200;
        const unsigned bytes = (i < 2 ? 1 : 2) * SCREEN_PLANE_BYTES;
        boot_key = i & 1 ? OD_BOOT_KEY_SHOWN : OD_BOOT_KEY_NOT_SET;
        claim_draw(20 + 2 * i, OD_BC_CODE, false);
        CHECK(screen_due);
        clear_faults();
        recording_claim = true;
        opendisplay_display_boot_apply();
        recording_claim = false;
        CHECK(fx_data_bytes == bytes && !screen_due);
        memcpy(boot[i & 1], claim_image, bytes);
        claim_draw(21 + 2 * i, OD_BC_CODE, true);
        CHECK(screen_due && memcmp(boot[i & 1], claim_image, bytes));
        claim_draw(22 + 2 * i, OD_BC_RESTORE, false);
        CHECK(!screen_due && !memcmp(boot[i & 1], claim_image, bytes));
        if (i & 1) CHECK(memcmp(boot[0], boot[1], bytes));
    }
    boot_key = OD_BOOT_KEY_NOT_SET;

    CASE("or white where the QR does not fit");
    uint8_t white[CLAIM_PLANE_BYTES];
    claim_panel(OD_COLOR_SCHEME_MONO, false, 0);
    claim_draw(40, OD_BC_CLEAR, false);
    memcpy(white, claim_image, sizeof white);
    claim_draw(41, OD_BC_CODE, false);
    CHECK(memcmp(white, claim_image, sizeof white));
    claim_draw(42, OD_BC_RESTORE, false);
    CHECK(!screen_due && !memcmp(white, claim_image, sizeof white));
}

static void test_wide_screen(void)
{
    CASE("a 129-byte mono row is inverted for both setup and claim");
    claim_panel(OD_COLOR_SCHEME_MONO, false, 0);
    struct DisplayConfig *d = &config.displays[0];
    d->pixel_width = 1032;
    d->frame_scan = 0;
    clear_faults();
    recording_claim = true;
    CHECK(od_claim_app_draw(OD_SETUP_SCREEN_CODE, 1));
    recording_claim = false;
    CHECK(fx_data_bytes == WIDE_BYTES && od_config_store_crc32(claim_image, WIDE_BYTES) == 0x4fe0c0e7);
    memset(claim_image, 0, sizeof claim_image);
    claim_draw(7, OD_BC_CODE, false);
    CHECK(od_config_store_crc32(claim_image, WIDE_BYTES) == 0x4fe0c0e7);

    CASE("the unused six bits of a mirrored 66-pixel row are inverted from zero");
    d->pixel_width = 66;
    d->frame_scan = OD_FRAME_SCAN_MIRROR_X;
    claim_draw(12, OD_BC_CLEAR, false);
    CHECK(claim_image[8] == 0x3f);

    CASE("inversion of the wide blank plane is independent of plane zero");
    claim_panel(OD_COLOR_SCHEME_BWR, false, 0);
    d->pixel_width = 1032;
    d->plane_invert = OD_PLANE_INVERT_1;
    claim_draw(8, OD_BC_CODE, false);
    CHECK(od_config_store_crc32(claim_image, WIDE_BYTES) == 0x777a1dba);
    CHECK(od_config_store_crc32(claim_image + WIDE_BYTES, WIDE_BYTES) == 0x4054a0da);
}

static void claim_refused(void)
{
    struct od_bc_snapshot snapshot = {0};
    od_claim_app_panel_snapshot(&snapshot);
    CHECK(!snapshot.drawable);
    CHECK(!od_claim_app_panel_start(7, OD_BC_CLEAR, 0, fx_clock_ms + 10000));
    CHECK(!rail && !fx_trace_n);
}

static void test_claim_admission(void)
{
    clear_faults();
    CASE("refuse a second image without a marker");
    claim_panel(OD_COLOR_SCHEME_MONO, false, 0);
    struct DisplayConfig *d = &config.displays[0];
    d->color_scheme = OD_COLOR_SCHEME_BWR;
    claim_refused();

    CASE("refuse slice markers on ordinary controller planes");
    claim_panel(OD_COLOR_SCHEME_MONO, true, 0);
    *d = fx_display(0, 72, 9, OD_COLOR_SCHEME_BWR);
    claim_refused();

    CASE("unsupported local layouts fail before powering the panel");
    claim_panel(OD_COLOR_SCHEME_MONO, false, 0);
    d->frame_scan = OD_FRAME_SCAN_COLUMN_MAJOR;
    claim_refused();
    d->frame_scan = OD_FRAME_SCAN_LSB_FIRST;
    claim_refused();
    d->frame_scan = 0;
    d->row_order = OD_ROW_ORDER_FOLD;
    claim_refused();
    d->row_order = 0;
    d->frame_split = OD_FRAME_SPLIT_HALVES;
    d->pixel_width = 80;
    claim_refused();
    claim_panel(OD_COLOR_SCHEME_BWRY, false, 0);
    d->pixel_pack = OD_PIXEL_PACK_NIBBLE;
    claim_refused();

    CASE("two rail starts and fixed refresh waits plus drain must fit");
    claim_panel(OD_COLOR_SCHEME_MONO, false, 19500);
    claim_refused();

    CASE("a settling rail can be cancelled without touching the controller");
    claim_panel(OD_COLOR_SCHEME_MONO, false, 0);
    CHECK(od_claim_app_panel_start(8, OD_BC_CLEAR, 0, fx_clock_ms + 10000));
    struct od_bc_snapshot snapshot = {0};
    od_claim_app_panel_snapshot(&snapshot);
    CHECK(snapshot.busy && !snapshot.drawable);
    CHECK(!od_claim_app_draw(OD_SETUP_SCREEN_CODE, 1) && rail && !fx_cmd_count);
    uint8_t ws[OD_CONFIG_STORE_HEADER_SIZE + 1];
    CHECK(od_config_store_save(ws, sizeof ws, pixels, 1) == OD_CONFIG_STORE_BUSY);
    CHECK(od_claim_app_panel_drain(8, OD_BC_CLEAR, true));
    CHECK(!rail && !strcmp(fx_trace, "UP\nDOWN\n"));

    CASE("deadline expiry during power-up skips bus initialization");
    clear_faults();
    CHECK(od_claim_app_panel_start(9, OD_BC_CLEAR, 0, fx_clock_ms + 500));
    fx_clock_ms += 500;
    bool ok = true;
    uint64_t at;
    CHECK(od_claim_app_panel_poll(9, OD_BC_CLEAR, &ok, &at) && !ok && at == fx_clock_ms);
    CHECK(od_claim_app_panel_drain(9, OD_BC_CLEAR, false));
    CHECK(!rail && !strcmp(fx_trace, "UP\nDOWN\n"));

    CASE("a failed row keeps config writes blocked until the busy panel is isolated");
    clear_faults();
    CHECK(od_claim_app_panel_start(10, OD_BC_CODE, 1, fx_clock_ms + 10000));
    fx_clock_ms += 800;
    for (unsigned i = 0; i < 10 && !fx_data_bytes; ++i) {
        CHECK(!od_claim_app_panel_poll(10, OD_BC_CODE, &ok, &at));
    }
    CHECK(fx_data_bytes == 9);
    fx_bus_fault = true;
    fx_busy_level = 0;
    CHECK(!od_claim_app_panel_poll(10, OD_BC_CODE, &ok, &at) && rail);
    CHECK(od_config_store_save(ws, sizeof ws, pixels, 1) == OD_CONFIG_STORE_BUSY);
    fx_clock_ms += 500;
    CHECK(od_claim_app_panel_poll(10, OD_BC_CODE, &ok, &at) && !ok);
    CHECK(od_claim_app_panel_drain(10, OD_BC_CODE, false));
    CHECK(!rail && fx_reset_count == 2 && fx_data_bytes == 9);

    CASE("a stale descriptor cannot start I/O after the rail settles");
    clear_faults();
    CHECK(od_claim_app_panel_start(11, OD_BC_RESTORE, 0, fx_clock_ms + 10000));
    CHECK(od_config_store_clear() == OD_CONFIG_STORE_OK);
    fx_clock_ms += 800;
    CHECK(od_claim_app_panel_poll(11, OD_BC_RESTORE, &ok, &at) && !ok);
    CHECK(od_claim_app_panel_drain(11, OD_BC_RESTORE, false));
    CHECK(!rail && !strcmp(fx_trace, "UP\nDOWN\n"));
}

static void test_claim_rows(void)
{
    CASE("centered BG22 glyphs in panel order");
    /* Packed white-padded rows for the minimum screen and a 3x code, clockwise from 0. */
    static const struct {
        enum od_bc_panel_job job;
        uint32_t code;
        uint16_t w, h;
        uint32_t crc[4];
    } screens[] = {
        {OD_BC_CLEAR, 0, 66, 9, {0xbf5acaf6, 0x587a512e, 0xbf5acaf6, 0x587a512e}},
        {OD_BC_CODE, 0, 66, 9, {0xc2e27025, 0x15d3d4ee, 0x6702dacd, 0xbd474a7b}},
        {OD_BC_CODE, 1, 66, 9, {0x25c43d3a, 0x9a85879a, 0x193a8c80, 0x546a267b}},
        {OD_BC_CODE, 123456, 152, 36, {0xbbb5a85b, 0xb09f8f1b, 0xc90c2cda, 0x0478c653}},
        {OD_BC_CODE, 999999, 66, 9, {0xe99884fc, 0xb5b9e27f, 0x93cf9d02, 0x8d386124}},
    };
    struct od_boot_bufs bufs;
    bool busy, native;
    od_claim_app_screen(&bufs, &busy, &native);
    for (unsigned i = 0; i < sizeof screens / sizeof screens[0]; ++i) {
        for (unsigned rot = 0; rot < 4; ++rot) {
            const uint16_t w = rot & 1 ? screens[i].h : screens[i].w;
            const uint16_t h = rot & 1 ? screens[i].w : screens[i].h;
            struct DisplayConfig d = fx_display(0, w, h, OD_COLOR_SCHEME_MONO);
            d.rotation = rot;
            uint8_t frame[5 * 152];
            unsigned pitch = (w + 7u) / 8;
            for (unsigned y = 0; y < h; ++y) {
                CHECK(od_claim_app_row(&d, screens[i].job, screens[i].code, y, 0, NULL) == pitch);
                memcpy(frame + y * pitch, bufs.row, pitch);
            }
            CHECK(od_config_store_crc32(frame, h * pitch) == screens[i].crc[rot]);
        }
    }

    CASE("target claim row uses panel whites and separates controller planes");
    const uint8_t pitch[] = {9, 9, 9, 18, 36, 18, 36, 36};
    const uint8_t white[] = {255, 255, 255, 0x55, 0x11, 255, 255, 0x11};
    const uint8_t map[] = {2, 0, 3, 1};
    for (unsigned scheme = 0; scheme <= OD_COLOR_SCHEME_SEVEN_COLOR; ++scheme) {
        struct DisplayConfig d = fx_display(0, 72, 9, scheme);
        CHECK(od_claim_app_row(&d, OD_BC_CLEAR, 0, 0, 0, map) == pitch[scheme]);
        for (unsigned j = 0; j < pitch[scheme]; ++j) CHECK(bufs.row[j] == white[scheme]);
        if (scheme == OD_COLOR_SCHEME_BWR || scheme == OD_COLOR_SCHEME_BWY) {
            CHECK(od_claim_app_row(&d, OD_BC_CODE, 1, 1, 1, map) == 9);
            CHECK(memcmp(bufs.row, (uint8_t[9]){0}, 9) == 0);
        } else if (scheme == OD_COLOR_SCHEME_GRAY4) {
            CHECK(od_claim_app_row(&d, OD_BC_CODE, 1, 1, 0, map) == 18 && bufs.row[20] == 0x1c);
            CHECK(od_claim_app_row(&d, OD_BC_CODE, 1, 1, 1, map) == 18 && bufs.row[20] == 0xe3);
        }
    }

    CASE("claim admission refuses clipped text and oversize workspaces");
    struct DisplayConfig d = fx_display(0, 65, 9, OD_COLOR_SCHEME_MONO);
    CHECK(!od_claim_app_row(&d, OD_BC_CLEAR, 0, 0, 0, NULL));
    d = fx_display(0, 66, 8, OD_COLOR_SCHEME_MONO);
    CHECK(!od_claim_app_row(&d, OD_BC_CLEAR, 0, 0, 0, NULL));
    d = fx_display(0, 513, 9, OD_COLOR_SCHEME_SEVEN_COLOR);
    CHECK(!od_claim_app_row(&d, OD_BC_CLEAR, 0, 0, 0, NULL));
    d = fx_display(0, 684, 9, OD_COLOR_SCHEME_GRAY4);
    CHECK(!od_claim_app_row(&d, OD_BC_CLEAR, 0, 0, 0, map));
    d = fx_display(0, 66, 9, OD_COLOR_SCHEME_GRAY8);
    CHECK(!od_claim_app_row(&d, OD_BC_CLEAR, 0, 0, 0, NULL));
    d.color_scheme = OD_COLOR_SCHEME_MONO;
    CHECK(!od_claim_app_row(&d, OD_BC_CODE, 1000000, 0, 0, NULL));
    d.rotation = 4;
    CHECK(!od_claim_app_row(&d, OD_BC_CLEAR, 0, 0, 0, NULL));
}

int main(int argc, char **argv)
{
    (void)argv;
    fx_cfg_t c;
    od_epd_shim_mode_t hdr;
    const uint8_t panel[] = {
        0, OD_PANEL_FLAG_BUSY_USABLE, 1, 10, 0, 0, 0, 0, 1, 2, 3, 4, 4,
        1, 0x10, 0, OD_EPD_SEQ_END,
    };

    config.display_count = 1u;
    config.system_config.pwr_pin = POWER_PIN;
    rail_active_low = argc > 1;
    config.system_config.device_flags = rail_active_low ? OD_DEVICE_FLAG_PWR_PIN_ACTIVE_LOW : 0u;
    CASE("claim on the config link replaces the queued boot screen only after its last picture");
    claim_panel(OD_COLOR_SCHEME_MONO, false, 0);
    config.displays[0].pixel_width = config.displays[0].pixel_height = 200;
    opendisplay_display_boot_request();
    struct od_bc_snapshot snapshot = {0};
    od_claim_app_panel_snapshot(&snapshot);
    CHECK(!snapshot.busy && snapshot.drawable && od_action_app_display_busy());
    claim_draw(13, OD_BC_CLEAR, false);
    claim_draw(14, OD_BC_RESTORE, true);
    CHECK(od_action_app_display_busy());
    claim_draw(15, OD_BC_RESTORE, false);
    opendisplay_display_boot_request();
    CHECK(!od_action_app_display_busy());

    CASE("the boot screen takes the code off the panel when that picture fails");
    claim_draw(16, OD_BC_CODE, false);
    claim_draw(17, OD_BC_RESTORE, true);
    CHECK(od_action_app_display_busy());
    clear_faults();
    opendisplay_display_boot_apply();
    CHECK(fx_data_bytes == 200 / 8 * 200 && strstr(fx_trace, "C 20\n"));
    CHECK(od_config_store_clear() == OD_CONFIG_STORE_OK);
    setups = rail_ups = 0;

    config.displays[0] = fx_display(0, 8, 4, OD_COLOR_SCHEME_MONO);
    clear_faults();
    fx_cfg_begin(&c, OD_CONFIG_VERSION);
    fx_cfg_legacy_head(&c, &config.displays[0]);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, &panel, sizeof panel);
    mode(&c, 0, 0, 1, OD_DRIVE_TEMP_ADVISORY);
    mode(&c, 0, 1, 3, OD_DRIVE_TEMP_SUBSTITUTE);
    mode(&c, 0, 2, 1, OD_DRIVE_TEMP_REJECT);
    mode(&c, 0, 3, 2, OD_DRIVE_TEMP_ADVISORY);
    lut_mode(&c, 5, 0, 2);
    uint8_t good_lut[] = { 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
    const uint16_t lut_crc = od_lut_crc16(0xFFFFu, &good_lut[4], 8u);
    good_lut[2] = (uint8_t)lut_crc;
    good_lut[3] = (uint8_t)(lut_crc >> 8);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_LUT, good_lut, sizeof good_lut);
    mode(&c, 1, 1, 4, OD_DRIVE_TEMP_ADVISORY);
    mode(&c, 0, 1, 2, OD_DRIVE_TEMP_ADVISORY);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);

    CASE("stored metadata inspection is instance-specific, first wins and uses no panel I/O");
    CHECK(od_epd_shim_inspect_mode(0, 1, &hdr) && hdr.passes == 3);
    CHECK(hdr.temp_policy == OD_DRIVE_TEMP_SUBSTITUTE && hdr.temp_min_c == 40);
    CHECK(od_epd_shim_inspect_mode(1, 1, &hdr) && hdr.passes == 4);
    CHECK(!od_epd_shim_inspect_mode(0, 6, &hdr));
    CHECK(fx_trace_n == 0 && setups == 0 && rail_ups == 0);

    CASE("ETAG, temperature rejection and compressed substitution refuse before pin setup");
    od_xfer_app_set_displayed_etag(7u);
    CHECK(start((uint8_t[]){1, 0, DRIVE_WRITE_FLAG_ETAG, 0, 0, 0, 0, 0, 8}, 9) == OD_CMD_NACK);
    CHECK(reply[2] == OD_ERR_DRIVE_ETAG_MISMATCH && od_xfer_app_displayed_etag() == 0u);
    CHECK(start((uint8_t[]){2, 0, 0, 0, 0}, 5) == OD_CMD_NACK);
    CHECK(reply[2] == OD_ERR_DRIVE_TEMP_RANGE && reply[3] == 2);
    CHECK(start((uint8_t[]){1, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 12, 0, 0, 0}, 9)
          == OD_CMD_NACK);
    CHECK(reply[2] == OD_ERR_DRIVE_TEMP_RANGE && reply[3] == 0);
    CHECK(fx_trace_n == 0 && setups == 0 && rail_ups == 0);

    CASE("disabled STORE_ONLY never reaches BG22 live drive or changes the displayed etag");
    const uint8_t marked_start[] = { 1u, 0u, DRIVE_WRITE_FLAG_STORE_ONLY, 2u, 3u, 0u, 0u, 0u, 0u };
    od_xfer_app_set_displayed_etag(0x11223344u);
    for (unsigned len = 3u; len <= 5u; ++len) {
        CHECK(command(grouped_drive_write_start, marked_start, len) == OD_CMD_NACK);
        CHECK(reply_count == 1u && reply_len == 4u && reply[0] == RESP_NACK &&
              reply[1] == RESP_DRIVE_WRITE_START);
        CHECK(reply[2] == (len < 5u ? OD_ERR_DRIVE_BAD_ARGS : OD_ERR_DRIVE_STORE_REFUSED));
        CHECK(reply[3] == (len < 5u ? 0u : 1u) && od_xfer_app_displayed_etag() == 0x11223344u);
    }
    CHECK(start(marked_start, sizeof marked_start) == OD_CMD_NACK);
    CHECK(reply_len == 4u && memcmp(reply, (uint8_t[]){
        RESP_NACK, RESP_DRIVE_WRITE_START, OD_ERR_DRIVE_BAD_ARGS, 1u
    }, 4u) == 0);
    CHECK(od_xfer_app_displayed_etag() == 0x11223344u && fx_trace_n == 0 &&
          setups == 0 && rail_ups == 0 && !od_xfer_active());

    CASE("live substitution runs mode 0 and inspection leaves its paused pass intact");
    CHECK(start((uint8_t[]){1, 0, 0, 0, 0}, 5) == OD_CMD_OK);
    CHECK(reply_len == 5 && reply[0] == RESP_ACK && reply[2] == 0 && reply[3] == 1 && reply[4] == 25);
    CHECK(setups == 1 && rail_ups == 1);
    CHECK(strcmp(fx_trace, "UP\nSETUP\nR 10\nC 24\n") == 0);
    CHECK(od_epd_shim_inspect_mode(1, 1, &hdr) && hdr.passes == 4);
    CHECK(strcmp(fx_trace, "UP\nSETUP\nR 10\nC 24\n") == 0);
    CHECK(command(od_xfer_data, pixels, sizeof pixels) == OD_CMD_OK);
    CHECK(command(od_xfer_end, end_etag, sizeof end_etag) == OD_CMD_OK);
    check_completion(RESP_ACK, RESP_DIRECT_WRITE_REFRESH_SUCCESS);
    CHECK(strcmp(fx_trace, "UP\nSETUP\nR 10\nC 24\nD a5 33 22 11\nFLUSH\nC 20\nC 10\nDOWN\n") == 0);

    CASE("the settings are cleared during a raw session: its end still switches the panel off");
    CHECK(opendisplay_display_spi_raw_open(false) == 0 && rail);
    /* A cleared pwr_pin is 0, PA00: the supply pin of the BG22 boards. Here it stays POWER_PIN. */
    config.display_count = 0u;
    opendisplay_display_spi_raw_close();
    CHECK(!rail);
    config.display_count = 1u;
    test_start_failures();
    test_end_failures();
    test_lut_preflight();
    test_lut_encoding_match();
    test_claim_screen();
    test_claim_restore();
    test_claim_rows();
    test_wide_screen();
    test_claim_admission();
    CASE("claim cannot displace a required key redraw");
    od_sec2_app_key_screen_changed();
    snapshot = (struct od_bc_snapshot){0};
    od_claim_app_panel_snapshot(&snapshot);
    CHECK(snapshot.busy && !snapshot.drawable && od_action_app_display_busy());
    return OD_CHECK_REPORT("silabs_drive_mode");
}
