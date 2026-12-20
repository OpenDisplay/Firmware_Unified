/* Stored-mode validation and live LUT selection under the BG22 profile. */
#include "drive_fixture.h"
#include "od_check.h"

#include "od_cfg_index.h"
#include "od_epd.h"
#include "od_epd_lut.h"

OD_STATIC_ASSERT(OD_CONFIG_MAX_SIZE == 3120u, "BG22 config capacity");
OD_STATIC_ASSERT(OD_CFG_DEFAULT_LUT_MATCH == OD_CFG_LUT_MATCH_PLAIN_SLOT, "BG22 plain LUT slots");
OD_STATIC_ASSERT(OD_EPD_LUT_CACHE == 0u && OD_EPD_STORED_CONTROLLER_PLANES == 0, "BG22 stored modes");

static void make_config(fx_cfg_t *cfg, const struct DisplayConfig *display, od_span_t seq,
                        uint16_t seq_flags, uint8_t slot)
{
    const struct DisplayPanelHead panel = {.panel_flags = OD_PANEL_FLAG_LUT_SUPPORTED};
    const struct DisplayModeHead mode = {
        .mode_index = 1u, .color_scheme = 0xffu, .passes = 2u,
        .lut_slot = {slot, slot, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu},
        .seq_len = (uint16_t)(seq.n | seq_flags),
    };
    uint8_t body[sizeof mode + 16u];

    CHECK(seq.n <= sizeof body - sizeof mode);
    memcpy(body, &mode, sizeof mode);
    memcpy(body + sizeof mode, seq.p, seq.n);
    fx_cfg_begin(cfg, OD_CONFIG_VERSION);
    fx_cfg_legacy_head(cfg, display);
    fx_cfg_ext(cfg, OD_PKT_DISPLAY_PANEL, &panel, sizeof panel);
    fx_cfg_ext(cfg, OD_PKT_DISPLAY_MODE, body, sizeof mode + seq.n);
}

static void append_lut(fx_cfg_t *cfg, uint8_t slot, od_span_t data)
{
    const uint16_t crc = od_lut_crc16(0xffffu, data.p, data.n);
    uint8_t body[sizeof(struct DisplayLutHead) + 16u] = {
        0u, slot, (uint8_t)crc, (uint8_t)(crc >> 8),
    };

    CHECK(data.n <= sizeof body - sizeof(struct DisplayLutHead));
    memcpy(body + sizeof(struct DisplayLutHead), data.p, data.n);
    fx_cfg_ext(cfg, OD_PKT_DISPLAY_LUT, body, sizeof(struct DisplayLutHead) + data.n);
}

static void save_config(fx_cfg_t *cfg)
{
    static uint8_t workspace[OD_CONFIG_STORE_MAX_RECORD];

    fx_cfg_finish(cfg);
    CHECK(od_config_store_save(workspace, sizeof workspace, cfg->b, cfg->n) == OD_CONFIG_STORE_OK);
    fx_bus_clear();
}

static bool preflight(const struct DisplayConfig *display, od_epd_cfg_stored_mode_t *mode)
{
    uint8_t scratch[64];
    const bool valid =
        od_epd_cfg_preflight_stored(display, od_config_store_generation(), OD_EPD_CFG_VIEW_DEFAULT,
                                    1u, &FX_BUS, od_mut_span_make(scratch, sizeof scratch), mode);
    CHECK(fx_trace_n == 0u && fx_busy_reads == 0u);
    return valid;
}

static void test_lut(void)
{
    const uint8_t seq[] = {1u, 0x20u, 0u, OD_EPD_ESC_LUT, 1u, 0x10u, 0u, OD_EPD_ESC_IMAGE, 0u, 0u};
    const uint8_t wave[] = {0u, 1u, 2u, 3u, 4u, 5u, 6u};
    const uint8_t deflated[] = {0x63u, 0x60u, 0x64u, 0x62u, 0x66u, 0x61u, 0x65u, 0x03u, 0x00u};
    const od_span_t program = od_span_make(seq, sizeof seq);
    const struct DisplayConfig display = fx_display(0u, 32u, 4u, OD_COLOR_SCHEME_MONO);
    od_epd_cfg_stored_mode_t mode = {0};
    fx_cfg_t cfg;

    CASE("a plain LUT qualifies for preflight on BG22");
    make_config(&cfg, &display, program, 0u, 0u);
    append_lut(&cfg, 0u, od_span_make(wave, sizeof wave));
    save_config(&cfg);
    CHECK(preflight(&display, &mode));
    const uint32_t plain_k = mode.fingerprint;

    CASE("a compressed copy alone does not provide the plain slot");
    make_config(&cfg, &display, program, 0u, 0u);
    append_lut(&cfg, OD_LUT_SLOT_COMPRESSED, od_span_make(deflated, sizeof deflated));
    save_config(&cfg);
    CHECK(!preflight(&display, &mode));

    CASE("preflight and live streaming both select the later exact plain slot");
    make_config(&cfg, &display, program, 0u, 0u);
    append_lut(&cfg, OD_LUT_SLOT_COMPRESSED, od_span_make(deflated, sizeof deflated));
    append_lut(&cfg, 0u, od_span_make(wave, sizeof wave));
    save_config(&cfg);
    CHECK(preflight(&display, &mode) && mode.fingerprint == plain_k);
    CHECK(od_epd_cfg_load(&display, &FX_BUS));
    CHECK(od_epd_cfg_select(1u, NULL));
    CHECK(od_epd_cfg_begin_pass(0u));
    CHECK(strstr(fx_trace, "D 00 01 02 03 04 05 06\n") != NULL);
    od_epd_cfg_raw_detach();
}

static void test_unsupported(void)
{
    const uint8_t packed[] = {1u, 0x10u, 0u, OD_EPD_ESC_IMAGE, 0u, 0u};
    const uint8_t deflated[] = {0x63u, 0x14u, 0x60u, 0x60u, 0x66u, 0x60u, 0x00u, 0x00u};
    const uint8_t bwr[] = {1u, 0x10u, 0u, OD_EPD_ESC_IMAGE, 1u, 0x13u, 0u, OD_EPD_ESC_IMAGE, 0u, 0u};
    struct DisplayConfig display = fx_display(0u, 32u, 4u, OD_COLOR_SCHEME_MONO);
    od_epd_cfg_stored_mode_t mode = {0};
    fx_cfg_t cfg;

    CASE("BG22 accepts the plain packed program but refuses its compressed encoding");
    make_config(&cfg, &display, od_span_make(packed, sizeof packed), 0u, 0xffu);
    save_config(&cfg);
    CHECK(preflight(&display, &mode));
    make_config(&cfg, &display, od_span_make(deflated, sizeof deflated), OD_MODE_SEQ_COMPRESSED, 0xffu);
    save_config(&cfg);
    CHECK(!preflight(&display, &mode));

    CASE("ordered two-marker BWR remains unsupported for BG22 multipass storage");
    display.color_scheme = OD_COLOR_SCHEME_BWR;
    make_config(&cfg, &display, od_span_make(bwr, sizeof bwr), 0u, 0xffu);
    save_config(&cfg);
    CHECK(!preflight(&display, &mode));
}

int main(void)
{
    test_lut();
    test_unsupported();
    return OD_CHECK_REPORT("stored_mode_bg22");
}
