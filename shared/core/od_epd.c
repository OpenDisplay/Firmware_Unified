/* od_epd -- config-driven e-paper driver. See od_epd.h for the rationale.
 *
 * The whole point of this file is that it contains NO panel knowledge. Search
 * it for a panel name, a register number or a delay and you will not find one:
 * every byte it writes came out of the device config.
 */
#include "od_epd.h"
#include "od_color.h"
#include "od_epd_lut.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#if OD_EPD_WITH_CANDIDATE_ESC
#include "od_span.h"

OD_STATIC_ASSERT(5u + 2u * OD_SEQ_TEMP_PATCH_MAX <= OD_EPD_SEQ_WINDOW,
                 "the window must hold a complete TEMP_PATCH step");
#endif

#include <string.h>

#define OD_OK           OD_EPD_RC_OK
#define OD_ERR_ARG      OD_EPD_RC_ARG
#define OD_ERR_MODE     OD_EPD_RC_MODE
#define OD_ERR_SEQ      OD_EPD_RC_SEQ
#define OD_ERR_LUT      OD_EPD_RC_LUT
#define OD_ERR_BUSY     OD_EPD_RC_BUSY
#define OD_ERR_STATE    OD_EPD_RC_STATE
#define OD_ERR_UNSUP    OD_EPD_RC_UNSUP
#define OD_ERR_IO       OD_EPD_RC_IO
#define OD_ERR_STALE    OD_EPD_RC_STALE
#define OD_ERR_LINT     OD_EPD_RC_LINT

/* Streaming chunk for the waveform. 64 B of stack against a 535-byte upload:
 * the alternative is a resident 535-byte buffer, which is 1.7% of this part's
 * RAM held permanently for bytes that are only ever clocked straight out. */
#define LUT_CHUNK 64u

/* Post-reset settle for a panel whose BUSY line is unusable (begin_pass). */
#define OD_EPD_RESET_SETTLE_MS 200u
/* Longest wait for BUSY while no refresh can be running and the panel only gets ready: the
 * descriptor's limit is sized for a refresh. */
#define OD_EPD_READY_BUSY_MS 10000u
/* A panel that has only taken picture data is at rest after this time. */
#define OD_EPD_PICTURE_SETTLE_MS 200u
/* od_epd_t.busy_wait: the descriptor's limit, at most OD_EPD_READY_BUSY_MS, no wait at all. */
enum { WAIT_FULL, WAIT_READY, WAIT_NONE };

/* ------------------------------------------------------------------ helpers */

#if OD_EPD_WITH_BUSY_LATCH
static bool s_busy_timed_out;

bool od_epd_busy_timed_out(void)
{
    return s_busy_timed_out;
}

void od_epd_busy_timeout_clear(void)
{
    s_busy_timed_out = false;
}
#endif

static bool panel_faulted(od_epd_t *e)
{
    if (!e->bus_faulted && e->io->faulted != NULL && e->io->faulted()) {
        e->bus_faulted = true;
    }
    return e->bus_faulted;
}

static bool send_data(od_epd_t *e, const uint8_t *data, size_t len)
{
    e->io->data(data, len);
    return !panel_faulted(e);
}

static bool send_step(od_epd_t *e, uint8_t cmd, const uint8_t *data, size_t len)
{
    e->io->cmd(cmd);
    return !panel_faulted(e) && (len == 0u || send_data(e, data, len));
}

bool od_epd_is_busy(od_epd_t *e)
{
    if (!e->desc->busy_usable) {
        return false;
    }
    return e->io->busy_level() != (e->desc->busy_idle_level != 0u);
}

/* Is BUSY at rest? Seen at rest after the last image marker, the line gets the time of a refresh. */
static bool at_rest(od_epd_t *e)
{
    if (od_epd_is_busy(e)) {
        return false;
    }
    if (e->seq_pos == e->seq_tail) {
        e->busy_wait = WAIT_FULL;
    }
    return true;
}

static int wait_idle(od_epd_t *e, uint32_t timeout_ms)
{
    /* A panel whose BUSY line lies gets a fixed delay instead of a poll.
     * This is not a workaround bolted on for one panel -- it is a declared
     * per-panel property. The 4.2" GDEM042F52 reports busy immediately after
     * power-up with nothing sent and never releases after a refresh; polling it
     * stalls forever. bb_epaper encoded the same fact as an UNDOCUMENTED local
     * patch (BBEP_SKIP_BUSY_WAIT) to its vendored tree, which is exactly the
     * kind of hidden knowledge this driver exists to make explicit. */
    if (!e->desc->busy_usable) {
        uint32_t d = e->desc->busy_fixed_delay_ms;
        e->io->delay_ms(d ? d : timeout_ms);
        return panel_faulted(e) ? OD_ERR_IO : OD_OK;
    }
    if (e->busy_wait == WAIT_READY && timeout_ms > OD_EPD_READY_BUSY_MS) {
        timeout_ms = OD_EPD_READY_BUSY_MS;
    }
    uint32_t waited = 0;
    for (;;) {
        const bool rest = at_rest(e);
        if (panel_faulted(e)) {
            return OD_ERR_IO;
        }
        if (rest) {
            return OD_OK;
        }
        if (waited >= timeout_ms) {
#if OD_EPD_WITH_BUSY_LATCH
            s_busy_timed_out = true;
#endif
            return OD_ERR_BUSY;
        }
        e->io->delay_ms(5);
        if (panel_faulted(e)) {
            return OD_ERR_IO;
        }
        waited += 5;
    }
}

bool od_epd_wait_idle(od_epd_t *e, uint32_t timeout_ms)
{
#if OD_EPD_WITH_ASYNC
    if (e->phase) {
        return false;
    }
#endif
    return !panel_faulted(e) && wait_idle(e, timeout_ms) == OD_OK;
}

/* Substitute a byte that the sequence takes from the waveform's analog header.
 * PWRR/PLL/VCOM are properties of the WAVEFORM, not of the init sequence, so a
 * mode that uploads a custom waveform must drive the analog rails that waveform
 * was authored for. Sending a custom waveform with the stock rails plays the
 * right waveform at the wrong voltages -- which does not fail, it renders a
 * plausible-but-wrong image. */
static uint8_t wave_byte(const uint8_t *hdr, bool have_hdr, uint8_t idx)
{
    if (!have_hdr) {
        return 0u;
    }
    if (idx == OD_EPD_WAVE_VCOM) {
        return (uint8_t)(hdr[5] ^ 0x80u);
    }
    return (idx < 7u) ? hdr[idx] : 0u;
}

/* Bytes of escape arguments, -1 for variable (SUBST) or unknown. Shared by the
 * validator and the runtime walk so the two cannot disagree about framing. */
static int esc_arg_bytes(uint8_t esc)
{
    switch (esc) {
        case OD_EPD_SEQ_END:
        case OD_EPD_ESC_BUSY:
        case OD_EPD_ESC_IMAGE:
        case OD_EPD_ESC_LUT:           return 0;
        case OD_EPD_ESC_DELAY:
        case OD_EPD_ESC_SET_PIN:
        case OD_EPD_ESC_IMAGE_SLICE:   return 2;
        case OD_EPD_ESC_CS_SELECT:     return 1;
        case OD_EPD_ESC_READ_SCRATCH:  return 2;
        case OD_EPD_ESC_WRITE_SCRATCH: return 3;
        case OD_EPD_ESC_LUT_SLICE:     return 4;
        case OD_EPD_ESC_FILL:          return 3;
#if OD_EPD_WITH_CANDIDATE_ESC
        case OD_EPD_ESC_PIXEL_XFORM:   return 4;
#endif
        default:                       return -1;
    }
}

/* Per-sequence state every sequence starts from: an empty scratch and CS 0.
 * CS_SELECT is sticky, so without the reset a pass that ended on cs_pin_2 would
 * route the next pass's first steps to the wrong controller. */
static bool seq_start(od_epd_t *e)
{
    memset(e->scratch, 0, sizeof e->scratch);
    if (panel_faulted(e)) {
        return false;
    }
    const bool selected = e->io->cs_select == NULL || e->io->cs_select(0u);
    return !panel_faulted(e) && selected;
}

/* ------------------------------------------------------------- the reader */

#define SRC_MODE  0u
#define SRC_SLEEP 1u
#if OD_CAP_PANEL_CANDIDATES || OD_CAP_IMGSTORE
#define SRC_RESIDENT 2u
#endif

OD_STATIC_ASSERT(OD_EPD_SEQ_WINDOW >= 64u && OD_EPD_SEQ_WINDOW <= 0xFFFFu,
               "the window must hold the largest escape argument run (32 SUBST/WINDOW pairs)");

