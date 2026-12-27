/* epd_seq_test -- the shared od_epd sequence executor, against a recording io table.
 *
 * Covers the escapes whose behaviour is not exercised by any panel on the bench: CS_SELECT
 * (0x08), READ_SCRATCH (0x09) and WRITE_SCRATCH (0x0A), plus the validation rule that a refused
 * sequence executes nothing, and the streaming reader: a step longer than the window, a storage
 * read that fails or comes back short at any point of the walk, and a config write landing
 * between two reads. Only the hardware beneath od_epd is faked. */

#include "od_epd.h"
#include "od_ble_claim_epd.h"
#include "od_claim_app.h"
#include "od_epd_lut.h"

#include <stdio.h>
#include <string.h>

static unsigned g_checks;
static unsigned g_failures;
static const char *g_case = "(none)";

#define CHECK(cond)                                                            \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            ++g_failures;                                                      \
            printf("FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, g_case, #cond); \
        }                                                                      \
    } while (0)
#define CASE(name) (g_case = (name))

/* ------------------------------------------------------------- recording io --- */

enum { OP_CMD = 1, OP_DATA, OP_RESET, OP_CS, OP_READ };

struct op {
    int     kind;
    uint8_t a;          /* cmd byte, cs index, pin_ref */
    uint8_t n;          /* data/read length */
    uint8_t d[16];
};

static struct op g_ops[64];
static unsigned g_nops;
static uint8_t  g_seq[2048];
static uint16_t g_seq_len;
static uint8_t  g_read_src[16];
static bool     g_cs2_wired;
static bool     g_cs_held;
static bool     g_release_failed;

bool od_epd_async_release_cs(void)
{
    if (g_release_failed) {
        return false;
    }
    g_cs_held = false;
    return true;
}

static void rec(int kind, uint8_t a, const uint8_t *d, size_t n)
{
    if (g_nops >= sizeof g_ops / sizeof g_ops[0]) {
        return;
    }
    if (kind == OP_CMD || kind == OP_DATA) {
        g_cs_held = true;
    }
    struct op *o = &g_ops[g_nops++];
    memset(o, 0, sizeof *o);
    o->kind = kind;
    o->a = a;
    o->n = (uint8_t)n;
    if (d != NULL) {
        memcpy(o->d, d, n < sizeof o->d ? n : sizeof o->d);
    }
}

static bool g_busy_stuck;                        /* BUSY never reaches its idle level */
static uint8_t g_stuck_cmd;                      /* from this command on (0 = no such command) */
static void io_cmd(uint8_t c)
{
    rec(OP_CMD, c, NULL, 0u);
    g_busy_stuck |= g_stuck_cmd != 0u && c == g_stuck_cmd;
}
static void io_data(const uint8_t *d, size_t n)  { rec(OP_DATA, 0u, d, n); }
static void io_reset(uint32_t ms)                { (void)ms; rec(OP_RESET, 0u, NULL, 0u); }
static uint32_t g_delays[16];
static unsigned g_ndelays;
static uint32_t g_delay_ms;                      /* all of them together */
static void io_delay(uint32_t ms)
{
    g_delay_ms += ms;
    if (g_ndelays < sizeof g_delays / sizeof g_delays[0]) {
        g_delays[g_ndelays] = ms;
    }
    ++g_ndelays;
}
static uint32_t g_rest_at;                       /* it comes to rest when g_delay_ms gets there (0 = no) */
static bool io_busy(void)                                                    /* idle level 1 */
{
    if (g_rest_at != 0u && g_delay_ms >= g_rest_at) {
        g_busy_stuck = false;
        g_rest_at = 0u;
    }
    return !g_busy_stuck;
}

/* Storage faults: the g_fail_call'th seq_read (1-based; 0 = never) returns 0 bytes, or one byte
 * short when g_fail_short is set, and
 * the g_bump_call'th bumps the config generation after it returns (a config write landing
 * between two reads). */
static unsigned g_read_calls;
static unsigned g_fail_call;
static bool     g_fail_short;
static unsigned g_bump_call;
static uint32_t g_gen;

static uint16_t io_seq_read(uint8_t mode, uint16_t off, uint8_t *dst, uint16_t len)
{
    (void)mode;
    ++g_read_calls;
    if ((uint32_t)off + len > g_seq_len) {
        return 0u;
    }
    memcpy(dst, &g_seq[off], len);
    if (g_read_calls == g_bump_call) {
        ++g_gen;
    }
    if (g_read_calls == g_fail_call) {
        return g_fail_short ? (uint16_t)(len - 1u) : 0u;
    }
    return len;
}

static uint32_t io_config_gen(void) { return g_gen; }

static od_epd_mode_t g_mode;

static bool io_mode_read(uint8_t index, od_epd_mode_t *out)
{
    if (index != 0u) {
        return false;
    }
    *out = g_mode;
    return true;
}

static bool io_cs_select(uint8_t cs)
{
    if (cs == 1u && !g_cs2_wired) {
        return false;
    }
    rec(OP_CS, cs, NULL, 0u);
    return true;
}

static bool io_read_bytes(uint8_t pin_ref, uint8_t *dst, uint8_t n)
{
    memcpy(dst, g_read_src, n);
    rec(OP_READ, pin_ref, NULL, n);
    return true;
}

static uint8_t g_lut[16];

static bool io_lut_info(uint8_t slot, uint16_t *len_out)
{
    if (slot != 0u) {
        return false;
    }
    *len_out = sizeof g_lut;
    return true;
}

static uint16_t io_lut_read(uint8_t slot, uint16_t off, uint8_t *dst, uint16_t len)
{
    if (slot != 0u || (uint32_t)off + len > sizeof g_lut) {
        return 0u;
    }
    memcpy(dst, &g_lut[off], len);
    return len;
}

static od_epd_io_t g_io;
static od_panel_desc_t g_desc;
static od_epd_t g_epd;

static void setup(const uint8_t *seq, uint16_t len, uint8_t passes, bool cs_hook, bool rd_hook)
{
    memset(g_ops, 0, sizeof g_ops);
    g_nops = 0u;
    g_ndelays = 0u;
    g_read_calls = 0u;
    g_fail_call = 0u;
    g_fail_short = false;
    g_bump_call = 0u;
    g_gen = 7u;
    memcpy(g_seq, seq, len);
    g_seq_len = len;
    g_cs2_wired = true;
    g_cs_held = false;
    g_release_failed = false;
    g_busy_stuck = false;
    g_stuck_cmd = 0u;
    g_rest_at = 0u;
    for (unsigned k = 0; k < sizeof g_read_src; ++k) {
        g_read_src[k] = (uint8_t)(0xA0u + k);
    }

    memset(&g_io, 0, sizeof g_io);
    g_io.cmd = io_cmd;
    g_io.data = io_data;
    g_io.reset = io_reset;
    g_io.busy_level = io_busy;
    g_io.delay_ms = io_delay;
    g_io.seq_read = io_seq_read;
    g_io.mode_read = io_mode_read;
    g_io.cs_select = cs_hook ? io_cs_select : NULL;
    g_io.read_bytes = rd_hook ? io_read_bytes : NULL;

    memset(&g_desc, 0, sizeof g_desc);
    g_desc.width = 8u;
    g_desc.height = 8u;
    g_desc.busy_usable = true;
    g_desc.busy_idle_level = 1u;
    g_desc.busy_timeout_ms = 100u;
    g_desc.mode_count = 1u;

    memset(&g_mode, 0, sizeof g_mode);
    g_mode.passes = passes;
    g_mode.seq_len = len;
    memset(g_mode.lut_slot, 0xFF, sizeof g_mode.lut_slot);

    CHECK(od_epd_init(&g_epd, &g_desc, &g_io) == OD_EPD_RC_OK);
    CHECK(od_epd_select_mode(&g_epd, 0u) == OD_EPD_RC_OK);
}

static unsigned count_kind(int kind)
{
    unsigned n = 0u;
    for (unsigned k = 0; k < g_nops; ++k) {
        n += (g_ops[k].kind == kind) ? 1u : 0u;
    }
    return n;
}

/* ------------------------------------------------------------------ cases --- */

static int8_t g_temp;
static unsigned g_temp_reads;
static unsigned g_ops_at_temp_read;

static int8_t io_temperature(void)
{
    g_ops_at_temp_read = g_nops;
    g_temp_reads++;
    return g_temp;
}

static void check_refusal(int rc)
{
    CHECK(od_epd_check_pass(&g_epd, 0u) == rc);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == rc);
    CHECK(g_nops == 0u && g_ndelays == 0u);
}

