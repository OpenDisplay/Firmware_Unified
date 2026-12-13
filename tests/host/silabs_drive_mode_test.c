#include "em_emu.h"
#include "drive_fixture.h"
#include "od_check.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_epd_io_silabs.h"
#include "od_epd_shim.h"
#include "od_reply.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "opendisplay_ble.h"
#include "opendisplay_display.h"

static struct GlobalConfig config;
static unsigned setups, rail_ups, replaces;
static bool rail;
static uint32_t etag, expected;
static od_color_geometry_t frame;
static uint8_t reply[5];
static uint16_t reply_len;

const struct GlobalConfig *opendisplay_get_global_config(void) { return &config; }
const struct DisplayConfig *opendisplay_display_config(void) { return &config.displays[0]; }
float EMU_TemperatureGet(void) { return 25.0f; }
void od_xfer_replace_active(void) { ++replaces; }
uint32_t od_xfer_app_displayed_etag(void) { return etag; }
void od_xfer_app_set_displayed_etag(uint32_t value) { etag = value; }

void opendisplay_display_power(bool on)
{
    rail = on;
    if (on) {
        ++rail_ups;
    }
    fx_trace_line(on ? "UP" : "DOWN");
}

void opendisplay_display_abort(void)
{
    if (rail) {
        od_epd_shim_sleep();
        opendisplay_display_power(false);
    }
}

bool opendisplay_display_drive_adopt(const od_color_geometry_t *g, uint8_t passes,
                                     uint8_t mode, bool compressed,
                                     const uint8_t *payload, uint16_t payload_len)
{
    (void)mode;
    (void)compressed;
    (void)payload;
    (void)payload_len;
    frame = *g;
    expected = g->total_bytes * passes;
    return true;
}

bool opendisplay_display_drive_stream_info(od_color_geometry_t *g, uint32_t *size)
{
    *g = frame;
    *size = expected;
    return true;
}

bool od_xfer_adopt_full(const od_reply_t *owner, const od_color_geometry_t *g,
                       uint32_t size, bool compressed, od_span_t tail, uint8_t *start_error)
{
    (void)start_error;
    (void)owner;
    (void)compressed;
    return g->total_bytes == frame.total_bytes && size == expected && tail.n == 0u;
}

od_txq_status_t od_reply(od_tx_reservation_t *r, const od_reply_t *rp,
                         const uint8_t *p, uint16_t n)
{
    (void)r;
    (void)rp;
    CHECK(n <= sizeof reply);
    reply_len = n;
    if (n <= sizeof reply) {
        memcpy(reply, p, n);
    }
    return OD_TXQ_OK;
}

void od_epd_io_silabs_setup(uint8_t dc, uint8_t rst, uint8_t busy, uint8_t cs,
                           uint8_t mosi, uint8_t sck, uint32_t speed, bool idle_high)
{
    (void)dc; (void)rst; (void)busy; (void)cs; (void)mosi; (void)sck; (void)speed;
    CHECK(rail && idle_high);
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

const od_epd_io_t *od_epd_io_silabs(void)
{
    static const od_epd_io_t io = {
        .cmd = fx_bus_cmd, .data = fx_bus_data, .busy_level = busy_level,
        .reset = fx_bus_reset, .delay_ms = fx_bus_delay,
    };
    return &io;
}

static void mode(fx_cfg_t *c, uint8_t instance, uint8_t index, uint8_t passes, uint8_t policy)
{
    const uint8_t body[sizeof(struct DisplayModeHead) + 8u] = {
        [0] = instance, [1] = index, [14] = 0xFFu, [15] = passes,
        [16] = policy ? 40u : 0u, [17] = policy ? 50u : 0u, [18] = policy,
        [19] = 0xFFu, [35] = 8u,
        [37] = 1, 0x24u + index, 0, OD_EPD_ESC_IMAGE, 1, 0x20, 0, OD_EPD_SEQ_END,
    };
    fx_cfg_ext(c, OD_PKT_DISPLAY_MODE, body, sizeof body);
}

static od_cmd_result_t start(const uint8_t *body, uint16_t len)
{
    const od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){0}, NULL, len, false);

    reply_len = 0;
    return od_cmd_app_drive_write_start(&ctx, od_span_make(body, len));
}

