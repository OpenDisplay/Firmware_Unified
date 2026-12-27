/* Named mode validation with production NVS walking and the recording panel bus. */
#include "drive_fixture.h"
#include "od_check.h"

#include "od_cfg_index.h"
#include "od_drive_app.h"
#include "od_epd.h"

/* B1 and AE from opendisplay-protocol tests/drive_vectors.json (dd2b8b3). */
static const uint8_t vector_panel[] = {
    0x00u, 0x03u, 0x01u, 0x30u, 0x75u, 0x00u, 0x00u, 0x00u, 0x01u, 0x02u, 0x03u, 0x04u,
    0x08u, 0x02u, 0x02u, 0x00u, 0x02u, 0x07u, 0xa5u, 0x00u, 0x00u, 0x01u, 0x1eu, 0x00u,
    0x01u, 0x00u, 0x00u, 0x14u, 0x02u, 0x78u,
};
static const uint8_t vector_mode[] = {
    0x00u, 0x01u, 0x63u, 0x6fu, 0x6cu, 0x6fu, 0x75u, 0x72u, 0x31u, 0x36u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x0au, 0x03u, 0x12u, 0x1eu, 0x01u, 0x00u, 0x01u, 0x01u, 0xffu, 0xffu,
    0xffu, 0xffu, 0xffu, 0x00u, 0x14u, 0x41u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x63u,
    0x00u, 0x02u, 0x4du, 0x78u, 0x03u, 0x00u, 0x0fu, 0xa9u, 0x00u, 0x02u, 0x07u, 0x00u,
    0x01u, 0x00u, 0x07u, 0xffu, 0x00u, 0xffu, 0x01u, 0xffu, 0x02u, 0xffu, 0x03u, 0xffu,
    0x04u, 0x04u, 0x03u, 0x10u, 0x54u, 0x44u, 0x08u, 0x06u, 0x05u, 0x00u, 0x3fu, 0x0au,
    0x25u, 0x12u, 0x1au, 0x00u, 0x02u, 0x02u, 0x00u, 0x30u, 0xffu, 0x06u, 0x02u, 0x50u,
    0x37u, 0x03u, 0x60u, 0x02u, 0x02u, 0x05u, 0x61u, 0x00u, 0xa8u, 0x01u, 0x80u, 0x02u,
    0xe7u, 0x1cu, 0x02u, 0xe3u, 0x22u, 0x02u, 0xb4u, 0xd0u, 0x02u, 0xb5u, 0x03u, 0x02u,
    0xe9u, 0x01u, 0x00u, 0x02u, 0x02u, 0x00u, 0x82u, 0xffu, 0xffu, 0x01u, 0x20u, 0x00u,
    0x04u, 0x01u, 0x10u, 0x00u, 0x03u, 0x01u, 0x04u, 0x00u, 0x01u, 0x02u, 0x12u, 0x00u,
    0x00u, 0x01u, 0x00u, 0x00u, 0x01u, 0x01u, 0x01u, 0xffu,
};

#define VECTOR_K 0x9a02d9fcu
#define ALTERNATE_K 0xc91b6af0u /* Same vector with K's binding byte set to one. */

static const uint8_t recipe[] = {
    0u, 4u, 1u, 0u, OD_EPD_ESC_READ_SCRATCH, OD_SEQ_PINREF_DATA, 1u, 7u, 0xffu,
};

static od_epd_cfg_bus_t bus;
static unsigned probe_ups, probe_downs, probe_reads;
static uint8_t probe_value;
static bool probe_fail;
static uint8_t scratch[2048];

enum { TEST_BOARD = 42u };

bool od_drive_app_panel_up(const struct DisplayConfig *display)
{
    (void)display;
    ++probe_ups;
    return true;
}

void od_drive_app_panel_down(void) { ++probe_downs; }

static bool read_probe(uint8_t pin, uint8_t *data, uint8_t length)
{
    CHECK(pin == 5u && length == 1u);
    ++probe_reads;
    if (length != 1u) {
        return false;
    }
    data[0] = probe_value;
    return !probe_fail;
}

static bool select_cs(uint8_t which)
{
    fx_trace_line(which == 0u ? "CS 0" : "CS 1");
    return true;
}

static bool write_pin(uint8_t pin, uint8_t level)
{
    (void)pin;
    (void)level;
    fx_trace_line("PIN");
    return true;
}

static void no_panel_io(void)
{
    CHECK(fx_trace_n == 0u && fx_busy_reads == 0u);
    CHECK(probe_ups == 0u && probe_downs == 0u && probe_reads == 0u);
}