static void seq_open(od_epd_t *e, uint8_t src, uint8_t mode, uint16_t len)
{
    e->seq_src = src;
    e->seq_mode = mode;
    e->seq_len = len;
    e->seq_pos = 0u;
    e->seq_win_off = 0u;
    e->seq_win_n = 0u;
#if OD_EPD_WITH_CANDIDATE_ESC
    e->pixel_map_set = false;
#endif
}

static bool config_moved(const od_epd_t *e)
{
    return e->gen_on && e->io->config_gen() != e->gen;
}

/* Make bytes [at, at+need) of the sequence resident and return them, or NULL with *rc set:
 * OD_ERR_SEQ when the range runs past the sequence (a malformed step), OD_ERR_STALE when the
 * stored config changed since the pass began, OD_ERR_IO when the read fails or is short. The
 * pointer is valid until the next call. need <= OD_EPD_SEQ_WINDOW. */
static const uint8_t *seq_at(od_epd_t *e, uint16_t at, uint16_t need, int *rc)
{
    uint16_t want;
    uint16_t got;

    if ((uint32_t)at + need > e->seq_len) {
        *rc = OD_ERR_SEQ;
        return NULL;
    }
#if OD_CAP_PANEL_CANDIDATES || OD_CAP_IMGSTORE
    if (e->seq_src == SRC_RESIDENT) {
        return e->seq_bytes.resident.p + at;
    }
#endif
    if (at >= e->seq_win_off && (uint32_t)(at - e->seq_win_off) + need <= e->seq_win_n) {
        return &e->seq_bytes.window[at - e->seq_win_off];
    }
    if (e->seq_src == SRC_SLEEP) {
        return &e->desc->sleep_seq[at];      /* held in the descriptor; seq_len <= its size */
    }
    e->seq_win_n = 0u;
    if (config_moved(e)) {
        *rc = OD_ERR_STALE;
        return NULL;
    }
    want = (uint16_t)(e->seq_len - at);
    if (want > OD_EPD_SEQ_WINDOW) {
        want = OD_EPD_SEQ_WINDOW;
    }
    got = e->io->seq_read(e->seq_mode, at, e->seq_bytes.window, want);
    if (got != want) {
        *rc = OD_ERR_IO;
        return NULL;
    }
    e->seq_win_off = at;
    e->seq_win_n = want;
    return e->seq_bytes.window;
}

/* One decoded step. Plain: n = cmd + data length. Escape: n = 0, esc, size, and `a` points at
 * the resident arguments (fixed args, or the 2*cnt SUBST/WINDOW pair bytes). */
typedef struct {
    uint8_t        n;
    uint8_t        esc;
    uint8_t        cnt;
    uint16_t       size;
    const uint8_t *a;
} step_t;

/* Decode and check the step at `i`. The validator and the executor both walk through this, so
 * they cannot disagree about framing or about which arguments are legal: every walk re-reads the
 * bytes, and the executor indexes arrays with them. Returns OD_OK, or OD_ERR_SEQ (malformed),
 * OD_ERR_UNSUP (unknown escape, or one this io table does not implement), OD_ERR_IO /
 * OD_ERR_STALE (from the reader). */
static int step_decode(od_epd_t *e, uint16_t i, step_t *st)
{
    const uint16_t len = e->seq_len;
    const uint8_t *p;
    const uint8_t *a;
    int rc = OD_OK;
    int args;

    if ((p = seq_at(e, i, 1u, &rc)) == NULL) {
        return rc;
    }
    st->n = p[0];
    if (st->n != OD_EPD_ESC) {
        st->size = (uint16_t)(1u + st->n);
        return (uint32_t)i + st->size > len ? OD_ERR_SEQ : OD_OK;
    }
    if ((p = seq_at(e, i, 2u, &rc)) == NULL) {
        return rc;
    }
    st->esc = p[1];
    st->size = 2u;
    if (st->esc == OD_EPD_SEQ_END) {
        return OD_OK;
    }
#if !OD_EPD_WITH_WINDOW
    if (st->esc == OD_EPD_ESC_WINDOW) {
        return OD_ERR_UNSUP;
    }
#endif
    if (st->esc == OD_EPD_ESC_WAVE || st->esc == OD_EPD_ESC_WINDOW) {
        if ((p = seq_at(e, i, 3u, &rc)) == NULL) {
            return rc;
        }
        st->cnt = p[2];
        st->size = (uint16_t)(3u + (uint16_t)st->cnt * 2u);
        if (st->cnt == 0u || st->cnt > 32u || (uint32_t)i + st->size > len) {
            return OD_ERR_SEQ;
        }
        if ((a = seq_at(e, (uint16_t)(i + 3u), (uint16_t)(st->cnt * 2u), &rc)) == NULL) {
            return rc;
        }
        st->a = a;
#if OD_EPD_WITH_WINDOW
        for (uint8_t k = 0u; st->esc == OD_EPD_ESC_WINDOW && k < st->cnt; k++) {
            const uint8_t v = a[k * 2u + 1u];
            if (a[k * 2u] == OD_EPD_WIN_KIND_GEOM) {
                if ((v & 0xC0u) != 0u ||
                    ((v & OD_EPD_WIN_MIRROR) != 0u && (v & 0x07u) >= OD_EPD_WIN_WIDTH)) {
                    return OD_ERR_SEQ;
                }
            } else if (a[k * 2u] != OD_EPD_WIN_KIND_LITERAL) {
                return OD_ERR_SEQ;
            }
        }
#endif
        return OD_OK;
    }
#if OD_EPD_WITH_CANDIDATE_ESC
    if (st->esc == OD_EPD_ESC_TEMP_PATCH) {
        if (e->io->temperature_c == NULL) {
            return OD_ERR_UNSUP;
        }
        if ((p = seq_at(e, i, 4u, &rc)) == NULL) {
            return rc;
        }
        st->cnt = p[3];
        if (st->cnt == 0u || st->cnt > OD_SEQ_TEMP_PATCH_MAX) {
            return OD_ERR_SEQ;
        }
        args = 3 + 2 * st->cnt;
    } else
#endif
    {
        args = esc_arg_bytes(st->esc);
    }
    if (args < 0) {
        /* Unknown escape -- including the reserved 0x80+ length-carrying range, which this
         * executor does not implement either. Refusing the WHOLE sequence at validation
         * (nothing has touched the panel yet) is the contract behind
         * OD_ERR_DRIVE_SEQ_UNSUPPORTED. */
        return OD_ERR_UNSUP;
    }
    st->size = (uint16_t)(2u + (uint16_t)args);
    if ((uint32_t)i + st->size > len) {
        return OD_ERR_SEQ;
    }
#if !OD_EPD_WITH_WINDOW
    if (st->esc == OD_EPD_ESC_FILL) {
        return OD_ERR_UNSUP;   /* after the length check, as the validator always ordered it */
    }
#endif
    /* Known but not implemented by THIS io table. */
    if ((st->esc == OD_EPD_ESC_SET_PIN && e->io->set_pin == NULL) ||
        (st->esc == OD_EPD_ESC_CS_SELECT && e->io->cs_select == NULL) ||
        (st->esc == OD_EPD_ESC_READ_SCRATCH && e->io->read_bytes == NULL)) {
        return OD_ERR_UNSUP;
    }
    if ((p = seq_at(e, i, st->size, &rc)) == NULL) {
        return rc;
    }
    a = st->a = p + 2;
    switch (st->esc) {
        case OD_EPD_ESC_CS_SELECT:     return a[0] > 1u ? OD_ERR_SEQ : OD_OK;   /* cs_pin / cs_pin_2 */
        case OD_EPD_ESC_READ_SCRATCH:  return (a[1] == 0u || a[1] > OD_EPD_SCRATCH_LEN)
                                              ? OD_ERR_SEQ : OD_OK;
        case OD_EPD_ESC_WRITE_SCRATCH: return (uint32_t)a[1] + a[2] > OD_EPD_SCRATCH_LEN
                                              ? OD_ERR_SEQ : OD_OK;
        case OD_EPD_ESC_IMAGE_SLICE:   return (a[1] == 0u || a[0] >= a[1]) ? OD_ERR_SEQ : OD_OK;
        case OD_EPD_ESC_SET_PIN:       return a[1] > 2u ? OD_ERR_SEQ : OD_OK;   /* 0, 1, 2 = Hi-Z */
        case OD_EPD_ESC_FILL:          return ((a[2] & 0x03u) > 2u || (a[2] & 0x7Cu) != 0u)
                                              ? OD_ERR_SEQ : OD_OK;
#if OD_EPD_WITH_CANDIDATE_ESC
        case OD_EPD_ESC_PIXEL_XFORM:
            for (size_t k = 0u; k < sizeof e->pixel_map; k++) {
                if (a[k] > 3u) {
                    return OD_ERR_UNSUP;
                }
            }
            return OD_OK;
        case OD_EPD_ESC_TEMP_PATCH:
            for (uint8_t k = 1u; k < st->cnt; k++) {
                if ((int8_t)a[2u * k] >= (int8_t)a[2u * k + 2u]) {
                    return OD_ERR_SEQ;
                }
            }
            return OD_OK;
#endif
        default:                       return OD_OK;
    }
}

