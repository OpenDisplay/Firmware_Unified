#include "drive_fixture.h"
#include "od_check.h"
#include "od_cfg_index.h"
#include "od_config.h"
#include "od_config_store.h"
#include "od_epd.h"
#include "od_epd_lut.h"

#if OD_CAP_PANEL_CANDIDATES
#include "od_boot_app.h"
#include "od_boot_screen.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_display.h"
#include "od_display_app.h"
#include "od_drive_app.h"
#include "od_ident_app.h"
#include "od_reply.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "../vectors/ssd2677_full.inc"
#endif

static void alt(fx_cfg_t *c, uint8_t instance, uint8_t id, const void *body, size_t len)
{
    const struct DisplayAltHead head = { instance, id };
    uint8_t wrapped[128];

    if (len > sizeof(wrapped) - sizeof(head)) {
        abort();
    }
    memcpy(wrapped, &head, sizeof(head));
    memcpy(wrapped + sizeof(head), body, len);
    fx_cfg_ext(c, OD_PKT_DISPLAY_ALT, wrapped, sizeof(head) + len);
}

static void panel(fx_cfg_t *c, uint8_t instance, bool wrapped)
{
    const struct DisplayPanelHead head = {
        .instance_number = instance, .busy_idle_level = wrapped,
        .panel_flags = OD_PANEL_FLAG_LUT_SUPPORTED | (wrapped ? 0u : OD_PANEL_FLAG_GRAY4_MAP),
        .code_map = { wrapped ? 0u : 3u, 1, 2, wrapped ? 3u : 0u },
    };
    if (wrapped) {
        alt(c, instance, OD_PKT_DISPLAY_PANEL, &head, sizeof(head));
    } else {
        fx_cfg_ext(c, OD_PKT_DISPLAY_PANEL, &head, sizeof(head));
    }
}

static void mode(fx_cfg_t *c, uint8_t instance, uint8_t index, bool wrapped, uint8_t cmd)
{
    uint8_t seq[] = { 1, cmd, 0, OD_EPD_ESC_LUT, 0, OD_EPD_ESC_IMAGE, 0, 0 };
    uint8_t body[sizeof(struct DisplayModeHead) + sizeof(seq)] = {
        [0] = instance, [1] = index, [14] = 0xFFu,
        [15] = 1u, [35] = sizeof(seq),
    };
    memcpy(body + sizeof(struct DisplayModeHead), seq, sizeof(seq));
    if (wrapped) {
        alt(c, instance, OD_PKT_DISPLAY_MODE, body, sizeof(body));
    } else {
        fx_cfg_ext(c, OD_PKT_DISPLAY_MODE, body, sizeof(body));
    }
}

static void lut(fx_cfg_t *c, bool wrapped, uint8_t slot, uint8_t data)
{
    uint8_t body[] = { 0, slot, 0, 0, data, 0, 0, 0, 0, 0, 0 };
    const uint16_t crc = od_lut_crc16(0xFFFFu, body + sizeof(struct DisplayLutHead), 7);
    body[2] = (uint8_t)crc;
    body[3] = (uint8_t)(crc >> 8);

    if (wrapped) {
        alt(c, 0u, OD_PKT_DISPLAY_LUT, body, sizeof(body));
    } else {
        fx_cfg_ext(c, OD_PKT_DISPLAY_LUT, body, sizeof(body));
    }
}

static void check_drive(const char *cmd, const char *waveform)
{
    fx_bus_clear();
    CHECK(od_epd_cfg_select(0, NULL));
    CHECK(od_epd_cfg_begin_pass(0));
    CHECK(strstr(fx_trace, cmd) != NULL);
    CHECK(strstr(fx_trace, waveform) != NULL);
    od_epd_cfg_sleep();
}

#if OD_CAP_PANEL_CANDIDATES
static const uint8_t sticky_probe[] = {
    0, 24, 1, 0, 6, 0x10, 0, 0, 5, 20, 0, 0, 6, 0x10, 1, 0, 5, 50, 0,
    1, 0x70, 0, 9, 0x14, 1, 0, 0, 7, 0xFF,
};
static unsigned probe_ups, probe_downs, scratch_reads;
static bool refuse_power, fail_read, fault_read, allow_xfer_adopt;
static bool boot_partial_available;
static uint8_t scratch_reply[OD_EPD_SCRATCH_LEN] = { 7u };
static struct DisplayConfig display;
static struct od_config ident_config;
static uint8_t ident_reply[32];
static uint16_t ident_reply_len;

const struct DisplayConfig *od_drive_app_display(void) { return &display; }
bool od_drive_app_panel_busy(void) { return false; }
int8_t od_drive_app_temp_c(void) { return OD_DRIVE_TEMP_UNKNOWN; }
void od_display_app_phase(od_display_phase_t phase) { (void)phase; }
void od_drive_app_abort(void) { od_display_abort(); }
void od_xfer_replace_active(void) {}
uint32_t od_xfer_app_displayed_etag(void) { return 0u; }
void od_xfer_app_set_displayed_etag(uint32_t etag) { (void)etag; }

bool od_drive_app_adopt(const od_color_geometry_t *frame, uint8_t passes, bool compressed,
                        od_span_t tail)
{
    return od_display_adopt_drive(frame, passes, compressed, tail);
}

bool od_xfer_adopt_full(const od_reply_t *owner, const od_color_geometry_t *frame,
                       uint32_t expected, bool compressed, od_span_t tail, uint8_t *start_error)
{
    (void)start_error;
    (void)owner; (void)frame; (void)expected; (void)compressed; (void)tail;
    if (!allow_xfer_adopt) {
        abort();
    }
    return true;
}

bool od_boot_screen_render(const struct od_config *cfg, bool partial_available,
                           const struct od_boot_bufs *bufs)
{
    const uint8_t row[100] = { 0 };

    (void)bufs;
    boot_partial_available = partial_available;
    for (uint16_t y = 0; y < cfg->displays[0].pixel_height; ++y) {
        if (od_boot_app_write_row(y, 0u, row, sizeof(row)) != 0) {
            return false;
        }
    }
    return true;
}

bool od_boot_screen_render_setup(const struct od_config *cfg, enum od_setup_screen kind,
                                 uint32_t code, const struct od_boot_bufs *bufs)
{
    (void)cfg; (void)kind; (void)code; (void)bufs;
    return false;
}

bool od_drive_app_panel_up(const struct DisplayConfig *d)
{
    (void)d;
    if (od_epd_cfg_probing()) {
        ++probe_ups;
    }
    if (refuse_power) {
        return false;
    }
    fx_trace_line(od_epd_cfg_probing() ? "PROBE UP" : "DRAW UP");
    return true;
}

void od_drive_app_panel_down(void)
{
    if (od_epd_cfg_probing()) {
        ++probe_downs;
    }
    fx_trace_line("DOWN");
}

const struct od_config *od_ident_app_config(void) { return &ident_config; }
uint8_t od_sec2_ident_flags(void) { return 0u; }

bool od_ident_app_native_panel(const struct DisplayConfig *d)
{
    const od_cfg_entry_t *e = od_cfg_find(OD_PKT_DISPLAY_CONTROLLER, 0u);
    uint8_t cls;

    return e != NULL && e->instance == d->instance_number &&
           od_cfg_read(e, 2u, &cls, 1u) == 1u && cls == 1u;
}

od_txq_status_t od_reply_plain(od_tx_reservation_t *r, const od_reply_t *rp, const uint8_t *frame,
                               uint16_t len)
{
    (void)r;
    (void)rp;
    CHECK(len <= sizeof(ident_reply));
    if (len <= sizeof(ident_reply)) {
        memcpy(ident_reply, frame, len);
        ident_reply_len = len;
    }
    return OD_TXQ_OK;
}

