#include "od_ble_claim_epd.h"
#include "od_config_store.h"
#include "od_cfg_index.h"
#include "od_color.h"

#include <string.h>

static struct {
    const struct od_config *cfg;
    struct od_boot_bufs bufs;
    od_epd_t *epd;
    enum od_bc_panel_job job;
    uint32_t code;
    od_frame_walk_t walk;
    od_color_geometry_t geometry;
    uint32_t sent;
    unsigned pitch;
    uint8_t plane, codes[4];
    uint64_t drain_until;
    uint32_t drain_ms;
} draw;

static bool plane_begin(const struct DisplayConfig *d, const struct od_boot_bufs *bufs,
                        unsigned pitch, uint8_t plane, od_frame_walk_t *walk)
{
    od_color_frame_layout_t layout;
    if (od_color_frame_layout(d, d->color_scheme, &layout) != OD_COLOR_OK) return false;
    const bool gray = d->color_scheme == OD_COLOR_SCHEME_GRAY4;
    unsigned used = pitch + (gray ? (d->pixel_width + 7u) / 8u : 0);
    uint8_t white = gray || plane ? 0 : bufs->row[0] >> (8 - layout.bits_per_pixel);
    return used <= bufs->row_len &&
        od_frame_walk_init(walk, &layout, d->pixel_width, d->pixel_height, white,
                           (layout.plane_invert >> plane) & 1, bufs->row + used,
                           bufs->row_len - used);
}

static unsigned clear_row(const struct od_config *cfg, const struct od_boot_bufs *bufs)
{
#if OD_CLAIM_TARGET_ROW
    (void)bufs;
    return od_claim_app_row(&cfg->displays[0], OD_BC_CLEAR, 0, 0, 0, NULL);
#else
    return od_boot_claim_row(cfg, OD_BC_CLEAR, 0, 0, bufs);
#endif
}

static bool inspect(struct od_bc_snapshot *s, struct od_boot_bufs *bufs,
                    const struct od_config **cfg, od_epd_t **epd, uint32_t *drain_ms)
{
    bool busy = false, native = false;
    *cfg = od_claim_app_screen(bufs, &busy, &native);
    s->busy |= busy;
    s->configured = *cfg && (*cfg)->display_count;
    if (s->busy || !s->configured) return false;
    const struct DisplayConfig *d = &(*cfg)->displays[0];
    unsigned pitch = clear_row(*cfg, bufs);
    if (!pitch) return false;
    if (native) return od_color_layout_is_linear(d) && !d->plane_invert;
    od_frame_walk_t walk;
    if (!plane_begin(d, bufs, pitch, 0, &walk)) return false;
    *epd = od_claim_app_select(d);
    if (!*epd) return false;
    const od_panel_desc_t *desc = (*epd)->desc;
    const od_epd_mode_t *mode = &(*epd)->active;
    uint32_t waits, drain;
    /* Two complete passes must fit for clear/code and restore/retry.
     * Reject impossible fixed waits before debit. Target qualification must
     * still cover bus, scheduler, BUSY, and worker latency within the cap. */
    if (!od_epd_async_timing(*epd, &waits, &drain) ||
        2 * waits + drain >= 60000 || (!desc->busy_usable && !drain)) return false;
    if (drain_ms) *drain_ms = drain;
    return (!desc->busy_usable || d->busy_pin != 0xff) &&
           desc->width == d->pixel_width && desc->height == d->pixel_height &&
           desc->colour_scheme == d->color_scheme && mode->passes == 1 &&
           (mode->color_scheme == 0xff || mode->color_scheme == d->color_scheme) &&
           od_epd_check_pass(*epd, 0) == OD_EPD_RC_OK;
}

void od_claim_app_panel_snapshot(struct od_bc_snapshot *s)
{
    struct od_boot_bufs bufs;
    const struct od_config *cfg;
    od_epd_t *epd;
    if (draw.epd) s->busy = true;
    s->drawable = inspect(s, &bufs, &cfg, &epd, NULL);
    s->config_id = od_config_store_generation();
}

od_epd_t *od_claim_epd_prepare(enum od_bc_panel_job job, uint32_t code)
{
    struct od_bc_snapshot s = {0};
    if (draw.epd) return NULL;
    if (!inspect(&s, &draw.bufs, &draw.cfg, &draw.epd, &draw.drain_ms) || !draw.epd) {
        draw.epd = NULL;
        return NULL;
    }
    const struct DisplayConfig *d = &draw.cfg->displays[0];
    draw.pitch = clear_row(draw.cfg, &draw.bufs);
    if (od_color_display_geometry(d, d->color_scheme, &draw.geometry) != OD_COLOR_OK ||
        !plane_begin(d, &draw.bufs, draw.pitch, 0, &draw.walk)) {
        draw.epd = NULL;
        return NULL;
    }
    if (d->color_scheme == OD_COLOR_SCHEME_GRAY4)
        od_cfg_gray4_code_map(d->instance_number, d->panel_ic_type, draw.codes);
    od_claim_app_screen_lock(true);
    if (!od_claim_app_power_up(&draw.cfg->displays[0])) {
        od_claim_app_screen_lock(false);
        draw.epd = NULL;
        return NULL;
    }
    od_config_store_hold_writes(true);
    draw.job = job;
    draw.code = code;
    return draw.epd;
}