static struct DisplayConfig vector_display(void)
{
    struct DisplayConfig display = fx_display(0u, 168u, 384u, OD_COLOR_SCHEME_BWRY);
    display.panel_ic_type = 0x001eu;
    return display;
}

static void start_config(fx_cfg_t *cfg, const struct DisplayConfig *display)
{
    fx_cfg_begin(cfg, OD_CONFIG_VERSION);
    fx_cfg_legacy_head(cfg, display);
}

static void store_config(fx_cfg_t *cfg)
{
    static uint8_t workspace[OD_CONFIG_STORE_MAX_RECORD];

    fx_cfg_finish(cfg);
    CHECK(od_config_store_save(workspace, sizeof workspace, cfg->b, cfg->n) == OD_CONFIG_STORE_OK);
    fx_bus_clear();
    probe_ups = probe_downs = probe_reads = 0u;
}

static void set_record(fx_cfg_t *cfg, bool alternate, uint8_t type, od_span_t body)
{
    uint8_t wrapper[sizeof(struct DisplayAltHead) + sizeof fxp_ep29yr_168x384_001e_3];

    if (!alternate) {
        fx_cfg_ext(cfg, type, body.p, body.n);
        return;
    }
    CHECK(body.n + sizeof(struct DisplayAltHead) <= sizeof wrapper);
    wrapper[0] = body.p[0];
    wrapper[1] = type;
    memcpy(wrapper + sizeof(struct DisplayAltHead), body.p, body.n);
    fx_cfg_ext(cfg, OD_PKT_DISPLAY_ALT, wrapper, body.n + sizeof(struct DisplayAltHead));
}

static void vector_set(fx_cfg_t *cfg, bool alternate, od_span_t panel, od_span_t mode,
                       od_span_t lut1)
{
    uint8_t mode0[sizeof fxp_ep29yr_168x384_001e_1];

    memcpy(mode0, fxp_ep29yr_168x384_001e_1, sizeof mode0);
    if (alternate) {
        memcpy(mode0 + offsetof(struct DisplayModeHead, mode_name), "alt-full", sizeof "alt-full");
    }
    set_record(cfg, alternate, OD_PKT_DISPLAY_PANEL, panel);
    set_record(cfg, alternate, OD_PKT_DISPLAY_MODE, od_span_make(mode0, sizeof mode0));
    set_record(cfg, alternate, OD_PKT_DISPLAY_MODE, mode);
    set_record(cfg, alternate, OD_PKT_DISPLAY_LUT,
               od_span_make(fxp_ep29yr_168x384_001e_3, sizeof fxp_ep29yr_168x384_001e_3));
    if (lut1.n != 0u) {
        set_record(cfg, alternate, OD_PKT_DISPLAY_LUT, lut1);
    }
}

static void full_vector(fx_cfg_t *cfg, bool alternate)
{
    vector_set(cfg, alternate, od_span_make(vector_panel, sizeof vector_panel),
               od_span_make(vector_mode, sizeof vector_mode),
               od_span_make(fxp_ep29yr_168x384_001e_4, sizeof fxp_ep29yr_168x384_001e_4));
}

static bool fingerprint(const struct DisplayConfig *display, od_epd_cfg_view_t view, uint32_t *out)
{
    return od_epd_cfg_stored_fingerprint(display, od_config_store_generation(), view, 1u, out);
}

static bool preflight(const struct DisplayConfig *display, od_epd_cfg_view_t view,
                      od_epd_cfg_stored_mode_t *out)
{
    return od_epd_cfg_preflight_stored(display, od_config_store_generation(), view, 1u, &bus,
                                      od_mut_span_make(scratch, sizeof scratch), out);
}