static unsigned g_fault_after_op;

static bool io_faulted(void)
{
    return g_fault_after_op != 0u && g_nops == g_fault_after_op;
}

static void test_pixel_xform(void)
{
    static const uint8_t seq[] = { 0, 0x0E, 0, 3, 0, 0, 1, 0x10, 0, 3, 0, 0 };
    static const uint8_t frame[] = { 0xA5, 0xF0, 0x80 };
    static const uint8_t want[][3][2] = {
        { {0xCC, 0x33}, {0xFF, 0x00}, {0xC0, 0x00} },
        { {0x33, 0xCC}, {0x00, 0xFF}, {0x3F, 0xFF} },
    };

    CASE("one image is expanded MSB first through the map across writes");
    for (unsigned inverted = 0u; inverted < 2u; inverted++) {
        setup(seq, sizeof seq, 1u, false, false);
        g_seq[2] = inverted ? 3u : 0u;
        g_seq[3] = inverted ? 0u : 3u;
        od_epd_set_window(&g_epd, 0u, 0u, 8u, 8u, 1u);
        CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
        CHECK(od_epd_write_image_chunk(&g_epd, frame, 1u) == OD_EPD_RC_OK);
        CHECK(od_epd_write_image_chunk(&g_epd, NULL, 0u) == OD_EPD_RC_OK);
        CHECK(od_epd_write_image_chunk(&g_epd, frame + 1u, 2u) == OD_EPD_RC_OK);
        CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_OK);
        CHECK(g_nops == 4u && g_ops[1].kind == OP_CMD && g_ops[1].a == 0x10);
        CHECK(g_ops[2].kind == OP_DATA && g_ops[2].n == 2u);
        CHECK(memcmp(g_ops[2].d, want[inverted][0], 2u) == 0);
        CHECK(g_ops[3].kind == OP_DATA && g_ops[3].n == 4u);
        CHECK(memcmp(g_ops[3].d, want[inverted][1], 2u) == 0);
        CHECK(memcmp(g_ops[3].d + 2u, want[inverted][2], 2u) == 0);
    }

    CASE("a subsequent sequence starts with no pixel map");
    memmove(g_seq, g_seq + 6u, sizeof seq - 6u);
    g_seq_len -= 6u;
    g_mode.seq_len = g_seq_len;
    g_nops = 0u;
    CHECK(od_epd_select_mode(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(od_epd_write_image_chunk(&g_epd, frame, sizeof frame) == OD_EPD_RC_OK);
    CHECK(g_nops == 3u && g_ops[2].n == sizeof frame);
    CHECK(memcmp(g_ops[2].d, frame, sizeof frame) == 0);
    CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_OK);

    CASE("a pixel map after the last IMAGE goes unused");
    const uint8_t unused[] = { 1, 0x10, 0, 3, 0, 0x0E, 0, 3, 0, 0, 1, 0x12 };
    setup(unused, sizeof unused, 1u, false, false);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(od_epd_write_image_chunk(&g_epd, frame, sizeof frame) == OD_EPD_RC_OK);
    CHECK(g_ops[2].n == sizeof frame && memcmp(g_ops[2].d, frame, sizeof frame) == 0);
    CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_OK);
    CHECK(g_nops == 4u && g_ops[3].kind == OP_CMD && g_ops[3].a == 0x12);

    CASE("a pixel map in the sleep sequence goes unused");
    const uint8_t sleep[] = { 0, 0x0E, 0, 3, 0, 0, 1, 0x07 };
    memcpy(g_desc.sleep_seq, sleep, sizeof sleep);
    g_desc.sleep_seq_len = sizeof sleep;
    CHECK(od_epd_sleep(&g_epd) == OD_EPD_RC_OK);
    CHECK(g_nops == 5u && g_ops[4].kind == OP_CMD && g_ops[4].a == 0x07);

    CASE("a fault in the first transformed data chunk suppresses the second and sleep");
    const uint8_t large_frame[33] = { 0u };
    setup(seq, sizeof seq, 1u, false, false);
    g_io.faulted = io_faulted;
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    g_fault_after_op = g_nops + 1u;
    CHECK(od_epd_write_image_chunk(&g_epd, large_frame, sizeof large_frame) == OD_EPD_RC_IO);
    CHECK(g_nops == g_fault_after_op && g_ops[g_nops - 1u].n == 64u);
    CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_STATE);
    CHECK(od_epd_sleep(&g_epd) == OD_EPD_RC_IO);
    g_fault_after_op = 0u;

    CASE("invalid map is refused even in an unused slot after a command");
    const uint8_t map_bad[] = { 1, 0x10, 0, 0x0E, 0, 3, 0, 4, 0, 3, 0, 0 };
    setup(map_bad, sizeof map_bad, 1u, false, false);
    check_refusal(OD_EPD_RC_UNSUP);

    const uint8_t markers[] = { 1, 0x10, 0, 0x0E, 0, 3, 0, 0, 0, 3, 0, 3, 0, 3 };
    CASE("two or three image markers after the escape are refused before any I/O");
    setup(markers, sizeof markers - 2u, 1u, false, false);
    check_refusal(OD_EPD_RC_UNSUP);
    setup(markers, sizeof markers, 1u, false, false);
    check_refusal(OD_EPD_RC_UNSUP);

    CASE("a window smaller than the panel is refused even with WINDOW");
    const uint8_t window[] = { 0, 0x0C, 1, 0, 0x44, 0, 0x0E, 0, 3, 0, 0, 0, 3 };
    setup(window, sizeof window, 1u, false, false);
    od_epd_set_window(&g_epd, 0u, 1u, 8u, 7u, 1u);
    check_refusal(OD_EPD_RC_UNSUP);
}

