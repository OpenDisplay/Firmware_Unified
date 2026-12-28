/* cfg_index: od_cfg_index over a stored config record -- the map every drive, action and
 * carry-over read goes through.
 *
 * Built twice, once per config cap (4096 B on ESP32/Nordic, 3120 B on BG22), because the cap is
 * the index's only size bound. Every walk result is also checked against od_config_tlv_walk,
 * the parser od_config uses at boot: two walkers over the same bytes that disagree about where a
 * packet is are a divergence a host cannot see.
 */
#include "od_check.h"
#include "drive_fixture.h"

#include "od_cfg_index.h"

/* ------------------------------------------------------------------ differential oracle -- */

typedef struct {
    uint8_t  type, instance, sub;
    uint16_t offset, len;
} walk_pkt_t;

typedef struct {
    walk_pkt_t     pkt[64];
    unsigned       n;
    const uint8_t *base;
} walk_t;

static bool indexed_type(uint8_t id)
{
    if (id >= OD_CFG_TLV_LEN_PREFIXED_MIN) {
        return id == OD_PKT_DISPLAY_MODE || id == OD_PKT_DISPLAY_LUT ||
               id == OD_PKT_DISPLAY_CAL || id == OD_PKT_DISPLAY_PANEL ||
               id == OD_PKT_ACTION_TABLE;
    }
    return false;          /* legacy packets are stepped over, not indexed (INDEX-FULL) */
}

static bool walk_cb(void *ctx, uint8_t id, od_span_t body)
{
    walk_t *w = ctx;

    if (indexed_type(id) && body.n > 0u && w->n < 64u) {
        walk_pkt_t *p = &w->pkt[w->n++];
        p->type = id;
        p->instance = body.p[0];
        p->sub = body.n >= 2u ? body.p[1] : 0u;
        p->offset = (uint16_t)(body.p - w->base);
        p->len = (uint16_t)body.n;
    }
    return true;
}

/* The index must be exactly the first OD_CFG_INDEX_MAX packets the boot parser delivers. */
static bool index_matches_walk(const uint8_t *payload, uint32_t n)
{
    walk_t w;
    const int count = od_cfg_index_build();

    memset(&w, 0, sizeof w);
    w.base = payload;
    (void)od_config_tlv_walk(od_span_make(payload, n), walk_cb, &w, NULL, NULL);
    const unsigned expect = w.n < OD_CFG_INDEX_MAX ? w.n : OD_CFG_INDEX_MAX;
    if (count < 0 || (unsigned)count != expect) {
        printf("  index %d entries, walk %u\n", count, w.n);
        return false;
    }
    for (unsigned i = 0; i < expect; i++) {
        const od_cfg_entry_t *e = od_cfg_index_entry((int)i);
        if (e->type != w.pkt[i].type || e->offset != w.pkt[i].offset ||
            e->len != w.pkt[i].len || e->instance != w.pkt[i].instance ||
            e->sub != w.pkt[i].sub) {
            printf("  entry %u: index %02x@%u+%u, walk %02x@%u+%u\n", i, e->type, e->offset,
                   e->len, w.pkt[i].type, w.pkt[i].offset, w.pkt[i].len);
            return false;
        }
    }
    return true;
}

static uint8_t pad[4096];

/* ------------------------------------------------------------------------------------ cases -- */

static void test_record_framing(void)
{
    fx_cfg_t c;
    struct DisplayConfig d = fx_display(0u, 168u, 384u, 3u);

    CASE("nothing stored: -1, not an empty index");
    od_hal_nvs_erase();
    CHECK(od_cfg_index_build() == -1);
    CHECK(od_cfg_index_count() == 0);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) == NULL);

    CASE("a header-only record is not a config");
    fx_store_payload(pad, 0u);
    CHECK(od_cfg_index_build() == -1);

    CASE("bad magic");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    fx_nvs[0] ^= 0xFFu;
    CHECK(od_cfg_index_build() == -1);

    CASE("declared data_len past the record");
    fx_cfg_store(&c);
    fx_put32(&fx_nvs[12], c.n + 1u);
    CHECK(od_cfg_index_build() == -1);

    CASE("record CRC-32 is NOT checked by the index (od_config_store_load would refuse it)");
    fx_cfg_store(&c);
    fx_nvs[8] ^= 0x01u;
    CHECK(od_cfg_index_build() == 0);
    /* The boot path refuses this record as CORRUPT and boots on defaults, but the index
     * consumers -- the drive path and the action runner -- still read it. */

    CASE("a data_len that agrees with the record is used, not the record size");
    fx_cfg_store(&c);
    fx_nvs_len += 7u;          /* trailing slack in the medium */
    CHECK(od_cfg_index_build() == 0);
    CHECK(od_cfg_blob_len() == c.n);

    CASE("a medium read failure part-way returns what was indexed so far");
    fx_cfg_store(&c);
    fx_nvs_fail_after = 3;     /* size + header read, then the first packet header */
    {
        const int got = od_cfg_index_build();
        CHECK(got >= 0 && got < 4);
    }
}