#if OD_EPD_WITH_WINDOW || OD_EPD_WITH_CANDIDATE_ESC
static bool window_is_panel(const od_epd_t *e)
{
    return e->win_x == 0u && e->win_y == 0u &&
           e->win_w == e->desc->width && e->win_h == e->desc->height;
}
#endif

#if OD_EPD_WITH_PIN_CHECK
static bool step_pins_supported(const od_epd_t *e, const step_t *st)
{
    return st->n != 0u || (st->esc != OD_EPD_ESC_SET_PIN && st->esc != OD_EPD_ESC_READ_SCRATCH) ||
           e->io->pin_supported == NULL || e->io->pin_supported(st->esc, st->a[0], st->a[1]);
}
#endif

uint32_t od_epd_image_budget(uint8_t layout, uint32_t frame_bytes, uint32_t plane_size,
                             const uint32_t part_bytes[2], uint8_t part, uint8_t of)
{
    if (of == 0u) {
        return 0u;
    }
    if (layout == OD_COLOR_LAYOUT_SPLIT_HALVES && of == 2u && part < 2u) {
        return part_bytes[part];
    }
    const uint32_t unit = of == 1u && plane_size != 0u ? plane_size : frame_bytes;
    const uint32_t bytes = unit / of;
    return part + 1u == of ? unit - bytes * (uint32_t)(of - 1u) : bytes;
}

#if OD_CAP_IMGSTORE
struct stored_sequence {
    const od_epd_stored_limits_t *limits;
    uint32_t bytes;
    uint8_t markers;
    uint8_t cs;
};

static bool stored_marker(struct stored_sequence *s, const step_t *step)
{
    const od_color_geometry_t *g = s->limits->geometry;
    if (g == NULL || s->markers >= g->part_count) {
        return false;
    }

    const bool slice = step->esc == OD_EPD_ESC_IMAGE_SLICE;
    const bool split = g->layout == OD_COLOR_LAYOUT_SPLIT_HALVES;
    const uint8_t part = slice ? step->a[0] : 0u;
    const uint8_t of = slice ? step->a[1] : 1u;
    if (slice != split || (split && (part != s->markers || of != 2u)) ||
        s->cs != (split ? s->markers : 0u)) {
        return false;
    }
    const uint32_t plane = g->layout == OD_COLOR_LAYOUT_CONTROLLER_PLANES ? g->part_bytes[0] : 0u;
    const uint32_t n = od_epd_image_budget(g->layout, g->total_bytes, plane, g->part_bytes, part, of);
    if (n == 0u || n != g->part_bytes[s->markers] || n > g->total_bytes - s->bytes) {
        return false;
    }
    s->bytes += n;
    ++s->markers;
    return true;
}

static bool stored_lut_range(const od_epd_stored_limits_t *limits, uint32_t end)
{
    if (limits->passes == 0u) {
        return false;
    }
    for (uint8_t i = 0u; i < limits->passes; ++i) {
        if (limits->lut_len[i] < end) {
            return false;
        }
    }
    return true;
}

static bool stored_step(struct stored_sequence *s, const step_t *step)
{
    const uint8_t *a = step->a;
    const od_color_geometry_t *g = s->limits->geometry;

    switch (step->esc) {
    case OD_EPD_ESC_CS_SELECT:
        s->cs = a[0];
        return true;
    case OD_EPD_ESC_IMAGE:
    case OD_EPD_ESC_IMAGE_SLICE:
        return stored_marker(s, step);
    case OD_EPD_ESC_SET_PIN:
        return a[0] < 32u && (s->limits->set_pins[a[1]] & (UINT32_C(1) << a[0])) != 0u;
    case OD_EPD_ESC_READ_SCRATCH:
        return a[0] < 32u && (s->limits->read_pins[a[1] - 1u] & (UINT32_C(1) << a[0])) != 0u;
    case OD_EPD_ESC_LUT:
        return stored_lut_range(s->limits, 7u);
    case OD_EPD_ESC_LUT_SLICE: {
        const uint16_t off = (uint16_t)(a[0] | ((uint16_t)a[1] << 8));
        const uint16_t len = (uint16_t)(a[2] | ((uint16_t)a[3] << 8));
        return len != 0u && stored_lut_range(s->limits, (uint32_t)off + len);
    }
    case OD_EPD_ESC_WAVE:
        for (uint8_t i = 0u; i < step->cnt; ++i) {
            if (a[i * 2u] == 0xFFu && !stored_lut_range(s->limits, 7u)) {
                return false;
            }
        }
        return true;
    case OD_EPD_ESC_PIXEL_XFORM:
        return g != NULL && g->layout == OD_COLOR_LAYOUT_PACKED_ROWS && g->bits_per_pixel == 1u;
    default:
        return true;
    }
}

static int validate_sequence(od_epd_t *e, struct stored_sequence *stored)
#else
static int validate_sequence(od_epd_t *e)
#endif
{
    uint16_t i = 0;
    uint16_t steps = 0;
    step_t st;

    if (e == NULL || e->io == NULL) {
        return OD_ERR_ARG;
    }
    const uint8_t family = e->desc != NULL ? e->desc->lut_family : 0u;
    /* A waveform upload is followed by its refresh (0x12) with no temperature read (0x40) in
     * between: on the 7.09in class a TSC read reloads the waveform register from OTP. */
    bool lut_pending = false;

    e->seq_has_window = false;
    e->seq_has_cs2 = false;
    e->seq_slice_of = 0u;
    e->seq_has_lut = false;
    e->seq_tail = 0u;
    uint8_t halves = 0u;
    bool whole_image = false;
#if OD_EPD_WITH_CANDIDATE_ESC
    bool pixel_xform = false;
    bool transformed_marker = false;
    e->seq_temp_patch = 0u;
#endif

    while (i < e->seq_len) {
        if (++steps > OD_EPD_MAX_SEQ_STEPS) {
            return OD_ERR_SEQ;
        }
        int rc = step_decode(e, i, &st);
        if (rc != OD_OK) {
            return rc;
        }
#if OD_EPD_WITH_PIN_CHECK
        if (!step_pins_supported(e, &st)) {
            return OD_ERR_UNSUP;
        }
#endif
        if (family != 0u) {
            int cmd = -1;

            if (st.n != 0u) {
                const uint8_t *p = seq_at(e, i, 2u, &rc);

                if (p == NULL) {
                    return rc;
                }
                cmd = p[1];
#if OD_EPD_WITH_CANDIDATE_ESC
            } else if (st.esc == OD_EPD_ESC_TEMP_PATCH) {
                cmd = st.a[0];
#endif
            } else if (st.esc == OD_EPD_ESC_WRITE_SCRATCH) {
                cmd = st.a[0];
            } else if ((st.esc == OD_EPD_ESC_WAVE || st.esc == OD_EPD_ESC_WINDOW) &&
                       st.a[0] == 0x00u) {
                cmd = st.a[1];
            }
            if (cmd >= 0) {
                if (od_lut_never_send(family, (uint8_t)cmd) ||
                    (lut_pending && cmd == 0x40)) {
                    return OD_ERR_LINT;
                }
                if (cmd == 0x12) {
                    lut_pending = false;
                }
            }
        }
        i = (uint16_t)(i + st.size);
        if (st.n == 0u) {
            if (st.esc == OD_EPD_SEQ_END) {
                break;
            }
#if OD_CAP_IMGSTORE
            if (stored != NULL && !stored_step(stored, &st)) {
                return OD_ERR_SEQ;
            }
#endif
#if OD_EPD_WITH_CANDIDATE_ESC
            if (st.esc == OD_EPD_ESC_PIXEL_XFORM) {
                if (e->desc == NULL || !window_is_panel(e)) {
                    return OD_ERR_UNSUP;
                }
                pixel_xform = true;
            } else if (st.esc == OD_EPD_ESC_IMAGE && pixel_xform) {
                if (transformed_marker) {
                    return OD_ERR_UNSUP;   /* this executor has no plane buffer */
                }
                transformed_marker = true;
            } else if (st.esc == OD_EPD_ESC_TEMP_PATCH) {
                e->seq_temp_patch = i;
            }
#endif
            if (st.esc == OD_EPD_ESC_IMAGE || st.esc == OD_EPD_ESC_IMAGE_SLICE) {
                e->seq_tail = i;
                if (st.esc == OD_EPD_ESC_IMAGE_SLICE && st.a[1] > e->seq_slice_of) {
                    e->seq_slice_of = st.a[1];
                }
                if (st.esc == OD_EPD_ESC_IMAGE_SLICE && st.a[1] == 2u) {
                    halves |= (uint8_t)(1u << st.a[0]);
                } else {
                    whole_image = true;
                }
            }
            if (st.esc == OD_EPD_ESC_LUT || st.esc == OD_EPD_ESC_LUT_SLICE) {
                e->seq_has_lut = true;
                lut_pending = true;
            }
            e->seq_has_window = e->seq_has_window || st.esc == OD_EPD_ESC_WINDOW;
            e->seq_has_cs2 = e->seq_has_cs2 || (st.esc == OD_EPD_ESC_CS_SELECT && st.a[0] != 0u);
        }
    }
    /* Running off the end without an END escape is legal -- the runtime walk
     * treats it as end-of-sequence, so the validator must agree with it. */
    /* A split frame goes out as IMAGE_SLICE 0/2 and 1/2, both or neither (sleep, setup steps). */
    if (e->desc != NULL && e->desc->frame_parts == 2u &&
        (whole_image || (halves != 0u && halves != 0x03u))) {
        return OD_ERR_SEQ;
    }
    return OD_OK;
}