od_txq_status_t od_reply(od_tx_reservation_t *r, const od_reply_t *rp, const uint8_t *frame,
                         uint16_t len)
{
    return od_reply_plain(r, rp, frame, len);
}

static od_cmd_result_t start_drive(uint8_t mode)
{
    const uint8_t req[] = { mode, 0, 0, 0, 0 };
    const od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, NULL,
                                           sizeof(req) + 2u, false);

    ident_reply_len = 0u;
    return od_cmd_app_drive_write_start(&ctx, od_span_make(req, sizeof(req)));
}

static void expect_drive_refusal(uint8_t mode, uint8_t error)
{
    const uint8_t reply[] = { RESP_NACK, RESP_DRIVE_WRITE_START, error, mode };

    CHECK(start_drive(mode) == OD_CMD_NACK);
    CHECK(ident_reply_len == sizeof(reply) && memcmp(ident_reply, reply, sizeof(reply)) == 0);
}

static bool pin_supported(od_epd_cfg_spi_pins_t pins, uint8_t escape, uint8_t pin, uint8_t arg)
{
    if (escape == OD_EPD_ESC_READ_SCRATCH) {
        return pin == pins.data_pin;
    }
    return pin != pins.clk_pin && (pin != pins.data_pin || arg == 2u);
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

    ++scratch_reads;
    snprintf(line, sizeof(line), "READ %u %u", (unsigned)pin, (unsigned)n);
    fx_trace_line(line);
    memcpy(out, scratch_reply, n);
    fx_bus_fault = fault_read;
    return !fail_read;
}

static bool cs_select(uint8_t which)
{
    (void)which;
    return true;
}

static od_epd_cfg_bus_t probe_bus;

const od_epd_cfg_bus_t *od_drive_app_bus(void) { return &probe_bus; }

static void new_config(fx_cfg_t *c)
{
    fx_cfg_begin(c, OD_CONFIG_VERSION);
    fx_cfg_legacy_head(c, &display);
}

static void save_config(fx_cfg_t *c)
{
    uint8_t record[OD_CONFIG_STORE_HEADER_SIZE + OD_CONFIG_MAX_SIZE];

    fx_cfg_finish(c);
    CHECK(od_config_store_save(record, sizeof(record), c->b, c->n) == OD_CONFIG_STORE_OK);
    probe_ups = probe_downs = scratch_reads = 0u;
    fx_bus_clear();
}

static void candidate(fx_cfg_t *c, const uint8_t *seq, uint8_t n, const uint8_t *expect,
                      const uint8_t *mask, uint8_t match_len)
{
    const struct DisplayCandidateHead head = { 0, n, match_len };
    uint8_t body[sizeof(head) + UINT8_MAX + 2u * OD_EPD_SCRATCH_LEN];

    memcpy(body, &head, sizeof(head));
    memcpy(body + sizeof(head), seq, n);
    memcpy(body + sizeof(head) + n, expect, match_len);
    memcpy(body + sizeof(head) + n + match_len, mask, match_len);
    fx_cfg_ext(c, OD_PKT_DISPLAY_CANDIDATE, body, sizeof(head) + n + 2u * match_len);
}

static void basic_sets(fx_cfg_t *c)
{
    panel(c, 0, false);
    mode(c, 0, 0, false, 0x32);
    panel(c, 0, true);
    mode(c, 0, 0, true, 0x33);
}

static void expect_set(bool alternate, unsigned attempts)
{
    CHECK(od_epd_cfg_load_for_drive(&display, &probe_bus));
    CHECK(od_epd_cfg_busy_idle_level() == alternate);
    CHECK(probe_ups == attempts);
}
#endif

static void check_views(void)
{
    fx_cfg_t c;
    const struct DisplayConfig d = fx_display(0, 8, 4, OD_COLOR_SCHEME_MONO);
    const uint8_t probe[] = { 0, 4, 1, 0, OD_EPD_ESC_READ_SCRATCH, OD_SEQ_PINREF_DATA, 1, 7, 255 };
    const struct LedConfig led = { .instance_number = 1 };
    struct od_config plain_cfg, candidate_cfg;
    uint8_t map[4];

    fx_cfg_begin(&c, OD_CONFIG_VERSION);
    fx_cfg_legacy_head(&c, &d);
    panel(&c, 0, false);
    mode(&c, 0, 0, false, 0x32);
    mode(&c, 0, 1, false, 0x32);
    lut(&c, false, 0, 0xA1);
    const fx_cfg_t start = c;
    fx_cfg_legacy(&c, OD_PKT_LED, &led, sizeof(led));
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CASE("default index and drive without wrappers");
    CHECK(od_cfg_index_build() == 4);
    CHECK(od_epd_cfg_load(&d, &FX_BUS));
    CHECK(od_epd_cfg_mode_count() == 2);
    check_drive("C 32\n", "D a1 ");

    CASE("runtime config skips candidate and alternate packets and parses the following LED");
    CHECK(od_config_parse(&plain_cfg, od_span_make(c.b, c.n), NULL) == OD_CFG_TLV_OK);
    c = start;
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, probe, sizeof(probe));
    panel(&c, 0, true);
    panel(&c, 1, true);
    mode(&c, 0, 0, true, 0x33);
    lut(&c, true, 0, 0xB2);
    fx_cfg_legacy(&c, OD_PKT_LED, &led, sizeof(led));
    fx_cfg_finish(&c);
    CHECK(od_config_parse(&candidate_cfg, od_span_make(c.b, c.n), NULL) == OD_CFG_TLV_OK);
    CHECK(memcmp(&plain_cfg, &candidate_cfg, sizeof(plain_cfg)) == 0);
    CHECK(candidate_cfg.led_count == 1 && candidate_cfg.leds[0].instance_number == 1);
    fx_cfg_store(&c);

    CASE("default index and drive with wrappers");
    CHECK(od_cfg_index_build() == 4);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_CANDIDATE, 0) == NULL);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_ALT, 0) == NULL);
    CHECK(od_epd_cfg_load(&d, &FX_BUS));
    CHECK(od_epd_desc_diag() == 4);
    CHECK(od_epd_cfg_mode_count() == 2);
    check_drive("C 32\n", "D a1 ");

#if OD_CAP_PANEL_CANDIDATES
    CASE("first probe at config generation zero");
    CHECK(od_config_store_generation() == 0u);
    ident_config = candidate_cfg;
    const od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, NULL, 2u, false);
    CHECK(od_cmd_app_read_ident(&ctx, od_span_none()) == OD_CMD_OK);
    uint8_t before[sizeof(ident_reply)];
    const uint16_t before_len = ident_reply_len;
    memcpy(before, ident_reply, before_len);
    CHECK(probe_ups == 0);
    CHECK(od_epd_cfg_load_for_drive(&d, &probe_bus));
    CHECK(probe_ups == 1);
    CASE("alternate drive stays selected during default metadata lookups");
    CHECK(od_cmd_app_read_ident(&ctx, od_span_none()) == OD_CMD_OK);
    CHECK(ident_reply_len == before_len && memcmp(ident_reply, before, before_len) == 0);
    CHECK(probe_ups == 1);
    CHECK(od_cfg_alt_slot_limit(0) == 4);
    CHECK(od_epd_desc_diag() == 4);
    CHECK(od_epd_cfg_busy_idle_level() == 1);
    CHECK(od_epd_cfg_mode_count() == 1);
    CHECK(!od_epd_cfg_select(1, NULL));
    CHECK(od_cfg_has_drive_data(0, d.color_scheme));
    const od_cfg_entry_t *e = od_cfg_find(OD_PKT_DISPLAY_PANEL, 0);
    uint8_t idle = 0xFFu;
    CHECK(od_cfg_read(e, offsetof(struct DisplayPanelHead, busy_idle_level), &idle, 1) == 1);
    CHECK(idle == 0);
