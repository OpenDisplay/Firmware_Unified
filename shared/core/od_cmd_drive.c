/* CMD_DRIVE_WRITE_START (0x0085) for targets that run od_epd through od_epd_cfg.
 *
 * A full-frame write naming a config-declared drive mode, so a multi-pass mode is one transfer.
 * This selects the mode, applies its temp_policy and brings the panel up for pass 0; the shared
 * transfer layer then carries DATA (0x0071) and END (0x0072). Wire behaviour matches
 * targets/efr32bg22-slc/od_cmd_drive.c, which keeps its own copy over its own panel adapter.
 * With OD_DRIVE_NATIVE, a display on a built-in controller driver takes the native branch
 * instead: its modes name a controller waveform (od_drive_app.h), not a sequence. Flag RECT
 * draws a mode on a rectangle, RECT_LIST on several (od_drive_rect.h). A substitution a
 * compressed START cannot take is refused TEMP_RANGE naming the substituted mode
 * (od_drive_subst.h).
 */
#include "od_cmd_app.h"
#include "od_store_display.h"

#include "od_cfg_index.h"
#include "od_color.h"
#include "od_drive_app.h"
#include "od_epd.h"
#include "od_epd_cfg.h"
#include "od_epd_lut.h"
#include "od_reply.h"
#include "od_xfer.h"
#if OD_CAP_STORE_WRITE
#include "od_store_write.h"
#endif
#include "od_drive_etag.h"
#include "od_drive_rect.h"
#include "od_drive_subst.h"
#include "od_xfer_app.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#include <stddef.h>

#if OD_CAP_DRIVE_WRITE

/* [mode][refresh][flags][rsv:2] before any payload tail. */
#define DRIVE_START_HDR 5u

/* 0xAE head offsets (struct DisplayModeHead). */
#define MODE_OFF_SCHEME  14u
#define MODE_OFF_PASSES  15u
#define MODE_OFF_TMIN    16u
#define MODE_OFF_SLOT    19u
#define MODE_OFF_SEQLEN  35u
#define MODE_HEAD        37u
OD_STATIC_ASSERT(sizeof(struct DisplayModeHead) == MODE_HEAD, "0xAE head size");
OD_STATIC_ASSERT(offsetof(struct DisplayModeHead, color_scheme) == MODE_OFF_SCHEME, "0xAE scheme");
OD_STATIC_ASSERT(offsetof(struct DisplayModeHead, lut_slot) == MODE_OFF_SLOT, "0xAE lut_slot");
OD_STATIC_ASSERT(offsetof(struct DisplayModeHead, seq_len) == MODE_OFF_SEQLEN, "0xAE seq_len");

static od_cmd_result_t nack(const od_cmd_ctx_t *ctx, uint8_t err, uint8_t mode)
{
    const uint8_t r[4] = { RESP_NACK, RESP_DRIVE_WRITE_START, err, mode };

    (void)od_reply(ctx->r, &ctx->rp, r, sizeof r);
    return OD_CMD_NACK;
}

#if OD_DRIVE_NATIVE

/* A RECT_LIST table, read at START; the target copies what it keeps. */
static od_drive_rect_list_t s_rect_list;

typedef struct {
    uint8_t color_scheme;
    uint8_t waveform;
    uint8_t clear;       /* lut_slot[1]: drawn before waveform, OD_DRIVE_NATIVE_NONE for none */
    int8_t  temp_min_c;
    int8_t  temp_max_c;
    uint8_t temp_policy;
} native_mode_t;

/* The first 0xAE of `instance` with this mode_index, as a native mode: one pass, no sequence.
 * BAD_MODE when there is none; SEQ_UNSUPPORTED when it carries a sequence, which a built-in
 * controller does not run. */
static uint8_t native_mode(uint8_t instance, uint8_t mode, native_mode_t *out)
{
    for (int i = 0; i < od_cfg_index_count(); i++) {
        const od_cfg_entry_t *e = od_cfg_index_entry(i);
        uint8_t h[MODE_HEAD];

        if (e == NULL || e->type != OD_PKT_DISPLAY_MODE || e->instance != instance ||
            e->sub != mode) {
            continue;
        }
        if (e->len < MODE_HEAD || od_cfg_read(e, 0u, h, sizeof h) != sizeof h ||
            h[MODE_OFF_PASSES] != 1u ||
            (h[MODE_OFF_SEQLEN] | h[MODE_OFF_SEQLEN + 1u]) != 0u) {
            return OD_ERR_DRIVE_SEQ_UNSUPPORTED;
        }
        out->color_scheme = h[MODE_OFF_SCHEME];
        out->temp_min_c = (int8_t)h[MODE_OFF_TMIN];
        out->temp_max_c = (int8_t)h[MODE_OFF_TMIN + 1u];
        out->temp_policy = h[MODE_OFF_TMIN + 2u];
        out->waveform = h[MODE_OFF_SLOT];
        out->clear = h[MODE_OFF_SLOT + 1u];
        return 0u;
    }
    return OD_ERR_DRIVE_BAD_MODE;
}