static void test_vector(void)
{
    const struct DisplayConfig display = vector_display();
    od_epd_cfg_stored_mode_t mode = {0};
    uint32_t key = 0u;
    fx_cfg_t cfg;

    CASE("canonical K covers exact B1, AE and AF bodies including repeated LUT slot 1");
    start_config(&cfg, &display);
    full_vector(&cfg, false);
    store_config(&cfg);
    CHECK(fingerprint(&display, OD_EPD_CFG_VIEW_DEFAULT, &key) && key == VECTOR_K);
    CHECK(preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    CHECK(mode.fingerprint == VECTOR_K && mode.passes == 3u && mode.color_scheme == OD_COLOR_SCHEME_BWRY16);
    CHECK(mode.geometry.total_bytes == 16128u && mode.total_bytes == 48384u);
    CHECK(mode.temp_min_c == 18 && mode.temp_max_c == 30 && mode.temp_policy == OD_DRIVE_TEMP_SUBSTITUTE);
    no_panel_io();

    CASE("packet numbers, calibration and later duplicate packets leave K alone");
    start_config(&cfg, &display);
    cfg.counter = 37u;
    full_vector(&cfg, false);
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_CAL, fxp_ep29yr_168x384_001e_5, sizeof fxp_ep29yr_168x384_001e_5);
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_MODE, vector_mode, sizeof(struct DisplayModeHead));
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_LUT, "\x00\x00", 2u);
    store_config(&cfg);
    CHECK(fingerprint(&display, OD_EPD_CFG_VIEW_DEFAULT, &key) && key == VECTOR_K);

    CASE("the stored name is part of K");
    uint8_t edited[sizeof vector_mode];
    memcpy(edited, vector_mode, sizeof edited);
    edited[offsetof(struct DisplayModeHead, mode_name)] = 'C';
    start_config(&cfg, &display);
    vector_set(&cfg, false, od_span_make(vector_panel, sizeof vector_panel),
               od_span_make(edited, sizeof edited),
               od_span_make(fxp_ep29yr_168x384_001e_4, sizeof fxp_ep29yr_168x384_001e_4));
    store_config(&cfg);
    CHECK(fingerprint(&display, OD_EPD_CFG_VIEW_DEFAULT, &key) && key != VECTOR_K);

    CASE("preflight rejects a corrupt waveform even when its stored bytes can be fingerprinted");
    uint8_t lut[sizeof fxp_ep29yr_168x384_001e_4];
    memcpy(lut, fxp_ep29yr_168x384_001e_4, sizeof lut);
    lut[sizeof lut - 1u] ^= 1u;
    start_config(&cfg, &display);
    vector_set(&cfg, false, od_span_make(vector_panel, sizeof vector_panel),
               od_span_make(vector_mode, sizeof vector_mode), od_span_make(lut, sizeof lut));
    store_config(&cfg);
    CHECK(!preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    no_panel_io();

    CASE("a compressed first matching LUT cannot fall back to a later plain copy");
    const uint8_t bad_compressed[] = {0u, OD_LUT_SLOT_COMPRESSED | 1u, 0u, 0u, 0xffu};
    start_config(&cfg, &display);
    vector_set(&cfg, false, od_span_make(vector_panel, sizeof vector_panel),
               od_span_make(vector_mode, sizeof vector_mode),
               od_span_make(bad_compressed, sizeof bad_compressed));
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_LUT, fxp_ep29yr_168x384_001e_4, sizeof fxp_ep29yr_168x384_001e_4);
    store_config(&cfg);
    CHECK(!preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    no_panel_io();

    CASE("a missing used slot cannot produce K");
    start_config(&cfg, &display);
    vector_set(&cfg, false, od_span_make(vector_panel, sizeof vector_panel),
               od_span_make(vector_mode, sizeof vector_mode), od_span_make(NULL, 0u));
    store_config(&cfg);
    CHECK(!fingerprint(&display, OD_EPD_CFG_VIEW_DEFAULT, &key));
    CHECK(!preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    no_panel_io();
}

static od_epd_cfg_stored_qualification_t qualification(const struct DisplayConfig *display,
                                                       od_epd_cfg_view_t view, od_span_t recipe_bytes)
{
    od_epd_cfg_stored_mode_t mode = {0};

    CHECK(preflight(display, view, &mode));
    return (od_epd_cfg_stored_qualification_t){
        .board = TEST_BOARD,
        .panel_ic = display->panel_ic_type,
        .mode = 1u,
        .view = view,
        .recipe = recipe_bytes,
        .behavior_crc = mode.behavior_crc,
        .sleep_crc = mode.sleep_crc,
        .temp_policies = 1u << mode.temp_policy,
        .temp_min_c = mode.temp_min_c,
        .temp_max_c = mode.temp_max_c,
    };
}

static bool qualified(const struct DisplayConfig *display, uint32_t board,
                      const od_epd_cfg_stored_qualification_t *entry, od_epd_cfg_stored_mode_t *out)
{
    return od_epd_cfg_stored_qualified(display, od_config_store_generation(), board, entry, &bus,
                                       od_mut_span_make(scratch, sizeof scratch), out);
}

static void test_qualification(void)
{
    const struct DisplayConfig display = vector_display();
    od_epd_cfg_stored_mode_t mode = {0};
    fx_cfg_t cfg;

    CASE("qualification is local to the actual board and panel");
    start_config(&cfg, &display);
    full_vector(&cfg, false);
    store_config(&cfg);
    od_epd_cfg_stored_qualification_t entry =
        qualification(&display, OD_EPD_CFG_VIEW_DEFAULT, od_span_make(NULL, 0u));
    CHECK(qualified(&display, TEST_BOARD, &entry, &mode));
    CHECK(!qualified(&display, TEST_BOARD + 1u, &entry, &mode));
    CHECK(!qualified(&display, TEST_BOARD, NULL, &mode));
    entry.panel_ic ^= 1u;
    CHECK(!qualified(&display, TEST_BOARD, &entry, &mode));
    entry.panel_ic = display.panel_ic_type;
    no_panel_io();

    CASE("a changed label and narrower qualified window are allowed with a new K");
    uint8_t edited[sizeof vector_mode];
    memcpy(edited, vector_mode, sizeof edited);
    edited[offsetof(struct DisplayModeHead, mode_name)] = 'C';
    ++edited[offsetof(struct DisplayModeHead, temp_min_c)];
    --edited[offsetof(struct DisplayModeHead, temp_max_c)];
    const od_span_t panel = od_span_make(vector_panel, sizeof vector_panel);
    const od_span_t lut = od_span_make(fxp_ep29yr_168x384_001e_4, sizeof fxp_ep29yr_168x384_001e_4);
    start_config(&cfg, &display);
    vector_set(&cfg, false, panel, od_span_make(edited, sizeof edited), lut);
    store_config(&cfg);
    CHECK(qualified(&display, TEST_BOARD, &entry, &mode));
    CHECK(mode.fingerprint != VECTOR_K);
    no_panel_io();

    CASE("the same decoded sequence qualifies with a different stored encoding");
    static const uint8_t deflated[] = {
        0x63u, 0xf2u, 0xadu, 0x60u, 0x66u, 0xe0u, 0x5fu, 0xc9u, 0xc0u, 0xc4u, 0xceu, 0xc0u,
        0xc8u, 0xc0u, 0xfeu, 0x9fu, 0xe1u, 0x3fu, 0xe3u, 0x7fu, 0xa6u, 0xffu, 0xccu, 0xffu,
        0x59u, 0x58u, 0x98u, 0x05u, 0x42u, 0x5cu, 0x38u, 0xd8u, 0x58u, 0x19u, 0xecu, 0xb9u,
        0x54u, 0x85u, 0xa4u, 0x18u, 0x98u, 0x98u, 0x18u, 0x0cu, 0xfeu, 0xb3u, 0x31u, 0x05u,
        0x98u, 0x33u, 0x27u, 0x30u, 0x31u, 0xb1u, 0x26u, 0x32u, 0xacu, 0x60u, 0x6cu, 0x60u,
        0x7au, 0x2eu, 0xc3u, 0xf4u, 0x58u, 0x89u, 0x69u, 0xcbu, 0x05u, 0xa6u, 0xadu, 0xccu,
        0x4cu, 0x2fu, 0x19u, 0x41u, 0x4au, 0x9au, 0xfeu, 0xffu, 0x67u, 0x54u, 0x60u, 0x60u,
        0x61u, 0x14u, 0x60u, 0x60u, 0x66u, 0x64u, 0x61u, 0x60u, 0x64u, 0x12u, 0x62u, 0x00u,
        0x1au, 0xcau, 0x00u, 0x00u,
    };
    const size_t header_len = sizeof(struct DisplayModeHead);
    enum { VECTOR_SEQUENCE_BYTES = 99u };
    const size_t tail_at = header_len + VECTOR_SEQUENCE_BYTES;
    uint8_t compressed[sizeof vector_mode - VECTOR_SEQUENCE_BYTES + sizeof deflated];

    memcpy(compressed, vector_mode, header_len);
    compressed[offsetof(struct DisplayModeHead, seq_len)] = sizeof deflated;
    compressed[offsetof(struct DisplayModeHead, seq_len) + 1u] = OD_MODE_SEQ_COMPRESSED >> 8;
    memcpy(compressed + header_len, deflated, sizeof deflated);
    memcpy(compressed + header_len + sizeof deflated, vector_mode + tail_at,
           sizeof vector_mode - tail_at);
    start_config(&cfg, &display);
    vector_set(&cfg, false, panel, od_span_make(compressed, sizeof compressed), lut);
    store_config(&cfg);
    CHECK(qualified(&display, TEST_BOARD, &entry, &mode));
    CHECK(mode.fingerprint != VECTOR_K);
    no_panel_io();

    CASE("widening the window, making it advisory or changing a pass patch requires qualification");
    const struct {
        size_t offset;
        uint8_t value;
    } edits[] = {
        {offsetof(struct DisplayModeHead, temp_min_c), 17u},
        {offsetof(struct DisplayModeHead, temp_policy), OD_DRIVE_TEMP_ADVISORY},
        {offsetof(struct DisplayModeHead, vsn1) + 1u, 0x15u},
    };
    for (unsigned i = 0u; i < sizeof edits / sizeof edits[0]; ++i) {
        memcpy(edited, vector_mode, sizeof edited);
        edited[edits[i].offset] = edits[i].value;
        start_config(&cfg, &display);
        vector_set(&cfg, false, panel, od_span_make(edited, sizeof edited), lut);
        store_config(&cfg);
        CHECK(!qualified(&display, TEST_BOARD, &entry, &mode));
        no_panel_io();
    }

    CASE("0/0 cannot satisfy a restrictive qualification even when it contains zero");
    od_epd_cfg_stored_qualification_t winter = entry;
    winter.temp_min_c = -5;
    winter.temp_max_c = 5;
    memcpy(edited, vector_mode, sizeof edited);
    edited[offsetof(struct DisplayModeHead, temp_min_c)] = 0u;
    edited[offsetof(struct DisplayModeHead, temp_max_c)] = 0u;
    for (uint8_t policy = OD_DRIVE_TEMP_SUBSTITUTE; policy <= OD_DRIVE_TEMP_REJECT; ++policy) {
        winter.temp_policies = 1u << policy;
        edited[offsetof(struct DisplayModeHead, temp_policy)] = policy;
        start_config(&cfg, &display);
        vector_set(&cfg, false, panel, od_span_make(edited, sizeof edited), lut);
        store_config(&cfg);
        CHECK(!preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
        CHECK(!qualified(&display, TEST_BOARD, &winter, &mode));
    }
    CASE("0/0 permits an explicitly qualified advisory mode");
    winter.temp_policies = 1u << OD_DRIVE_TEMP_ADVISORY;
    edited[offsetof(struct DisplayModeHead, temp_policy)] = OD_DRIVE_TEMP_ADVISORY;
    start_config(&cfg, &display);
    vector_set(&cfg, false, panel, od_span_make(edited, sizeof edited), lut);
    store_config(&cfg);
    CHECK(qualified(&display, TEST_BOARD, &winter, &mode));
    no_panel_io();

    CASE("an unqualified sleep ending prevents named operation");
    uint8_t sleep[sizeof vector_panel];
    memcpy(sleep, vector_panel, sizeof sleep);
    sleep[offsetof(struct DisplayPanelHead, sleep_seq_len)] = 0u;
    start_config(&cfg, &display);
    vector_set(&cfg, false, od_span_make(sleep, sizeof(struct DisplayPanelHead)),
               od_span_make(vector_mode, sizeof vector_mode), lut);
    store_config(&cfg);
    CHECK(!qualified(&display, TEST_BOARD, &entry, &mode));
    no_panel_io();
}

static void test_binding(void)
{
    const struct DisplayConfig display = vector_display();
    const od_span_t expected = od_span_make(recipe, sizeof recipe);
    const od_span_t absent = od_span_make(NULL, 0u);
    uint8_t different[sizeof recipe];
    od_epd_cfg_stored_mode_t mode = {0};
    uint32_t key = 0u;
    fx_cfg_t cfg;

    CASE("a fixed-controller signature requires proven absence of B4");
    start_config(&cfg, &display);
    full_vector(&cfg, false);
    store_config(&cfg);
    CHECK(od_epd_cfg_stored_recipe(&display, od_config_store_generation(), absent));
    CHECK(!od_epd_cfg_stored_recipe(&display, od_config_store_generation(), expected));
    no_panel_io();

    CASE("an exact recipe permits inspecting both sets without binding or power");
    start_config(&cfg, &display);
    full_vector(&cfg, false);
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_CANDIDATE, recipe, sizeof recipe);
    full_vector(&cfg, true);
    store_config(&cfg);
    const uint32_t generation = od_config_store_generation();
    CHECK(od_epd_cfg_stored_recipe(&display, generation, expected));
    CHECK(!od_epd_cfg_stored_recipe(&display, generation, absent));
    CHECK(fingerprint(&display, OD_EPD_CFG_VIEW_DEFAULT, &key) && key == VECTOR_K);
    CHECK(fingerprint(&display, OD_EPD_CFG_VIEW_ALTERNATE, &key) && key == ALTERNATE_K);
    CHECK(od_epd_cfg_cached_view(display.instance_number) == OD_EPD_CFG_VIEW_UNRESOLVED);
    const od_epd_cfg_stored_qualification_t alt =
        qualification(&display, OD_EPD_CFG_VIEW_ALTERNATE, expected);
    const od_epd_cfg_stored_qualification_t base =
        qualification(&display, OD_EPD_CFG_VIEW_DEFAULT, expected);
    CHECK(!qualified(&display, TEST_BOARD, &alt, &mode));
    CHECK(!qualified(&display, TEST_BOARD, &base, &mode));
    no_panel_io();

    CASE("a successful live match is cached until the config changes");
    probe_value = 7u;
    CHECK(od_epd_cfg_load_for_drive(&display, &bus));
    CHECK(od_epd_cfg_cached_view(display.instance_number) == OD_EPD_CFG_VIEW_ALTERNATE);
    CHECK(od_epd_cfg_find_mode("alt-full") == 0);
    CHECK(preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode) && mode.fingerprint == VECTOR_K);
    CHECK(od_epd_cfg_find_mode("alt-full") == 0);
    CHECK(qualified(&display, TEST_BOARD, &alt, &mode) && mode.fingerprint == ALTERNATE_K);
    CHECK(!qualified(&display, TEST_BOARD, &base, &mode));
    CHECK(probe_ups == 1u && probe_downs == 1u && probe_reads == 1u);

    CASE("a successful non-match authorizes only the qualified default");
    od_epd_cfg_forget_probe();
    probe_value = 6u;
    CHECK(od_epd_cfg_load_for_drive(&display, &bus));
    CHECK(od_epd_cfg_cached_view(display.instance_number) == OD_EPD_CFG_VIEW_DEFAULT);
    CHECK(qualified(&display, TEST_BOARD, &base, &mode) && mode.fingerprint == VECTOR_K);
    CHECK(!qualified(&display, TEST_BOARD, &alt, &mode));

    CASE("a failed probe read leaves both qualified sets unavailable");
    od_epd_cfg_forget_probe();
    probe_fail = true;
    CHECK(od_epd_cfg_load_for_drive(&display, &bus));
    CHECK(od_epd_cfg_cached_view(display.instance_number) == OD_EPD_CFG_VIEW_UNRESOLVED);
    CHECK(!qualified(&display, TEST_BOARD, &base, &mode));
    CHECK(!qualified(&display, TEST_BOARD, &alt, &mode));
    probe_fail = false;

    CASE("a different first recipe invalidates evidence even with identical default K");
    od_epd_cfg_forget_probe();
    probe_value = 7u;
    CHECK(od_epd_cfg_load_for_drive(&display, &bus));
    CHECK(od_epd_cfg_cached_view(display.instance_number) == OD_EPD_CFG_VIEW_ALTERNATE);
    memcpy(different, recipe, sizeof different);
    different[sizeof different - 2u] = 6u;
    start_config(&cfg, &display);
    full_vector(&cfg, false);
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_CANDIDATE, different, sizeof different);
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_CANDIDATE, recipe, sizeof recipe);
    full_vector(&cfg, true);
    store_config(&cfg);
    CHECK(od_epd_cfg_cached_view(display.instance_number) == OD_EPD_CFG_VIEW_UNRESOLVED);
    CHECK(!od_epd_cfg_stored_recipe(&display, generation, expected));
    CHECK(!od_epd_cfg_stored_recipe(&display, od_config_store_generation(), expected));
    CHECK(fingerprint(&display, OD_EPD_CFG_VIEW_DEFAULT, &key) && key == VECTOR_K);
    no_panel_io();
}