int od_epd_validate(od_epd_t *e)
{
#if OD_CAP_IMGSTORE
    return validate_sequence(e, NULL);
#else
    return validate_sequence(e);
#endif
}

#if OD_CAP_IMGSTORE
int od_epd_check_stored_sequence(const od_panel_desc_t *desc, const od_epd_io_t *io,
                                 od_span_t sequence, const od_epd_stored_limits_t *limits)
{
    if (desc == NULL || io == NULL || limits == NULL || !od_span_valid(sequence) ||
        sequence.n > UINT16_MAX || limits->passes > OD_EPD_MAX_PASSES) {
        return OD_ERR_ARG;
    }
    const od_color_geometry_t *g = limits->geometry;
    if (g != NULL && (g->part_count == 0u || g->part_count > 2u ||
                      g->layout > OD_COLOR_LAYOUT_SPLIT_HALVES || limits->passes == 0u)) {
        return OD_ERR_ARG;
    }
    od_epd_t e = {.desc = desc, .io = io, .seq_bytes.resident = sequence};
    struct stored_sequence stored = {.limits = limits};

    od_epd_set_window(&e, 0u, 0u, desc->width, desc->height, 1u);
    seq_open(&e, SRC_RESIDENT, 0u, (uint16_t)sequence.n);
    const int rc = validate_sequence(&e, &stored);
    if (rc == OD_OK && g != NULL &&
        (stored.markers != g->part_count || stored.bytes != g->total_bytes)) {
        return OD_ERR_SEQ;
    }
    return rc;
}
#endif

/* Stream the active pass's waveform straight to the panel.
 *
 * vsn1 patching happens here rather than at authoring time because the same
 * waveform slot is shared by more than one pass with DIFFERENT patches: the
 * 16-colour mode's passes 1 and 2 both use the edit waveform but patch byte 3
 * to 0x14 and 0x41 respectively. Storing them pre-patched would cost a second
 * 535-byte copy in the config to hold one differing byte. */
static int stream_lut(od_epd_t *e, uint8_t slot, uint8_t vsn1,
                      uint16_t start, uint16_t len)
{
    uint8_t buf[LUT_CHUNK];
    uint16_t off = start;
    uint16_t end = (uint16_t)(start + len);

    while (off < end) {
        uint16_t want = (uint16_t)((uint16_t)(end - off) < (uint16_t)LUT_CHUNK
                                 ? (uint16_t)(end - off) : (uint16_t)LUT_CHUNK);
        if (config_moved(e)) {
            return OD_ERR_STALE;
        }
        uint16_t got = e->io->lut_read(slot, off, buf, want);
        if (got != want) {
            return OD_ERR_LUT;
        }
        /* The vsn1 patch targets ABSOLUTE slot offset 3 -- also when the slot
         * is streamed in register-sized slices (LUT_SLICE). */
        if (vsn1 != 0u && off <= 3u && (uint16_t)(off + got) > 3u) {
            buf[3u - off] = vsn1;
        }
        if (!send_data(e, buf, (size_t)got)) {
            return OD_ERR_IO;
        }
        off += got;
    }
    return OD_OK;
}

/* Forward-only walk over a length-prefixed sequence.
 *
 * Deliberately NOT a bytecode VM. Sequences arrive in the config, which is
 * parsed pre-auth, so this is untrusted input. There are no jumps, no loops and
 * no addressing: the walk only moves forward, every step is bounded by the
 * sequence length, and the step count is capped. The worst a malformed sequence
 * can do is clock out nonsense and time out -- which the raw-SPI debug command
 * can already do deliberately.
 *
 * Returns OD_OK at end, 1 at an image, OD_EPD_RC_WAIT for an async wait or a
 * negative error. `e->seq_pos` is where to resume.
 */
#if OD_EPD_WITH_WINDOW
static uint16_t win_value(const od_epd_t *e, uint8_t desc)
{
    const uint8_t sel = (uint8_t)(desc & 0x07u);
    uint32_t v;
    uint32_t dim;

    switch (sel) {
        case OD_EPD_WIN_X0:     v = e->win_x; break;
        case OD_EPD_WIN_X1:     v = (uint32_t)e->win_x + e->win_w - 1u; break;
        case OD_EPD_WIN_Y0:     v = e->win_y; break;
        case OD_EPD_WIN_Y1:     v = (uint32_t)e->win_y + e->win_h - 1u; break;
        case OD_EPD_WIN_W_LAST: v = (uint32_t)e->desc->width - 1u; break;
        case OD_EPD_WIN_H_LAST: v = (uint32_t)e->desc->height - 1u; break;
        case OD_EPD_WIN_WIDTH:  v = e->win_w; break;
        default:                v = e->win_h; break;
    }
    if ((desc & OD_EPD_WIN_MIRROR) != 0u) {
        dim = (sel == OD_EPD_WIN_Y0 || sel == OD_EPD_WIN_Y1 || sel == OD_EPD_WIN_H_LAST)
            ? e->desc->height : e->desc->width;
        v = (v < dim) ? dim - 1u - v : 0u;
    }
    if ((desc & OD_EPD_WIN_DIV8) != 0u) {
        v >>= 3;
    }
    return (uint16_t)v;
}

static int run_fill(od_epd_t *e, uint8_t cmd, uint8_t value, uint8_t flags)
{
    static const uint8_t bpp_of[3] = { 1u, 2u, 4u };
    const bool rect = (flags & OD_EPD_FILL_RECT) != 0u;
    const uint32_t w = rect ? e->win_w : e->desc->width;
    const uint32_t h = rect ? e->win_h : e->desc->height;
    uint32_t left = ((w * bpp_of[flags & 0x03u] + 7u) / 8u) * h;
    uint8_t buf[32];

    memset(buf, value, sizeof buf);
    if (!send_step(e, cmd, NULL, 0u)) {
        return OD_ERR_IO;
    }
    while (left > 0u) {
        const uint32_t n = left < sizeof buf ? left : (uint32_t)sizeof buf;
        if (!send_data(e, buf, n)) {
            return OD_ERR_IO;
        }
        left -= n;
    }
    return OD_OK;
}
#endif

/* cmd + data of a plain step [n][cmd][data...] at `i`. The first window's worth is read before
 * the command byte goes out, so a step that fits the window is one cmd() and one data() call; a
 * longer step continues in window-sized data() calls. */
static int run_plain(od_epd_t *e, uint16_t i, uint8_t n)
{
    uint16_t at = (uint16_t)(i + 1u);
    uint16_t left = n;
    bool first = true;
    int rc = OD_OK;

    while (left > 0u) {
        const uint16_t c = left < OD_EPD_SEQ_WINDOW ? left : (uint16_t)OD_EPD_SEQ_WINDOW;
        const uint8_t *p = seq_at(e, at, c, &rc);
        if (p == NULL) {
            return rc;
        }
        if (first) {
            if (!send_step(e, p[0], &p[1], (size_t)(c - 1u))) {
                return OD_ERR_IO;
            }
            first = false;
        } else if (!send_data(e, p, c)) {
            return OD_ERR_IO;
        }
        at = (uint16_t)(at + c);
        left = (uint16_t)(left - c);
    }
    return OD_OK;
}