static void test_legacy_only_2x(void)
{
    fx_cfg_t c;
    struct DisplayConfig d = fx_display(0u, 296u, 128u, 1u);

    CASE("a 2.x config: legacy packets are stepped over, not indexed; no drive data");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 0);
    CHECK(od_cfg_find(0x20u, 0u) == NULL);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_MODE, 0u) == NULL);
    CHECK(!od_cfg_has_drive_data(0u, 0u));
    CHECK(index_matches_walk(c.b, c.n));

    CASE("the walk starts after [reserved:2][version], whatever those bytes hold");
    {
        static const uint8_t t[10] = { 10u, 5u, 0, 0, 1u, 1u, 1u, 1u, 16u, 0u };
        fx_cfg_begin(&c, 1u);
        fx_cfg_legacy_head(&c, &d);
        fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, t, sizeof t);
        fx_cfg_finish(&c);
    }
    c.b[0] = 0x12u;            /* the toolbox's length field */
    c.b[1] = 0x34u;
    c.b[2] = 0x07u;
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 1);
}

static void test_real_panel(void)
{
    for (unsigned p = 0; p < FX_PANEL_COUNT; p++) {
        const fx_panel_t *pan = &FX_PANELS[p];
        fx_cfg_t c;
        struct DisplayConfig d = fx_display(0u, pan->width, pan->height, pan->scheme);

        CASE(pan->name);
        fx_cfg_begin(&c, 1u);
        fx_cfg_legacy_head(&c, &d);
        fx_cfg_panel(&c, pan, 0u);
        fx_cfg_finish(&c);
        if (c.n > OD_CONFIG_MAX_SIZE) {
            continue;          /* does not fit this cap; the cap test covers refusal */
        }
        fx_cfg_store(&c);
        CHECK(od_cfg_index_build() == (int)pan->count);
        CHECK(index_matches_walk(c.b, c.n));
        CHECK(od_cfg_has_drive_data(0u, pan->scheme) ==
              (od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) != NULL &&
               od_cfg_find(OD_PKT_DISPLAY_MODE, 0u) != NULL));
        /* Every indexed body reads back byte-identical to what was written. */
        for (unsigned i = 0; i < pan->count; i++) {
            const od_cfg_entry_t *e = od_cfg_index_entry((int)i);
            uint8_t back[1024];
            CHECK(e != NULL && e->type == pan->pkts[i].id && e->len == pan->pkts[i].n);
            if (e != NULL && e->len <= sizeof back) {
                CHECK(od_cfg_read(e, 0u, back, e->len) == e->len);
                CHECK(memcmp(back, pan->pkts[i].body, e->len) == 0);
                CHECK(e->instance == pan->pkts[i].body[0]);
                CHECK(e->len < 2u || e->sub == pan->pkts[i].body[1]);
            }
        }
    }
}