static void test_temp_patch(void)
{
    static const uint8_t patch[] = { 0, 0x0F, 0xE6, 4, 10, 0xE8, 20, 0xEB,
                                    30, 0xEE, 127, 0xF1, 0xEE };
    static const struct { int8_t temp; uint8_t value; } bands[] = {
        { -5, 0xE8 }, { 10, 0xE8 }, { 11, 0xEB }, { 30, 0xEE }, { 31, 0xF1 }, { 127, 0xEE },
    };
    const uint16_t prefix = OD_EPD_SEQ_WINDOW - 3u;
    uint8_t seq[OD_EPD_SEQ_WINDOW + 2u * sizeof patch + 2u] = { 0 };
    seq[0] = (uint8_t)(prefix - 1u);
    seq[1] = 0x10;
    memcpy(seq + prefix, patch, sizeof patch);
    seq[prefix + sizeof patch + 1u] = 0x03;
    memcpy(seq + prefix + sizeof patch + 2u, patch, sizeof patch);
    const uint16_t seq_len = prefix + 2u * sizeof patch + 2u;

    CASE("TEMP_PATCH crosses the read window and shares the pass reading across IMAGE");
    for (size_t i = 0u; i < sizeof bands / sizeof bands[0]; i++) {
        setup(seq, seq_len, 1u, false, false);
        g_io.temperature_c = io_temperature;
        g_temp = bands[i].temp;
        g_temp_reads = 0u;
        CHECK(od_epd_check_pass(&g_epd, 0u) == OD_EPD_RC_OK && g_temp_reads == 0u);
        CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK && g_temp_reads == 1u);
        CHECK(g_ops_at_temp_read == 0u);
        g_temp = g_temp == 127 ? 11 : 127;
        CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_OK && g_temp_reads == 1u);
        CHECK(g_nops == 7u);
        CHECK(g_ops[3].kind == OP_CMD && g_ops[3].a == 0xE6);
        CHECK(g_ops[4].kind == OP_DATA && g_ops[4].n == 1u && g_ops[4].d[0] == bands[i].value);
        CHECK(g_ops[5].kind == OP_CMD && g_ops[5].a == 0xE6);
        CHECK(g_ops[6].kind == OP_DATA && g_ops[6].n == 1u && g_ops[6].d[0] == bands[i].value);
    }

    const uint8_t fallback[] = { 1, 0x10, 0, 3, 0, 0x0F, 0xE6, 2, 0xF6, 0xE8, 30, 0xEE, 0xEB };
    CASE("signed thresholds and the last band above every maximum");
    setup(fallback, sizeof fallback, 2u, false, false);
    g_io.temperature_c = io_temperature;
    g_temp_reads = 0u;
    for (uint8_t pass = 0u; pass < 2u; pass++) {
        g_nops = 0u;
        g_temp = pass == 0u ? -10 : 45;
        CHECK(od_epd_begin_pass(&g_epd, pass) == OD_EPD_RC_OK);
        CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_OK);
        CHECK(g_nops == 4u && g_ops[3].kind == OP_DATA && g_ops[3].n == 1u);
        CHECK(g_ops[3].d[0] == (pass == 0u ? 0xE8 : 0xEE));
        CHECK(g_temp_reads == (unsigned)pass + 1u);
    }

    CASE("TEMP_PATCH without a temperature hook is refused");
    setup(fallback, sizeof fallback, 1u, false, false);
    check_refusal(OD_EPD_RC_UNSUP);

    CASE("a complete TEMP_PATCH with zero pairs is malformed");
    const uint8_t zero_pairs[] = { 1, 0x10, 0, 0x0F, 0xE6, 0, 0xEE, 0, 3 };
    setup(zero_pairs, sizeof zero_pairs, 1u, false, false);
    g_io.temperature_c = io_temperature;
    check_refusal(OD_EPD_RC_SEQ);

    CASE("a complete TEMP_PATCH with 17 ascending pairs is malformed");
    const uint8_t seventeen_pairs[] = {
        1, 0x10, 0, 3,
        0, 0x0F, 0xE6, 17,
        0, 0xE8, 1, 0xE8, 2, 0xE8, 3, 0xE8, 4, 0xE8, 5, 0xE8,
        6, 0xE8, 7, 0xE8, 8, 0xE8, 9, 0xE8, 10, 0xE8, 11, 0xE8,
        12, 0xE8, 13, 0xE8, 14, 0xE8, 15, 0xE8, 16, 0xE8, 0xEE,
    };
    setup(seventeen_pairs, sizeof seventeen_pairs, 1u, false, false);
    g_io.temperature_c = io_temperature;
    check_refusal(OD_EPD_RC_SEQ);

    CASE("malformed TEMP_PATCH in the tail prevents even the first command");
    const uint8_t bad[] = { 0xF6, 0x80 };
    for (size_t i = 0u; i < sizeof bad; i++) {
        setup(fallback, sizeof fallback, 1u, false, false);
        g_io.temperature_c = io_temperature;
        g_seq[10] = bad[i];
        check_refusal(OD_EPD_RC_SEQ);
    }
    setup(fallback, sizeof fallback - 1u, 1u, false, false);
    g_io.temperature_c = io_temperature;
    check_refusal(OD_EPD_RC_SEQ);

    CASE("TEMP_PATCH obeys the bound LUT family's never-send list");
    setup(fallback, sizeof fallback, 1u, false, false);
    g_io.temperature_c = io_temperature;
    g_seq[6] = 0x90;
    g_desc.lut_family = OD_LUT_FAMILY_JD_BWRY;
    check_refusal(OD_EPD_RC_LINT);
    g_desc.lut_family = OD_LUT_FAMILY_NONE;
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_OK);
    CHECK(g_ops[2].kind == OP_CMD && g_ops[2].a == 0x90);
}

static void test_refused_escapes_execute_nothing(void)
{
    static const uint8_t cs_seq[] = { 0x00, 0x08, 0x01, 0x01, 0x12, 0x00, 0x03, 0x00, 0x00 };
    static const uint8_t rd_seq[] = { 0x01, 0x70, 0x00, 0x09, 0x14, 0x02, 0x00, 0x03, 0x00, 0x00 };

    CASE("CS_SELECT with no cs_select hook is refused before any panel I/O");
    setup(cs_seq, sizeof cs_seq, 1u, false, true);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_UNSUP);
    CHECK(g_nops == 0u);

    CASE("READ_SCRATCH with no read_bytes hook is refused before any panel I/O");
    setup(rd_seq, sizeof rd_seq, 1u, true, false);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_UNSUP);
    CHECK(g_nops == 0u);
}

static void test_malformed_args_are_seq_errors(void)
{
    static const uint8_t cs_bad[]  = { 0x00, 0x08, 0x02, 0x00, 0x03, 0x00, 0x00 };
    static const uint8_t rd_zero[] = { 0x00, 0x09, 0x14, 0x00, 0x00, 0x03, 0x00, 0x00 };
    static const uint8_t rd_big[]  = { 0x00, 0x09, 0x14, 0x11, 0x00, 0x03, 0x00, 0x00 };
    static const uint8_t wr_big[]  = { 0x00, 0x0A, 0x30, 0x0F, 0x02, 0x00, 0x03, 0x00, 0x00 };

    CASE("CS_SELECT index > 1 is malformed");
    setup(cs_bad, sizeof cs_bad, 1u, true, true);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_SEQ);
    CHECK(g_nops == 0u);

    CASE("READ_SCRATCH of 0 bytes is malformed");
    setup(rd_zero, sizeof rd_zero, 1u, true, true);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_SEQ);

    CASE("READ_SCRATCH past the 16-byte scratch is malformed");
    setup(rd_big, sizeof rd_big, 1u, true, true);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_SEQ);

    CASE("WRITE_SCRATCH whose slice runs past the scratch is malformed");
    setup(wr_big, sizeof wr_big, 1u, true, true);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_SEQ);
    CHECK(g_nops == 0u);
}

/* After reset, a BUSY-usable panel polls (no delay when it reads idle), and a BUSY-unusable one
 * waits a short settle. The refresh-sized busy_fixed_delay_ms belongs to @busy only: spending
 * it after reset made every pass of the 4.2in GDEM042F52 (0x003A) start 35 s late, so a 0x0070
 * START answered after ~36 s against a 10 s host bound. */
static void test_post_reset_wait(void)
{
    /* cmd 0x12, @busy, @image, end */
    static const uint8_t seq[] = {
        0x01, 0x12,
        0x00, 0x01,
        0x00, 0x03,
        0x00, 0x00,
    };

    CASE("BUSY unusable: 200 ms after reset, the fixed delay only at @busy");
    setup(seq, sizeof seq, 1u, false, false);
    g_desc.busy_usable = false;
    g_desc.busy_fixed_delay_ms = 35000u;
    g_ndelays = 0u;
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(g_ndelays == 2u);
    CHECK(g_delays[0] == 200u);
    CHECK(g_delays[1] == 35000u);
    CHECK(count_kind(OP_RESET) == 1u && count_kind(OP_CMD) == 1u);

    CASE("BUSY unusable with no fixed delay: @busy still falls back to the timeout");
    setup(seq, sizeof seq, 1u, false, false);
    g_desc.busy_usable = false;
    g_desc.busy_fixed_delay_ms = 0u;
    g_ndelays = 0u;
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(g_ndelays == 2u && g_delays[0] == 200u && g_delays[1] == g_desc.busy_timeout_ms);

    CASE("BUSY usable and idle: no delay at all after reset or at @busy (unchanged)");
    setup(seq, sizeof seq, 1u, false, false);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(g_ndelays == 0u);
    CHECK(count_kind(OP_RESET) == 1u && count_kind(OP_CMD) == 1u);
}

static void test_read_then_write_scratch(void)
{
    /* cmd 0x70 (a read-back register), READ 3 bytes from DATA_PIN, then send cmd 0x30 with
     * scratch[1..3) -- the UC8159 EEPROM -> register shape. */
    static const uint8_t seq[] = {
        0x01, 0x70,
        0x00, 0x09, 0x14, 0x03,
        0x00, 0x0A, 0x30, 0x01, 0x02,
        0x00, 0x03,
        0x00, 0x00,
    };

    CASE("READ_SCRATCH lands bytes that WRITE_SCRATCH then sends as data");
    setup(seq, sizeof seq, 1u, true, true);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(count_kind(OP_READ) == 1u);
    {
        unsigned k = 0u;
        while (k < g_nops && g_ops[k].kind != OP_READ) { ++k; }
        CHECK(k < g_nops && g_ops[k].a == 0x14u && g_ops[k].n == 3u);
        CHECK(k + 2u < g_nops);
        CHECK(g_ops[k + 1u].kind == OP_CMD && g_ops[k + 1u].a == 0x30u);
        CHECK(g_ops[k + 2u].kind == OP_DATA && g_ops[k + 2u].n == 2u);
        CHECK(g_ops[k + 2u].d[0] == 0xA1u && g_ops[k + 2u].d[1] == 0xA2u);
    }
}