#endif
    od_cfg_gray4_code_map(0, 0x0028, map);
    CHECK(memcmp(map, (uint8_t[]){ 3, 1, 2, 0 }, sizeof(map)) == 0);
#if OD_CAP_PANEL_CANDIDATES
    check_drive("C 33\n", "D b2 ");
    CHECK(od_config_store_clear() == OD_CONFIG_STORE_OK);
    CHECK(!od_epd_cfg_load_for_drive(&d, &probe_bus));
    CHECK(od_epd_desc_diag() == 0x20u);
    fx_cfg_store(&c);
    CHECK(od_epd_cfg_load(&d, &FX_BUS));
    CHECK(od_epd_cfg_mode_count() == 2);
    uint8_t stored[sizeof(c.b)];
    uint32_t n = sizeof(stored);
    CHECK(od_config_store_load(stored, &n) == OD_CONFIG_STORE_OK);
    CHECK(n == c.n && memcmp(stored, c.b, n) == 0);
#endif
}

#if OD_CAP_PANEL_CANDIDATES
static void check_invalid_and_duplicate(void)
{
    fx_cfg_t c;
    const struct DisplayConfig d = fx_display(0, 8, 4, OD_COLOR_SCHEME_MONO);
    const uint8_t short_panel[sizeof(struct DisplayPanelHead) - 1] = { 0 };
    const struct DisplayPanelHead mismatch = { .instance_number = 1 };

    CASE("bounded malformed wrappers are ignored and the first duplicate wins");
    new_config(&c);
    panel(&c, 0, false);
    mode(&c, 0, 0, false, 0x32);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
    const fx_cfg_t required = c;
    fx_cfg_ext(&c, OD_PKT_DISPLAY_ALT, short_panel, 1);
    alt(&c, 0, OD_PKT_DISPLAY_PANEL, short_panel, sizeof(short_panel));
    alt(&c, 0, OD_PKT_DISPLAY_PANEL, &mismatch, sizeof(mismatch));
    alt(&c, 0, OD_PKT_DISPLAY_CAL, short_panel, sizeof(short_panel));
    panel(&c, 0, true);
    mode(&c, 0, 0, true, 0x33);
    mode(&c, 0, 0, true, 0x34);
    lut(&c, true, 0x10, 0xA1);  /* Reserved bits must not claim slot 0. */
    lut(&c, true, 0, 0xB2);
    lut(&c, true, 0, 0xC3);
    save_config(&c);
    CHECK(od_cfg_index_build() == 2);
    CHECK(od_cfg_alt_slot_limit(0) == 3);
    CHECK(od_cfg_alt_slot_limit(1) == 0);
    CHECK(od_epd_cfg_load_for_drive(&d, &probe_bus));
    check_drive("C 33\n", "D b2 ");

    CASE("mismatch cannot supply a required wrapped panel or mode");
    c = required;
    alt(&c, 0, OD_PKT_DISPLAY_PANEL, &mismatch, sizeof(mismatch));
    mode(&c, 0, 0, true, 0x33);
    save_config(&c);
    expect_set(false, 0);

    CASE("a built-in controller ignores otherwise valid candidates");
    c = required;
    panel(&c, 0, true);
    mode(&c, 0, 0, true, 0x33);
    uint8_t controller[12] = { 0, 0, 1 };
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CONTROLLER, controller, sizeof(controller));
    save_config(&c);
    expect_set(false, 0);
}

static void check_overflow(void)
{
    fx_cfg_t c;
    const struct DisplayConfig d = fx_display(0, 8, 4, OD_COLOR_SCHEME_MONO);

    CASE("overflow drops the whole affected set and preserves default slots");
    fx_cfg_begin(&c, OD_CONFIG_VERSION);
    panel(&c, 0, false);
    mode(&c, 0, 0, false, 0x32);
    lut(&c, false, 0, 0xA1);
    for (uint8_t i = 3; i < OD_CFG_INDEX_MAX - 3; ++i) {
        mode(&c, 1, i, false, 0x32);
    }
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
    panel(&c, 2, true);
    panel(&c, 0, true);
    mode(&c, 0, 0, true, 0x33);
    mode(&c, 0, 1, false, 0x32);  /* A late default entry evicts instance 0's alternate. */
    lut(&c, true, 0, 0xB2);
    mode(&c, 2, 0, true, 0x33);
    panel(&c, 1, true);          /* No space even for the first entry of this set. */
    save_config(&c);
    CHECK(od_cfg_index_build() == OD_CFG_INDEX_MAX - 2);
    CHECK(od_cfg_alt_slot_limit(0) == 0);
    CHECK(od_cfg_alt_slot_limit(1) == 0);
    od_cfg_index_inspection_t result;
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_COMPLETE && result.overflow && result.alternate_dropped);
    CHECK(!result.default_drive_dropped && result.candidate.len == sizeof(sticky_probe));
    od_cfg_index_build_checked(1u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_COMPLETE && result.overflow && result.alternate_dropped);
    od_cfg_index_build_checked(2u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_COMPLETE && result.overflow && !result.alternate_dropped);
    const od_cfg_entry_t *panel_entry = od_cfg_alt_entry(2, 0);
    const od_cfg_entry_t *mode_entry = od_cfg_alt_entry(2, 1);
    CHECK(panel_entry != NULL && panel_entry->type == OD_PKT_DISPLAY_PANEL);
    CHECK(mode_entry != NULL && mode_entry->type == OD_PKT_DISPLAY_MODE);
    CHECK(od_epd_cfg_load_for_drive(&d, &probe_bus));
    CHECK(probe_ups == 0);
    CHECK(od_epd_cfg_mode_count() == 2);
    check_drive("C 32\n", "D a1 ");

    CASE("a wrapped LUT that does not fit drops the panel and mode already indexed");
    new_config(&c);
    panel(&c, 0, false);
    mode(&c, 0, 0, false, 0x32);
    lut(&c, false, 0, 0xA1);
    for (uint8_t i = 3; i < OD_CFG_INDEX_MAX - 2; ++i) {
        mode(&c, 1, i, false, 0x32);
    }
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
    panel(&c, 0, true);
    mode(&c, 0, 0, true, 0x33);
    lut(&c, true, 0, 0xB2);
    save_config(&c);
    CHECK(od_cfg_index_build() == OD_CFG_INDEX_MAX - 2);
    CHECK(od_cfg_alt_slot_limit(0) == 0);
    expect_set(false, 0);
    check_drive("C 32\n", "D a1 ");
}