static void sequence_config(fx_cfg_t *cfg, const struct DisplayConfig *display, od_span_t sequence,
                            uint8_t passes, uint8_t flags)
{
    const struct DisplayPanelHead panel = {.instance_number = display->instance_number};
    const struct DisplayModeHead mode = {
        .instance_number = display->instance_number,
        .mode_index = 1u,
        .color_scheme = 0xffu,
        .passes = passes,
        .lut_slot = {0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu},
        .seq_len = (uint16_t)sequence.n,
    };
    const uint8_t tail[] = {OD_DRIVE_MODE_EXT_VERSION, flags};
    uint8_t body[sizeof mode + 32u + sizeof tail];

    CHECK(sequence.n <= 32u);
    memcpy(body, &mode, sizeof mode);
    memcpy(body + sizeof mode, sequence.p, sequence.n);
    memcpy(body + sizeof mode + sequence.n, tail, sizeof tail);
    start_config(cfg, display);
    fx_cfg_ext(cfg, OD_PKT_DISPLAY_PANEL, &panel, sizeof panel);
    fx_cfg_ext(cfg, OD_PKT_DISPLAY_MODE, body, sizeof mode + sequence.n + sizeof tail);
}

#define IMAGE(cmd) 1u, (cmd), 0u, OD_EPD_ESC_IMAGE
#define SLICE(cmd, part) 1u, (cmd), 0u, OD_EPD_ESC_IMAGE_SLICE, (part), 2u
#define CS(which) 0u, OD_EPD_ESC_CS_SELECT, (which)
#define END 0u, 0u