#if OD_EPD_WITH_CANDIDATE_ESC
static uint8_t temp_patch_value(od_span_t args, uint8_t n, int8_t temp)
{
    if (temp == OD_EPD_TEMP_UNKNOWN) {
        return args.p[args.n - 1u];
    }
    uint8_t k = 0u;
    while (k + 1u < n && temp > (int8_t)args.p[2u * k + 2u]) {
        k++;
    }
    return args.p[2u * k + 3u];
}

static bool write_transformed_image(od_epd_t *e, od_span_t image)
{
    uint8_t packed[64];
    while (!od_span_is_empty(image)) {
        od_span_t chunk = od_span_take(image, sizeof packed / 2u);
        for (size_t i = 0u; i < chunk.n; i++) {
            uint8_t bits = chunk.p[i];
            for (size_t j = 0u; j < 2u; j++) {
                uint8_t pixels = 0u;
                for (unsigned k = 0u; k < 4u; k++) {
                    pixels = (uint8_t)((pixels << 2) | e->pixel_map[bits >> 7]);
                    bits <<= 1;
                }
                packed[2u * i + j] = pixels;
            }
        }
        if (!send_data(e, packed, 2u * chunk.n)) {
            return false;
        }
        image = od_span_drop(image, chunk.n);
    }
    return true;
}
#endif

#if OD_EPD_WITH_ASYNC
enum { BLOCKING, TO_IMAGE, IMAGE, TO_END, PASS_DONE, SLEEPING, STOPPED };

static int suspend_wait(od_epd_t *e, bool busy, uint32_t ms)
{
    /* End the command before the caller samples the wait start time. */
    if (!od_epd_async_release_cs() || panel_faulted(e)) {
        e->bus_faulted = true;
        return OD_ERR_IO;
    }
    e->wait_armed = false;
    e->wait_busy = busy && e->desc->busy_usable;
    if (busy && !e->wait_busy && e->desc->busy_fixed_delay_ms) {
        ms = e->desc->busy_fixed_delay_ms;
    }
    e->wait_ms = ms;
    return OD_EPD_RC_WAIT;
}

static int stop_session(od_epd_t *e, int rc)
{
    e->phase = STOPPED;
    e->paused = false;
    return rc;
}
#endif

static int run_sequence(od_epd_t *e)
{
    const uint16_t len = e->seq_len;
    uint16_t i = e->seq_pos;
    uint16_t steps = 0;
    uint8_t  buf[32];
    step_t   st;
    int rc;

    if (panel_faulted(e)) {
        return OD_ERR_IO;
    }
    while (i < len) {
        if (++steps > OD_EPD_MAX_SEQ_STEPS) {
            e->seq_pos = i;
            return OD_ERR_SEQ;
        }
        if ((rc = step_decode(e, i, &st)) != OD_OK) {
            return rc;
        }
        if (panel_faulted(e)) {
            return OD_ERR_IO;
        }
        const uint8_t *a = st.a;
        bool ok = true;

        if (st.n != 0u) {
            /* plain step: [len][cmd][data...] */
            if ((rc = run_plain(e, i, st.n)) != OD_OK) {
                return rc;
            }
            i = (uint16_t)(i + st.size);
            continue;
        }
#if OD_EPD_WITH_ASYNC
        if (e->phase && (st.esc == OD_EPD_ESC_BUSY || st.esc == OD_EPD_ESC_DELAY)) {
            e->seq_pos = (uint16_t)(i + st.size);
            bool busy = st.esc == OD_EPD_ESC_BUSY;
            return suspend_wait(e, busy, busy ? e->desc->busy_timeout_ms :
                                (uint32_t)a[0] | ((uint32_t)a[1] << 8));
        }
#endif
        switch (st.esc) {
            case OD_EPD_SEQ_END:
                e->seq_pos = len;
                return OD_OK;
            case OD_EPD_ESC_IMAGE:
            case OD_EPD_ESC_IMAGE_SLICE:
                e->img_part = st.esc == OD_EPD_ESC_IMAGE_SLICE ? a[0] : 0u;
                e->img_of = st.esc == OD_EPD_ESC_IMAGE_SLICE ? a[1] : 1u;
#if OD_EPD_WITH_CANDIDATE_ESC
                e->image_transformed = st.esc == OD_EPD_ESC_IMAGE && e->pixel_map_set;
#endif
                e->seq_pos = (uint16_t)(i + st.size);
                return 1;        /* caller streams frame_bytes / img_of bytes, then resumes */
            case OD_EPD_ESC_BUSY:
                if (e->busy_wait != WAIT_NONE &&
                    (rc = wait_idle(e, e->desc->busy_timeout_ms)) != OD_OK) {
                    return rc;
                }
                break;
            case OD_EPD_ESC_DELAY:
                e->io->delay_ms((uint32_t)a[0] | ((uint32_t)a[1] << 8));
                break;
            /* Validation keeps a NULL hook from ever landing on these three; a false return
             * means the reference is unwired on this board. */
            case OD_EPD_ESC_SET_PIN:
                ok = e->io->set_pin(a[0], a[1]);
                break;
            case OD_EPD_ESC_CS_SELECT:
                ok = e->io->cs_select(a[0]);
                break;
            case OD_EPD_ESC_READ_SCRATCH:
                ok = e->io->read_bytes(a[0], e->scratch, a[1]);
                break;
            case OD_EPD_ESC_WRITE_SCRATCH:
                if (!send_step(e, a[0], &e->scratch[a[1]], a[2])) {
                    return OD_ERR_IO;
                }
                break;
            case OD_EPD_ESC_LUT:
            case OD_EPD_ESC_LUT_SLICE: {
                /* Loud, not silent: a mode whose sequence uploads a waveform but whose pass
                 * resolved no slot would otherwise refresh with whatever the panel had in its
                 * waveform register. */
                uint16_t s_off = 0u;
                uint16_t s_len = e->lut_len;
                if (st.esc == OD_EPD_ESC_LUT_SLICE) {
                    s_off = (uint16_t)(a[0] | ((uint16_t)a[1] << 8));
                    s_len = (uint16_t)(a[2] | ((uint16_t)a[3] << 8));
                }
                if (!e->lut_have) {
                    return OD_ERR_LUT;
                }
                if ((uint32_t)s_off + s_len > e->lut_len) {
                    return OD_ERR_SEQ;   /* slice runs past the stored slot */
                }
                if ((rc = stream_lut(e, e->lut_slot, e->lut_vsn1, s_off, s_len)) != OD_OK) {
                    return rc;
                }
                break;
            }
#if OD_EPD_WITH_WINDOW
            case OD_EPD_ESC_FILL:
                if ((rc = run_fill(e, a[0], a[1], a[2])) != OD_OK) {
                    return rc;
                }
                break;
#endif
#if OD_EPD_WITH_CANDIDATE_ESC
            case OD_EPD_ESC_PIXEL_XFORM:
                memcpy(e->pixel_map, a, sizeof e->pixel_map);
                e->pixel_map_set = true;
                break;
            case OD_EPD_ESC_TEMP_PATCH: {
                const uint8_t value =
                    temp_patch_value(od_span_make(a, st.size - 2u), st.cnt, e->pass_temp_c);
                if (!send_step(e, a[0], &value, 1u)) {
                    return OD_ERR_IO;
                }
                break;
            }
#endif
            default:   /* SUBST, WINDOW: one command built from (kind, value) pairs */
                for (uint8_t k = 0; k < st.cnt; k++) {
                    const uint8_t kind = a[k * 2u];
                    const uint8_t v = a[k * 2u + 1u];
#if OD_EPD_WITH_WINDOW
                    if (st.esc == OD_EPD_ESC_WINDOW) {
                        const uint16_t w = kind == OD_EPD_WIN_KIND_GEOM ? win_value(e, v) : v;
                        buf[k] = (uint8_t)((kind == OD_EPD_WIN_KIND_GEOM &&
                                            (v & OD_EPD_WIN_HIGH) != 0u) ? (w >> 8) : w);
                        continue;
                    }
#endif
                    buf[k] = (kind == 0xFFu) ? wave_byte(e->lut_hdr, e->lut_have, v) : v;
                }
                if (!send_step(e, buf[0], &buf[1], (size_t)(st.cnt - 1u))) {
                    return OD_ERR_IO;
                }
                break;
        }
        if (panel_faulted(e)) {
            return OD_ERR_IO;
        }
        if (!ok) {
            return OD_ERR_UNSUP;
        }
        i = (uint16_t)(i + st.size);
    }
    e->seq_pos = len;
    return OD_OK;
}