#if OD_CAP_IMGSTORE
static void check_admission_overflow(void)
{
    uint32_t generation = UINT32_MAX;
    fx_cfg_t c;
    fx_cfg_begin(&c, OD_CONFIG_VERSION);
    for (uint8_t i = 0u; i < OD_CFG_INDEX_MAX - 2u; ++i) {
        mode(&c, 1u, i, false, 0x32u);
    }
    const fx_cfg_t prefix = c;
    panel(&c, 0u, true);
    mode(&c, 0u, 0u, true, 0x33u);
    panel(&c, 1u, true);
    mode(&c, 1u, 0u, true, 0x33u);
    save_config(&c);
    CASE("admission preserves an existing overflowing alternate set");
    CHECK(od_cfg_index_admit(od_span_make(c.b, c.n), OD_CFG_LUT_MATCH_SLOT_ID, &generation));
    CHECK(generation == od_config_store_generation());

    CASE("restoring one alternate set while evicting another is refused");
    c = prefix;
    panel(&c, 1u, true);
    mode(&c, 1u, 0u, true, 0x33u);
    panel(&c, 0u, true);
    mode(&c, 0u, 0u, true, 0x33u);
    fx_cfg_finish(&c);
    CHECK(!od_cfg_index_admit(od_span_make(c.b, c.n), OD_CFG_LUT_MATCH_SLOT_ID, &generation));

    CASE("admission permits restoring both alternate sets' index coverage");
    fx_cfg_begin(&c, OD_CONFIG_VERSION);
    for (uint8_t i = 0u; i < OD_CFG_INDEX_MAX - 4u; ++i) {
        mode(&c, 1u, i, false, 0x32u);
    }
    panel(&c, 0u, true);
    mode(&c, 0u, 0u, true, 0x33u);
    panel(&c, 1u, true);
    mode(&c, 1u, 0u, true, 0x33u);
    fx_cfg_finish(&c);
    CHECK(od_cfg_index_admit(od_span_make(c.b, c.n), OD_CFG_LUT_MATCH_SLOT_ID, &generation));
}
#endif

static void check_records(void)
{
    fx_cfg_t c;
    uint8_t record[sizeof(sticky_probe) + 1u];

    CASE("Sticky probe order, raw cleanup and no BUSY or sleep");
    new_config(&c);
    basic_sets(&c);
    memcpy(record, sticky_probe, sizeof(sticky_probe));
    record[sizeof(sticky_probe)] = 0xBD;
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, record, sizeof(record));
    save_config(&c);
    expect_set(true, 1);
    CHECK(strcmp(fx_trace, "PROBE UP\nPIN 1 0\nW 20\nPIN 1 1\nW 50\nC 70\nREAD 5 1\nDOWN\n") == 0);
    CHECK(fx_busy_reads == 0 && fx_reset_count == 0 && probe_downs == 1);
    expect_set(true, 1);

    CASE("exact misses and partial-mask match");
    const uint8_t reply[] = { 0, 255, 6, 7, 7 };
    for (size_t i = 0; i < sizeof(reply); ++i) {

        new_config(&c);
        basic_sets(&c);
        record[sizeof(sticky_probe) - 2u] = i >= 3 ? 0x57 : 7;
        record[sizeof(sticky_probe) - 1u] = i == 3 ? 0x0F : 0xFF;
        fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, record, sizeof(sticky_probe));
        save_config(&c);
        scratch_reply[0] = reply[i];
        expect_set(i == 3, 1);
    }
    scratch_reply[0] = 7;

    CASE("first malformed candidate wins, including a short head");
    const struct {
        uint8_t probe_len;
        uint8_t match_len;
        size_t body_len;
    } invalid[] = {
        { 24, 0, sizeof(sticky_probe) }, { 24, 255, sizeof(sticky_probe) },
        { 0, 1, sizeof(sticky_probe) }, { 24, 1, sizeof(sticky_probe) - 1u },
        { 24, 1, 1u },
    };
    unsigned invalid_mask_reads = 0u;
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        new_config(&c);
        basic_sets(&c);
        memcpy(record, sticky_probe, sizeof(sticky_probe));
        record[1] = invalid[i].probe_len;
        record[2] = invalid[i].match_len;
        fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, record, invalid[i].body_len);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
        save_config(&c);
        const unsigned before = fx_nvs_reads;
        expect_set(false, 0);
        if (invalid[i].match_len == 0u) {
            invalid_mask_reads = fx_nvs_reads - before;
        }
        if (invalid[i].match_len == 255u) {
            CHECK(fx_nvs_reads - before == invalid_mask_reads);
        }
    }
    new_config(&c);
    basic_sets(&c);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
    record[1] = 0;
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, record, sizeof(record));
    save_config(&c);
    expect_set(true, 1);

    CASE("only the first candidate for the loaded display is used");
    memcpy(record, sticky_probe, sizeof(sticky_probe));
    record[0] = 1u;
    record[sizeof(sticky_probe) - 2u] = 6u;
    for (unsigned include_local = 0; include_local < 2; ++include_local) {
        new_config(&c);
        basic_sets(&c);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, record, sizeof(sticky_probe));
        if (include_local) {
            fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
        }
        save_config(&c);
        expect_set(include_local != 0, include_local);
    }

    CASE("a nonzero mask selects only bytes written before END");
    const uint8_t seq[] = { 1, 0x70, 0, 9, 0x14, 1, 0, 0, 0, 9, 0x14, 2 };
    const uint8_t expect[] = { 7, 0 };
    const uint8_t masks[][2] = { { 255, 0 }, { 0, 0 }, { 0, 0 }, { 0, 255 }, { 255, 0 } };
    const uint8_t lengths[] = { 2, 6, 6, sizeof(seq), sizeof(seq) };
    for (size_t i = 0; i < sizeof(lengths); ++i) {
        new_config(&c);
        basic_sets(&c);
        candidate(&c, seq, lengths[i], expect, masks[i], i < 2 ? 1 : 2);
        save_config(&c);
        expect_set(i == 4, i == 4 ? 1 : 0);
    }
    new_config(&c);
    basic_sets(&c);
    const uint8_t after_end[] = { 0, 0, 0, 9, 0x14, 1 };
    candidate(&c, after_end, sizeof(after_end), expect, masks[0], 1);
    save_config(&c);
    expect_set(false, 0);
}