static void test_burned_and_unknown(void)
{
    fx_cfg_t c;
    struct DisplayConfig d = fx_display(0u, 168u, 384u, 3u);
    const fx_panel_t *pan = &FX_PANELS[0];

    CASE("burned 0x2E-0x31 are stepped over at their lab sizes and never indexed");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    memset(pad, 0xAB, sizeof pad);
    fx_cfg_legacy(&c, 0x2Eu, pad, OD_CFG_TLV_BURNED_2E_SIZE);
    fx_cfg_legacy(&c, 0x2Fu, pad, OD_CFG_TLV_BURNED_2F_SIZE);
    fx_cfg_legacy(&c, 0x30u, pad, OD_CFG_TLV_BURNED_30_SIZE);
    fx_cfg_legacy(&c, 0x31u, pad, OD_CFG_TLV_BURNED_31_SIZE);
    fx_cfg_panel(&c, pan, 0u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == (int)pan->count);
    for (int i = 0; i < od_cfg_index_count(); i++) {
        const uint8_t t = od_cfg_index_entry(i)->type;
        CHECK(!(t >= 0x2Eu && t <= 0x31u));
    }
    CHECK(od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) != NULL);
    CHECK(index_matches_walk(c.b, c.n));

    CASE("an unknown LEGACY id abandons the tail: drive packets after it are lost");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_legacy(&c, 0x3Fu, pad, 8u);
    fx_cfg_panel(&c, pan, 0u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 0);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) == NULL);
    CHECK(index_matches_walk(c.b, c.n));

    CASE("an unknown 0x80+ id is stepped over by its length and costs no slot");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_ext(&c, 0x90u, pad, 10u);
    fx_cfg_ext(&c, 0xFFu, pad, 300u);
    fx_cfg_panel(&c, pan, 0u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == (int)pan->count);
    CHECK(index_matches_walk(c.b, c.n));

    CASE("zero-length drive packets are skipped, not indexed with a zero length");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, NULL, 0u);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, NULL, 0u);
    fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, NULL, 0u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 0);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) == NULL);
    CHECK(index_matches_walk(c.b, c.n));

    CASE("IDX-1BYTE: a one-byte body should index its instance (body[0]) with sub = 0");
    fx_cfg_begin(&c, 1u);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_LUT, "\x05", 1u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 1);
    CHECK(od_cfg_index_entry(0)->sub == 0u);
    CHECK(od_cfg_index_entry(0)->instance == 5u);
}

static void test_truncation_and_overrun(void)
{
    fx_cfg_t c;
    struct DisplayConfig d = fx_display(0u, 168u, 384u, 3u);
    uint8_t body[40];

    memset(body, 0x11, sizeof body);

    CASE("a declared length one past the CRC tail stops the walk; earlier packets are kept");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_ext_len(&c, OD_PKT_DISPLAY_MODE, body, sizeof body, (uint16_t)(sizeof body + 1u));
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 0);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_MODE, 0u) == NULL);
    CHECK(index_matches_walk(c.b, c.n));
    /* od_config_parse() reports the same blob TRUNCATED and leaves cfg->loaded false, so the
     * device boots on defaults while the index still serves the four packets in front. */
    CHECK(od_config_tlv_walk(od_span_make(c.b, c.n), walk_cb, &(walk_t){ .base = c.b }, NULL,
                             NULL) == OD_CFG_TLV_TRUNCATED);

    CASE("a body ending exactly at the CRC tail is accepted");
    fx_cfg_begin(&c, 1u);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, body, sizeof body);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 1);
    CHECK(od_cfg_index_entry(0)->len == sizeof body);

    CASE("length 0xFFFF does not wrap the offset arithmetic");
    fx_cfg_begin(&c, 1u);
    fx_cfg_ext_len(&c, OD_PKT_DISPLAY_LUT, body, sizeof body, 0xFFFFu);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 0);
    CHECK(index_matches_walk(c.b, c.n));

    CASE("a length-prefixed header that straddles the CRC tail");
    fx_cfg_begin(&c, 1u);
    fx_cfg_u8(&c, 0u);
    fx_cfg_u8(&c, OD_PKT_DISPLAY_PANEL);
    fx_cfg_u8(&c, 3u);          /* only one length byte before the CRC */
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 0);
    CHECK(index_matches_walk(c.b, c.n));

    CASE("a legacy body running into the CRC tail");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy(&c, 0x20u, &d, sizeof d - 1u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 0);
    CHECK(index_matches_walk(c.b, c.n));

    CASE("one stray byte before the CRC is ignored by both walkers");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_u8(&c, 0x5Au);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 0);
    CHECK(index_matches_walk(c.b, c.n));

    CASE("blobs of 0..6 bytes");
    for (uint32_t n = 0; n < 7u; n++) {
        memset(pad, 0, n);
        fx_store_payload(pad, n);
        const int got = od_cfg_index_build();
        CHECK(got == (n == 0u ? -1 : 0));
    }
}