/* -------------------------------------------------------------------- API */

#if OD_CAP_PANEL_CANDIDATES
#if OD_CAP_IMGSTORE
static bool check_probe(od_epd_t *e, od_span_t seq, od_span_t mask,
                        const od_epd_stored_limits_t *limits)
#else
static bool check_probe(od_epd_t *e, od_span_t seq, od_span_t mask)
#endif
{
    uint16_t steps = 0u;
    uint8_t read_len = 0u;
    bool compares = false;
    bool valid = false;

    if (e == NULL || e->io == NULL || !od_span_has(seq, 1u) || seq.n > UINT8_MAX ||
        !od_span_has(mask, 1u) || mask.n > OD_EPD_SCRATCH_LEN) {
        return false;
    }
    seq_open(e, SRC_RESIDENT, 0u, (uint16_t)seq.n);
    e->seq_bytes.resident = seq;
    for (uint16_t i = 0u; i < e->seq_len;) {
        step_t st;

        if (++steps > OD_EPD_MAX_SEQ_STEPS || step_decode(e, i, &st) != OD_OK) {
            goto cleanup;
        }
        i = (uint16_t)(i + st.size);
        if (st.n != 0u) {
            continue;
        }
        if (st.esc == OD_EPD_SEQ_END) {
            break;
        }
        if (st.esc != OD_EPD_ESC_DELAY && st.esc != OD_EPD_ESC_SET_PIN &&
            st.esc != OD_EPD_ESC_READ_SCRATCH) {
            goto cleanup;
        }
        if (!step_pins_supported(e, &st)) {
            goto cleanup;
        }
#if OD_CAP_IMGSTORE
        if (limits != NULL) {
            struct stored_sequence stored = {.limits = limits};
            if (!stored_step(&stored, &st)) {
                goto cleanup;
            }
        }
#endif
        if (st.esc == OD_EPD_ESC_READ_SCRATCH && st.a[1] > read_len) {
            read_len = st.a[1];
        }
    }
    for (size_t i = 0u; i < mask.n; ++i) {
        if (mask.p[i] != 0u) {
            if (i >= read_len) {
                goto cleanup;
            }
            compares = true;
        }
    }
    valid = compares;

cleanup:
    e->seq_bytes.resident = (od_span_t){ 0 };
    return valid;
}

bool od_epd_check_probe(od_epd_t *e, od_span_t seq, od_span_t mask)
{
#if OD_EPD_WITH_ASYNC
    if (e && e->phase) {
        return false;
    }
#endif
#if OD_CAP_IMGSTORE
    return check_probe(e, seq, mask, NULL);
#else
    return check_probe(e, seq, mask);
#endif
}

#if OD_CAP_IMGSTORE
bool od_epd_check_stored_probe(const od_epd_io_t *io, od_span_t sequence, od_span_t mask,
                               const od_epd_stored_limits_t *limits)
{
    od_epd_t e = {.io = io};
    return check_probe(&e, sequence, mask, limits);
}
#endif

int od_epd_run_probe(od_epd_t *e, od_span_t seq)
{
#if OD_EPD_WITH_ASYNC
    if (e && e->phase) {
        return OD_ERR_STATE;
    }
#endif
    int rc = OD_ERR_IO;

    seq_open(e, SRC_RESIDENT, 0u, (uint16_t)seq.n);
    e->seq_bytes.resident = seq;
    if (seq_start(e)) {
        rc = run_sequence(e);
    }
    e->seq_bytes.resident = (od_span_t){ 0 };
    return rc;
}
#endif

int od_epd_init(od_epd_t *e, const od_panel_desc_t *d, const od_epd_io_t *io)
{
    if (!e || !d || !io || !io->cmd || !io->data || !io->reset || !io->delay_ms ||
        !io->busy_level || !io->seq_read || !io->mode_read) {
        return OD_ERR_ARG;
    }
    memset(e, 0, sizeof(*e));
    e->desc = d;
    e->io = io;
#if OD_EPD_WITH_CANDIDATE_ESC
    e->pass_temp_c = OD_EPD_TEMP_UNKNOWN;
#endif
    return OD_OK;
}

int od_epd_select_mode(od_epd_t *e, uint8_t mode)
{
#if OD_EPD_WITH_ASYNC
    if (e && e->phase) {
        return OD_ERR_STATE;
    }
#endif
    if (!e || mode >= e->desc->mode_count || !e->io->mode_read) {
        return OD_ERR_MODE;
    }
    if (!e->io->mode_read(mode, &e->active)) {
        return OD_ERR_MODE;
    }
    e->mode = mode;
    e->pass = 0;
    e->paused = false;
    od_epd_set_window(e, 0u, 0u, e->desc->width, e->desc->height, 1u);
    return OD_OK;
}

/* Resolve a pass's waveform. Only the 7-byte analog header is read into RAM -- the body is
 * streamed later, at the marker. An absent slot is not an error here; a LUT step that needs
 * one is (run_sequence). */
static int resolve_lut(od_epd_t *e, uint8_t slot, uint8_t vsn1)
{
    uint16_t lut_len = 0u;

    e->lut_have = false;
    e->lut_slot = slot;
    e->lut_vsn1 = vsn1;
    e->lut_len = 0u;
    if (slot != 0xFFu && e->io->lut_info && e->io->lut_read &&
        e->io->lut_info(slot, &lut_len)) {
        if (lut_len < 7u) {
            return OD_ERR_LUT;   /* too short to carry an analog header */
        }
        if (e->io->lut_read(slot, 0u, e->lut_hdr, 7u) != 7u) {
            return OD_ERR_LUT;
        }
        if (vsn1 != 0u) {
            e->lut_hdr[3] = vsn1;
        }
        e->lut_len = lut_len;
        e->lut_have = true;
    }
    return OD_OK;
}

void od_epd_set_window(od_epd_t *e, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                       uint8_t planes)
{
    if (e == NULL) {
        return;
    }
    e->win_x = x;
    e->win_y = y;
    e->win_w = w;
    e->win_h = h;
    e->win_planes = planes;
}

#if OD_EPD_WITH_WINDOW
/* After od_epd_validate(): whether the sequence can draw the window. */
static bool window_drawable(const od_epd_t *e)
{
    return window_is_panel(e) ||
           (e->seq_has_window && !e->seq_has_cs2 &&
            (e->seq_slice_of == 0u || (e->seq_slice_of == 2u && e->win_planes == 2u)));
}
#endif

/* The descriptor's RAM copy can put the panel to sleep after a pass failure while the bus
 * still works. A bus fault leaves power isolation to the caller. */
static int pass_failed(od_epd_t *e, int rc)
{
    e->paused = false;
#if OD_EPD_WITH_ASYNC
    if (e->phase) {
        return stop_session(e, rc);
    }
#endif
    if (e->io_started && !panel_faulted(e)) {
        if (rc == OD_ERR_BUSY && e->busy_wait == WAIT_READY) {
            e->busy_wait = WAIT_NONE;   /* a line that never came to rest does not do so now */
        }
        (void)od_epd_sleep(e);
        e->busy_wait = WAIT_FULL;
        e->slept_on_fail = true;
    }
    return rc;
}

#if OD_CAP_DRIVE_WRITE
uint8_t od_epd_drive_begin_error(int rc, bool io_started)
{
    if (rc == OD_ERR_BUSY) {
        return OD_ERR_DRIVE_PANEL_BUSY;
    }
    if (io_started) {
        return OD_ERR_DRIVE_RUNTIME;
    }
    return rc == OD_ERR_UNSUP || rc == OD_ERR_LINT ? OD_ERR_DRIVE_SEQ_UNSUPPORTED
                                                  : OD_ERR_DRIVE_NO_CONFIG;
}
#endif

int od_epd_check_pass(od_epd_t *e, uint8_t pass)
{
#if OD_EPD_WITH_ASYNC
    if (e && e->phase) {
        return OD_ERR_STATE;
    }
#endif
    const od_epd_mode_t *m = &e->active;
    int vrc;

    if (pass >= m->passes) {
        return OD_ERR_MODE;
    }
    if (m->seq_len == 0u) {
        return OD_ERR_SEQ;
    }
    e->pass = pass;
    seq_open(e, SRC_MODE, e->mode, m->seq_len);
    vrc = od_epd_validate(e);
#if OD_EPD_WITH_WINDOW
    if (vrc == OD_OK && !window_drawable(e)) {
        vrc = OD_ERR_UNSUP;
    }
#endif
    return vrc;
}

