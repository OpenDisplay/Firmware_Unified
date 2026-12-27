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

static unsigned g_store_invalidations;
void od_store_inventory_invalidate_bindings(void) { ++g_store_invalidations; }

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
    expect_preference(&ordered);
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

/* An unclaimed display holding an order set over plaintext BLE. */
static void setup_unowned_order(void)
{
    g_slideshow_erase_fails = false;
    setup(false);
    g_app_sec = NULL;
    CHECK(od_slideshow_sources_clear());
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
    CHECK(od_slideshow_sources_set(&ordered) == 0u);
    expect_preference(&ordered);
    g_slideshow_resets = g_store_invalidations = 0u;
}

static void claim_display(void)
{
    struct od_sec2_records records;
    od_slideshow_preference_t current;
    CHECK(od_sec2_owner_begin(51u, MASTER, records.key));
    CHECK(g_store_invalidations != 0u);
    CHECK(od_slideshow_sources_get(&current) == OD_ERR_STORE_IO);
    CHECK(od_slideshow_sources_set(&ordered) == OD_ERR_STORE_IO);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_KEY, records.key, sizeof records.key));
    CHECK(od_sec2_owner_read(&records));
    CHECK(od_sec2_owner_settle(51u, &records, NULL, false).durable);
    CHECK(od_sec2_state() == OD_SEC2_CLAIMED);
}

static void unclaim_display(void)
{
    const uint8_t unclaim[] = { OD_SEC2_KEY_UNCLAIM, 0xA5u, 0x5Au };
    uint8_t reply[256];
    uint16_t reply_len;
    CHECK(sec2c_auth(&C, &BLE) == 0);
    CHECK(send_sealed(CMD_SEC_KEY, unclaim, sizeof unclaim) == 1u);
    CHECK(sec2c_open(&C, f0, n0, reply, &reply_len) && reply_len == 3u && reply[0] == RESP_ACK);
    CHECK(od_sec2_state() == OD_SEC2_UNCLAIMED);
}

static void test_slideshow_unclaimed(void)
{
    const od_slideshow_preference_t legacy = { .mode = OD_SLIDESHOW_MODE_LEGACY };
    const od_slideshow_preference_t owners = {
        .mode = OD_SLIDESHOW_MODE_ORDERED, .count = 1u, .ids = { 2u },
    };

    CASE("an order set while unclaimed survives reboot, and a damaged one reads LEGACY");
    setup_unowned_order();
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
    expect_preference(&ordered);
    for (uint32_t i = 0u; i < g_slideshow_len; ++i) {
        g_slideshow_record[i] ^= 1u;
        expect_preference(&legacy);
        g_slideshow_record[i] ^= 1u;
    }
    expect_preference(&ordered);

    CASE("an abandoned claim leaves the unclaimed order in use");
    struct od_sec2_records records;
    CHECK(od_sec2_owner_begin(50u, MASTER, records.key));
    CHECK(od_sec2_owner_read(&records));
    CHECK(od_sec2_owner_settle(50u, &records, NULL, false).known);
    CHECK(od_sec2_state() == OD_SEC2_UNCLAIMED && g_slideshow_resets == 0u);
    expect_preference(&ordered);

    CASE("a claim expires plaintext grants and returns navigation to LEGACY until the owner sets one");
    claim_display();
    CHECK(g_slideshow_resets == 1u && g_slideshow_len != 0u);
    expect_preference(&legacy);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    expect_preference(&legacy);

    CASE("an unclaim whose erase fails does not bring back the order from before the claim");
    g_slideshow_erase_fails = true;
    unclaim_display();
    CHECK(g_slideshow_len != 0u);
    expect_preference(&legacy);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
    expect_preference(&legacy);

    CASE("nor does it leave the owner's order in use");
    setup_unowned_order();
    claim_display();
    CHECK(od_slideshow_sources_set(&owners) == 0u);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    expect_preference(&owners);
    g_slideshow_erase_fails = true;
    unclaim_display();
    CHECK(g_slideshow_len != 0u);
    expect_preference(&legacy);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
    expect_preference(&legacy);

    CASE("nor does a rotation that failed at the key write, whose record names two periods");
    setup_unowned_order();
    claim_display();
    CHECK(od_slideshow_sources_set(&owners) == 0u);
    CHECK(od_slideshow_sources_prepare_rotation(od_sec2_period() ^ 1u));
    expect_preference(&owners);
    g_slideshow_erase_fails = true;
    unclaim_display();
    CHECK(g_slideshow_len != 0u);
    expect_preference(&legacy);

    CASE("a new unclaimed order replaces the surviving record");
    CHECK(od_slideshow_sources_set(&ordered) == 0u);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
    expect_preference(&ordered);

    CASE("a claim found by a storage recheck ends the unclaimed order the same way");
    setup_unowned_order();
    struct od_sec2_state_rec state;
    od_sec2_os2s_get(&state, NULL);
    put_os2k(OD_SEC2_ORIGIN_CLAIMED, (uint16_t)(state.key_gen + 1u), MASTER);
    CHECK(od_sec2_owner_read(&records));
    CHECK(od_sec2_owner_refresh(&records, NULL, false));
    CHECK(od_sec2_state() == OD_SEC2_CLAIMED);
    CHECK(g_slideshow_resets == 1u && g_store_invalidations != 0u);
    expect_preference(&legacy);
    CHECK(od_slideshow_sources_clear());
}