static void test_duplicates(void)
{
    fx_cfg_t c;
    struct DisplayConfig d = fx_display(0u, 168u, 384u, 3u);
    uint8_t t1[10] = { 6u, 1u, 0, 0, 1u, 1u, 1u, 1u, 16u, 0u };   /* one BOOT entry */
    uint8_t t2[10] = { 6u, 5u, 0, 0, 1u, 1u, 1u, 2u, 16u, 0u };   /* one HOST entry */

    CASE("duplicate 0xB2: od_cfg_find(…, 0) is the FIRST (older) table -- the documented trap");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, t1, sizeof t1);
    fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, t2, sizeof t2);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 2);
    {
        const od_cfg_entry_t *a = od_cfg_find(OD_PKT_ACTION_TABLE, 0u);
        const od_cfg_entry_t *b = od_cfg_find(OD_PKT_ACTION_TABLE, 1u);
        uint8_t got[2];
        CHECK(a != NULL && b != NULL && a->offset < b->offset);
        CHECK(a != NULL && od_cfg_read(a, 0u, got, 2u) == 2u && got[1] == 1u);
        CHECK(od_cfg_find(OD_PKT_ACTION_TABLE, 2u) == NULL);
    }
    CHECK(index_matches_walk(c.b, c.n));

    CASE("od_cfg_find's second argument is an ORDINAL, not an instance number");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_panel(&c, &FX_PANELS[0], 1u);   /* only display 1 has drive data */
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
#if OD_CONFIG_STORE_LOCKING
    /* A discovery probe must leave the previous action-table index untouched. */
    CHECK(od_cfg_has_drive_data(1u, FX_PANELS[0].scheme));
    CHECK(od_cfg_index_count() == 2 && od_cfg_find(OD_PKT_ACTION_TABLE, 1u) != NULL);
#endif
    CHECK(od_cfg_index_build() > 0);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) != NULL);     /* instance 1's panel */
    CHECK(od_cfg_find(OD_PKT_DISPLAY_PANEL, 1u) == NULL);     /* asking for "instance 1" */
    CHECK(od_cfg_has_drive_data(1u, FX_PANELS[0].scheme));
    CHECK(!od_cfg_has_drive_data(0u, FX_PANELS[0].scheme));
}

static void test_gray4_code_map(void)
{
    fx_cfg_t c;
    struct DisplayConfig d = fx_display(0u, 400u, 300u, OD_COLOR_SCHEME_GRAY4);
    uint8_t head[13] = { 0u, 0u, 0u, 0, 0, 0, 0, 0u, 1u, 2u, 3u, 0u, 0u };
    uint8_t got[4];

    CASE("GRAY4 map: no 0xB1 gives the fallback by panel_ic");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    od_cfg_gray4_code_map(0u, 0x0048u, got);
    CHECK(got[0] == 3u && got[1] == 2u && got[2] == 1u && got[3] == 0u);
    od_cfg_gray4_code_map(0u, 0x0028u, got);
    CHECK(got[0] == 3u && got[1] == 2u && got[2] == 1u && got[3] == 0u);
    od_cfg_gray4_code_map(0u, 0x0043u, got);
    CHECK(got[0] == 3u && got[1] == 1u && got[2] == 2u && got[3] == 0u);

    CASE("GRAY4 map: a 0xB1 without GRAY4_MAP keeps the fallback (its map is BWRY's)");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, head, sizeof head);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    od_cfg_gray4_code_map(0u, 0x0043u, got);
    CHECK(got[0] == 3u && got[1] == 1u && got[2] == 2u && got[3] == 0u);

    CASE("GRAY4 map: with GRAY4_MAP the 0xB1 code_map is used");
    head[1] = (uint8_t)(1u << 2);
    head[7] = 2u; head[8] = 0u; head[9] = 3u; head[10] = 1u;
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, head, sizeof head);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    od_cfg_gray4_code_map(0u, 0x0048u, got);
    CHECK(got[0] == 2u && got[1] == 0u && got[2] == 3u && got[3] == 1u);
    od_cfg_gray4_code_map(1u, 0x0048u, got);     /* another instance: no 0xB1 */
    CHECK(got[0] == 3u && got[1] == 2u && got[2] == 1u && got[3] == 0u);
}