#if OD_EPD_WITH_CANDIDATE_ESC
static bool tail_has_temp_patch(od_epd_t *e, int mode)
{
    od_epd_mode_t tail;

    if (mode < 0 || mode >= e->desc->mode_count || mode == e->mode ||
        e->io->temperature_c == NULL || !e->io->mode_read((uint8_t)mode, &tail)) {
        return false;
    }
    seq_open(e, SRC_MODE, (uint8_t)mode, tail.seq_len);
    return od_epd_validate(e) == OD_OK && e->seq_tail != 0u &&
           e->seq_temp_patch > e->seq_tail;
}
#endif

static int prepare_pass(od_epd_t *e, uint8_t pass, int tail_mode)
{
    const od_epd_mode_t *m = &e->active;
    (void)tail_mode;

    e->io_started = false;
    if (panel_faulted(e)) {
        return OD_ERR_IO;
    }
    if (pass >= m->passes) {
        return OD_ERR_MODE;
    }
    if (m->seq_len == 0u) {
        return OD_ERR_SEQ;
    }
    e->pass = pass;
    e->paused = false;
    e->slept_on_fail = false;
    e->busy_wait = WAIT_READY;
#if OD_EPD_WITH_CANDIDATE_ESC
    e->pass_temp_c = OD_EPD_TEMP_UNKNOWN;
#endif
    e->gen_on = e->io->config_gen != NULL;
    e->gen = e->gen_on ? e->io->config_gen() : 0u;
#if OD_EPD_WITH_CANDIDATE_ESC
    /* FAST can replace the tail after upload, so check it before starting the pass. */
    const bool tail_needs_temp = tail_has_temp_patch(e, tail_mode);
#endif
    seq_open(e, SRC_MODE, e->mode, m->seq_len);

    /* Capability + structure pre-scan BEFORE any panel I/O, over the same reader the walk
     * uses. A sequence using an escape this target does not implement is refused wholesale
     * here -- no reset, no power, nothing half-executed (wire: SEQ_UNSUPPORTED). */
    {
        int vrc = od_epd_validate(e);
        if (vrc != OD_OK) {
            return vrc;
        }
    }
#if OD_EPD_WITH_WINDOW
    if (!window_drawable(e)) {
        return OD_ERR_UNSUP;
    }
#endif
#if OD_EPD_WITH_CANDIDATE_ESC
    if (e->seq_temp_patch != 0u || tail_needs_temp) {
        e->pass_temp_c = e->io->temperature_c();
    }
#endif
#if OD_EPD_WITH_ASYNC
    if (!seq_start(e) && e->phase) {
        return OD_ERR_IO;
    }
#else
    (void)seq_start(e);
#endif
    if (e->bus_faulted) {
        return OD_ERR_IO;
    }
    {
        int lrc = resolve_lut(e, m->lut_slot[pass], m->vsn1[pass]);
        if (lrc != OD_OK) {
            return lrc;
        }
        /* The slot is absent, failed its CRC or its family lint: refuse before any panel I/O
         * rather than at the LUT step, mid-sequence with the rails coming up. */
        if (e->seq_has_lut && !e->lut_have && e->desc->lut_family != 0u) {
            return OD_ERR_LINT;
        }
    }

    if (panel_faulted(e)) {
        return OD_ERR_IO;
    }
    e->io_started = true;
    e->io->reset(10);
    if (panel_faulted(e)) {
        return pass_failed(e, OD_ERR_IO);
    }
    return OD_OK;
}

#if OD_EPD_WITH_CANDIDATE_ESC
int od_epd_begin_pass(od_epd_t *e, uint8_t pass)
{
    return od_epd_begin_pass_with_tail(e, pass, -1);
}

int od_epd_begin_pass_with_tail(od_epd_t *e, uint8_t pass, int tail_mode)
#else
int od_epd_begin_pass(od_epd_t *e, uint8_t pass)
#endif
{
#if !OD_EPD_WITH_CANDIDATE_ESC
    const int tail_mode = -1;
#endif
#if OD_EPD_WITH_ASYNC
    if (e->phase) {
        return OD_ERR_STATE;
    }
#endif
    int rc = prepare_pass(e, pass, tail_mode);
    if (rc != OD_OK) {
        return rc;
    }
    /* A panel with a lying BUSY line gets a short post-reset settle, not busy_fixed_delay_ms:
     * that value is sized for a refresh (35 s on the GDEM042F52) and would be spent once per
     * pass before the first command. 200 ms is bb_epaper's BBEP_SKIP_BUSY_WAIT wake delay. */
    if (!e->desc->busy_usable) {
        e->io->delay_ms(OD_EPD_RESET_SETTLE_MS);
    } else if ((rc = wait_idle(e, e->desc->busy_timeout_ms)) != OD_OK) {
        return pass_failed(e, rc);
    }

    rc = run_sequence(e);
    if (rc < 0) {
        return pass_failed(e, rc);
    }
    if (rc == 1) {
        e->paused = true;        /* stopped on the image marker, as expected */
        return OD_OK;
    }
    /* A sequence with no image marker is a programming error in the config,
     * not something to paper over: the frame would have nowhere to go. */
    return pass_failed(e, OD_ERR_SEQ);
}

int od_epd_write_image_chunk(od_epd_t *e, const uint8_t *buf, size_t n)
{
    if (!e || (!buf && n)) {
        return OD_ERR_ARG;
    }
    if (!e->paused) {
        return OD_ERR_STATE;
    }
    if (panel_faulted(e)) {
        return pass_failed(e, OD_ERR_IO);
    }
#if OD_EPD_WITH_ASYNC
    if (e->phase && config_moved(e)) {
        return stop_session(e, OD_ERR_STALE);
    }
#endif
#if OD_EPD_WITH_CANDIDATE_ESC
    if (e->image_transformed) {
        return write_transformed_image(e, od_span_make(buf, n)) ? OD_OK : pass_failed(e, OD_ERR_IO);
    }
#endif
    if (n && !send_data(e, buf, n)) {
        return pass_failed(e, OD_ERR_IO);
    }
    return OD_OK;
}

/* Goes on after picture data. After the last of it nothing is running, so BUSY is at rest, if need
 * be after a moment. A line that stays busy belongs to another panel type or is stuck: the next
 * wait keeps the short limit. */
static int walk_on(od_epd_t *e)
{
    if (e->seq_pos == e->seq_tail && !at_rest(e)) {
        e->io->delay_ms(OD_EPD_PICTURE_SETTLE_MS);
        (void)at_rest(e);
    }
    const int rc = run_sequence(e);
    return rc < 0 ? pass_failed(e, rc) : rc;
}

/* Resume a paused walk. The bytes ahead are read from storage again, so the config must still be
 * the one the pass began on. */
static int resume(od_epd_t *e)
{
    e->paused = false;
    if (panel_faulted(e)) {
        return pass_failed(e, OD_ERR_IO);
    }
    if (config_moved(e)) {
        return pass_failed(e, OD_ERR_STALE);
    }
    return walk_on(e);
}

int od_epd_next_plane(od_epd_t *e)
{
#if OD_EPD_WITH_ASYNC
    if (e && e->phase) {
        return OD_ERR_STATE;
    }
#endif
    /* Panels that take two 1bpp planes (3-colour black/white/red) have a second
     * image command between them -- bb_epaper spelled this startWrite(PLANE_1).
     * Here it is a second image marker in the same sequence, so the register
     * that opens plane 1 is config data like every other byte. */
    if (!e || !e->paused) {
        return OD_ERR_STATE;
    }
    int rc = resume(e);
    if (rc < 0) {
        return rc;
    }
    if (rc != 1) {
        return OD_ERR_SEQ;      /* caller wanted another plane; sequence has none */
    }
    e->paused = true;
    return OD_OK;
}

int od_epd_finish_pass(od_epd_t *e)
{
#if OD_EPD_WITH_ASYNC
    if (e && e->phase) {
        return OD_ERR_STATE;
    }
#endif
    if (!e || !e->paused) {
        return OD_ERR_STATE;
    }
    /* The tail -- power-on, refresh opcode, BUSY wait -- is the remainder of
     * the same sequence. A panel needing a different refresh command or an
     * extra register poke after the frame needs no code change here. */
    int rc = resume(e);
    if (rc == 1) {
        return pass_failed(e, OD_ERR_SEQ);   /* paused on another image marker: no tail ran */
    }
    return (rc < 0) ? rc : OD_OK;
}