/* min == max == 0 is the zero-filled "no window declared". */
static bool native_temp_ok(const native_mode_t *m, int8_t t)
{
    return t == OD_DRIVE_TEMP_UNKNOWN || (m->temp_min_c == 0 && m->temp_max_c == 0) ||
           (t >= m->temp_min_c && t <= m->temp_max_c);
}

/* temp_policy as od_epd_cfg_select_policy() applies it to sequence modes. */
static uint8_t native_begin(const struct DisplayConfig *d, uint8_t flags, uint16_t inline_len,
                            od_span_t tail, bool prior_claimed, const od_drive_rect_t *rect,
                            const od_drive_rect_list_t *list, uint8_t *mode, uint8_t *passes,
                            int8_t *temp_c, od_color_geometry_t *geom)
{
    native_mode_t m;
    uint8_t asked_scheme;
    od_drive_mode_ext_t x;
    uint8_t scheme;
    uint8_t rc;

    if ((flags & DRIVE_WRITE_FLAG_PIPELINED) != 0u || inline_len != 0u) {
        return OD_ERR_DRIVE_UNSUPPORTED;
    }
    od_xfer_replace_active();
    od_drive_app_abort();
    if (od_cfg_index_build() < 0) {
        return OD_ERR_DRIVE_NO_CONFIG;
    }
    rc = native_mode(d->instance_number, *mode, &m);
    if (rc != 0u) {
        return rc;
    }
    *temp_c = od_drive_app_temp_c();
    asked_scheme = m.color_scheme == 0xFFu ? d->color_scheme : m.color_scheme;
    if (!native_temp_ok(&m, *temp_c)) {
        if (m.temp_policy == OD_DRIVE_TEMP_REJECT) {
            return OD_ERR_DRIVE_TEMP_RANGE;
        }
        if (m.temp_policy == OD_DRIVE_TEMP_SUBSTITUTE) {
            if (rect != NULL || *mode == 0u || native_mode(d->instance_number, 0u, &m) != 0u ||
                !native_temp_ok(&m, *temp_c)) {
                return OD_ERR_DRIVE_TEMP_RANGE;
            }
            *mode = 0u;
        }
    }
    x = od_drive_mode_ext(d->instance_number, *mode);
    scheme = m.color_scheme == 0xFFu ? d->color_scheme : m.color_scheme;
    if (!od_drive_app_native_accepts(scheme, m.waveform) ||
        (m.clear != OD_DRIVE_NATIVE_NONE &&
         (m.waveform == OD_DRIVE_NATIVE_LOAD_STATE || m.clear == OD_DRIVE_NATIVE_LOAD_STATE ||
          !od_drive_app_native_accepts(scheme, m.clear)))) {
        return OD_ERR_DRIVE_SEQ_UNSUPPORTED;
    }
    if (rect != NULL && m.waveform == OD_DRIVE_NATIVE_LOAD_STATE) {
        return OD_ERR_DRIVE_UNSUPPORTED;
    }
    if (rect != NULL) {
        rc = od_drive_rect_geometry(d, scheme, rect, &x, false, geom);
        if (rc == 0u && list != NULL) {
            rc = od_drive_rect_list_bytes(scheme, rect, list, &x, &geom->total_bytes);
        }
        if (rc != 0u) {
            return rc;
        }
    } else if (od_color_display_geometry(d, scheme, geom) != OD_COLOR_OK) {
        return OD_ERR_DRIVE_NO_CONFIG;
    }
    if (scheme != asked_scheme) {
        od_color_geometry_t g;

        if (od_color_display_geometry(d, asked_scheme, &g) == OD_COLOR_OK &&
            od_drive_subst_refused((flags & DRIVE_WRITE_FLAG_COMPRESSED) != 0u, tail,
                                   g.total_bytes, geom->total_bytes)) {
            return OD_ERR_DRIVE_TEMP_RANGE;
        }
    }
    /* The caller has already cleared the displayed etag, as a mismatch must. A rectangle is
     * never redrawn as a full refresh: it asks. */
    if (m.waveform != OD_DRIVE_NATIVE_LOAD_STATE &&
        !od_drive_app_native_ready(&m.waveform, (x.flags & OD_DRIVE_MODE_FLAG_FAST) != 0u,
                                   prior_claimed, rect == NULL)) {
        return OD_ERR_DRIVE_ETAG_MISMATCH;
    }
    if (!od_drive_app_native_adopt(geom, scheme, m.clear, m.waveform, rect, list)) {
        od_drive_app_abort();
        return OD_ERR_DRIVE_NO_CONFIG;
    }
    *passes = 1u;
    return 0u;
}
#endif