static void test_frame_identity(void)
{
    fx_cfg_t c;
    struct DisplayConfig d = fx_display(0u, 400u, 300u, OD_COLOR_SCHEME_BWRY);
    struct DisplayPanelHead head = { .code_map = { 0u, 1u, 2u, 3u } };
    uint8_t expected[15] = { 0x90u, 1u, 0x2cu, 1u, 0, 0, 0, 0,
                             OD_COLOR_SCHEME_BWRY, 0, 0, 0, 0, 0, 0xe4u };

    CASE("replay identity matches the ODF byte order and the effective code map");
    od_hal_nvs_erase();
    const uint32_t identity = od_cfg_frame_identity(&d);
    CHECK(identity == od_config_store_crc32_update(0u, expected, sizeof expected));
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    head.code_map[2] = 3u;
    head.code_map[3] = 2u;
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, (const uint8_t *)&head, sizeof head);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    expected[14] = 0xb4u;
    CHECK(od_cfg_frame_identity(&d) == od_config_store_crc32_update(0u, expected, sizeof expected));
    CHECK(od_cfg_frame_identity(&d) != identity);

    CASE("the identity changes with layout and normalizes implicit split dimensions");
    d.frame_scan = OD_FRAME_SCAN_MIRROR_X;
    expected[10] = OD_FRAME_SCAN_MIRROR_X;
    CHECK(od_cfg_frame_identity(&d) == od_config_store_crc32_update(0u, expected, sizeof expected));
    d.frame_split = OD_FRAME_SPLIT_HALVES;
    const uint32_t implicit_split = od_cfg_frame_identity(&d);
    d.part_width = 200u;
    d.part_stride = 200u;
    CHECK(od_cfg_frame_identity(&d) == implicit_split);
    d.part_stride = 196u;
    CHECK(od_cfg_frame_identity(&d) != implicit_split);
}

static void test_two_displays(void)
{
    fx_cfg_t c;
    struct DisplayConfig d0 = fx_display(0u, 400u, 300u, 0u);
    struct DisplayConfig d1 = fx_display(1u, 400u, 300u, 0u);

    CASE("drive packets for two displays index with their own instances");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d0);
    fx_cfg_legacy(&c, 0x20u, &d1, sizeof d1);
    fx_cfg_panel(&c, &FX_PANELS[0], 0u);
    fx_cfg_panel(&c, &FX_PANELS[1], 1u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == (int)(FX_PANELS[0].count + FX_PANELS[1].count));
    CHECK(od_cfg_has_drive_data(0u, FX_PANELS[0].scheme) &&
          od_cfg_has_drive_data(1u, FX_PANELS[1].scheme));
    CHECK(index_matches_walk(c.b, c.n));
}

static void test_caps(void)
{
    fx_cfg_t c;
    const uint32_t cap = OD_CONFIG_MAX_SIZE;
    struct DisplayConfig d = fx_display(0u, 168u, 384u, 3u);

    CASE("a config of exactly OD_CONFIG_MAX_SIZE indexes, the drive packets at the very end");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    {
        /* Filler: an unknown 0x80+ packet sized so the whole blob lands on the cap. */
        const uint32_t tail = 4u + FX_PANELS[0].pkts[0].n + 4u + FX_PANELS[0].pkts[1].n + 2u;
        const uint32_t fill = cap - c.n - 4u - tail;
        memset(pad, 0xEE, sizeof pad);
        fx_cfg_ext(&c, 0xC0u, pad, fill);
    }
    fx_cfg_ext(&c, FX_PANELS[0].pkts[0].id, FX_PANELS[0].pkts[0].body, FX_PANELS[0].pkts[0].n);
    fx_cfg_ext(&c, FX_PANELS[0].pkts[1].id, FX_PANELS[0].pkts[1].body, FX_PANELS[0].pkts[1].n);
    fx_cfg_finish(&c);
    CHECK(c.n == cap);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 2);
    CHECK(od_cfg_has_drive_data(0u, FX_PANELS[0].scheme));
    CHECK(index_matches_walk(c.b, c.n));

    CASE("one byte over the cap is refused outright");
    fx_store_payload(c.b, c.n);
    {
        uint8_t big[4097 + 8];
        memcpy(big, c.b, c.n);
        big[c.n] = 0u;
        fx_store_payload(big, c.n + 1u);
    }
    CHECK(od_cfg_index_build() == -1);
}

