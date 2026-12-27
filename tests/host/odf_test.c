#include "od_odf.h"

#include <string.h>

#include "od_check.h"
#include "od_config_store.h"
#include "od_hal_nvs.h"

static const uint8_t mono_header[OD_ODF_HEADER_SIZE] = {
    0x4f, 0x44, 0x46, 0x31, 0x20, 0x03, 0xe0, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0xb7, 0x15, 0xe4,
};

static const uint8_t gray4_header[OD_ODF_HEADER_SIZE] = {
    0x4f, 0x44, 0x46, 0x31, 0x90, 0x01, 0x2c, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x27, 0x00, 0x20, 0x4a, 0x02, 0x65,
};

static uint8_t record[OD_CONFIG_STORE_HEADER_SIZE + 3u + 4u + sizeof(struct DisplayPanelHead) + 2u];
static uint32_t record_size;

int od_hal_nvs_init(void) { return OD_HAL_NVS_OK; }

int od_hal_nvs_size(uint32_t *len)
{
    *len = record_size;
    return record_size == 0u ? OD_HAL_NVS_ENOENT : OD_HAL_NVS_OK;
}

int od_hal_nvs_read(uint32_t offset, void *buf, uint32_t len)
{
    if (offset > record_size || len > record_size - offset) {
        return OD_HAL_NVS_E2BIG;
    }
    memcpy(buf, record + offset, len);
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_write(const void *buf, uint32_t len)
{
    if (len > sizeof record) {
        return OD_HAL_NVS_E2BIG;
    }
    memcpy(record, buf, len);
    record_size = len;
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_erase(void)
{
    record_size = 0u;
    return OD_HAL_NVS_OK;
}

static void test_build(void)
{
    struct DisplayConfig display = {
        .pixel_width = 800u, .pixel_height = 480u, .color_scheme = OD_COLOR_SCHEME_MONO,
    };
    static uint8_t frame[48000];
    uint8_t header[OD_ODF_HEADER_SIZE];
    od_mut_span_t out = od_mut_span_make(header, sizeof header);
    od_span_t built = od_mut_span_const(out);

    CASE("worked examples");
    memset(frame, 0xff, sizeof frame);
    uint32_t digest = od_config_store_crc32_update(0u, frame, sizeof frame);
    CHECK(digest == 0xe415b746u);
    CHECK(od_odf_build(&display, digest, out));
    CHECK(memcmp(header, mono_header, sizeof header) == 0);
    CHECK(od_odf_identity_crc(built) == 0x164bab84u);

    display.pixel_width = 400u;
    display.pixel_height = 300u;
    display.color_scheme = OD_COLOR_SCHEME_GRAY4;
    memset(frame, 0, 30000u);
    digest = od_config_store_crc32_update(0u, frame, 30000u);
    CHECK(digest == 0x65024a20u);
    CHECK(od_odf_build(&display, digest, out));
    CHECK(memcmp(header, gray4_header, sizeof header) == 0);
    CHECK(od_odf_identity_crc(built) == 0x056aa9c8u);

    CASE("code map fallbacks");
    display.panel_ic_type = 0x0028u;
    CHECK(od_odf_build(&display, digest, out));
    CHECK(header[18] == 0x1bu);
    CHECK(!od_odf_fits(od_span_make(gray4_header, sizeof gray4_header), 30024u,
                      built, 30000u, NULL));
    display.color_scheme = OD_COLOR_SCHEME_BWRY;
    CHECK(od_odf_build(&display, digest, out));
    CHECK(header[18] == 0xe4u);

    CASE("configured code maps");
    const struct DisplayPanelHead panel = {
        .instance_number = 1u,
        .code_map = {2u, 3u, 0u, 1u},
        .panel_flags = OD_PANEL_FLAG_GRAY4_MAP,
    };
    uint8_t payload[3u + 4u + sizeof panel + 2u] = {
        0u, 0u, 1u, 0u, OD_PKT_DISPLAY_PANEL, sizeof panel, 0u,
    };
    uint8_t workspace[sizeof record];
    memcpy(payload + 7u, &panel, sizeof panel);
    CHECK(od_config_store_save(workspace, sizeof workspace, payload, sizeof payload) ==
          OD_CONFIG_STORE_OK);
    CHECK(od_odf_build(&display, digest, out));
    CHECK(header[18] == 0xe4u);
    display.instance_number = panel.instance_number;
    CHECK(od_odf_build(&display, digest, out));
    CHECK(header[18] == 0x4eu);
    display.color_scheme = OD_COLOR_SCHEME_GRAY4;
    CHECK(od_odf_build(&display, digest, out));
    CHECK(header[18] == 0x4eu);
    CHECK(od_config_store_clear() == OD_CONFIG_STORE_OK);

    CASE("header output bounds");
    CHECK(!od_odf_build(&display, digest, od_mut_span_make(header, sizeof header - 1u)));
    CHECK(!od_odf_build(&display, digest, od_mut_span_make(NULL, sizeof header)));
    CHECK(!od_odf_build(NULL, digest, out));
}

static void test_fits(void)
{
    const od_span_t expected = od_span_make(mono_header, sizeof mono_header);
    uint8_t file_header[OD_ODF_HEADER_SIZE];
    const od_span_t header = od_span_make(file_header, sizeof file_header);
    uint32_t digest = 0u;

    CASE("fits and reports stored digest");
    memcpy(file_header, mono_header, sizeof file_header);
    CHECK(od_odf_fits(header, 48024u, expected, 48000u, &digest));
    CHECK(digest == 0xe415b746u);
    file_header[20] = 0x55u;
    CHECK(od_odf_fits(header, 48024u, expected, 48000u, &digest));
    CHECK(digest == 0xe415b755u);
    CHECK(od_odf_identity_crc(header) == 0x164bab84u);

    CASE("each identity byte is significant");
    for (size_t i = 4u; i <= 18u; ++i) {
        file_header[i] ^= 1u;
        CHECK(!od_odf_fits(header, 48024u, expected, 48000u, &digest));
        file_header[i] ^= 1u;
    }
    CHECK(digest == 0xe415b755u);

    CASE("bad sizes and magic");
    CHECK(!od_odf_fits(header, 48023u, expected, 48000u, NULL));
    CHECK(!od_odf_fits(header, 48025u, expected, 48000u, NULL));
    CHECK(!od_odf_fits(od_span_take(header, 23u), 23u, expected, 48000u, NULL));
    CHECK(!od_odf_fits(od_span_take(header, 23u), 48024u, expected, 48000u, NULL));
    CHECK(!od_odf_fits(header, 48024u, od_span_take(expected, 23u), 48000u, NULL));
    file_header[3] = '2';
    CHECK(!od_odf_fits(header, 48024u, expected, 48000u, NULL));
}

static void test_effective_halves(void)
{
    struct DisplayConfig display = {
        .pixel_width = 1360u, .pixel_height = 480u, .color_scheme = OD_COLOR_SCHEME_BWGBRY,
        .frame_split = OD_FRAME_SPLIT_HALVES,
    };
    uint8_t explicit_header[OD_ODF_HEADER_SIZE];
    uint8_t default_header[OD_ODF_HEADER_SIZE];
    od_mut_span_t explicit = od_mut_span_make(explicit_header, sizeof explicit_header);
    od_mut_span_t defaults = od_mut_span_make(default_header, sizeof default_header);

    CASE("effective HALVES dimensions and reserved byte");
    CHECK(od_odf_build(&display, 0u, defaults));
    display.part_width = 680u;
    display.part_stride = 680u;
    CHECK(od_odf_build(&display, 0u, explicit));
    const uint8_t part_fields[] = {0xa8, 0x02, 0xa8, 0x02};
    CHECK(memcmp(explicit_header + 8u, part_fields, sizeof part_fields) == 0);
    CHECK(od_odf_fits(od_mut_span_const(explicit), 326424u, od_mut_span_const(defaults),
                      326400u, NULL));
    explicit_header[19] = 0xffu;
    CHECK(od_odf_fits(od_mut_span_const(explicit), 326424u, od_mut_span_const(defaults),
                      326400u, NULL));
    CHECK(od_odf_identity_crc(od_mut_span_const(explicit)) ==
          od_odf_identity_crc(od_mut_span_const(defaults)));

    CASE("part dimensions are zero outside HALVES");
    display.frame_split = OD_FRAME_SPLIT_NONE;
    CHECK(od_odf_build(&display, 0u, explicit));
    const uint8_t zeros[4] = {0};
    CHECK(memcmp(explicit_header + 8u, zeros, sizeof zeros) == 0);
}

int main(void)
{
    test_build();
    test_fits();
    test_effective_halves();
    return OD_CHECK_REPORT("odf");
}