int od_epd_finish_with_tail(od_epd_t *e, uint8_t mode)
{
#if OD_EPD_WITH_ASYNC
    if (e && e->phase) {
        return OD_ERR_STATE;
    }
#endif
    od_epd_mode_t m;
    int rc;

    if (!e || !e->paused) {
        return OD_ERR_STATE;
    }
    if (panel_faulted(e)) {
        return pass_failed(e, OD_ERR_IO);
    }
    if (mode >= e->desc->mode_count || !e->io->mode_read(mode, &m) || m.seq_len == 0u) {
        return OD_ERR_MODE;
    }
    e->paused = false;
    if (config_moved(e)) {
        return pass_failed(e, OD_ERR_STALE);
    }
    seq_open(e, SRC_MODE, mode, m.seq_len);
    rc = od_epd_validate(e);
    if (rc != OD_OK) {
        return pass_failed(e, rc);
    }
    if (e->seq_tail == 0u) {
        return pass_failed(e, OD_ERR_SEQ);   /* a tail is defined by the marker it follows */
    }
    rc = resolve_lut(e, m.lut_slot[0], m.vsn1[0]);
    if (rc != OD_OK) {
        return pass_failed(e, rc);
    }
    e->seq_pos = e->seq_tail;
    rc = walk_on(e);
    return rc == 1 ? pass_failed(e, OD_ERR_SEQ) : rc;   /* only the last marker's tail may run here */
}

static int prepare_sleep(od_epd_t *e)
{
    if (e->desc->sleep_seq_len > OD_EPD_SLEEP_SEQ_MAX) {
        return OD_ERR_SEQ;
    }
    seq_open(e, SRC_SLEEP, 0u, e->desc->sleep_seq_len);
    e->paused = false;
    e->lut_have = false;
    /* The sleep sequence is config data like any mode sequence: same validator, before any
     * panel I/O. run_sequence() relies on it (FILL's bpp code, CS_SELECT's range). It is held
     * in the descriptor, so it does not depend on the stored config staying put. */
    return od_epd_validate(e);
}

int od_epd_sleep(od_epd_t *e)
{
#if OD_EPD_WITH_ASYNC
    if (e && e->phase) {
        return OD_ERR_STATE;
    }
#endif
    if (e != NULL && panel_faulted(e)) {
        e->paused = false;
        return OD_ERR_IO;
    }
    if (e != NULL && e->slept_on_fail) {
        e->slept_on_fail = false;
        return OD_OK;            /* the failed pass already ran it */
    }
    if (!e || e->desc->sleep_seq_len == 0u) {
        return OD_OK;            /* panel declares no sleep sequence */
    }
    int rc = prepare_sleep(e);
    if (rc != OD_OK) {
        return rc;
    }
    (void)seq_start(e);
    rc = run_sequence(e);
#if OD_EPD_WITH_CANDIDATE_ESC
    e->pass_temp_c = OD_EPD_TEMP_UNKNOWN;
#endif
    if (rc == 1) {
        return OD_ERR_SEQ;      /* an image marker has no frame to take here */
    }
    return (rc < 0) ? rc : OD_OK;
}

#if OD_EPD_WITH_ASYNC
bool od_epd_async_timing(od_epd_t *e, uint8_t parts, bool split,
                         uint32_t *mandatory_ms, uint32_t *drain_ms)
{
    uint32_t total = e->desc->busy_usable ? 0 : OD_EPD_RESET_SETTLE_MS;
    uint32_t longest = 0;
    for (unsigned sleep = 0; sleep < 2; ++sleep) {
        if (sleep && !e->desc->sleep_seq_len) break;
        if ((sleep ? prepare_sleep(e) : od_epd_check_pass(e, 0)) != OD_OK) return false;
        unsigned markers = 0;
        const uint16_t len = sleep ? e->desc->sleep_seq_len : e->active.seq_len;
        for (uint16_t i = 0; i < len;) {
            step_t st;
            if (step_decode(e, i, &st) != OD_OK) return false;
            i = (uint16_t)(i + st.size);
            if (st.n) continue;
            if (st.esc == OD_EPD_SEQ_END) break;
            if (parts && (st.esc == OD_EPD_ESC_IMAGE || st.esc == OD_EPD_ESC_IMAGE_SLICE)) {
                if (sleep || (st.esc == OD_EPD_ESC_IMAGE_SLICE) != split ||
                    (split && (st.a[0] != markers || st.a[1] != parts))) return false;
                ++markers;
            }
            uint32_t wait = 0;
            if (st.esc == OD_EPD_ESC_DELAY)
                wait = st.a[0] | ((uint32_t)st.a[1] << 8);
            if (st.esc == OD_EPD_ESC_BUSY && !e->desc->busy_usable)
                wait = e->desc->busy_fixed_delay_ms ? e->desc->busy_fixed_delay_ms :
                                                     e->desc->busy_timeout_ms;
            total += wait;
            if (wait > longest) longest = wait;
        }
        if (parts && !sleep && markers != parts) return false;
    }
    *mandatory_ms = total;
    *drain_ms = e->desc->busy_usable ? 0 : longest;
    return true;
}

static int async_run(od_epd_t *e)
{
    int rc = run_sequence(e);
    if (rc == OD_EPD_RC_WAIT) {
        return rc;
    }
    if (rc < 0 || (rc == 1) != (e->phase == TO_IMAGE)) {
        return stop_session(e, rc < 0 ? rc : OD_ERR_SEQ);
    }
    e->paused = rc == 1;
    if (e->phase == SLEEPING) {
        return stop_session(e, OD_OK);
    }
    e->phase = e->paused ? IMAGE : PASS_DONE;
    return OD_OK;
}

int od_epd_async_begin(od_epd_t *e, uint8_t pass)
{
    if (!e || e->paused || (e->phase != BLOCKING && e->phase != PASS_DONE)) {
        return OD_ERR_STATE;
    }
    if (e->phase == PASS_DONE && config_moved(e)) {
        return stop_session(e, OD_ERR_STALE);
    }
    e->phase = TO_IMAGE;
    int rc = prepare_pass(e, pass, -1);
    if (rc != OD_OK) {
        return stop_session(e, rc);
    }
    rc = e->desc->busy_usable ? suspend_wait(e, true, e->desc->busy_timeout_ms)
                              : suspend_wait(e, false, OD_EPD_RESET_SETTLE_MS);
    return rc < 0 ? stop_session(e, rc) : rc;
}

int od_epd_async_advance(od_epd_t *e, bool another_plane)
{
    if (!e || e->phase != IMAGE) {
        return OD_ERR_STATE;
    }
    if (panel_faulted(e)) {
        return stop_session(e, OD_ERR_IO);
    }
    if (config_moved(e)) {
        return stop_session(e, OD_ERR_STALE);
    }
    e->paused = false;
    e->phase = another_plane ? TO_IMAGE : TO_END;
    return async_run(e);
}

int od_epd_async_sleep(od_epd_t *e)
{
    if (!e || e->phase != PASS_DONE) {
        return OD_ERR_STATE;
    }
    if (panel_faulted(e)) {
        return stop_session(e, OD_ERR_IO);
    }
    if (!e->desc->sleep_seq_len) {
        return stop_session(e, OD_OK);
    }
    int rc = prepare_sleep(e);
    if (rc != OD_OK || !seq_start(e)) {
        return stop_session(e, rc != OD_OK ? rc : OD_ERR_IO);
    }
    e->phase = SLEEPING;
    return async_run(e);
}

int od_epd_async_poll(od_epd_t *e, uint32_t now_ms)
{
    if (!e || (e->phase != TO_IMAGE && e->phase != TO_END && e->phase != SLEEPING)) {
        return OD_ERR_STATE;
    }
    if (panel_faulted(e)) {
        return stop_session(e, OD_ERR_IO);
    }
    if (e->phase != SLEEPING && config_moved(e)) {
        return stop_session(e, OD_ERR_STALE);
    }
    if (!e->wait_armed) {
        e->wait_start = now_ms;
        e->wait_armed = true;
    }
    uint32_t elapsed = now_ms - e->wait_start;
    if (e->wait_busy) {
        bool busy = od_epd_is_busy(e);
        if (panel_faulted(e)) {
            return stop_session(e, OD_ERR_IO);
        }
        if (elapsed > e->wait_ms || (busy && elapsed == e->wait_ms)) {
#if OD_EPD_WITH_BUSY_LATCH
            s_busy_timed_out = true;
#endif
            return stop_session(e, OD_ERR_BUSY);
        }
        if (busy) {
            return OD_EPD_RC_WAIT;
        }
    } else if (elapsed < e->wait_ms) {
        return OD_EPD_RC_WAIT;
    }
    return async_run(e);
}

int od_epd_async_cancel(od_epd_t *e)
{
    if (!e || e->phase == BLOCKING || e->phase == STOPPED) {
        return OD_ERR_STATE;
    }
    return stop_session(e, OD_EPD_RC_CANCELLED);
}
#endif