static int emit(void *ctx, uint16_t y, uint8_t part, const uint8_t *p, uint16_t n)
{
    (void)ctx;
    (void)y;
    (void)part;
    if (n > draw.geometry.part_bytes[draw.plane] - draw.sent ||
        od_epd_write_image_chunk(draw.epd, p, n) != OD_EPD_RC_OK) return -1;
    draw.sent += n;
    return 0;
}

enum od_claim_chunk od_claim_epd_emit(od_epd_t *epd, uint8_t pass)
{
    uint16_t y, x0, x1;
    if (pass || epd != draw.epd) return OD_CLAIM_IO_ERROR;
    const struct DisplayConfig *d = &draw.cfg->displays[0];
    uint8_t *row = draw.bufs.row;
    if (od_frame_walk_next(&draw.walk, &y, &x0, &x1)) {
#if OD_CLAIM_TARGET_ROW
        if (od_claim_app_row(d, draw.job, draw.code, y, draw.plane, draw.codes) != draw.pitch)
            return OD_CLAIM_IO_ERROR;
        if (d->color_scheme == OD_COLOR_SCHEME_GRAY4) row += draw.pitch;
#else
        if (!od_boot_claim_row(draw.cfg, draw.job, draw.code, y, &draw.bufs))
            return OD_CLAIM_IO_ERROR;
        if (d->color_scheme == OD_COLOR_SCHEME_GRAY4) {
            uint8_t *bits = row + draw.pitch;
            memset(bits, 0, (d->pixel_width + 7u) / 8u);
            for (unsigned x = x0; x < x1; ++x) {
                unsigned level = (row[x / 4] >> (6 - (x % 4) * 2)) & 3;
                if ((draw.codes[level] >> draw.plane) & 1) bits[x / 8] |= 0x80 >> (x % 8);
            }
            row = bits;
        } else if (draw.plane && draw.geometry.layout == OD_COLOR_LAYOUT_CONTROLLER_PLANES) {
            memset(row, 0, draw.pitch);
        }
#endif
        if (!od_frame_walk_emit(&draw.walk, row, emit, NULL)) return OD_CLAIM_IO_ERROR;
    } else if (!od_frame_walk_finish(&draw.walk, emit, NULL) ||
               draw.sent != draw.geometry.part_bytes[draw.plane]) {
        return OD_CLAIM_IO_ERROR;
    }
    if (draw.sent < draw.geometry.part_bytes[draw.plane]) return OD_CLAIM_MORE;
    if (++draw.plane == draw.geometry.part_count) return OD_CLAIM_END_PASS;
    draw.sent = 0;
    if (draw.geometry.layout == OD_COLOR_LAYOUT_CONTROLLER_PLANES &&
        !plane_begin(d, &draw.bufs, draw.pitch, draw.plane, &draw.walk)) return OD_CLAIM_IO_ERROR;
    return OD_CLAIM_NEXT_PLANE;
}

bool od_claim_epd_retired(bool aborting, uint64_t deadline, bool *ok, uint64_t *completed)
{
    od_epd_t *e = draw.epd;
    if (!e) return false;
    /* Writes are synchronous. Deselect before polling or resetting, including
     * on boards whose panel supply cannot be switched independently. */
    if (!od_epd_async_release_cs()) aborting = true;
    if (od_epd_is_busy(e)) {
        uint64_t now = od_claim_app_now_ms();
        /* Leave room for reset and the first redraw within the one-second
         * cancellation budget. A stuck input cannot certify completion. */
        if (aborting && !draw.drain_until) draw.drain_until = now + 500;
        if (now < deadline && (!aborting || now < draw.drain_until)) return false;
        e->io->reset(10);
        aborting = true;
    }
    if (aborting && !e->desc->busy_usable && e->io_started) {
        uint64_t now = od_claim_app_now_ms();
        if (!draw.drain_until) draw.drain_until = now + draw.drain_ms;
        if (now < draw.drain_until) return false;
    }
    *completed = od_claim_app_now_ms();
    *ok = !aborting && !e->bus_faulted && !(e->io->faulted && e->io->faulted());
    od_claim_app_power_down();
    memset(draw.bufs.row, 0, draw.bufs.row_len);
    od_claim_app_screen_lock(false);
    od_config_store_hold_writes(false);
    memset(&draw, 0, sizeof draw);
    return true;
}