static void test_scratch_is_zeroed_per_pass(void)
{
    /* Pass 0 reads into scratch; pass 1 writes from it without reading. The write must see
     * zeros: a pass may not inherit the previous pass's read-back. */
    static const uint8_t seq[] = {
        0x00, 0x0A, 0x31, 0x00, 0x02,
        0x00, 0x09, 0x14, 0x02,
        0x00, 0x03,
        0x00, 0x00,
    };
    unsigned k;

    CASE("scratch starts zeroed at every pass");
    setup(seq, sizeof seq, 2u, true, true);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_OK);
    g_nops = 0u;
    CHECK(od_epd_begin_pass(&g_epd, 1u) == OD_EPD_RC_OK);
    for (k = 0u; k < g_nops && !(g_ops[k].kind == OP_CMD && g_ops[k].a == 0x31u); ++k) { }
    CHECK(k + 1u < g_nops);
    CHECK(g_ops[k + 1u].kind == OP_DATA && g_ops[k + 1u].n == 2u);
    CHECK(g_ops[k + 1u].d[0] == 0u && g_ops[k + 1u].d[1] == 0u);
}

static void test_cs_select_is_sticky_and_resets_per_pass(void)
{
    static const uint8_t seq[] = {
        0x01, 0x10,               /* cmd 0x10 on CS 0 */
        0x00, 0x08, 0x01,         /* select cs_pin_2 */
        0x01, 0x11,               /* cmd 0x11 on CS 1 */
        0x00, 0x03,
        0x00, 0x00,
    };

    CASE("every pass begins by selecting CS 0, and CS_SELECT holds until changed");
    setup(seq, sizeof seq, 2u, true, true);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(g_nops >= 4u);
    CHECK(g_ops[0].kind == OP_CS && g_ops[0].a == 0u);
    {
        unsigned k;
        for (k = 0u; k < g_nops && !(g_ops[k].kind == OP_CS && g_ops[k].a == 1u); ++k) { }
        CHECK(k + 1u < g_nops && g_ops[k + 1u].kind == OP_CMD && g_ops[k + 1u].a == 0x11u);
    }
    CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_OK);
    g_nops = 0u;
    CHECK(od_epd_begin_pass(&g_epd, 1u) == OD_EPD_RC_OK);
    CHECK(g_nops >= 1u && g_ops[0].kind == OP_CS && g_ops[0].a == 0u);

    CASE("an unwired CS stops the pass and allows sleep and later draws");
    static const uint8_t sleep[] = { 1u, 0x07u };
    setup(seq, sizeof seq, 1u, true, true);
    memcpy(g_desc.sleep_seq, sleep, sizeof sleep);
    g_desc.sleep_seq_len = sizeof sleep;
    g_cs2_wired = false;
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_UNSUP);
    CHECK(g_nops != 0u && g_ops[g_nops - 1u].kind == OP_CMD && g_ops[g_nops - 1u].a == 0x07u);
    const unsigned ops_after_failure = g_nops;
    CHECK(od_epd_sleep(&g_epd) == OD_EPD_RC_OK && g_nops == ops_after_failure);
    g_cs2_wired = true;
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
}

static void test_lut_slice_after_image(void)
{
    /* Head: 0x10 + IMAGE. Tail: waveform bytes 8..12 into 0x32, then refresh 0x12. The LUT
     * context must survive the pause at the image marker. */
    static const uint8_t seq[] = {
        0x01, 0x10, 0x00, 0x03,
        0x01, 0x32, 0x00, 0x0B, 0x08, 0x00, 0x04, 0x00,
        0x01, 0x12,
        0x00, 0x00,
    };
    static const uint8_t img[4] = { 1, 2, 3, 4 };
    unsigned k;

    CASE("LUT_SLICE after the image marker streams the pass's slot");
    for (k = 0u; k < sizeof g_lut; ++k) {
        g_lut[k] = (uint8_t)(0x40u + k);
    }
    setup(seq, sizeof seq, 1u, false, false);
    g_io.lut_info = io_lut_info;
    g_io.lut_read = io_lut_read;
    g_mode.lut_slot[0] = 0u;
    CHECK(od_epd_select_mode(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(od_epd_write_image_chunk(&g_epd, img, sizeof img) == OD_EPD_RC_OK);
    g_nops = 0u;
    CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_OK);
    for (k = 0u; k < g_nops && !(g_ops[k].kind == OP_CMD && g_ops[k].a == 0x32u); ++k) { }
    CHECK(k + 1u < g_nops && g_ops[k + 1u].kind == OP_DATA && g_ops[k + 1u].n == 4u);
    CHECK(k + 1u < g_nops && g_ops[k + 1u].d[0] == 0x48u && g_ops[k + 1u].d[3] == 0x4Bu);
    CHECK(count_kind(OP_CMD) == 2u);
}

/* A sequence longer than the window with one step longer than it, an image pause and a tail:
 *   [1][0x10]  [201][0x32][200 B]  [3][0x11][a][b]  IMAGE  [1][0x12]  BUSY  [2][0x13][x] x12  END
 * and a two-byte sleep sequence [2][0x07][0xA5] END. */
#define LONG_STEP 200u
static uint16_t build_long(uint8_t *out)
{
    uint16_t n = 0u;

    out[n++] = 1u; out[n++] = 0x10u;
    out[n++] = (uint8_t)(LONG_STEP + 1u); out[n++] = 0x32u;
    for (unsigned k = 0u; k < LONG_STEP; ++k) {
        out[n++] = (uint8_t)k;
    }
    out[n++] = 3u; out[n++] = 0x11u; out[n++] = 0xAAu; out[n++] = 0xBBu;
    out[n++] = 0u; out[n++] = 3u;
    out[n++] = 1u; out[n++] = 0x12u;
    out[n++] = 0u; out[n++] = 1u;
    for (unsigned k = 0u; k < 12u; ++k) {
        out[n++] = 2u; out[n++] = 0x13u; out[n++] = (uint8_t)k;
    }
    out[n++] = 0u; out[n++] = 0u;
    return n;
}

static const uint8_t SLEEP_SEQ[] = { 2u, 0x07u, 0xA5u, 0u, 0u };

static void setup_long(void)
{
    static uint8_t seq[300];
    const uint16_t len = build_long(seq);

    setup(seq, len, 1u, false, false);
    memcpy(g_desc.sleep_seq, SLEEP_SEQ, sizeof SLEEP_SEQ);
    g_desc.sleep_seq_len = sizeof SLEEP_SEQ;
    g_io.config_gen = io_config_gen;
}

static unsigned count_cmd(uint8_t c)
{
    unsigned n = 0u;
    for (unsigned k = 0; k < g_nops; ++k) {
        n += (g_ops[k].kind == OP_CMD && g_ops[k].a == c) ? 1u : 0u;
    }
    return n;
}

/* begin, one image chunk, finish, then the caller's sleep -- the od_display order, whatever the
 * outcome. Returns the first failure, or OD_OK. */
static int drive_long(void)
{
    static const uint8_t img[4] = { 9, 9, 9, 9 };
    int rc = od_epd_begin_pass(&g_epd, 0u);

    if (rc == OD_EPD_RC_OK) {
        rc = od_epd_write_image_chunk(&g_epd, img, sizeof img);
    }
    if (rc == OD_EPD_RC_OK) {
        rc = od_epd_finish_pass(&g_epd);
    }
    (void)od_epd_sleep(&g_epd);
    return rc;
}

/* The walk's outcome after a storage fault: either refused before any panel I/O (nothing on the
 * bus but the caller's sleep, which also runs on a clean pass), or the panel was put to sleep
 * exactly once, as the last thing on the bus, and the refresh never ran. */
static unsigned g_pre_io;
static unsigned g_post_io;

static void check_failed_cleanly(int rc, int want_rc)
{
    CHECK(rc == want_rc);
    CHECK(count_cmd(0x07u) == 1u);
    CHECK(g_nops >= 2u && g_ops[g_nops - 2u].kind == OP_CMD && g_ops[g_nops - 2u].a == 0x07u);
    CHECK(g_ops[g_nops - 1u].kind == OP_DATA && g_ops[g_nops - 1u].d[0] == 0xA5u);
    CHECK(count_cmd(0x12u) == 0u || count_cmd(0x13u) < 12u);
    if (count_kind(OP_RESET) == 0u) {
        CHECK(g_nops == 2u);                 /* refused before I/O: only the caller's sleep */
        ++g_pre_io;
    } else {
        ++g_post_io;
    }
}

static void test_long_step_is_chunked(void)
{
    unsigned k;
    unsigned got = 0u;

    CASE("a step longer than the window goes out as one command and window-sized data runs");
    setup_long();
    CHECK(drive_long() == OD_EPD_RC_OK);
    for (k = 0u; k < g_nops && !(g_ops[k].kind == OP_CMD && g_ops[k].a == 0x32u); ++k) { }
    CHECK(k < g_nops);
    for (++k; k < g_nops && g_ops[k].kind == OP_DATA; ++k) {
        CHECK(g_ops[k].n <= OD_EPD_SEQ_WINDOW);
        CHECK(g_ops[k].d[0] == (uint8_t)got);
        got += g_ops[k].n;
    }
    CHECK(got == LONG_STEP);
    CHECK(count_cmd(0x13u) == 12u && count_cmd(0x12u) == 1u && count_cmd(0x07u) == 1u);
}

static void test_read_fault_at_every_call(void)
{
    unsigned clean_calls;
    char name[96];

    CASE("the long sequence needs several reads in validation and again in the walk");
    setup_long();
    CHECK(drive_long() == OD_EPD_RC_OK);
    clean_calls = g_read_calls;
    CHECK(clean_calls >= 4u);

    g_pre_io = g_post_io = 0u;
    for (unsigned short_by = 0u; short_by < 2u; ++short_by) {
        for (unsigned call = 1u; call <= clean_calls; ++call) {
            snprintf(name, sizeof name, "seq_read %u of %u %s", call, clean_calls,
                     short_by ? "returns one byte short" : "fails");
            CASE(name);
            setup_long();
            g_fail_call = call;
            g_fail_short = short_by != 0u;
            check_failed_cleanly(drive_long(), OD_EPD_RC_IO);
        }
    }
    CASE("read faults landed both before the first panel I/O and mid-walk");
    CHECK(g_pre_io > 0u && g_post_io > 0u);
}

static void test_config_write_mid_pass(void)
{
    unsigned clean_calls;
    char name[96];

    CASE("a config write during the image pause fails the pass and sleeps the panel once");
    setup_long();
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    ++g_gen;
    CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_STALE);
    CHECK(count_cmd(0x12u) == 0u);
    CHECK(od_epd_sleep(&g_epd) == OD_EPD_RC_OK);
    CHECK(count_cmd(0x07u) == 1u);
    CHECK(g_ops[g_nops - 2u].kind == OP_CMD && g_ops[g_nops - 2u].a == 0x07u);

    CASE("the next pass after a stale one runs normally");
    g_nops = 0u;
    CHECK(drive_long() == OD_EPD_RC_OK);
    CHECK(count_cmd(0x12u) == 1u && count_cmd(0x07u) == 1u);

    setup_long();
    CHECK(drive_long() == OD_EPD_RC_OK);
    clean_calls = g_read_calls;
    g_pre_io = g_post_io = 0u;
    for (unsigned call = 1u; call < clean_calls; ++call) {
        snprintf(name, sizeof name, "config generation moves after seq_read %u of %u", call,
                 clean_calls);
        CASE(name);
        setup_long();
        g_bump_call = call;
        check_failed_cleanly(drive_long(), OD_EPD_RC_STALE);
    }
    CASE("config writes landed both before the first panel I/O and mid-walk");
    CHECK(g_pre_io > 0u && g_post_io > 0u);
}