#if OD_DRIVE_NATIVE
/* The RECT_LIST checks that need the mode, made without touching the panel or the transfer so
 * the caller can run them before it clears the displayed etag: a refused list leaves the claim
 * standing for a single-RECT fallback. native_begin() repeats them on the same inputs. */
static uint8_t native_list_check(uint8_t mode, const od_drive_rect_t *bbox,
                                 const od_drive_rect_list_t *list)
{
    const struct DisplayConfig *d = od_drive_app_display();
    native_mode_t m;
    od_drive_mode_ext_t x;
    od_color_geometry_t g;
    uint32_t bytes;
    uint8_t scheme;
    uint8_t rc;

    if (od_cfg_index_build() < 0) {
        return OD_ERR_DRIVE_NO_CONFIG;
    }
    rc = native_mode(d->instance_number, mode, &m);
    if (rc != 0u) {
        /* A list is drawn in one pass of a mode without a sequence. */
        return rc == OD_ERR_DRIVE_SEQ_UNSUPPORTED ? OD_ERR_DRIVE_UNSUPPORTED : rc;
    }
    if (m.waveform == OD_DRIVE_NATIVE_LOAD_STATE) {
        return OD_ERR_DRIVE_UNSUPPORTED;
    }
    /* A rectangle is never substituted (native_begin), so the asked mode's scheme is the one
     * drawn. */
    x = od_drive_mode_ext(d->instance_number, mode);
    scheme = m.color_scheme == 0xFFu ? d->color_scheme : m.color_scheme;
    rc = od_drive_rect_geometry(d, scheme, bbox, &x, false, &g);
    return rc != 0u ? rc : od_drive_rect_list_bytes(scheme, bbox, list, &x, &bytes);
}
#endif

/* Only a built-in controller draws a RECT_LIST; asked before the displayed etag is cleared, so a
 * host can fall back to one RECT claiming the same prior. */
static bool draws_list(void)
{
#if OD_DRIVE_NATIVE
    return od_drive_app_display() != NULL && od_drive_app_native();
#else
    return false;
#endif
}

