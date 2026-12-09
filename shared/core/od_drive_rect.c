/* CMD_DRIVE_WRITE_START RECT: the mode's tail flags and the rectangle's stream geometry, shared by
 * the shared handler (od_cmd_drive.c) and BG22's own (targets/efr32bg22-slc/od_display_drive.cpp).
 * Built where a rectangle can be drawn: a WINDOW step, or a built-in controller. */
#include "od_drive_rect.h"

#include "od_cfg_index.h"
#include "od_drive_app.h"
#include "od_epd.h"
#include "opendisplay_structs.h"

#include <stddef.h>

#if OD_EPD_WITH_WINDOW || OD_DRIVE_NATIVE

#define MODE_OFF_SEQLEN 35u
#define MODE_HEAD       37u
OD_STATIC_ASSERT(sizeof(struct DisplayModeHead) == MODE_HEAD, "0xAE head size");
OD_STATIC_ASSERT(offsetof(struct DisplayModeHead, seq_len) == MODE_OFF_SEQLEN, "0xAE seq_len");

od_drive_mode_ext_t od_drive_mode_ext(uint8_t instance, uint8_t mode)
{
    for (int i = 0; i < od_cfg_index_count(); i++) {
        const od_cfg_entry_t *e = od_cfg_index_entry(i);
        uint8_t h[MODE_HEAD];
        uint8_t t[OD_DRIVE_MODE_EXT_OFF_ALIGN + 1u];
        uint32_t off;
        uint32_t n;

        if (e == NULL || e->type != OD_PKT_DISPLAY_MODE || e->instance != instance ||
            e->sub != mode) {
            continue;
        }
        if (e->len < MODE_HEAD || od_cfg_read(e, 0u, h, sizeof h) != sizeof h) {
            break;
        }
        /* The tail follows the stored sequence, compressed or not. */
        off = MODE_HEAD + (((uint32_t)h[MODE_OFF_SEQLEN] | ((uint32_t)h[MODE_OFF_SEQLEN + 1u] << 8)) &
                           OD_MODE_SEQ_LEN_MASK);
        if (off >= e->len) {
            break;
        }
        n = e->len - off;
        if (n > sizeof t) {
            n = sizeof t;
        }
        if (od_cfg_read(e, (uint16_t)off, t, (uint16_t)n) != n) {
            break;
        }
        return od_drive_mode_ext_parse(t, (uint16_t)n);
    }
    return od_drive_mode_ext_parse(NULL, 0u);
}

uint8_t od_drive_rect_geometry(const struct DisplayConfig *d, uint8_t scheme,
                               const od_drive_rect_t *r, const od_drive_mode_ext_t *x,
                               bool old_plane, od_color_geometry_t *g)
{
    if (r->w == 0u || r->h == 0u) {
        return OD_ERR_DRIVE_BAD_ARGS;
    }
    if ((x->flags & (OD_DRIVE_MODE_FLAG_AREA | OD_DRIVE_MODE_FLAG_FAST)) == 0u ||
        !od_color_layout_is_linear(d) ||
        od_color_direct_geometry(scheme, r->w, r->h, g) != OD_COLOR_OK ||
        g->bits_per_pixel == 0u || g->bits_per_pixel > 8u) {
        return OD_ERR_DRIVE_UNSUPPORTED;
    }
    if (!od_drive_rect_fits(r, x, d->pixel_width, d->pixel_height,
                            (uint8_t)(8u / g->bits_per_pixel))) {
        return OD_ERR_DRIVE_BAD_ARGS;
    }
    if (old_plane) {
        if (g->part_count != 1u || g->part_bytes[0] > UINT32_MAX / 2u) {
            return OD_ERR_DRIVE_UNSUPPORTED;
        }
        g->layout = OD_COLOR_LAYOUT_CONTROLLER_PLANES;
        g->part_count = 2u;
        g->part_width[1] = g->part_width[0];
        g->row_bytes[1] = g->row_bytes[0];
        g->part_bytes[1] = g->part_bytes[0];
        g->total_bytes = g->part_bytes[0] * 2u;
    }
    return 0u;
}

#if OD_DRIVE_NATIVE
uint8_t od_drive_rect_list_bytes(uint8_t scheme, const od_drive_rect_t *bbox,
                                 const od_drive_rect_list_t *l, const od_drive_mode_ext_t *x,
                                 uint32_t *bytes)
{
    uint32_t sum = 0u;

    for (uint8_t i = 0u; i < l->count; i++) {
        const od_drive_rect_t *r = &l->r[i];
        od_drive_rect_t in;
        od_color_geometry_t g;

        if (r->x < bbox->x || r->y < bbox->y) {
            return OD_ERR_DRIVE_BAD_ARGS;
        }
        /* Placed in the box: the box's own x is aligned, so alignment is unchanged. */
        in.x = (uint16_t)(r->x - bbox->x);
        in.y = (uint16_t)(r->y - bbox->y);
        in.w = r->w;
        in.h = r->h;
        if (in.w == 0u || in.h == 0u ||
            od_color_direct_geometry(scheme, in.w, in.h, &g) != OD_COLOR_OK ||
            g.bits_per_pixel == 0u || g.bits_per_pixel > 8u) {
            return OD_ERR_DRIVE_BAD_ARGS;
        }
        if (!od_drive_rect_fits(&in, x, bbox->w, bbox->h, (uint8_t)(8u / g.bits_per_pixel))) {
            return OD_ERR_DRIVE_BAD_ARGS;
        }
        sum += g.total_bytes;
    }
    *bytes = sum;
    return 0u;
}
#endif

#endif