static void test_index_full(void)
{
    fx_cfg_t c;
    struct DisplayConfig d = fx_display(0u, 168u, 384u, 3u);
    struct LedConfig led;
    unsigned legacy = 0u;

    memset(&led, 0, sizeof led);
    CASE("INDEX-FULL: 28 legacy packets cost no index slot; the panel's drive packets all index");
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy_head(&c, &d);
    legacy = 4u;
    while (legacy < 28u) {
        fx_cfg_legacy(&c, 0x21u, &led, sizeof led);
        legacy++;
    }
    fx_cfg_panel(&c, &FX_PANELS[3], 0u);   /* 6 packets: 34 in all */
    fx_cfg_finish(&c);
    CHECK(c.n <= 4096u);
    if (c.n <= OD_CONFIG_MAX_SIZE) {
        fx_cfg_store(&c);
        CHECK(od_cfg_index_build() == (int)FX_PANELS[3].count);
        CHECK(index_matches_walk(c.b, c.n));
        /* A legal config (each legacy type is capped at 4 instances by od_config, but there
         * are ten repeatable types). Legacy packets, which nothing reads through the index,
         * used to spend the 32 slots first and leave the panel without LUT slot 1 and its
         * colour16 mode. */
        unsigned drive = 0u;
        for (int i = 0; i < od_cfg_index_count(); i++) {
            drive += od_cfg_index_entry(i)->type >= 0x80u ? 1u : 0u;
        }
        CHECK(drive == FX_PANELS[3].count);
    }
}

static void test_checked_boundaries(void)
{
    fx_cfg_t c;
    od_cfg_index_inspection_t result;

    CASE("checked walk distinguishes absent storage from a complete packet region");
    od_hal_nvs_erase();
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_ABSENT);
    fx_cfg_begin(&c, 1u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_COMPLETE && result.candidate.len == 0u);
    CHECK(result.generation == od_config_store_generation());

    CASE("checked walk distinguishes framing errors and storage read failures");
    fx_nvs_fail_after = 0;
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_IO);
    fx_nvs_fail_after = -1;
    fx_nvs[0] ^= 0xFFu;
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_MALFORMED);
    fx_cfg_store(&c);
    --fx_nvs_len;
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_TRUNCATED);

    fx_cfg_begin(&c, 1u);
    fx_cfg_u8(&c, 7u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_TRUNCATED);

    fx_cfg_begin(&c, 1u);
    fx_cfg_u8(&c, 7u);
    fx_cfg_u8(&c, 0x7Fu);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_MALFORMED);

    fx_cfg_begin(&c, 1u);
    fx_cfg_u8(&c, 0u);
    fx_cfg_u8(&c, OD_PKT_DISPLAY_CANDIDATE);
    fx_cfg_u8(&c, 4u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_TRUNCATED);

    fx_cfg_begin(&c, 1u);
    fx_cfg_ext_len(&c, OD_PKT_DISPLAY_CANDIDATE, "\x00", 1u, UINT16_MAX);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_TRUNCATED);
}

static void save_same_payload(void)
{
    uint8_t workspace[64];
    CHECK(od_config_store_save(workspace, sizeof workspace, fx_nvs + OD_CONFIG_STORE_HEADER_SIZE,
                               fx_nvs_len - OD_CONFIG_STORE_HEADER_SIZE) == OD_CONFIG_STORE_OK);
}

static void inspect_during_write(void)
{
    od_cfg_index_inspection_t result;
    const uint32_t generation = od_config_store_generation();

    CHECK((generation & 1u) != 0u);
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_CHANGED);
    CHECK(result.generation == generation && od_config_store_generation() == generation);
}

static void test_checked_generation(void)
{
    fx_cfg_t c;
    od_cfg_index_inspection_t result;
    fx_cfg_begin(&c, 1u);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, "\x00\x00", 2u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);

    CASE("a rewrite during the walk invalidates the starting generation even with identical bytes");
    const uint32_t generation = od_config_store_generation();
    CHECK((generation & 1u) == 0u);
    fx_nvs_after_read = save_same_payload;
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_CHANGED);
    CHECK(result.generation == generation && od_config_store_generation() == generation + 2u);

    CASE("a walk entirely inside a write has no committed generation");
    fx_nvs_before_write = inspect_during_write;
    save_same_payload();
    CHECK(fx_nvs_before_write == NULL);
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_COMPLETE && result.generation == generation + 4u);

    CASE("a stale admission cannot reach the medium or leave a stale reply error");
    uint8_t workspace[64];
    const unsigned writes = fx_nvs_writes;
    od_config_store_set_save_error(OD_ERR_CONFIG_SECRET_NEEDS_CLAIM);
    CHECK(od_config_store_save_current(workspace, sizeof workspace, c.b, c.n, generation) ==
          OD_CONFIG_STORE_IO);
    CHECK(od_config_store_save_error() == OD_ERR_CONFIG_WRITE_FAILED);
    CHECK(fx_nvs_writes == writes && od_config_store_generation() == generation + 4u);
}