/* `list` is non-NULL only where draws_list(). */
static uint8_t drive_begin(uint8_t *mode, uint8_t flags, uint16_t inline_len, od_span_t tail,
                           bool prior_claimed, const od_drive_rect_t *rect,
                           const od_drive_rect_list_t *list, uint8_t *passes, int8_t *temp_c,
                           od_color_geometry_t *geom)
{
    const struct DisplayConfig *d = od_drive_app_display();
    const uint8_t asked = *mode;
    od_epd_cfg_mode_t hdr;
    od_epd_cfg_mode_t asked_hdr;
    uint8_t scheme;

#if OD_DRIVE_NATIVE
    if (d != NULL && od_drive_app_native()) {
        if (od_drive_app_panel_busy()) {
            return OD_ERR_DRIVE_PANEL_BUSY;
        }
        return native_begin(d, flags, inline_len, tail, prior_claimed, rect, list, mode, passes,
                            temp_c, geom);
    }
#endif
    (void)prior_claimed;
    (void)list;

    /* The windowed path is not implemented for a config-declared mode. */
    if ((flags & DRIVE_WRITE_FLAG_PIPELINED) != 0u) {
        return OD_ERR_DRIVE_UNSUPPORTED;
    }
    /* Abort first: it may sleep a previous od_epd_cfg session, which must not run against the
     * descriptor this load is about to replace. The transfer that owned that panel ends with
     * it, accepted or refused: the app abort does not touch od_xfer, and a transfer left
     * active with no panel behind it defers the display service until it times out. */
    if (od_drive_app_panel_busy()) {
        return OD_ERR_DRIVE_PANEL_BUSY;
    }
    od_xfer_replace_active();
    od_drive_app_abort();
    if (d == NULL || !od_epd_cfg_load_for_drive(d, od_drive_app_bus())) {
        return OD_ERR_DRIVE_NO_CONFIG;
    }

    *temp_c = od_drive_app_temp_c();
    {
        const uint8_t err = od_epd_cfg_prepare_mode(mode, *temp_c, &hdr, &asked_hdr);
        if (err != 0u) {
            return err;
        }
    }
    scheme = hdr.color_scheme == 0xFFu ? d->color_scheme : hdr.color_scheme;
    if (rect != NULL) {
#if OD_EPD_WITH_WINDOW
        const od_drive_mode_ext_t x = od_drive_mode_ext(d->instance_number, *mode);
        const bool fast = (x.flags & OD_DRIVE_MODE_FLAG_FAST) != 0u;
        uint8_t rc;

        if (*mode != asked) {
            *mode = asked;   /* a rectangle is never substituted: the refusal names the request */
            return OD_ERR_DRIVE_TEMP_RANGE;
        }
        if (fast && hdr.passes != 1u) {
            return OD_ERR_DRIVE_UNSUPPORTED;
        }
        rc = od_drive_rect_geometry(d, scheme, rect, &x, fast, geom);
        if (rc != 0u) {
            return rc;
        }
#else
        (void)asked;
        return OD_ERR_DRIVE_UNSUPPORTED;
#endif
    } else if (od_color_display_geometry(d, scheme, geom) != OD_COLOR_OK) {
        return OD_ERR_DRIVE_NO_CONFIG;
    } else if (*mode != asked) {
        const uint8_t asked_scheme = asked_hdr.color_scheme == 0xFFu ? d->color_scheme
                                                                     : asked_hdr.color_scheme;
        od_color_geometry_t g;

        if (od_color_display_geometry(d, asked_scheme, &g) == OD_COLOR_OK &&
            od_drive_subst_refused((flags & DRIVE_WRITE_FLAG_COMPRESSED) != 0u, tail,
                                   g.total_bytes * asked_hdr.passes + inline_len,
                                   geom->total_bytes * hdr.passes + inline_len)) {
            return OD_ERR_DRIVE_TEMP_RANGE;
        }
    }
    if (!od_epd_cfg_select(*mode, NULL)) {
        return OD_ERR_DRIVE_BAD_MODE;
    }
#if OD_EPD_WITH_WINDOW
    if (rect != NULL) {
        od_epd_cfg_set_window(rect->x, rect->y, rect->w, rect->h, od_drive_rect_planes(geom));
    }
#endif
    if (inline_len != 0u) {
        /* Pass 0 needs the inline tables, which arrive in the stream: check what can be checked
         * without them now, and begin the pass once they are in. */
        const int rc = od_epd_cfg_check_pass(0u);

        if (rc != OD_EPD_RC_OK) {
            return od_epd_drive_begin_error(rc, false);
        }
        if (!od_epd_cfg_inline_expect(inline_len)) {
            return OD_ERR_DRIVE_UNSUPPORTED;
        }
    }
    if (!od_drive_app_panel_up(d)) {
        return OD_ERR_DRIVE_NO_CONFIG;
    }
#if OD_CAP_STORE_DISPLAY
    od_store_display_forget_glass();
#endif
    if (inline_len == 0u && !od_epd_cfg_begin_drive_pass(0u)) {
        const uint8_t err = od_epd_cfg_drive_begin_error();

        od_drive_app_panel_down();
        return err;
    }
    if (!od_drive_app_adopt(geom, hdr.passes, (flags & DRIVE_WRITE_FLAG_COMPRESSED) != 0u,
                            tail)) {
        od_drive_app_abort();
        return OD_ERR_DRIVE_BAD_SIZE;
    }
    *passes = hdr.passes;
    return 0u;
}