/* A pass that finishes while the sequence still has an image marker ahead must fail: the walk
 * pauses there, so the refresh tail after it never runs. */
static void test_extra_marker_fails_finish(void)
{
    static const uint8_t seq[] = {
        1u, 0x10u,  0u, 0x03u,  1u, 0x11u,  0u, 0x03u,  1u, 0x12u,  0u, 0x00u,
    };
    static const uint8_t img[2] = { 1, 2 };

    CASE("finish_pass that stops on a second image marker is a sequence error");
    setup(seq, sizeof seq, 1u, false, false);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(od_epd_write_image_chunk(&g_epd, img, sizeof img) == OD_EPD_RC_OK);
    CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_SEQ);
    CHECK(count_cmd(0x12u) == 0u);
    CHECK(od_epd_write_image_chunk(&g_epd, img, sizeof img) == OD_EPD_RC_STATE);

    CASE("the same sequence driven as two planes refreshes");
    setup(seq, sizeof seq, 1u, false, false);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    CHECK(od_epd_next_plane(&g_epd) == OD_EPD_RC_OK);
    CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_OK);
    CHECK(count_cmd(0x12u) == 1u);
}

/* A pass that fails after the reset leaves a controller that has seen I/O: the sleep sequence
 * runs once, whether or not the caller follows up with od_epd_sleep(). */
