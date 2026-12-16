#include "od_hal_nvs.h"
#include "od_slideshow_sources.h"
#include "od_store_inventory_app.h"

static uint8_t g_slideshow_record[64];
static uint32_t g_slideshow_len;
static unsigned g_slideshow_resets;
static bool g_slideshow_read_fails, g_slideshow_erase_fails;

int od_hal_nvs_slideshow_read(void *out, uint32_t len)
{
    if (g_slideshow_read_fails) {
        return OD_HAL_NVS_EIO;
    }
    if (g_slideshow_len == 0u) {
        return OD_HAL_NVS_ENOENT;
    }
    if (g_slideshow_len != len) {
        return OD_HAL_NVS_E2BIG;
    }
    memcpy(out, g_slideshow_record, len);
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_slideshow_write(const void *record, uint32_t len)
{
    if (len > sizeof g_slideshow_record) {
        return OD_HAL_NVS_E2BIG;
    }
    memcpy(g_slideshow_record, record, len);
    g_slideshow_len = len;
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_slideshow_erase(void)
{
    if (g_slideshow_erase_fails) {
        return OD_HAL_NVS_EIO;
    }
    g_slideshow_len = 0u;
    return OD_HAL_NVS_OK;
}

void od_store_inventory_invalidate_bindings(void) {}

od_cmd_result_t od_cmd_store(const od_cmd_ctx_t *ctx, od_span_t body)
{
    (void)ctx;
    (void)body;
    CHECK(false);
    return OD_CMD_NACK;
}

void od_slideshow_sources_app_changed(const od_slideshow_preference_t *previous,
                                      const od_slideshow_preference_t *next)
{
    (void)previous;
    if (next->mode == OD_SLIDESHOW_MODE_LEGACY) ++g_slideshow_resets;
}


static const od_slideshow_preference_t ordered = {
    .mode = OD_SLIDESHOW_MODE_ORDERED, .count = 2u, .ids = { 7u, 2u },
};

static void expect_preference(const od_slideshow_preference_t *expected)
{
    od_slideshow_preference_t current;
    CHECK(od_slideshow_sources_get(&current) == 0u);
    CHECK(current.mode == expected->mode && current.count == expected->count &&
          memcmp(current.ids, expected->ids, expected->count) == 0);
}

static void test_slideshow_rotation_with_unusable_record(void)
{
    CASE("rotation leaves an unsupported preference record intact");
    setup(true);
    CHECK(od_slideshow_sources_set(&ordered) == 0u);
    g_slideshow_record[0] = UINT8_MAX;

    uint8_t reply[256], confirm[17], context[24], confirmation_key[16];
    uint16_t reply_len;
    CHECK(sec2c_auth(&C, &BLE) == 0);
    const uint8_t rotate = OD_SEC2_KEY_ROTATE;
    CHECK(send_sealed(CMD_SEC_KEY, &rotate, 1u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, reply, &reply_len) && reply_len == 19u && reply[0] == RESP_ACK);
    uint8_t next_key[16];
    memcpy(next_key, &reply[3], sizeof next_key);
    memcpy(context, UID, 8u);
    memcpy(&context[8], C.sid, 16u);
    sec2c_kdf(next_key, "OD2/k-conf", UID, 8u, confirmation_key);
    confirm[0] = OD_SEC2_KEY_ROTATE_CONFIRM;
    sec2c_kdf(confirmation_key, "OD2/rotate-c", context, sizeof context, &confirm[1]);

    CASE("rotation refuses a genuine preference storage read failure");
    g_slideshow_read_fails = true;
    CHECK(send_sealed(CMD_SEC_KEY, confirm, sizeof confirm) == 1u);
    CHECK(sec2c_open(&C, f0, n0, reply, &reply_len) && reply_len == 4u &&
          reply[3] == OD_SEC_ERR_STORAGE_ERROR);
    g_slideshow_read_fails = false;

    CASE("rotation can proceed with a preference from an unsupported version");
    CHECK(send_sealed(CMD_SEC_KEY, &rotate, 1u) == 1u);
    CHECK(sec2c_open(&C, f0, n0, reply, &reply_len) && reply_len == 19u && reply[0] == RESP_ACK);
    memcpy(next_key, &reply[3], sizeof next_key);
    sec2c_kdf(next_key, "OD2/k-conf", UID, 8u, confirmation_key);
    sec2c_kdf(confirmation_key, "OD2/rotate-c", context, sizeof context, &confirm[1]);
    CHECK(send_sealed(CMD_SEC_KEY, confirm, sizeof confirm) == 1u);
    CHECK(sec2c_open(&C, f0, n0, reply, &reply_len) && reply_len == 3u && reply[0] == RESP_ACK);
    CHECK(g_slideshow_record[0] == UINT8_MAX);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    const od_slideshow_preference_t legacy = { .mode = OD_SLIDESHOW_MODE_LEGACY };
    expect_preference(&legacy);
    CHECK(od_slideshow_sources_clear());
}

static void test_slideshow_reboot(void)
{
    const od_slideshow_preference_t legacy = { .mode = OD_SLIDESHOW_MODE_LEGACY };

    CASE("slideshow preference survives reboot under the same claim");
    setup(true);
    expect_preference(&legacy);
    CHECK(od_slideshow_sources_set(&ordered) == 0u);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    expect_preference(&ordered);

    CASE("unclaim with a failed preference erase still scrubs the claim and keeps images");
    CHECK(sec2c_auth(&C, &BLE) == 0);
    const unsigned image_erases = g_image_erases;
    const uint8_t unclaim[] = { OD_SEC2_KEY_UNCLAIM, 0xA5u, 0x5Au };
    uint8_t reply[256];
    uint16_t reply_len;
    g_slideshow_erase_fails = true;
    CHECK(send_sealed(CMD_SEC_KEY, unclaim, sizeof unclaim) == 1u);
    CHECK(sec2c_open(&C, f0, n0, reply, &reply_len) && reply_len == 3u && reply[0] == RESP_ACK);
    CHECK(od_sec2_state() == OD_SEC2_UNCLAIMED && !g_secret[0].present);
    CHECK(g_slideshow_len != 0u && g_image_erases == image_erases);
    expect_preference(&legacy);
    g_slideshow_erase_fails = false;

    CASE("a different claim with the same generation cannot restore the surviving record");
    setup(true);
    struct od_sec2_key_rec key;
    CHECK(od_sec2_os2k_decode(g_secret[0].data, &key));
    const struct od_sec2_key_rec original = key;
    key.key[0] ^= 0x80u;
    od_sec2_os2k_encode(&key, g_secret[0].data);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    expect_preference(&legacy);

    CASE("the same key bytes in a later generation cannot restore the surviving record");
    key = original;
    ++key.gen;
    od_sec2_os2k_encode(&key, g_secret[0].data);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    expect_preference(&legacy);
    CHECK(od_slideshow_sources_clear());
}