static void check_probe_validation(void)
{
    fx_cfg_t c;
    const uint8_t expect[] = { 7u };
    const uint8_t mask[] = { 255u };

    CASE("unsupported escapes, malformed steps and bounded lengths do no I/O");
    const uint8_t forbidden[] = { 1, 2, 3, 4, 7, 8, 10, 11, 12, 13, 14, 15, 16, 128 };
    for (size_t i = 0; i < sizeof(forbidden); ++i) {
        const uint8_t seq[] = { 1, 0x70, 0, 9, 0x14, 1, 0, forbidden[i], 1, 0, 0, 0, 0 };

        new_config(&c);
        basic_sets(&c);
        candidate(&c, seq, sizeof(seq), expect, mask, 1);
        save_config(&c);
        expect_set(false, 0);
        CHECK(fx_trace_n == 0);
    }
    CASE("a probe refuses CS_SELECT even on a bus with a second chip select");
    const uint8_t select_second[] = {
        1, 0x70, 0, OD_EPD_ESC_READ_SCRATCH, OD_SEQ_PINREF_DATA, 1,
        0, OD_EPD_ESC_CS_SELECT, 1, 0, OD_EPD_SEQ_END,
    };
    display.cs_pin_2 = 7u;
    probe_bus.cs_select = cs_select;
    new_config(&c);
    basic_sets(&c);
    candidate(&c, select_second, sizeof(select_second), expect, mask, 1);
    save_config(&c);
    expect_set(false, 0);
    CHECK(fx_trace_n == 0);
    display.cs_pin_2 = 0xFFu;
    probe_bus.cs_select = NULL;

    const uint8_t malformed[][10] = {
        { 1, 0x70, 0, 9, 0x14, 1, 5, 1, 0, 0 },
        { 1, 0x70, 0, 9, 0x14, 1, 0, 6, 0x10, 3 },
        { 1, 0x70, 0, 9, 0x14, 17 },
        { 1, 0x70, 0, 9, 0x14, 0 },
    };
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); ++i) {
        new_config(&c);
        basic_sets(&c);
        candidate(&c, malformed[i], sizeof(malformed[i]), expect, mask, 1);
        save_config(&c);
        expect_set(false, 0);
    }

    CASE("target without an escape, a valid pin or supported pin operation");
    new_config(&c);
    basic_sets(&c);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
    save_config(&c);
    probe_bus.read_bytes = NULL;
    expect_set(false, 0);
    probe_bus.read_bytes = read_bytes;
    probe_bus.pin_write = NULL;
    expect_set(false, 0);
    probe_bus.pin_write = pin_write;
    display.reset_pin = 0xFF;
    expect_set(false, 0);
    display.reset_pin = 1;
    const uint8_t unsupported[][8] = {
        { 1, 0x70, 0, 9, 0x11, 1, 0, 0 },
        { 0, 6, 0x14, 0, 0, 9, 0x14, 1 },
        { 0, 6, 0x15, 2, 0, 9, 0x14, 1 },
    };
    for (size_t i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); ++i) {
        new_config(&c);
        basic_sets(&c);
        candidate(&c, unsupported[i], sizeof(unsupported[i]), expect, mask, 1);
        save_config(&c);
        expect_set(false, 0);
        CHECK(fx_trace_n == 0);
    }

    CASE("multi-byte read, no END and a never-send command");
    new_config(&c);
    uint8_t b1[sizeof(struct DisplayPanelHead) + OD_PANEL_EXT_V1_LEN] = {
        [sizeof(struct DisplayPanelHead) + OD_PANEL_EXT_VERSION] = 1,
        [sizeof(struct DisplayPanelHead) + OD_PANEL_EXT_FAMILY] = OD_LUT_FAMILY_S6_800,
    };
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, b1, sizeof(b1));
    b1[2] = 1;
    alt(&c, 0, OD_PKT_DISPLAY_PANEL, b1, sizeof(b1));
    mode(&c, 0, 0, false, 0x32);
    mode(&c, 0, 0, true, 0x33);
    const uint8_t seq[] = { 1, 0x90, 0, 9, 0x14, 3, 0, 9, 0x14, 1 };
    candidate(&c, seq, sizeof(seq), (uint8_t[]){ 7, 0x42, 0xA5 },
              (uint8_t[]){ 255, 255, 255 }, 3);
    save_config(&c);
    scratch_reply[1] = 0x42;
    scratch_reply[2] = 0xA5;
    expect_set(true, 1);
    CHECK(strcmp(fx_trace, "PROBE UP\nC 90\nREAD 5 3\nREAD 5 1\nDOWN\n") == 0);
    CHECK(scratch_reads == 2);
}

static void check_per_display_binding(void)
{
    fx_cfg_t c;
    const struct DisplayConfig second = fx_display(4, 8, 4, OD_COLOR_SCHEME_MONO);
    uint8_t second_probe[sizeof(sticky_probe)];

    CASE("each display probes once and keeps its own outcome");
    new_config(&c);
    fx_cfg_legacy(&c, OD_PKT_DISPLAY, &second, sizeof(second));
    basic_sets(&c);
    panel(&c, second.instance_number, false);
    mode(&c, second.instance_number, 0, false, 0x32);
    panel(&c, second.instance_number, true);
    mode(&c, second.instance_number, 0, true, 0x33);
    memcpy(second_probe, sticky_probe, sizeof(second_probe));
    second_probe[0] = second.instance_number;
    second_probe[sizeof(second_probe) - 2u] = 6u;
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, second_probe, sizeof(second_probe));
    save_config(&c);

    expect_set(true, 1);
    CHECK(od_epd_cfg_load_for_drive(&second, &probe_bus));
    CHECK(od_epd_cfg_busy_idle_level() == 0 && probe_ups == 2);
    expect_set(true, 2);
    CHECK(od_epd_cfg_load_for_drive(&second, &probe_bus));
    CHECK(od_epd_cfg_busy_idle_level() == 0 && probe_ups == 2);
}

static void contract_mode(fx_cfg_t *c, bool wrapped, uint8_t index, uint8_t scheme,
                          uint8_t passes, uint8_t version, uint8_t flags, uint8_t tail_len)
{
    const uint8_t seq[] = { 1, 0x32, 0, 3, 0, 0 };
    uint8_t body[sizeof(struct DisplayModeHead) + sizeof(seq) + 3u] = {
        [1] = index, [14] = scheme, [15] = passes, [19] = wrapped ? 3 : 0xFF,
        [35] = sizeof(seq),
    };
    memcpy(body + 2, index == 1 ? "partial" : wrapped ? "alternate" : "full",
           index == 1 ? sizeof("partial") : wrapped ? sizeof("alternate") : sizeof("full"));
    memcpy(body + sizeof(struct DisplayModeHead), seq, sizeof(seq));
    const size_t tail = sizeof(struct DisplayModeHead) + sizeof(seq);
    body[tail] = version;
    body[tail + 1u] = flags;
    body[tail + 2u] = wrapped ? 2 : 15;
    if (wrapped) {
        alt(c, 0, OD_PKT_DISPLAY_MODE, body, tail + tail_len);
    } else {
        fx_cfg_ext(c, OD_PKT_DISPLAY_MODE, body, tail + tail_len);
    }
}

static void check_contract(void)
{
    fx_cfg_t c;

    CASE("literal scheme, passes and AREA/FAST form the whole mode check");
    const struct {
        uint8_t index, scheme, passes, ext_version, flags, tail_len;
        uint8_t base_flags;
        bool panel, usable;
    } cases[] = {
        { 0, 255, 1, 1, 0, 0, 0, true, true },
        { 0, 255, 1, 1, 255, 1, 0, true, true },
        { 0, 255, 1, 2, 255, 2, 0, true, true },
        { 0, 255, 1, 1, OD_DRIVE_MODE_FLAG_EXPERIMENTAL, 3, 0, true, true },
        { 0, 255, 1, 1, OD_DRIVE_MODE_FLAG_AREA, 3, OD_DRIVE_MODE_FLAG_AREA, true, true },
        { 0, 0,   1, 1, 0, 2, 0, true, false },
        { 0, 255, 2, 1, 0, 2, 0, true, false },
        { 0, 255, 1, 1, OD_DRIVE_MODE_FLAG_AREA, 2, 0, true, false },
        { 0, 255, 1, 1, OD_DRIVE_MODE_FLAG_FAST, 2, 0, true, false },
        { 0, 255, 1, 1, 0, 2, 0, false, false },
        { 1, 255, 1, 1, 0, 2, 0, true, false },
        { 2, 255, 1, 1, 0, 2, 0, true, false },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        new_config(&c);
        panel(&c, 0, false);
        contract_mode(&c, false, 0, 255, 1, 1, cases[i].base_flags, 3);
        contract_mode(&c, false, 1, 255, 1, 1, 0, 0);
        if (cases[i].panel) {
            panel(&c, 0, true);
        }
        if (cases[i].index == 2u) {
            contract_mode(&c, true, 0, 255, 1, 1, 0, 0);
        }
        contract_mode(&c, true, cases[i].index, cases[i].scheme, cases[i].passes,
                      cases[i].ext_version, cases[i].flags, cases[i].tail_len);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
        save_config(&c);
        expect_set(cases[i].usable, cases[i].usable ? 1u : 0u);
    }

    CASE("metadata advertises default partial; driving START binds before checking");
    new_config(&c);
    basic_sets(&c);
    contract_mode(&c, false, 1, 255, 1, 1, 0, 0);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
    save_config(&c);
    CHECK(od_display_partial_available());
    CHECK(probe_ups == 0 && fx_trace_n == 0);
    CHECK(!od_display_partial_available_for_drive());
    expect_drive_refusal(1, OD_ERR_DRIVE_BAD_MODE);
    CHECK(od_epd_cfg_busy_idle_level() == 1u);
    CHECK(od_display_partial_available());
    CHECK(od_epd_cfg_busy_idle_level() == 1u);
    CHECK(probe_ups == 1 && probe_downs == 1);
}

