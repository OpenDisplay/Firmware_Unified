#include "od_odf.h"

#include <string.h>

#include "od_cfg_index.h"
#include "od_config_store.h"

enum {
    IDENTITY_OFFSET = 4,
    IDENTITY_SIZE = OD_CFG_FRAME_IDENTITY_SIZE,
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

bool od_odf_build(const struct DisplayConfig *display, uint32_t digest, od_mut_span_t out)
{
    if (display == NULL || !od_mut_span_valid(out) || out.n < OD_ODF_HEADER_SIZE) {
        return false;
    }

    put_le(&out.p[0], OD_ODF_MAGIC, 4u);
    (void)od_cfg_frame_identity_bytes(display, od_mut_span_make(out.p + IDENTITY_OFFSET, IDENTITY_SIZE));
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