static void test_checked_index_full(void)
{
    fx_cfg_t c;
    od_cfg_index_inspection_t result;
    const struct DisplayPanelHead panel = { .instance_number = 1u };
    const struct DisplayCandidateHead candidate = { .instance_number = 1u };

    for (unsigned n = OD_CFG_INDEX_MAX - 1u; n <= OD_CFG_INDEX_MAX; ++n) {
        const bool panel_dropped = n == OD_CFG_INDEX_MAX;
        fx_cfg_begin(&c, 1u);
        for (unsigned i = 0; i < n; ++i) {
            fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, "\x01\x00", 2u);
        }
        const uint32_t panel_at = c.n + 4u;
        fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, "\x01\x00", 2u);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, "\x00", 1u);
        const uint32_t candidate_at = c.n + 4u;
        fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, "\x01", 1u);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, &candidate, sizeof candidate);
        fx_cfg_ext(&c, 0xC0u, "\x00", 1u);
        const uint32_t prefix_len = c.n;
        fx_cfg_finish(&c);
        fx_cfg_store(&c);

        CASE("exactly 32 slots differs from a complete walk with a B1 in slot 33");
        od_cfg_index_build_checked(1u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
        CHECK(result.status == OD_CFG_WALK_COMPLETE);
        CHECK(result.overflow == panel_dropped && result.panel_dropped == panel_dropped);
        CHECK(result.default_drive_dropped == panel_dropped && !result.alternate_dropped);
        CHECK(result.panel.offset == panel_at && result.panel.len == 2u);
        CHECK(result.candidate.offset == candidate_at && result.candidate.len == 1u);
        CHECK(od_cfg_index_count() == OD_CFG_INDEX_MAX);
        CHECK((od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) == NULL) == panel_dropped);

        CASE("a short first B1 wins over a full later copy for the same instance");
        c.n = prefix_len;
        fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, &panel, sizeof panel);
        fx_cfg_finish(&c);
        fx_cfg_store(&c);
        od_cfg_index_build_checked(1u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
        CHECK(result.status == OD_CFG_WALK_COMPLETE && result.overflow);
        CHECK(result.panel.offset == panel_at && result.panel.len == 2u);
        CHECK(result.default_drive_dropped == panel_dropped);

        CASE("an unreadable identity prefix is an I/O failure even beyond index capacity");
        fx_nvs_fail_after = 1 + (int)(3u * n) + 2;  /* header and TLVs before the B1 body */
        od_cfg_index_build_checked(1u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
        CHECK(result.status == OD_CFG_WALK_IO);
        fx_nvs_fail_after = 1 + (int)(3u * n) + 5;  /* immediately before the first B4 body */
        od_cfg_index_build_checked(1u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
        CHECK(result.status == OD_CFG_WALK_IO);
        fx_nvs_fail_after = -1;
    }

    CASE("a dropped plain LUT can only win under exact plain-slot matching");
    const struct DisplayLutHead deflated = { .lut_slot = OD_LUT_SLOT_COMPRESSED };
    const struct DisplayLutHead plain = {0};
    fx_cfg_begin(&c, 1u);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_LUT, &deflated, sizeof deflated);
    for (unsigned i = 1; i < OD_CFG_INDEX_MAX; ++i) {
        fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, "\x00\x00", 2u);
    }
    fx_cfg_ext(&c, OD_PKT_DISPLAY_LUT, &plain, sizeof plain);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_SLOT_ID, &result);
    CHECK(result.status == OD_CFG_WALK_COMPLETE && result.overflow);
    CHECK(!result.default_drive_dropped);
    od_cfg_index_build_checked(0u, OD_CFG_LUT_MATCH_PLAIN_SLOT, &result);
    CHECK(result.status == OD_CFG_WALK_COMPLETE && result.overflow);
    CHECK(result.default_drive_dropped);