static void test_failed_begin_sleeps_once(void)
{
    static const uint8_t no_marker[] = { 1u, 0x10u, 1u, 0x12u, 0u, 0x00u };
    static const uint8_t ok[] = { 1u, 0x10u, 0u, 0x03u, 1u, 0x12u, 0u, 0x00u };
    static const uint8_t unsup[] = { 1u, 0x10u, 0u, 0x08u, 0x01u, 0u, 0x03u, 0u, 0x00u };

    CASE("BUSY stuck after reset: BUSY error, sleep sequence sent once");
    setup(ok, sizeof ok, 1u, false, false);
    memcpy(g_desc.sleep_seq, SLEEP_SEQ, sizeof SLEEP_SEQ);
    g_desc.sleep_seq_len = sizeof SLEEP_SEQ;
    g_busy_stuck = true;
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_BUSY);
    CHECK(count_cmd(0x10u) == 0u && count_cmd(0x07u) == 1u);
    CHECK(od_epd_sleep(&g_epd) == OD_EPD_RC_OK);
    CHECK(count_cmd(0x07u) == 1u);

    {
        /* Two planes, each after a wait; a wait before the refresh (0x12) and one for it. */
        static const uint8_t seq[] = { 1u, 0x06u, 0u, 0x01u, 1u, 0x10u, 0u, 0x03u, 0u, 0x01u,
                                       1u, 0x13u, 0u, 0x03u, 1u, 0x04u, 0u, 0x01u, 1u, 0x12u,
                                       0u, 0x01u, 0u, 0u };
        static const uint8_t sleep[] = { 1u, 0x02u, 0u, 0x01u, 2u, 0x07u, 0xA5u, 0u, 0u };
        /* Where BUSY leaves its rest level for good: with the reset (0) or with a command. A panel
         * whose BUSY has the other polarity reads as at rest while it starts after the reset, and
         * as busy as soon as it is ready: during the picture data in the last two rows. */
        static const struct { uint32_t limit, waited; uint8_t from_cmd; } rows[] = {
            { 3000u, 3000u, 0u }, { 10005u, 10000u, 0u }, { 60000u, 10000u, 0u },
            { 3000u, 3000u, 0x06u }, { 60000u, 10000u, 0x06u },
            { 60000u, 10000u, 0x10u }, { 60000u, 10200u, 0x13u }, { 3000u, 3200u, 0x13u } };

        CASE("BUSY not at rest where nothing runs: 10 s, the whole sleep sequence, no second wait");
        for (unsigned i = 0u; i < sizeof rows / sizeof rows[0]; ++i) {
            const uint8_t from = rows[i].from_cmd;
            setup(seq, sizeof seq, 1u, false, false);
            memcpy(g_desc.sleep_seq, sleep, sizeof sleep);
            g_desc.sleep_seq_len = sizeof sleep;
            g_desc.busy_timeout_ms = rows[i].limit;
            g_busy_stuck = from == 0u;
            g_stuck_cmd = from;
            g_delay_ms = 0u;
            if (from < 0x10u) {
                CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_BUSY);
            } else {
                CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK && g_delay_ms == 0u);
                CHECK(od_epd_next_plane(&g_epd) == (from == 0x10u ? OD_EPD_RC_BUSY : OD_EPD_RC_OK));
            }
            if (from == 0x13u) {
                CHECK(g_delay_ms == 0u && od_epd_finish_pass(&g_epd) == OD_EPD_RC_BUSY);
            }
            CHECK(g_delay_ms == rows[i].waited);
            CHECK(count_cmd(0x12u) == 0u && count_cmd(0x02u) == 1u && count_cmd(0x07u) == 1u);
            CHECK(od_epd_sleep(&g_epd) == OD_EPD_RC_OK);
            CHECK(g_delay_ms == rows[i].waited);
            /* Only the sleep sequence of that pass goes without a wait. */
            CHECK(od_epd_sleep(&g_epd) == OD_EPD_RC_BUSY);
            CHECK(g_delay_ms == rows[i].waited + rows[i].limit);
        }

        CASE("a line that works: the refresh and the sleep sequence after it have the whole limit");
        /* Busy from the refresh on; from the last plane on, but at rest 150 ms or 4 s after it. */
        static const struct { uint8_t from_cmd; uint32_t rest_at, waited; } good[] = {
            { 0x12u, 0u, 120000u }, { 0x13u, 150u, 120200u }, { 0x13u, 4000u, 124000u } };
        for (unsigned i = 0u; i < sizeof good / sizeof good[0]; ++i) {
            setup(seq, sizeof seq, 1u, false, false);
            memcpy(g_desc.sleep_seq, sleep, sizeof sleep);
            g_desc.sleep_seq_len = sizeof sleep;
            g_desc.busy_timeout_ms = 60000u;
            g_stuck_cmd = good[i].from_cmd;
            g_rest_at = good[i].rest_at;
            g_delay_ms = 0u;
            CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
            CHECK(od_epd_next_plane(&g_epd) == OD_EPD_RC_OK && g_delay_ms == 0u);
            CHECK(g_busy_stuck == (good[i].rest_at != 0u));
            g_stuck_cmd = 0x12u;                  /* the refresh never ends */
            CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_BUSY);
            CHECK(g_delay_ms == good[i].waited);
        }

        CASE("at rest a moment after the picture: a refresh that follows at once has the whole limit");
        static const uint8_t at_once[] = { 1u, 0x10u, 0u, 0x03u, 1u, 0x12u, 0u, 0x01u, 0u, 0u };
        setup(at_once, sizeof at_once, 1u, false, false);
        g_desc.busy_timeout_ms = 60000u;
        g_stuck_cmd = 0x10u;
        g_rest_at = 150u;
        g_delay_ms = 0u;
        CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK && g_busy_stuck);
        g_stuck_cmd = 0x12u;
        CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_BUSY && g_delay_ms == 60200u);

        CASE("no refresh is running: the sleep sequence waits 10 s at most after another failure");
        setup(seq, sizeof seq, 1u, false, false);
        memcpy(g_desc.sleep_seq, sleep, sizeof sleep);
        g_desc.sleep_seq_len = sizeof sleep;
        g_desc.busy_timeout_ms = 60000u;
        g_io.config_gen = io_config_gen;
        CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
        ++g_gen;                                  /* a settings write between the planes */
        g_stuck_cmd = 0x02u;
        g_delay_ms = 0u;
        CHECK(od_epd_next_plane(&g_epd) == OD_EPD_RC_STALE);
        CHECK(count_cmd(0x02u) == 1u && g_delay_ms == 10000u);

        CASE("a BUSY line that cannot be used: the steps keep their delay");
        setup(seq, sizeof seq, 1u, false, false);
        g_desc.busy_usable = false;
        g_desc.busy_timeout_ms = 60000u;
        g_delay_ms = 0u;
        CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
        CHECK(g_delay_ms == 200u + 60000u);
        CHECK(od_epd_next_plane(&g_epd) == OD_EPD_RC_OK && g_delay_ms == 200u + 2u * 60000u);
        CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_OK && g_delay_ms == 200u + 4u * 60000u);
    }

    CASE("no image marker: the whole walk ran, so it is slept");
    setup(no_marker, sizeof no_marker, 1u, false, false);
    memcpy(g_desc.sleep_seq, SLEEP_SEQ, sizeof SLEEP_SEQ);
    g_desc.sleep_seq_len = sizeof SLEEP_SEQ;
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_SEQ);
    CHECK(count_cmd(0x12u) == 1u && count_cmd(0x07u) == 1u);
    CHECK(od_epd_sleep(&g_epd) == OD_EPD_RC_OK);
    CHECK(count_cmd(0x07u) == 1u);

    CASE("refused before any I/O: nothing at all is sent, not even the sleep sequence");
    setup(unsup, sizeof unsup, 1u, false, false);
    memcpy(g_desc.sleep_seq, SLEEP_SEQ, sizeof SLEEP_SEQ);
    g_desc.sleep_seq_len = sizeof SLEEP_SEQ;
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_UNSUP);
    CHECK(g_nops == 0u);

    CASE("an extra image marker at finish: slept once");
    {
        static const uint8_t two[] = { 1u, 0x10u, 0u, 0x03u, 0u, 0x03u, 1u, 0x12u, 0u, 0x00u };
        setup(two, sizeof two, 1u, false, false);
        memcpy(g_desc.sleep_seq, SLEEP_SEQ, sizeof SLEEP_SEQ);
        g_desc.sleep_seq_len = sizeof SLEEP_SEQ;
        CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_OK);
        CHECK(od_epd_finish_pass(&g_epd) == OD_EPD_RC_SEQ);
        CHECK(count_cmd(0x07u) == 1u);
        CHECK(od_epd_sleep(&g_epd) == OD_EPD_RC_OK);
        CHECK(count_cmd(0x07u) == 1u);
    }
}