static void busy_set(fx_cfg_t *c, bool wrapped)
{
    uint8_t b1[sizeof(struct DisplayPanelHead) + 4u] = {
        [1] = OD_PANEL_FLAG_BUSY_USABLE, [2] = wrapped,
        [3] = 5, [12] = 4, [13] = 1, [14] = 0x10, [15] = 0, [16] = 1,
    };
    uint8_t mode_body[sizeof(struct DisplayModeHead) + 6u] = {
        [14] = 255, [15] = 1, [19] = 255, [35] = 6,
        [37] = 0, [38] = 3, [39] = 0, [40] = 1, [41] = 0, [42] = 0,
    };

    if (wrapped) {
        alt(c, 0, OD_PKT_DISPLAY_PANEL, b1, sizeof(b1));
        alt(c, 0, OD_PKT_DISPLAY_MODE, mode_body, sizeof(mode_body));
    } else {
        fx_cfg_ext(c, OD_PKT_DISPLAY_PANEL, b1, sizeof(b1));
        fx_cfg_ext(c, OD_PKT_DISPLAY_MODE, mode_body, sizeof(mode_body));
    }
}

static void check_healing(void)
{
    fx_cfg_t c;

    for (unsigned outcome = 0; outcome < 4; ++outcome) {
        const bool matches = outcome == 0;

        CASE("cache match, miss, read failure and bus fault");
        new_config(&c);
        busy_set(&c, false);
        busy_set(&c, true);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
        save_config(&c);
        scratch_reply[0] = outcome == 1 ? 6 : 7;
        fail_read = outcome == 2;
        fault_read = outcome == 3;
        expect_set(matches, 1);
        expect_set(matches, 1);
        CHECK(probe_downs == 1 && scratch_reads == 1);
        CHECK(strstr(fx_trace, "C 10") == NULL && fx_busy_reads == 0);
        fx_bus_fault = false;

        CASE("timeouts in standalone sleep and raw BUSY never discard an outcome");
        fx_busy_level = !matches;
        od_epd_cfg_sleep();
        bool still_busy = false;
        od_epd_cfg_raw_busy(5, NULL, &still_busy);
        CHECK(still_busy);
        expect_set(matches, 1);

        CASE("failed presence check discards every outcome");
        od_epd_cfg_forget_probe();
        expect_set(matches, 2);
        fx_bus_fault = false;

        CASE("begin-pass and mode-tail BUSY timeouts discard every outcome");
        expect_drive_refusal(0, OD_ERR_DRIVE_PANEL_BUSY);
        CHECK(od_epd_cfg_last_rc() == OD_EPD_RC_BUSY);
        expect_set(matches, 3);
        fx_bus_fault = false;
        fx_busy_level = matches;
        CHECK(od_epd_cfg_select(0, NULL));
        CHECK(od_epd_cfg_begin_pass(0));
        fx_busy_level = !matches;
        CHECK(!od_epd_cfg_finish());
        CHECK(od_epd_cfg_last_rc() == OD_EPD_RC_BUSY);
        expect_set(matches, 4);
    }
    scratch_reply[0] = 7;
    fail_read = fault_read = false;

    CASE("rail refused at probe start leaves no cached outcome");
    new_config(&c);
    basic_sets(&c);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
    save_config(&c);
    refuse_power = true;
    expect_set(false, 1);
    CHECK(probe_downs == 0 && fx_trace_n == 0);
    refuse_power = false;
    expect_set(true, 2);
    CHECK(probe_downs == 1);
}

static void check_busy_during_pass(void)
{
    fx_cfg_t c;
    const uint8_t planes[] = {
        0, OD_EPD_ESC_IMAGE, 0, OD_EPD_ESC_BUSY, 0, OD_EPD_ESC_IMAGE, 0, OD_EPD_SEQ_END,
    };
    const uint8_t tail[] = { 0, OD_EPD_ESC_IMAGE, 0, OD_EPD_ESC_BUSY, 0, OD_EPD_SEQ_END };
    uint8_t body[sizeof(struct DisplayModeHead) + sizeof(planes)] = {
        [14] = 0xFF, [15] = 1, [19] = 0xFF, [35] = sizeof(planes),
    };

    new_config(&c);
    busy_set(&c, false);
    busy_set(&c, true);
    body[1] = 1u;
    memcpy(body + sizeof(struct DisplayModeHead), planes, sizeof(planes));
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, body, sizeof(body));
    alt(&c, 0, OD_PKT_DISPLAY_MODE, body, sizeof(body));
    body[1] = 2u;
    memcpy(body + 2, "fast", sizeof("fast"));
    body[35] = sizeof(tail);
    memcpy(body + sizeof(struct DisplayModeHead), tail, sizeof(tail));
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, body, sizeof(struct DisplayModeHead) + sizeof(tail));
    alt(&c, 0, OD_PKT_DISPLAY_MODE, body, sizeof(struct DisplayModeHead) + sizeof(tail));
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
    save_config(&c);

    CASE("a BUSY timeout between planes forgets the binding");
    expect_set(true, 1);
    fx_busy_level = 1;
    CHECK(od_epd_cfg_select(1u, NULL));
    CHECK(od_epd_cfg_begin_pass(0));
    fx_busy_level = 0;
    CHECK(!od_epd_cfg_next_plane());
    CHECK(od_epd_cfg_last_rc() == OD_EPD_RC_BUSY);
    expect_set(true, 2);

    CASE("a BUSY timeout in the fast tail forgets the binding");
    fx_busy_level = 1;
    CHECK(od_epd_cfg_select(0u, NULL));
    CHECK(od_epd_cfg_begin_pass_with_fast_tail());
    fx_busy_level = 0;
    CHECK(!od_epd_cfg_finish_with_tail(2u));
    CHECK(od_epd_cfg_last_rc() == OD_EPD_RC_BUSY);
    expect_set(true, 3);
    fx_busy_level = -1;
}