static void test_markers(void)
{
    static const uint8_t one[] = {IMAGE(0x10u), END};
    static const uint8_t none[] = {1u, 0x12u, END};
    static const uint8_t two[] = {IMAGE(0x10u), IMAGE(0x13u), END};
    static const uint8_t slices[] = {SLICE(0x10u, 0u), CS(1u), SLICE(0x10u, 1u), END};
    static const uint8_t reverse[] = {SLICE(0x10u, 1u), CS(1u), SLICE(0x10u, 0u), END};
    static const uint8_t mixed[] = {SLICE(0x10u, 0u), CS(1u), IMAGE(0x10u), END};
    static const uint8_t late[] = {IMAGE(0x10u), END, IMAGE(0x13u)};
    const struct {
        const char *name;
        uint8_t scheme;
        bool split;
        od_span_t sequence;
        bool accepted;
        uint32_t bytes;
    } cases[] = {
        {"packed IMAGE consumes exactly one frame", OD_COLOR_SCHEME_MONO, false,
         {one, sizeof one}, true, 16u},
        {"no packed marker", OD_COLOR_SCHEME_MONO, false, {none, sizeof none}, false, 0u},
        {"extra packed marker", OD_COLOR_SCHEME_MONO, false, {two, sizeof two}, false, 0u},
        {"marker after effective END is ignored", OD_COLOR_SCHEME_MONO, false,
         {late, sizeof late}, true, 16u},
        {"two controller planes consume distinct parts", OD_COLOR_SCHEME_BWR, false,
         {two, sizeof two}, true, 32u},
        {"one marker cannot represent two controller planes", OD_COLOR_SCHEME_BWR, false,
         {one, sizeof one}, false, 0u},
        {"halves must use ordered slices", OD_COLOR_SCHEME_BWGBRY, true,
         {slices, sizeof slices}, true, 64u},
        {"reversed slices", OD_COLOR_SCHEME_BWGBRY, true, {reverse, sizeof reverse}, false, 0u},
        {"mixed marker families", OD_COLOR_SCHEME_BWGBRY, true, {mixed, sizeof mixed}, false, 0u},
    };
    od_epd_cfg_stored_mode_t mode = {0};
    fx_cfg_t cfg;

    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        CASE(cases[i].name);
        struct DisplayConfig display = fx_display(0u, 32u, 4u, cases[i].scheme);
        if (cases[i].split) {
            display.frame_split = OD_FRAME_SPLIT_HALVES;
            display.cs_pin_2 = 10u;
        }
        sequence_config(&cfg, &display, cases[i].sequence, 2u, 0u);
        store_config(&cfg);
        CHECK(preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode) == cases[i].accepted);
        if (cases[i].accepted) {
            CHECK(mode.passes == 2u && mode.geometry.total_bytes == cases[i].bytes);
            CHECK(mode.total_bytes == 2u * cases[i].bytes);
        }
        no_panel_io();
    }

    const struct DisplayConfig display = fx_display(0u, 32u, 4u, OD_COLOR_SCHEME_MONO);
    CASE("each no-LUT pass contributes an empty AF record to K");
    sequence_config(&cfg, &display, od_span_make(one, sizeof one), 2u, 0u);
    store_config(&cfg);
    CHECK(preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    CHECK(mode.fingerprint == 0x25bb8b75u);

    CASE("eight packed passes fit the same per-pass budget");
    sequence_config(&cfg, &display, od_span_make(one, sizeof one), 8u, 0u);
    store_config(&cfg);
    CHECK(preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    CHECK(mode.passes == 8u && mode.total_bytes == 128u);

    CASE("native controller config refuses sequence-mode storage");
    const uint8_t controller[12] = {0u, 0u, 1u};
    sequence_config(&cfg, &display, od_span_make(one, sizeof one), 2u, 0u);
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_CONTROLLER, controller, sizeof controller);
    store_config(&cfg);
    CHECK(!preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    no_panel_io();

    CASE("named one-pass and FAST modes are refused before panel I/O");
    sequence_config(&cfg, &display, od_span_make(one, sizeof one), 1u, 0u);
    store_config(&cfg);
    CHECK(!preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    sequence_config(&cfg, &display, od_span_make(one, sizeof one), 2u, OD_DRIVE_MODE_FLAG_FAST);
    store_config(&cfg);
    CHECK(!preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    no_panel_io();
}

static void test_wiring(void)
{
    const uint8_t sequence[] = {
        0u, OD_EPD_ESC_SET_PIN, OD_SEQ_PINREF_AUX_1, 1u, IMAGE(0x10u), END,
    };
    const od_span_t program = od_span_make(sequence, sizeof sequence);
    struct DisplayConfig display = fx_display(0u, 32u, 4u, OD_COLOR_SCHEME_MONO);
    od_epd_cfg_stored_mode_t mode = {0};
    fx_cfg_t cfg;

    CASE("resolved wiring belongs to qualification but does not change K");
    display.aux_pin_1 = 7u;
    sequence_config(&cfg, &display, program, 2u, 0u);
    store_config(&cfg);
    const od_epd_cfg_stored_qualification_t entry =
        qualification(&display, OD_EPD_CFG_VIEW_DEFAULT, od_span_make(NULL, 0u));
    CHECK(qualified(&display, TEST_BOARD, &entry, &mode));
    const uint32_t k = mode.fingerprint;
    const size_t pins[] = {
        offsetof(struct DisplayConfig, reset_pin), offsetof(struct DisplayConfig, dc_pin),
        offsetof(struct DisplayConfig, cs_pin), offsetof(struct DisplayConfig, aux_pin_1),
    };
    for (unsigned i = 0u; i < sizeof pins / sizeof pins[0]; ++i) {
        struct DisplayConfig moved = display;
        ((uint8_t *)&moved)[pins[i]] = 11u;
        sequence_config(&cfg, &moved, program, 2u, 0u);
        store_config(&cfg);
        CHECK(preflight(&moved, OD_EPD_CFG_VIEW_DEFAULT, &mode));
        CHECK(mode.fingerprint == k && mode.behavior_crc != entry.behavior_crc);
        CHECK(!qualified(&moved, TEST_BOARD, &entry, &mode));
        no_panel_io();
    }
}

static void test_config_evidence(void)
{
    const struct DisplayConfig display = vector_display();
    od_epd_cfg_stored_mode_t mode = {0};
    fx_cfg_t cfg;

    CASE("a replaced config cannot authorize work using the earlier generation");
    start_config(&cfg, &display);
    full_vector(&cfg, false);
    store_config(&cfg);
    const uint32_t generation = od_config_store_generation();
    start_config(&cfg, &display);
    full_vector(&cfg, false);
    store_config(&cfg);
    uint32_t key = 0u;
    CHECK(!od_epd_cfg_stored_fingerprint(&display, generation, OD_EPD_CFG_VIEW_DEFAULT, 1u, &key));

    CASE("an unreadable B4 cannot establish recipe absence or a fingerprint");
    start_config(&cfg, &display);
    full_vector(&cfg, false);
    const uint32_t recipe_at = OD_CONFIG_STORE_HEADER_SIZE + cfg.n + 4u;
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_CANDIDATE, recipe, sizeof recipe);
    full_vector(&cfg, true);
    store_config(&cfg);
    fx_nvs_fail_offset = recipe_at;
    fx_nvs_fail_length = sizeof recipe;
    CHECK(!od_epd_cfg_stored_recipe(&display, od_config_store_generation(), od_span_make(NULL, 0u)));
    CHECK(!fingerprint(&display, OD_EPD_CFG_VIEW_DEFAULT, &key));
    CHECK(!preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    fx_nvs_fail_offset = UINT32_MAX;
    no_panel_io();

    CASE("a checked walk refuses a framing error beyond the requested mode");
    start_config(&cfg, &display);
    full_vector(&cfg, false);
    fx_cfg_ext_len(&cfg, 0xc0u, "a", 1u, UINT16_MAX);
    store_config(&cfg);
    CHECK(!fingerprint(&display, OD_EPD_CFG_VIEW_DEFAULT, &key));
    CHECK(!preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    no_panel_io();

    CASE("default B1 beyond runtime index capacity prevents named mode validation");
    start_config(&cfg, &display);
    for (unsigned i = 0u; i < OD_CFG_INDEX_MAX; ++i) {
        fx_cfg_ext(&cfg, OD_PKT_ACTION_TABLE, "\x00", 1u);
    }
    full_vector(&cfg, false);
    store_config(&cfg);
    CHECK(!preflight(&display, OD_EPD_CFG_VIEW_DEFAULT, &mode));
    no_panel_io();
}

int main(void)
{
    bus = FX_BUS;
    bus.read_bytes = read_probe;
    bus.cs_select = select_cs;
    bus.pin_write = write_pin;
    test_vector();
    test_qualification();
    test_binding();
    test_markers();
    test_wiring();
    test_config_evidence();
    return OD_CHECK_REPORT("stored_mode");
}