#if OD_EPD_WITH_WINDOW
static void test_window_refuses_second_controller(void)
{
    static const uint8_t win_img[] = { 0x00, 0x0C, 0x01, 0x00, 0x44, 0x01, 0x24, 0x00, 0x03,
                                       0x00, 0x00 };
    static const uint8_t win_cs2[] = { 0x00, 0x0C, 0x01, 0x00, 0x44, 0x00, 0x08, 0x01,
                                       0x01, 0x24, 0x00, 0x03, 0x00, 0x00 };
    static const uint8_t win_halves[] = { 0x00, 0x0C, 0x01, 0x00, 0x44, 0x01, 0x24,
                                          0x00, 0x07, 0x00, 0x02, 0x00, 0x07, 0x01, 0x02,
                                          0x00, 0x00 };
    static const uint8_t win_thirds[] = { 0x00, 0x0C, 0x01, 0x00, 0x44, 0x01, 0x24,
                                          0x00, 0x07, 0x00, 0x03, 0x00, 0x07, 0x01, 0x03,
                                          0x00, 0x07, 0x02, 0x03, 0x00, 0x00 };

    CASE("a rectangle with a WINDOW step and one IMAGE is drawable");
    setup(win_img, sizeof win_img, 1u, true, true);
    od_epd_set_window(&g_epd, 0u, 0u, 8u, 4u, 1u);
    CHECK(od_epd_check_pass(&g_epd, 0u) == OD_EPD_RC_OK);

    CASE("a rectangle is refused by a sequence that routes to the second chip select");
    setup(win_cs2, sizeof win_cs2, 1u, true, true);
    CHECK(od_epd_check_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    od_epd_set_window(&g_epd, 0u, 0u, 8u, 4u, 1u);
    CHECK(od_epd_check_pass(&g_epd, 0u) == OD_EPD_RC_UNSUP);
    CHECK(od_epd_begin_pass(&g_epd, 0u) == OD_EPD_RC_UNSUP);
    CHECK(g_nops == 0u);

    CASE("IMAGE_SLICE halves under a rectangle: the old/new planes of a two-plane frame only");
    setup(win_halves, sizeof win_halves, 1u, true, true);
    od_epd_set_window(&g_epd, 0u, 0u, 8u, 4u, 1u);
    CHECK(od_epd_check_pass(&g_epd, 0u) == OD_EPD_RC_UNSUP);
    od_epd_set_window(&g_epd, 0u, 0u, 8u, 4u, 2u);
    CHECK(od_epd_check_pass(&g_epd, 0u) == OD_EPD_RC_OK);

    CASE("IMAGE_SLICE thirds under a rectangle are refused whatever the planes");
    setup(win_thirds, sizeof win_thirds, 1u, true, true);
    CHECK(od_epd_check_pass(&g_epd, 0u) == OD_EPD_RC_OK);
    od_epd_set_window(&g_epd, 0u, 0u, 8u, 4u, 2u);
    CHECK(od_epd_check_pass(&g_epd, 0u) == OD_EPD_RC_UNSUP);
}
#endif

static uint64_t now;
static bool safe, cancelled;
static unsigned emitted;

uint64_t od_claim_app_now_ms(void) { return now; }

od_epd_t *od_claim_epd_prepare(enum od_bc_panel_job job, uint32_t code)
{
    CHECK(job == OD_BC_CODE && code == 1234);
    static const uint8_t seq[] = {1, 0x12, 0, 3, 1, 0x14, 0, 5, 200, 0, 0, 0};
    setup(seq, sizeof seq, 1, false, false);
    emitted = 0;
    safe = cancelled = false;
    return &g_epd;
}

enum od_claim_chunk od_claim_epd_emit(od_epd_t *e, uint8_t pass)
{
    uint8_t row = 0xff;
    CHECK(!pass && od_epd_write_image_chunk(e, &row, 1) == OD_EPD_RC_OK);
    return ++emitted == 8 ? OD_CLAIM_END_PASS : OD_CLAIM_MORE;
}

bool od_claim_epd_retired(bool aborting, uint64_t deadline, bool *ok, uint64_t *completed)
{
    CHECK(deadline != 0);
    cancelled = aborting;
    *ok = true;
    *completed = now - 1;
    return safe;
}

static void test_claim_panel(void)
{
    CASE("claim panel keeps lease through delayed physical retirement");
    now = UINT32_MAX - 30;
    bool ok = false;
    uint64_t at = 0;
    CHECK(od_claim_app_panel_start(4, OD_BC_CODE, 1234, now + 1000));
    for (unsigned i = 0; i < 9; ++i)
        CHECK(!od_claim_app_panel_poll(4, OD_BC_CODE, &ok, &at));
    CHECK(emitted == 8 && !g_cs_held);
    now += 199;
    safe = true;
    CHECK(!od_claim_app_panel_poll(4, OD_BC_CODE, &ok, &at));
    now++;
    safe = false;
    for (unsigned i = 0; i < 5; ++i)
        CHECK(!od_claim_app_panel_poll(4, OD_BC_CODE, &ok, &at));
    CHECK(!od_claim_app_panel_drain(4, OD_BC_CODE, false));
    safe = true;
    CHECK(!od_claim_app_panel_poll(3, OD_BC_CODE, &ok, &at));
    CHECK(od_claim_app_panel_poll(4, OD_BC_CODE, &ok, &at));
    CHECK(ok && at == now - 1 && !cancelled);
    CHECK(od_claim_app_panel_drain(4, OD_BC_CODE, false));
    CHECK(od_claim_app_panel_start(5, OD_BC_CODE, 1234, now + 1000));
    g_busy_stuck = true;
    CHECK(!od_claim_app_panel_poll(5, OD_BC_CODE, &ok, &at));
    CHECK(!od_claim_app_panel_drain(4, OD_BC_CODE, true) && !cancelled);
    CHECK(!od_claim_app_panel_drain(5, OD_BC_CLEAR, true) && !cancelled);
    CHECK(!od_claim_app_panel_drain(5, OD_BC_CODE, true) && cancelled);
    CHECK(od_epd_async_poll(&g_epd, 0) == OD_EPD_RC_STATE);
    CHECK(!od_claim_app_panel_start(5, OD_BC_RESTORE, 0, now + 1000));
    safe = true;
    CHECK(od_claim_app_panel_drain(5, OD_BC_CODE, true));
    CHECK(!od_claim_app_panel_start(6, OD_BC_CODE, 1234, now + 100));
    CHECK(od_claim_app_panel_start(6, OD_BC_CODE, 1234, now + 101));
    now++;
    safe = true;
    CHECK(od_claim_app_panel_poll(6, OD_BC_CODE, &ok, &at));
    CHECK(!ok && cancelled && !emitted);
    CHECK(od_claim_app_panel_drain(6, OD_BC_CODE, false));
}

static void test_async_pass(void)
{
    static const uint8_t seq[] = {
        1, 0x11, 0, 5, 255, 255, 1, 0x12, 0, 3,
        0, 5, 1, 0, 1, 0x13, 0, 3, 1, 0x14, 0, 1, 1, 0x15, 0, 0
    };
    static const uint8_t sleep[] = { 0, 5, 200, 0, 1, 0x16, 0, 0 };

    CASE("async fixed waits, wrap, two planes, tail and sleep");
    setup(seq, sizeof seq, 1, false, false);
    g_desc.busy_usable = false;
    g_desc.busy_fixed_delay_ms = 35000;
    memcpy(g_desc.sleep_seq, sleep, sizeof sleep);
    g_desc.sleep_seq_len = sizeof sleep;
    CHECK(od_epd_async_begin(&g_epd, 0) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, UINT32_MAX - 99) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 99) == OD_EPD_RC_WAIT && g_nops == 1);
    CHECK(od_epd_async_poll(&g_epd, 100) == OD_EPD_RC_WAIT && g_nops == 2);
    CHECK(g_ops[1].a == 0x11 && !g_cs_held);
    CHECK(od_epd_async_poll(&g_epd, 110) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 65644) == OD_EPD_RC_WAIT && g_nops == 2);
    CHECK(od_epd_async_poll(&g_epd, 65645) == OD_EPD_RC_OK && g_ops[2].a == 0x12);
    CHECK(od_epd_write_image_chunk(&g_epd, seq, 1) == OD_EPD_RC_OK);
    CHECK(od_epd_async_advance(&g_epd, true) == OD_EPD_RC_WAIT);
    CHECK(!g_cs_held);
    CHECK(od_epd_async_poll(&g_epd, 66000) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 66001) == OD_EPD_RC_OK && g_ops[4].a == 0x13);
    CHECK(od_epd_write_image_chunk(&g_epd, seq, 1) == OD_EPD_RC_OK);
    CHECK(od_epd_async_advance(&g_epd, false) == OD_EPD_RC_WAIT && g_ops[6].a == 0x14);
    CHECK(!g_cs_held);
    CHECK(od_epd_async_poll(&g_epd, 67000) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 101999) == OD_EPD_RC_WAIT && g_nops == 7);
    CHECK(od_epd_async_poll(&g_epd, 102000) == OD_EPD_RC_OK && g_ops[7].a == 0x15);
    CHECK(od_epd_async_sleep(&g_epd) == OD_EPD_RC_WAIT);
    CHECK(!g_cs_held);
    CHECK(od_epd_async_poll(&g_epd, 102001) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 102200) == OD_EPD_RC_WAIT && g_nops == 8);
    CHECK(od_epd_async_poll(&g_epd, 102201) == OD_EPD_RC_OK && g_ops[8].a == 0x16);
    CHECK(od_epd_async_poll(&g_epd, 102202) == OD_EPD_RC_STATE);
    CHECK(g_nops == 9 && g_ndelays == 0);
}