static void check_compressed_sequence_view(void)
{
    fx_cfg_t c;
    // A final uncompressed DEFLATE block containing a command on each side of IMAGE.
    uint8_t body[sizeof(struct DisplayModeHead) + 13u] = {
        [14] = 0xFF, [15] = 1, [19] = 0xFF, [35] = 13, [36] = 0x80,
        [37] = 1, 8, 0, 247, 255, 1, 0x32, 0, OD_EPD_ESC_IMAGE, 1, 0x44, 0, OD_EPD_SEQ_END,
    };

    CASE("a bound mode inflates its own sequence after a default mode was loaded");
    new_config(&c);
    panel(&c, 0, false);
    memcpy(body + 2, "partial", sizeof("partial"));
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, body, sizeof(body));
    panel(&c, 0, true);
    body[16] = 30u;
    body[sizeof(struct DisplayModeHead) + 6u] = 0x33u;
    body[sizeof(struct DisplayModeHead) + 10u] = 0x45u;
    alt(&c, 0, OD_PKT_DISPLAY_MODE, body, sizeof(body));
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
    save_config(&c);
    od_epd_cfg_mode_t hdr;
    CHECK(od_epd_cfg_cached_view(0u) == OD_EPD_CFG_VIEW_UNRESOLVED);
    CHECK(od_epd_cfg_inspect_mode(0u, OD_EPD_CFG_VIEW_ALTERNATE, 0u, &hdr));
    CHECK(hdr.passes == 1u && hdr.color_scheme == 0xFFu && hdr.temp_min_c == 30);
    CHECK(!od_epd_cfg_inspect_mode(0u, OD_EPD_CFG_VIEW_ALTERNATE, 1u, &hdr));
    CHECK(probe_ups == 0 && fx_trace_n == 0u);

    CHECK(od_epd_cfg_load(&display, &probe_bus));
    CHECK(od_epd_cfg_select(0, NULL));
    CHECK(od_epd_cfg_check_pass(0) == OD_EPD_RC_OK);
    CHECK(probe_ups == 0 && fx_trace_n == 0u);

    expect_set(true, 1);
    CHECK(od_epd_cfg_select(0, NULL));
    CHECK(od_epd_cfg_begin_pass(0));
    CHECK(strstr(fx_trace, "C 33\n") != NULL && strstr(fx_trace, "C 32\n") == NULL);
    fx_bus_clear();
    CHECK(od_epd_cfg_cached_view(0u) == OD_EPD_CFG_VIEW_ALTERNATE);
    CHECK(od_epd_cfg_inspect_mode(0u, OD_EPD_CFG_VIEW_DEFAULT, 0u, &hdr));
    CHECK(hdr.temp_min_c == 0 && od_epd_cfg_busy_idle_level() == 1u);
    CHECK(od_epd_cfg_has_usable_default_mode(0u, "partial", 20));
    CHECK(probe_ups == 1 && fx_trace_n == 0u);
    CHECK(od_epd_cfg_write((uint8_t[]){ 0xA5 }, 1u));
    CHECK(od_epd_cfg_finish());
    CHECK(strstr(fx_trace, "C 45\n") != NULL && strstr(fx_trace, "C 44\n") == NULL);

    od_epd_cfg_forget_probe();
    CHECK(od_epd_cfg_cached_view(0u) == OD_EPD_CFG_VIEW_UNRESOLVED);
    scratch_reply[0] = 6u;
    expect_set(false, 2);
    CHECK(od_epd_cfg_cached_view(0u) == OD_EPD_CFG_VIEW_DEFAULT);
    od_epd_cfg_forget_probe();
    fail_read = true;
    expect_set(false, 3);
    CHECK(od_epd_cfg_cached_view(0u) == OD_EPD_CFG_VIEW_UNRESOLVED);
    fail_read = false;
    scratch_reply[0] = 7u;
}

static int check_candidate_escape_draw(void)
{
    fx_cfg_t c;
    const uint8_t seq[] = {
        0, OD_EPD_ESC_TEMP_PATCH, 0xE6, 1, 20, 0xE8, 0xEE,
        0, OD_EPD_ESC_PIXEL_XFORM, 0, 3, 0, 0,
        1, 0x10, 0, OD_EPD_ESC_IMAGE, 0, OD_EPD_SEQ_END,
    };
    uint8_t mode_body[sizeof(struct DisplayModeHead) + sizeof(seq)] = {
        [14] = 0xFF, [15] = 1, [19] = 0xFF, [35] = sizeof(seq),
    };

    CASE("alternate draw with both candidate escapes");
    new_config(&c);
    panel(&c, 0, false);
    mode(&c, 0, 0, false, 0x32);
    panel(&c, 0, true);
    memcpy(mode_body + sizeof(struct DisplayModeHead), seq, sizeof(seq));
    alt(&c, 0, OD_PKT_DISPLAY_MODE, mode_body, sizeof(mode_body));
    fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, sticky_probe, sizeof(sticky_probe));
    save_config(&c);
    expect_set(true, 1);
    CHECK(od_epd_cfg_select(0, NULL));
    fx_bus_clear();
    const int rc = od_epd_cfg_check_pass(0);
    CHECK(fx_trace_n == 0);
    CHECK(rc == OD_EPD_RC_OK);
    fx_temperature_c = 20;
    CHECK(od_epd_cfg_begin_pass(0));
    const uint8_t frame[4] = { 0xA5, 0xA5, 0xA5, 0xA5 };
    CHECK(od_epd_cfg_write(frame, sizeof(frame)));
    CHECK(od_epd_cfg_finish());
    CHECK(strstr(fx_trace, "C e6\nD e8\n") != NULL);
    CHECK(fx_data_bytes == 9);
    return OD_CHECK_REPORT("panel_candidate_escape_draw");
}

/* The preset composer sends default-only, probe-only and full Sticky configs. */
static bool read_sticky_config(void)
{
    uint8_t blob[OD_CONFIG_MAX_SIZE];

    if (fread(blob, 1u, 2u, stdin) != 2u) {
        return false;
    }
    const size_t len = (size_t)blob[0] | ((size_t)blob[1] << 8);
    if (len < 5u || len > sizeof(blob) || fread(blob + 2, 1u, len - 2u, stdin) != len - 2u ||
        od_config_parse(&ident_config, od_span_make(blob, len), NULL) != OD_CFG_TLV_OK ||
        ident_config.display_count != 1u) {
        return false;
    }
    display = ident_config.displays[0];
    fx_store_payload(blob, (uint32_t)len);
    od_epd_cfg_forget_probe();
    return true;
}

static void start_sticky_full(void)
{
    od_color_geometry_t frame = { 0 };

    CHECK(od_color_display_geometry(&display, display.color_scheme, &frame) == OD_COLOR_OK);
    CHECK(frame.total_bytes == 48000u);
    CHECK(od_display_begin_full(&frame) == OD_DISPLAY_OK);
}

static bool write_sticky_frame(uint32_t size)
{
    const uint8_t first[] = { 0xA5, 0x00, 0xFF, 0x81 };
    static const uint8_t rest[256];

    if (!od_display_write(0, first, sizeof(first))) {
        return false;
    }
    for (uint32_t off = sizeof(first); off < size;) {
        const uint32_t n = size - off < sizeof(rest) ? size - off : sizeof(rest);

        if (!od_display_write(off, rest, n)) {
            return false;
        }
        off += n;
    }
    return true;
}

static void sticky_default_draws(uint32_t trace_crc[3])
{
    fx_busy_level = 0;
    CHECK(od_display_partial_available_for_drive());
    CHECK(od_epd_cfg_mode_count() == 3u);

    for (uint8_t mode = 0; mode < 3u; ++mode) {
        fx_bus_clear();
        uint32_t bytes = 48000u;

        if (mode == 0u) {
            start_sticky_full();
        } else if (mode == 1u) {
            CHECK(od_display_begin_partial(8, 8, 16, 8, 16) == OD_DISPLAY_OK);
            bytes = 32u;
        } else {
            allow_xfer_adopt = true;
            CHECK(start_drive(2) == OD_CMD_OK);
            allow_xfer_adopt = false;
            CHECK(ident_reply_len == 5u && ident_reply[0] == RESP_ACK &&
                  ident_reply[1] == RESP_DRIVE_WRITE_START && ident_reply[2] == 2u);
            bytes = 96000u;
        }
        CHECK(write_sticky_frame(bytes));
        CHECK(od_display_refresh(0));
        CHECK(!fx_trace_overflow);
        trace_crc[mode] = od_config_store_crc32((const uint8_t *)fx_trace, (uint32_t)fx_trace_n);
    }
}