int main(void)
{
    fx_cfg_t c;
    od_epd_shim_mode_t hdr;
    const struct DisplayPanelHead panel = { .busy_idle_level = 1u };

    config.display_count = 1u;
    config.displays[0] = fx_display(0, 8, 4, OD_COLOR_SCHEME_MONO);
    fx_cfg_begin(&c, OD_CONFIG_VERSION);
    fx_cfg_legacy_head(&c, &config.displays[0]);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, &panel, sizeof panel);
    mode(&c, 0, 0, 1, OD_DRIVE_TEMP_ADVISORY);
    mode(&c, 0, 1, 3, OD_DRIVE_TEMP_SUBSTITUTE);
    mode(&c, 0, 2, 1, OD_DRIVE_TEMP_REJECT);
    mode(&c, 1, 1, 4, OD_DRIVE_TEMP_ADVISORY);
    mode(&c, 0, 1, 2, OD_DRIVE_TEMP_ADVISORY);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);

    CASE("stored metadata inspection is instance-specific, first wins and uses no panel I/O");
    CHECK(od_epd_shim_inspect_mode(0, 1, &hdr) && hdr.passes == 3);
    CHECK(hdr.temp_policy == OD_DRIVE_TEMP_SUBSTITUTE && hdr.temp_min_c == 40);
    CHECK(od_epd_shim_inspect_mode(1, 1, &hdr) && hdr.passes == 4);
    CHECK(!od_epd_shim_inspect_mode(0, 4, &hdr));
    CHECK(fx_trace_n == 0 && setups == 0 && rail_ups == 0 && replaces == 0);

    CASE("ETAG, temperature rejection and compressed substitution refuse before pin setup");
    etag = 7u;
    CHECK(start((uint8_t[]){1, 0, DRIVE_WRITE_FLAG_ETAG, 0, 0, 0, 0, 0, 8}, 9) == OD_CMD_NACK);
    CHECK(reply[2] == OD_ERR_DRIVE_ETAG_MISMATCH && etag == 0u && replaces == 0);
    CHECK(start((uint8_t[]){2, 0, 0, 0, 0}, 5) == OD_CMD_NACK);
    CHECK(reply[2] == OD_ERR_DRIVE_TEMP_RANGE && reply[3] == 2);
    CHECK(start((uint8_t[]){1, 0, DRIVE_WRITE_FLAG_COMPRESSED, 0, 0, 12, 0, 0, 0}, 9)
          == OD_CMD_NACK);
    CHECK(reply[2] == OD_ERR_DRIVE_TEMP_RANGE && reply[3] == 0);
    CHECK(fx_trace_n == 0 && setups == 0 && rail_ups == 0);

    CASE("live substitution runs mode 0 and inspection leaves its paused pass intact");
    CHECK(start((uint8_t[]){1, 0, 0, 0, 0}, 5) == OD_CMD_OK);
    CHECK(reply_len == 5 && reply[0] == RESP_ACK && reply[2] == 0 && reply[3] == 1 && reply[4] == 25);
    CHECK(expected == 4u && setups == 1 && rail_ups == 1);
    CHECK(strcmp(fx_trace, "UP\nSETUP\nR 10\nW 200\nC 24\n") == 0);
    CHECK(od_epd_shim_inspect_mode(1, 1, &hdr) && hdr.passes == 4);
    CHECK(strcmp(fx_trace, "UP\nSETUP\nR 10\nW 200\nC 24\n") == 0);
    CHECK(od_epd_shim_write((uint8_t[]){ 0xA5, 0x33, 0x22, 0x11 }, 4));
    CHECK(od_epd_shim_finish());
    CHECK(strcmp(fx_trace, "UP\nSETUP\nR 10\nW 200\nC 24\nD a5 33 22 11\nC 20\n") == 0);
    opendisplay_display_abort();
    return OD_CHECK_REPORT("silabs_drive_mode");
}