static void test_async_stop(void)
{
    static const uint8_t seq[] = { 0, 3, 1, 0x20, 0, 1, 1, 0x21, 0, 0 };
    static const uint8_t sleep[] = { 0, 5, 255, 255, 1, 0x22, 0, 0 };

    CASE("CS release failure at reset or before BUSY stops the session");
    for (unsigned stage = 0; stage < 2; ++stage) {
        setup(seq, sizeof seq, 1, false, false);
        if (stage) {
            CHECK(od_epd_async_begin(&g_epd, 0) == OD_EPD_RC_WAIT);
            CHECK(od_epd_async_poll(&g_epd, 0) == OD_EPD_RC_OK);
        }
        g_release_failed = true;
        CHECK((stage ? od_epd_async_advance(&g_epd, false) :
                       od_epd_async_begin(&g_epd, 0)) == OD_EPD_RC_IO);
        CHECK(g_epd.bus_faulted);
        CHECK(od_epd_async_poll(&g_epd, 1) == OD_EPD_RC_STATE);
    }

    CASE("abort during reset, image, BUSY or sleep requires a fresh hardware session");
    for (unsigned stage = 0; stage < 4; ++stage) {
        setup(seq, sizeof seq, 1, false, false);
        memcpy(g_desc.sleep_seq, sleep, sizeof sleep);
        g_desc.sleep_seq_len = sizeof sleep;
        CHECK(od_epd_async_begin(&g_epd, 0) == OD_EPD_RC_WAIT);
        if (stage >= 1) {
            CHECK(od_epd_async_poll(&g_epd, 0) == OD_EPD_RC_OK);
        }
        if (stage >= 2) {
            CHECK(od_epd_async_advance(&g_epd, false) == OD_EPD_RC_WAIT);
            CHECK(!g_cs_held);
            g_busy_stuck = true;
            CHECK(od_epd_async_poll(&g_epd, 1) == OD_EPD_RC_WAIT);
        }
        if (stage == 3) {
            g_busy_stuck = false;
            CHECK(od_epd_async_poll(&g_epd, 101) == OD_EPD_RC_OK);
            CHECK(od_epd_async_sleep(&g_epd) == OD_EPD_RC_WAIT);
        }
        unsigned before = g_nops;
        CHECK(od_epd_async_cancel(&g_epd) == OD_EPD_RC_CANCELLED);
        CHECK(od_epd_async_cancel(&g_epd) == OD_EPD_RC_STATE);
        CHECK(od_epd_async_poll(&g_epd, 80000) == OD_EPD_RC_STATE);
        CHECK(od_epd_async_begin(&g_epd, 0) == OD_EPD_RC_STATE);
        CHECK(od_epd_async_advance(&g_epd, false) == OD_EPD_RC_STATE);
        CHECK(od_epd_write_image_chunk(&g_epd, seq, 1) == OD_EPD_RC_STATE);
        CHECK(od_epd_begin_pass(&g_epd, 0) == OD_EPD_RC_STATE);
        CHECK(od_epd_sleep(&g_epd) == OD_EPD_RC_STATE);
        CHECK(g_nops == before && g_ndelays == 0);
    }

    CASE("BUSY deadline, late idle, changed config and fault cannot resume or auto-sleep");
    const int errors[] = { OD_EPD_RC_BUSY, OD_EPD_RC_BUSY, OD_EPD_RC_STALE, OD_EPD_RC_IO };
    for (unsigned i = 0; i < 4; ++i) {
        setup(seq, sizeof seq, 1, false, false);
        memcpy(g_desc.sleep_seq, sleep, sizeof sleep);
        g_desc.sleep_seq_len = sizeof sleep;
        g_io.config_gen = io_config_gen;
        od_epd_busy_timeout_clear();
        CHECK(od_epd_async_begin(&g_epd, 0) == OD_EPD_RC_WAIT);
        CHECK(od_epd_async_poll(&g_epd, 0) == OD_EPD_RC_OK);
        CHECK(od_epd_async_advance(&g_epd, false) == OD_EPD_RC_WAIT);
        g_busy_stuck = true;
        CHECK(od_epd_async_poll(&g_epd, 50) == OD_EPD_RC_WAIT);
        CHECK(od_epd_async_poll(&g_epd, 149) == OD_EPD_RC_WAIT);
        g_busy_stuck = i == 0;
        if (i == 2) ++g_gen;
        if (i == 3) {
            g_fault_after_op = g_nops;
            g_io.faulted = io_faulted;
        }
        CHECK(od_epd_async_poll(&g_epd, i == 1 ? 151 : 150) == errors[i]);
        CHECK(od_epd_busy_timed_out() == (i < 2));
        CHECK(od_epd_async_poll(&g_epd, 152) == OD_EPD_RC_STATE);
        CHECK(od_epd_async_begin(&g_epd, 0) == OD_EPD_RC_STATE);
        CHECK(g_nops == 2 && g_ndelays == 0);
    }

    g_fault_after_op = 0;
    CASE("a fault during a fixed delay stops the pass before the deadline");
    static const uint8_t delayed[] = { 0, 3, 1, 0x20, 0, 5, 100, 0, 1, 0x21, 0, 0 };
    setup(delayed, sizeof delayed, 1, false, false);
    memcpy(g_desc.sleep_seq, sleep, sizeof sleep);
    g_desc.sleep_seq_len = sizeof sleep;
    g_io.faulted = io_faulted;
    CHECK(od_epd_async_begin(&g_epd, 0) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 0) == OD_EPD_RC_OK);
    CHECK(od_epd_async_advance(&g_epd, false) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 50) == OD_EPD_RC_WAIT);
    g_fault_after_op = g_nops;
    CHECK(od_epd_async_poll(&g_epd, 149) == OD_EPD_RC_IO);
    g_fault_after_op = 0;
    CHECK(od_epd_async_poll(&g_epd, 150) == OD_EPD_RC_STATE);
    CHECK(od_epd_async_sleep(&g_epd) == OD_EPD_RC_STATE);
    CHECK(g_nops == 2 && g_ndelays == 0);

    CASE("generation pinned between passes");
    setup(seq, sizeof seq, 2, false, false);
    g_io.config_gen = io_config_gen;
    CHECK(od_epd_async_begin(&g_epd, 0) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 0) == OD_EPD_RC_OK);
    CHECK(od_epd_async_advance(&g_epd, false) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 1) == OD_EPD_RC_OK);
    ++g_gen;
    CHECK(od_epd_async_begin(&g_epd, 1) == OD_EPD_RC_STALE);
    CHECK(g_nops == 3 && g_ndelays == 0);

    CASE("image I/O fault locks out the tail and sleep");
    setup(seq, sizeof seq, 1, false, false);
    memcpy(g_desc.sleep_seq, sleep, sizeof sleep);
    g_desc.sleep_seq_len = sizeof sleep;
    CHECK(od_epd_async_begin(&g_epd, 0) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 0) == OD_EPD_RC_OK);
    g_io.faulted = io_faulted;
    g_fault_after_op = g_nops + 1;
    CHECK(od_epd_write_image_chunk(&g_epd, seq, 1) == OD_EPD_RC_IO);
    CHECK(od_epd_async_advance(&g_epd, false) == OD_EPD_RC_STATE);
    CHECK(g_nops == 2 && g_ndelays == 0);
    g_fault_after_op = 0;

    CASE("retry after hardware reinitialization");
    setup(seq, sizeof seq, 1, false, false);
    CHECK(od_epd_async_begin(&g_epd, 0) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 200) == OD_EPD_RC_OK);
    CHECK(od_epd_async_advance(&g_epd, false) == OD_EPD_RC_WAIT);
    CHECK(od_epd_async_poll(&g_epd, 201) == OD_EPD_RC_OK);
    CHECK(od_epd_async_sleep(&g_epd) == OD_EPD_RC_OK);
    CHECK(g_nops == 3 && g_ndelays == 0);
}

int main(void)
{
    test_claim_panel();
    test_async_pass();
    test_async_stop();
    test_pixel_xform();
    test_temp_patch();
    test_refused_escapes_execute_nothing();
    test_malformed_args_are_seq_errors();
    test_post_reset_wait();
    test_read_then_write_scratch();
    test_scratch_is_zeroed_per_pass();
    test_cs_select_is_sticky_and_resets_per_pass();
    test_lut_slice_after_image();
    test_long_step_is_chunked();
    test_read_fault_at_every_call();
    test_config_write_mid_pass();
    test_extra_marker_fails_finish();
    test_failed_begin_sleeps_once();
#if OD_EPD_WITH_WINDOW
    test_window_refuses_second_controller();
#endif
    printf("epd_seq: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