static void check_sticky_boot(bool partial, unsigned reads)
{
    CHECK(od_epd_cfg_load(&display, &probe_bus));
    fx_bus_clear();
    boot_partial_available = !partial;
    CHECK(od_display_boot(&ident_config, NULL) == OD_DISPLAY_OK);
    CHECK(boot_partial_available == partial);
    CHECK(scratch_reads == reads && fx_reset_count == 1u);
    const char *up = strstr(fx_trace, "DRAW UP\n");
    CHECK(up != NULL && strstr(up + 1, "DRAW UP\n") == NULL);
}

static int check_shipped_sticky(void)
{
    uint32_t default_trace[3];
    od_cfg_entry_t probe = { 0 };
    uint8_t probe_body[sizeof(sticky_probe)];
    uint8_t seq[sizeof(SSD2677_FULL_SEQ)];
    struct DisplayModeHead hdr = { 0 };

    CASE("Sticky without candidate packets");
    if (!read_sticky_config()) {
        CHECK(false);
        return OD_CHECK_REPORT("sticky_panel_candidates");
    }
    fx_busy_level = 0;
    check_sticky_boot(true, 0);
    sticky_default_draws(default_trace);
    CHECK(scratch_reads == 0u);

    CASE("Sticky boot hides partial text when the probe has no alternate drive set");
    if (!read_sticky_config()) {
        CHECK(false);
        return OD_CHECK_REPORT("sticky_panel_candidates");
    }
    check_sticky_boot(false, 0);

    CASE("shipped Sticky probe and full sequence");
    if (!read_sticky_config()) {
        CHECK(false);
        return OD_CHECK_REPORT("sticky_panel_candidates");
    }
    CHECK(od_cfg_index_build_for_candidate(0, &probe) == 4);
    CHECK(probe.len == sizeof(sticky_probe));
    CHECK(od_cfg_read(&probe, 0, probe_body, sizeof(probe_body)) == sizeof(probe_body) &&
          memcmp(probe_body, sticky_probe, sizeof(probe_body)) == 0);
    CHECK(od_cfg_alt_slot_limit(0) == 2);
    const od_cfg_entry_t *alt_panel = od_cfg_alt_entry(0, 0);
    struct DisplayPanelHead panel_hdr = { 0 };
    CHECK(alt_panel != NULL && alt_panel->type == OD_PKT_DISPLAY_PANEL &&
          od_cfg_read(alt_panel, 0, (uint8_t *)&panel_hdr, sizeof(panel_hdr)) == sizeof(panel_hdr) &&
          panel_hdr.busy_idle_level == 1u && panel_hdr.busy_timeout_ms == 35000u);
    const od_cfg_entry_t *full = od_cfg_alt_entry(0, 1);
    CHECK(full != NULL && full->type == OD_PKT_DISPLAY_MODE && full->sub == 0u);
    CHECK(od_cfg_read(full, 0, (uint8_t *)&hdr, sizeof(hdr)) == sizeof(hdr));
    CHECK(hdr.seq_len == sizeof(SSD2677_FULL_SEQ));
    CHECK(od_cfg_read(full, sizeof(hdr), seq, sizeof(seq)) == sizeof(seq) &&
          memcmp(seq, SSD2677_FULL_SEQ, sizeof(seq)) == 0);

    CASE("shipped Sticky with SSD2677");
    fx_busy_level = 1;
    check_sticky_boot(false, 1);
    CHECK(od_epd_cfg_drive_resolved());
    expect_set(true, 1);
    CHECK(scratch_reads == 1u);
    CHECK(od_epd_cfg_mode_count() == 1u);
    if (od_epd_cfg_busy_idle_level() != 1u) {
        return OD_CHECK_REPORT("sticky_panel_candidates");
    }
    CHECK(!od_display_partial_available_for_drive());
    CHECK(od_display_begin_partial(8, 8, 16, 8, 16) == OD_DISPLAY_BAD_MODE);
    expect_drive_refusal(2, OD_ERR_DRIVE_BAD_MODE);

    fx_bus_clear();
    start_sticky_full();
    const unsigned data_before = fx_data_bytes;
    CHECK(write_sticky_frame(48000u));
    CHECK(fx_data_bytes - data_before == 96000u);
    CHECK(od_display_refresh(0));
    CHECK(!fx_trace_overflow);
    CHECK(strstr(fx_trace, "C e6\nD ee\nC a5\nW 20\nW 10\nC 10\nD cc 33 00 00 ff ff c0 03\n") != NULL);
    CHECK(strstr(fx_trace, "C 04\nW 20\nC 12\nD 00\nW 20\nC 02\nD 00\nW 20\n"
                           "C 02\nD 00\nW 20\nC 07\nD a5\nW 200\n") != NULL);
    CHECK(fx_busy_reads == 8u);

    CASE("Sticky sleep reload uses the cached binding");
    CHECK(od_epd_cfg_load(&display, &probe_bus));
    CHECK(od_epd_cfg_mode_count() == 3u);
    fx_bus_clear();
    expect_set(true, 1);
    od_epd_cfg_sleep();
    CHECK(strcmp(fx_trace, "C 02\nD 00\nW 20\nC 07\nD a5\nW 200\n") == 0);

    CASE("shipped Sticky probe misses preserve default full, partial and gray4 draws");
    const uint8_t misses[] = { 0x00, 0xFF, 0x12 };
    for (size_t i = 0; i < sizeof(misses); ++i) {
        uint32_t trace[3];

        scratch_reply[0] = misses[i];
        od_epd_cfg_forget_probe();
        sticky_default_draws(trace);
        CHECK(scratch_reads == i + 2u);
        CHECK(memcmp(trace, default_trace, sizeof(trace)) == 0);
        check_sticky_boot(true, (unsigned)i + 2u);
    }

    CASE("Sticky boot hides partial text when upload geometry forbids it");
    display.frame_scan = OD_FRAME_SCAN_MIRROR_X;
    check_sticky_boot(false, 4);
    display = ident_config.displays[0];

    CASE("Sticky boot hides partial text when the probe fails");
    fail_read = true;
    od_epd_cfg_forget_probe();
    check_sticky_boot(false, 5);
    CASE("Sticky boot hides partial text when the probe cannot run");
    probe_bus.read_bytes = NULL;
    od_epd_cfg_forget_probe();
    check_sticky_boot(false, 5);
    return OD_CHECK_REPORT("sticky_panel_candidates");
}
#endif

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
#if OD_CAP_PANEL_CANDIDATES
    display = fx_display(0, 8, 4, OD_COLOR_SCHEME_MONO);
    probe_bus = FX_BUS;
    probe_bus.pin_write = pin_write;
    probe_bus.read_bytes = read_bytes;
    probe_bus.pin_supported = pin_supported;
    probe_bus.temperature_c = fx_bus_temperature;
    if (argc == 2 && strcmp(argv[1], "--escape-draw") == 0) {
        return check_candidate_escape_draw();
    }
    if (argc == 2 && strcmp(argv[1], "--sticky") == 0) {
        return check_shipped_sticky();
    }
#endif
    check_views();
#if OD_CAP_PANEL_CANDIDATES
    check_invalid_and_duplicate();
    check_overflow();
#if OD_CAP_IMGSTORE
    check_admission_overflow();
#endif
    check_records();
    check_probe_validation();
    check_per_display_binding();
    check_contract();
    check_healing();
    check_busy_during_pass();
    check_compressed_sequence_view();
#endif
    return OD_CHECK_REPORT("panel_candidates");
}