od_cmd_result_t od_cmd_app_drive_write_start(const od_cmd_ctx_t *ctx, od_span_t body)
{
    uint8_t passes = 0u;
    uint8_t mode;
    uint8_t err;
    int8_t temp_c = OD_DRIVE_TEMP_UNKNOWN;
    od_color_geometry_t geom;
    uint32_t expected;
    uint16_t inline_len = 0u;
    bool compressed;
    od_span_t tail;
    bool prior_claimed;
    bool has_rect;
    od_drive_rect_t rect;
    const od_drive_rect_list_t *list = NULL;
    uint32_t shown;
    uint8_t r[5];

    if (body.p == NULL || body.n < DRIVE_START_HDR) {
        return nack(ctx, OD_ERR_DRIVE_BAD_ARGS, 0x00u);
    }
#if OD_IMGSTORE_GROUPS
    if ((body.p[2] & DRIVE_WRITE_FLAG_STORE_ONLY) != 0u) {
        return nack(ctx, OD_ERR_DRIVE_STORE_REFUSED, body.p[0]);
    }
#endif
    if ((body.p[2] & DRIVE_WRITE_FLAG_INLINE_LUT) != 0u) {
        inline_len = (uint16_t)(body.p[3] | ((uint16_t)body.p[4] << 8));
        if (inline_len == 0u) {
            return nack(ctx, OD_ERR_DRIVE_BAD_ARGS, body.p[0]);
        }
    } else if (body.p[3] != 0u || body.p[4] != 0u) {
        return nack(ctx, OD_ERR_DRIVE_BAD_ARGS, body.p[0]);
    }
    if ((body.p[2] & OD_DRIVE_FLAG_RESERVED_NO_RECT) != 0u) {
        return nack(ctx, OD_ERR_DRIVE_BAD_ARGS, body.p[0]);
    }
    mode = body.p[0];
    compressed = (body.p[2] & DRIVE_WRITE_FLAG_COMPRESSED) != 0u;
    tail = od_span_drop(body, DRIVE_START_HDR);
#if OD_CAP_STORE_WRITE
    /* BUSY takes precedence over claim mismatch, but malformed requests keep the etag. */
    if (od_store_write_active()) {
        uint32_t claim;

        if (!od_drive_etag_take(body.p[2], &tail, &claim) ||
            !od_drive_rect_take(body.p[2], &tail, &rect, &has_rect) ||
            (has_rect && claim == 0u)) {
            return nack(ctx, OD_ERR_DRIVE_BAD_ARGS, mode);
        }
        od_xfer_app_set_displayed_etag(0u);
        return nack(ctx, OD_ERR_DRIVE_PANEL_BUSY, mode);
    }
#endif
    err = od_drive_etag_check_claim(body.p[2], &tail, &prior_claimed);
    if (err != 0u) {
        return nack(ctx, err, body.p[0]);
    }
    if (!od_drive_rect_take(body.p[2], &tail, &rect, &has_rect) ||
        (has_rect && !prior_claimed)) {
        return nack(ctx, OD_ERR_DRIVE_BAD_ARGS, body.p[0]);
    }
    /* RECT_LIST follows the RECT field, its bounding box. */
    if ((body.p[2] & DRIVE_WRITE_FLAG_RECT_LIST) != 0u) {
        if (!has_rect) {
            return nack(ctx, OD_ERR_DRIVE_BAD_ARGS, body.p[0]);
        }
        if (!draws_list()) {
            return nack(ctx, OD_ERR_DRIVE_UNSUPPORTED, body.p[0]);
        }
#if OD_DRIVE_NATIVE
        if (!od_drive_rect_list_take(&tail, &s_rect_list)) {
            return nack(ctx, OD_ERR_DRIVE_BAD_ARGS, body.p[0]);
        }
        list = &s_rect_list;
        err = native_list_check(mode, &rect, list);
        if (err != 0u) {
            return nack(ctx, err, body.p[0]);
        }
#endif
    }

    /* From here the glass may change (drive_begin aborts whatever was running): only END's
     * new_etag names what it shows next, accepted or refused. */
    shown = od_xfer_app_displayed_etag();
    od_xfer_app_set_displayed_etag(0u);
    err = drive_begin(&mode, body.p[2], inline_len, tail, prior_claimed,
                      has_rect ? &rect : NULL, list, &passes, &temp_c, &geom);
    if (err != 0u) {
        /* A native controller asking for the prior it lost: the claim matched and nothing was
         * drawn, so the glass still shows it. Keeping the etag lets the host prove that by
         * claiming it again on the load-state write. */
        if (err == OD_ERR_DRIVE_ETAG_MISMATCH && prior_claimed) {
            od_xfer_app_set_displayed_etag(shown);
        }
        /* TEMP_RANGE names the mode the device would run: the request, or mode 0 when a
         * substitution was refused because the compressed stream was sized for the request. */
        return nack(ctx, err, err == OD_ERR_DRIVE_TEMP_RANGE ? mode : body.p[0]);
    }
    expected = geom.total_bytes * passes + inline_len;
    geom.total_bytes = expected;
    /* The 4-byte uncompressed_size is a START field, not stream data. */
    if (compressed) {
        tail = od_span_drop(tail, 4u);
    }
    if (!od_xfer_adopt_full(&ctx->rp, &geom, expected, compressed, tail, &err)) {
        return nack(ctx, err, body.p[0]);
    }

    r[0] = RESP_ACK;
    r[1] = RESP_DRIVE_WRITE_START;
    r[2] = mode;
    r[3] = passes;
    r[4] = (uint8_t)temp_c;
    (void)od_reply(ctx->r, &ctx->rp, r, sizeof r);
    return OD_CMD_OK;
}

#endif /* OD_CAP_DRIVE_WRITE */
