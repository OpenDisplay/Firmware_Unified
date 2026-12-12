#include "drive_fixture.h"
#include "od_check.h"
#include "od_cfg_index.h"
#include "od_config.h"
#include "od_config_store.h"
#include "od_epd.h"
#include "od_epd_lut.h"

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
        [0] = instance, [1] = index, [14] = wrapped ? OD_COLOR_SCHEME_GRAY4 : 0xFFu,
        [15] = 1u, [35] = sizeof(seq),
    };
    memcpy(body + sizeof(struct DisplayModeHead), seq, sizeof(seq));
    if (wrapped) {
        alt(c, instance, OD_PKT_DISPLAY_MODE, body, sizeof(body));
    } else {
        fx_cfg_ext(c, OD_PKT_DISPLAY_MODE, body, sizeof(body));
    }
}

static void lut(fx_cfg_t *c, bool wrapped, uint8_t data)
{
    uint8_t body[] = { 0, 0, 0, 0, data, 0, 0, 0, 0, 0, 0 };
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
    lut(&c, false, 0xA1);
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
    lut(&c, true, 0xB2);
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
    CASE("alternate drive stays selected during default metadata lookups");
    CHECK(od_epd_cfg_load_for_drive(&d, &FX_BUS, true));
    CHECK(od_cfg_alt_slot_limit(0) == 4);
    CHECK(od_epd_desc_diag() == 3);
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
    CHECK(!od_epd_cfg_load_for_drive(&d, &FX_BUS, true));
    CHECK(od_epd_desc_diag() == 0x20u);
    fx_cfg_store(&c);
    CHECK(od_epd_cfg_load(&d, &FX_BUS));
    CHECK(od_epd_cfg_mode_count() == 2);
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
    fx_cfg_begin(&c, OD_CONFIG_VERSION);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_ALT, short_panel, 1);
    alt(&c, 0, OD_PKT_DISPLAY_PANEL, short_panel, sizeof(short_panel));
    alt(&c, 0, OD_PKT_DISPLAY_PANEL, &mismatch, sizeof(mismatch));
    alt(&c, 0, OD_PKT_DISPLAY_CAL, short_panel, sizeof(short_panel));
    panel(&c, 0, true);
    mode(&c, 0, 0, true, 0x33);
    mode(&c, 0, 0, true, 0x34);
    lut(&c, true, 0xB2);
    lut(&c, true, 0xC3);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 0);
    CHECK(od_cfg_alt_slot_limit(0) == 5);
    CHECK(od_cfg_alt_slot_limit(1) == 0);
    CHECK(od_epd_cfg_load_for_drive(&d, &FX_BUS, true));
    check_drive("C 33\n", "D b2 ");
}

static void check_overflow(void)
{
    fx_cfg_t c;
    const struct DisplayConfig d = fx_display(0, 8, 4, OD_COLOR_SCHEME_MONO);

    CASE("overflow drops the whole affected set and preserves default slots");
    fx_cfg_begin(&c, OD_CONFIG_VERSION);
    panel(&c, 0, false);
    mode(&c, 0, 0, false, 0x32);
    lut(&c, false, 0xA1);
    for (uint8_t i = 3; i < OD_CFG_INDEX_MAX - 3; ++i) {
        mode(&c, 1, i, false, 0x32);
    }
    panel(&c, 2, true);
    panel(&c, 0, true);
    mode(&c, 0, 0, true, 0x33);
    mode(&c, 0, 1, false, 0x32);  /* A late default entry evicts instance 0's alternate. */
    lut(&c, true, 0xB2);
    mode(&c, 2, 0, true, 0x33);
    panel(&c, 1, true);          /* No space even for the first entry of this set. */
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == OD_CFG_INDEX_MAX - 2);
    CHECK(od_cfg_alt_slot_limit(0) == 0);
    CHECK(od_cfg_alt_slot_limit(1) == 0);
    const od_cfg_entry_t *panel_entry = od_cfg_alt_entry(2, 0);
    const od_cfg_entry_t *mode_entry = od_cfg_alt_entry(2, 1);
    CHECK(panel_entry != NULL && panel_entry->type == OD_PKT_DISPLAY_PANEL);
    CHECK(mode_entry != NULL && mode_entry->type == OD_PKT_DISPLAY_MODE);
    CHECK(od_epd_cfg_load_for_drive(&d, &FX_BUS, true));
    CHECK(od_epd_cfg_mode_count() == 2);
    check_drive("C 32\n", "D a1 ");
}
#endif

int main(void)
{
    check_views();
#if OD_CAP_PANEL_CANDIDATES
    check_invalid_and_duplicate();
    check_overflow();
#endif
    return OD_CHECK_REPORT("panel_candidates");
}