#if OD_CAP_IMGSTORE
    CASE("plain-slot admission refuses a first plain LUT displaced by index overflow");
    uint32_t generation;
    CHECK(od_hal_nvs_erase() == OD_HAL_NVS_OK);
    CHECK(od_cfg_index_admit(od_span_make(c.b, c.n), OD_CFG_LUT_MATCH_SLOT_ID, &generation));
    CHECK(!od_cfg_index_admit(od_span_make(c.b, c.n), OD_CFG_LUT_MATCH_PLAIN_SLOT, &generation));

    CASE("overflow mode matching uses both the instance and all eight mode bits");
    fx_cfg_begin(&c, 1u);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, NULL, 0u);
    for (unsigned i = 1; i < OD_CFG_INDEX_MAX; ++i) {
        fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, "\x01\x83", 2u);
    }
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, "\x01\x83", 2u);
    const uint32_t prefix = c.n;
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, "\x01\x83", 2u);
    fx_cfg_finish(&c);
    CHECK(od_cfg_index_admit(od_span_make(c.b, c.n), OD_CFG_LUT_MATCH_SLOT_ID, &generation));
    c.n = prefix;
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, "\x01\x03", 2u);
    fx_cfg_finish(&c);
    CHECK(!od_cfg_index_admit(od_span_make(c.b, c.n), OD_CFG_LUT_MATCH_SLOT_ID, &generation));
    c.n = prefix;
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, "\x02\x83", 2u);
    fx_cfg_finish(&c);
    CHECK(!od_cfg_index_admit(od_span_make(c.b, c.n), OD_CFG_LUT_MATCH_SLOT_ID, &generation));

    CASE("unchanged overflow retains both maps with a missing mode");
    const struct DisplayConfig display = fx_display(1u, 400u, 300u, OD_COLOR_SCHEME_BWRY);
    fx_cfg_begin(&c, 1u);
    fx_cfg_legacy(&c, OD_PKT_DISPLAY, &display, sizeof display);
    for (unsigned i = 1; i < OD_CFG_INDEX_MAX; ++i) {
        fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, "\x00", 1u);
    }
    const uint32_t type = c.n + 1u;
    fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, "\x00", 1u);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, &panel, sizeof panel);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, "\x01", 1u);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_admit(od_span_make(c.b, c.n), OD_CFG_LUT_MATCH_SLOT_ID, &generation));
    CASE("unreadable overflow mode blocks admission without publishing a generation");
    generation = UINT32_MAX;
    fx_nvs_fail_offset = fx_nvs_len - OD_CFG_TLV_CRC_LEN - 1u;
    fx_nvs_fail_length = 1u;
    CHECK(!od_cfg_index_admit(od_span_make(c.b, c.n), OD_CFG_LUT_MATCH_SLOT_ID, &generation));
    CHECK(generation == UINT32_MAX);
    fx_nvs_fail_offset = UINT32_MAX;

    CASE("moving the panel into slot 32 changes only the legacy map");
    c.b[type] = 0xC0u;
    c.n -= OD_CFG_TLV_CRC_LEN;
    fx_cfg_finish(&c);
    CHECK(!od_cfg_index_admit(od_span_make(c.b, c.n), OD_CFG_LUT_MATCH_SLOT_ID, &generation));
#endif
}

static void test_cfg_read(void)
{
    fx_cfg_t c;
    uint8_t body[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
    uint8_t out[16];

    CASE("od_cfg_read clamps to the body and refuses an offset at or past its end");
    fx_cfg_begin(&c, 1u);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, body, sizeof body);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_index_build() == 1);
    const od_cfg_entry_t *e = od_cfg_index_entry(0);
    CHECK(od_cfg_read(e, 6u, out, 10u) == 2u && out[0] == 6u && out[1] == 7u);
    CHECK(od_cfg_read(e, 8u, out, 1u) == 0u);
    CHECK(od_cfg_read(NULL, 0u, out, 1u) == 0u);
    CHECK(od_cfg_read(e, 0u, NULL, 1u) == 0u);
    CHECK(od_cfg_index_entry(-1) == NULL && od_cfg_index_entry(1) == NULL);

    CASE("entries go stale after a config write (documented): same offset, new bytes");
    body[0] = 9u;
    fx_cfg_begin(&c, 1u);
    fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, body, sizeof body);
    fx_cfg_finish(&c);
    fx_cfg_store(&c);
    CHECK(od_cfg_read(e, 0u, out, 1u) == 1u && out[0] == 9u);
}

int main(void)
{
    test_record_framing();
    test_legacy_only_2x();
    test_real_panel();
    test_burned_and_unknown();
    test_truncation_and_overrun();
    test_duplicates();
    test_two_displays();
    test_gray4_code_map();
    test_frame_identity();
    test_caps();
    test_index_full();
    test_checked_boundaries();
    test_checked_generation();
    test_checked_index_full();
    test_cfg_read();
    printf("cfg_index (cap %u): %u known bugs\n", (unsigned)OD_CONFIG_MAX_SIZE, fx_xfail_count);
    return OD_CHECK_REPORT_NONEMPTY("cfg_index", 100);
}
