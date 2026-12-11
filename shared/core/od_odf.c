#include "od_odf.h"

#include <string.h>

#include "od_cfg_index.h"
#include "od_config_store.h"

enum {
    IDENTITY_OFFSET = 4,
    IDENTITY_SIZE = 15,
    RESERVED_OFFSET = IDENTITY_OFFSET + IDENTITY_SIZE,
    DIGEST_OFFSET = RESERVED_OFFSET + 1,
};

_Static_assert(DIGEST_OFFSET + 4 == OD_ODF_HEADER_SIZE, "ODF wire header size");

static void put_le(uint8_t *p, uint32_t value, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        p[i] = (uint8_t)(value >> (8u * i));
    }
}

static uint8_t code_map(const struct DisplayConfig *display)
{
    uint8_t map[4] = {0u, 1u, 2u, 3u};

    switch (display->color_scheme) {
    case OD_COLOR_SCHEME_GRAY4:
        od_cfg_gray4_code_map(display->instance_number, display->panel_ic_type, map);
        break;
    case OD_COLOR_SCHEME_BWRY: {
        const int count = od_cfg_index_build();
        for (int i = 0; i < count; ++i) {
            const od_cfg_entry_t *entry = od_cfg_index_entry(i);
            if (entry->type == OD_PKT_DISPLAY_PANEL && entry->instance == display->instance_number) {
                struct DisplayPanelHead head;
                if (od_cfg_read(entry, 0u, (uint8_t *)&head, sizeof head) == sizeof head) {
                    memcpy(map, head.code_map, sizeof map);
                }
                break;
            }
        }
        break;
    }
    default:
        return 0u;
    }

    return (uint8_t)((map[0] & 3u) | ((map[1] & 3u) << 2) |
                     ((map[2] & 3u) << 4) | ((map[3] & 3u) << 6));
}

bool od_odf_build(const struct DisplayConfig *display, uint32_t digest, od_mut_span_t out)
{
    if (display == NULL || !od_mut_span_valid(out) || out.n < OD_ODF_HEADER_SIZE) {
        return false;
    }

    uint16_t width = 0u;
    uint16_t stride = 0u;
    if (display->frame_split == OD_FRAME_SPLIT_HALVES) {
        width = display->part_width != 0u ? display->part_width : display->pixel_width / 2u;
        stride = display->part_stride != 0u ? display->part_stride : width;
    }

    put_le(&out.p[0], OD_ODF_MAGIC, 4u);
    put_le(&out.p[4], display->pixel_width, 2u);
    put_le(&out.p[6], display->pixel_height, 2u);
    put_le(&out.p[8], width, 2u);
    put_le(&out.p[10], stride, 2u);
    out.p[12] = display->color_scheme;
    out.p[13] = display->frame_split;
    out.p[14] = display->frame_scan;
    out.p[15] = display->plane_invert;
    out.p[16] = display->pixel_pack;
    out.p[17] = display->row_order;
    out.p[18] = code_map(display);
    out.p[RESERVED_OFFSET] = 0u;
    put_le(&out.p[DIGEST_OFFSET], digest, 4u);
    return true;
}

bool od_odf_fits(od_span_t header, uint64_t file_size, od_span_t expected,
                 uint32_t frame_size, uint32_t *digest)
{
    if (file_size != (uint64_t)OD_ODF_HEADER_SIZE + frame_size ||
        !od_span_has(header, OD_ODF_HEADER_SIZE) || !od_span_has(expected, OD_ODF_HEADER_SIZE) ||
        memcmp(header.p, expected.p, RESERVED_OFFSET) != 0) {
        return false;
    }
    if (digest != NULL) {
        const uint8_t *p = &header.p[DIGEST_OFFSET];
        *digest = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                  ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    return true;
}

uint32_t od_odf_identity_crc(od_span_t header)
{
    if (!od_span_has(header, OD_ODF_HEADER_SIZE)) {
        return 0u;
    }
    return od_config_store_crc32_update(0u, &header.p[IDENTITY_OFFSET], IDENTITY_SIZE);
}
