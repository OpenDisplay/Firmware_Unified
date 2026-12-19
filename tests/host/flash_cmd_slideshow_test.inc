#if OD_STORE_SLIDESHOW
#include "od_hal_nvs.h"
#include "od_slideshow_sources.h"

static uint8_t s_slideshow_record[64];
static uint32_t s_slideshow_record_len;
static unsigned s_slideshow_writes;
static bool s_slideshow_read_fail, s_slideshow_write_fail;
#if !OD_STORE_ORDERED_NAV
static bool s_slideshow_busy;
static od_slideshow_status_t s_slideshow_status;
static unsigned s_slideshow_changes, s_slideshow_legacy_erases;
static uint8_t s_slideshow_erased_id;
static od_slideshow_preference_t s_slideshow_previous, s_slideshow_next;
#endif

bool od_sec2_slideshow_authenticator(od_span_t payload, uint8_t out[16])
{
    memset(out, 0, 16u);
    CHECK(payload.n != 0u);
    for (size_t i = 0u; i < payload.n; ++i) {
        out[i % 16u] ^= payload.p[i];
    }
    return true;
}

#if !OD_STORE_ORDERED_NAV
void od_slideshow_sources_app_changed(const od_slideshow_preference_t *previous,
                                      const od_slideshow_preference_t *next)
{
    ++s_slideshow_changes;
    s_slideshow_previous = *previous;
    s_slideshow_next = *next;
}

void od_slideshow_sources_app_erase_legacy(uint8_t id)
{
    ++s_slideshow_legacy_erases;
    s_slideshow_erased_id = id;
}

#endif

uint8_t od_store_inventory_app_cached_snapshot(const od_store_binding_t *binding,
                                                od_store_inventory_snapshot_t *out)
{
    *out = binding->id == 7u ? s_inventory_raw : (od_store_inventory_snapshot_t){0};
#if OD_CAP_STORE_DISPLAY
    if (s_display_fixture && binding->id == 0xFEu) {
        *out = s_inventory_peer;
    }
#endif
    return 0u;
}

int od_hal_nvs_slideshow_read(void *record, uint32_t len)
{
    if (s_slideshow_read_fail) {
        return OD_HAL_NVS_EIO;
    }
    if (s_slideshow_record_len == 0u) {
        return OD_HAL_NVS_ENOENT;
    }
    if (len != s_slideshow_record_len) {
        return OD_HAL_NVS_E2BIG;
    }
    memcpy(record, s_slideshow_record, len);
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_slideshow_write(const void *record, uint32_t len)
{
    ++s_slideshow_writes;
    if (s_slideshow_write_fail || len > sizeof s_slideshow_record) {
        return OD_HAL_NVS_EIO;
    }
    memcpy(s_slideshow_record, record, len);
    s_slideshow_record_len = len;
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_slideshow_erase(void)
{
    s_slideshow_record_len = 0u;
    return OD_HAL_NVS_OK;
}

#if !OD_STORE_ORDERED_NAV
uint8_t od_slideshow_sources_app_snapshot(od_slideshow_status_t *out)
{
    *out = s_slideshow_status;
    return 0u;
}

bool od_slideshow_sources_app_busy(void)
{
    return s_slideshow_busy;
}

static void test_unusable_slideshow_records(od_reply_t rp)
{
    const char configure[] = "\x00\x58\x10\x01\x02\x07\xFE";
    const char info[] = "\x00\x58\x0F";
    const char legacy[] = "\x00\x58\x0F\x00\x00\x00";

    CASE("an unreadable record reports IO and leaves the stored bytes intact");
    STORE_EXCHANGE(configure, configure);
    const unsigned writes = s_slideshow_writes;
    s_slideshow_read_fail = true;
    STORE_EXCHANGE(info, "\xFF\x58\x0A\x0F");
    STORE_EXCHANGE(configure, "\xFF\x58\x0A\x10");
    s_slideshow_read_fail = false;
    CHECK(s_slideshow_writes == writes);
    STORE_EXCHANGE(info, "\x00\x58\x0F\x01\x02\x07\xFE\x00");

    CASE("an unsupported preference version defaults to LEGACY until the owner replaces it");
    s_slideshow_record[0] = UINT8_MAX;
    STORE_EXCHANGE(info, legacy);
    CHECK(s_slideshow_record[0] == UINT8_MAX);
    STORE_EXCHANGE(configure, configure);

    CASE("invalid preference syntax defaults to LEGACY until the owner replaces it");
    s_slideshow_record[2] = OD_SLIDESHOW_SOURCE_MAX + 1u;
    STORE_EXCHANGE(info, legacy);
    CHECK(s_slideshow_record[2] == OD_SLIDESHOW_SOURCE_MAX + 1u);
    STORE_EXCHANGE(configure, configure);

    CASE("an unexpected preference record size defaults to LEGACY until the owner replaces it");
    const uint32_t correct_len = s_slideshow_record_len;
    --s_slideshow_record_len;
    STORE_EXCHANGE(info, legacy);
    CHECK(s_slideshow_record_len == correct_len - 1u);
    STORE_EXCHANGE(configure, configure);
    CHECK(s_slideshow_record_len == correct_len && s_slideshow_writes == writes + 3u);
    STORE_EXCHANGE(info, "\x00\x58\x0F\x01\x02\x07\xFE\x00");
}

static void test_slideshow_sources(od_reply_t rp)
{
    const char info[] = "\x00\x58\x0F";
    const char legacy[] = "\x00\x58\x0F\x00\x00\x00";
    const char first[] = "\x00\x58\x10\x01\x03\xFE\x02\x07";
    const char first_info[] = "\x00\x58\x0F\x01\x03\xFE\x02\x07\x00";
    const char reorder[] = "\x00\x58\x10\x01\x03\x07\xFE\x02";
    const char reorder_info[] = "\x00\x58\x0F\x01\x03\x07\xFE\x02\x00";
    const unsigned snapshots = s_inventory_snapshots, opens = s_inventory_opens;
    const unsigned reads = s_inventory_reads, wakes = s_wakes;
    const unsigned programs = s_program_attempts, erases = s_erase_attempts;

    CASE("an upgraded device defaults to the absent legacy SD location");
    CHECK(od_store_registry_legacy(&s_inventory_registry)->id == 2u);
    STORE_EXCHANGE(info, legacy);
    CHECK(s_slideshow_writes == 0u);

    CASE("slideshow CONFIG authenticates before checking shape or registry");
    s_sealed = true;
    expect_store(&rp, false, STORE_FRAME("\x00\x58\x10"), STORE_FRAME("\xFF\x58\x06\x10"));
    expect_store(&rp, false, STORE_FRAME(first), STORE_FRAME("\xFF\x58\x06\x10"));
    s_inventory_claim_mode = true;
    STORE_EXCHANGE("\x00\x58\x10", "\xFF\x58\x06\x10");
    s_inventory_claim_mode = false;
    const od_reply_t lan = { .origin = OD_ORIGIN_LAN_TLS };
    expect_store(&lan, false, STORE_FRAME(first), STORE_FRAME("\xFF\x58\x06\x10"));

    CASE("slideshow CONFIG rejects malformed requests before registry or busy checks");
    s_slideshow_busy = true;
    STORE_EXCHANGE("\x00\x58\x0F\x00", "\xFF\x58\x01\x0F");
    STORE_EXCHANGE("\x00\x58\x10", "\xFF\x58\x01\x10");
    STORE_EXCHANGE("\x00\x58\x10\x02\x00", "\xFF\x58\x01\x10");
    STORE_EXCHANGE("\x00\x58\x10\x00\x01\x07", "\xFF\x58\x01\x10");
    STORE_EXCHANGE("\x00\x58\x10\x01\x00", "\xFF\x58\x01\x10");
    STORE_EXCHANGE("\x00\x58\x10\x01\x02\x07", "\xFF\x58\x01\x10");
    STORE_EXCHANGE("\x00\x58\x10\x01\x01\x07\x02", "\xFF\x58\x01\x10");
    STORE_EXCHANGE("\x00\x58\x10\x01\x02\x07\x07", "\xFF\x58\x01\x10");
    STORE_EXCHANGE("\x00\x58\x10\x01\x01\xFF", "\xFF\x58\x01\x10");
    STORE_EXCHANGE("\x00\x58\x10\x01\x01\x03", "\xFF\x58\x03\x10");
    s_mtu = 27u;
    STORE_EXCHANGE(first, "\xFF\x58\x07\x10");
    s_slideshow_busy = false;
    STORE_EXCHANGE(first, "\xFF\x58\x0D\x10");
    CHECK(s_slideshow_writes == 0u && s_slideshow_changes == 0u);
    STORE_EXCHANGE(info, legacy);
    s_mtu = 28u;

    CASE("opt-in commits, echoes source order and includes absent configured stores");
    STORE_EXCHANGE(first, first);
    CHECK(s_slideshow_writes == 1u && s_slideshow_record_len != 0u);
    CHECK(s_slideshow_changes == 1u && s_slideshow_previous.mode == OD_SLIDESHOW_MODE_LEGACY);
    CHECK(s_slideshow_next.count == 3u && memcmp(s_slideshow_next.ids, &first[5], 3u) == 0);
    STORE_EXCHANGE(info, "\xFF\x58\x0D\x0F");
    s_mtu = 29u;
    STORE_EXCHANGE(info, first_info);
    s_mtu = 247u;
    STORE_EXCHANGE(first, first);
    CHECK(s_slideshow_writes == 1u && s_slideshow_changes == 1u);

    CASE("an interrupted save leaves the previous preference published");
    s_slideshow_write_fail = true;
    STORE_EXCHANGE(reorder, "\xFF\x58\x0A\x10");
    STORE_EXCHANGE(info, first_info);
    CHECK(s_slideshow_changes == 1u);
    s_slideshow_write_fail = false;
    STORE_EXCHANGE(reorder, reorder);
    STORE_EXCHANGE(info, reorder_info);
    CHECK(s_slideshow_writes == 3u && s_slideshow_changes == 2u);

    CASE("capacity refusal follows configured-ID validation and precedes busy");
    static const od_store_binding_t four_locations[] = {
        { .id = 0xFEu, .kind = OD_STORE_KIND_INTERNAL },
        { .id = 7u, .kind = OD_STORE_KIND_SPI_NOR, .chip_select = 4u, .length = 983040u },
        { .id = 2u, .kind = OD_STORE_KIND_SD, .chip_select = 5u },
        { .id = 8u, .kind = OD_STORE_KIND_INTERNAL, .route = 1u, .device = 1u },
    };
    CHECK(od_store_registry_init(&s_inventory_registry, four_locations,
                                 sizeof four_locations / sizeof four_locations[0], 2u));
    s_slideshow_busy = true;
    STORE_EXCHANGE("\x00\x58\x10\x01\x04\x07\xFE\x02\x05", "\xFF\x58\x03\x10");
    STORE_EXCHANGE("\x00\x58\x10\x01\x04\x07\xFE\x02\x08", "\xFF\x58\x09\x10");
    s_slideshow_busy = false;

    CASE("reconfigured registry keeps removed IDs in the preference without renumbering");
    static const od_store_binding_t reconfigured[] = {
        { .id = 7u, .kind = OD_STORE_KIND_SPI_NOR, .chip_select = 4u, .length = 983040u },
        { .id = 0xFEu, .kind = OD_STORE_KIND_INTERNAL },
    };
    CHECK(od_store_registry_init(&s_inventory_registry, reconfigured,
                                 sizeof reconfigured / sizeof reconfigured[0], 0xFEu));
    STORE_EXCHANGE(info, reorder_info);
    STORE_EXCHANGE(reorder, "\xFF\x58\x03\x10");
    CHECK(s_inventory_snapshots == snapshots && s_inventory_opens == opens);
    CHECK(s_inventory_reads == reads && s_wakes == wakes);
    CHECK(s_program_attempts == programs && s_erase_attempts == erases);

    CASE("ordinary config clear and legacy erase-all preserve ordered membership");
    const od_reply_t ble = rp;
    rp = lan;
    s_sealed = false;
    s_claimed = true;
    const od_span_t empty = od_span_make(NULL, 0u);
    EXPECT(od_cmd_app_config_clear, empty, OD_CMD_OK, 0, 0x45, 0, 0);
    STORE_EXCHANGE(info, reorder_info);
    const uint8_t erase_all = FLASH_ERASE_ALL;
    const od_span_t erase_all_body = od_span_make(&erase_all, 1u);
    od_flash_store_mount();
    CHECK(od_flash_store_begin(1u, 8u, 2u, OD_COLOR_SCHEME_MONO, sizeof s_frame));
    EXPECT(od_cmd_app_flash_erase, erase_all_body, OD_CMD_NACK, 0xFF, 0x49);
    CHECK(s_slideshow_legacy_erases == 0u && od_store_storing());
    CHECK(od_store_write(s_frame, sizeof s_frame) && od_flash_store_finish());
    s_fail_erase = 2u * OD_NOR_SECTOR_SIZE;
    EXPECT(od_cmd_app_flash_erase, erase_all_body, OD_CMD_NACK, 0xFF, 0x49);
    CHECK(s_slideshow_legacy_erases == 1u && s_slideshow_erased_id == 0xFEu);
    STORE_EXCHANGE(info, reorder_info);
    s_fail_erase = UINT32_MAX;
    EXPECT(od_cmd_app_flash_erase, erase_all_body, OD_CMD_OK, 0, 0x49, 0xFF);
    CHECK(s_slideshow_legacy_erases == 2u && s_slideshow_erased_id == 0xFEu);
    CHECK(run(od_cmd_app_flash_list, &rp, empty) == OD_CMD_OK);
    CHECK(s_reply[2] != 0u && s_reply_len == 3u + 6u * s_reply[2]);
    for (uint8_t i = 0u; i < s_reply[2]; ++i) {
        CHECK(s_reply[4u + 6u * i] == OD_SLOT_FREE);
    }
    STORE_EXCHANGE(info, reorder_info);
    CHECK(s_slideshow_writes == 3u);

    CASE("the peer's qualified slot remains available after legacy erase-all");
    s_inventory_raw = (od_store_inventory_snapshot_t){
        .proof = 100u, .flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPTED,
        .location = OD_STORE_LOCATION_MODULE, .state = OD_STORE_STATE_AVAILABLE,
        .slot_count = 240u,
    };
    CHECK(send_store(&rp, false, STORE_FRAME("\x00\x58\x02\x07")) == OD_CMD_OK);
    CHECK(s_reply_len == 34u && s_reply[3] == 7u);
    uint8_t peer_ref[OD_STORE_REF_SIZE] = { 7u };
    memcpy(peer_ref + 1u, &s_reply[26], OD_STORE_BINDING_SIZE);
    uint8_t list_peer[] = { 0x00u, 0x58u, 0x03u, [12] = 238u, [13] = 1u };
    memcpy(&list_peer[3], peer_ref, sizeof peer_ref);
    CHECK(send_store(&rp, false, od_span_make(list_peer, sizeof list_peer)) == OD_CMD_OK);
    const uint8_t peer_slot[] = { 238u, OD_SLOT_VALID, 0x40u, 0x30u, 0x20u, 0x10u };
    CHECK(s_reply_len == 14u + sizeof peer_slot &&
          memcmp(&s_reply[14], peer_slot, sizeof peer_slot) == 0);

    CASE("INFO publishes cursor and glass independently with STORE INFO's cached binding");
    const unsigned snapshots_before = s_inventory_snapshots, opens_before = s_inventory_opens;
    s_slideshow_status.cursor = (od_slideshow_ref_t){ .ref = {7u, 237u}, .proof = 100u };
    s_slideshow_status.glass = (od_slideshow_ref_t){
        .ref = {7u, 238u}, .proof = 99u, .role = OD_SLIDESHOW_REF_HEAD,
        .digest = 0x10203040u, .fingerprint = 0x9a8b7c6du,
    };
    uint8_t cursor_info[] = {
        0x00u, 0x58u, 0x0Fu, 0x01u, 0x03u, 0x07u, 0xFEu, 0x02u, OD_SLIDESHOW_STATUS_CURSOR,
        [18] = 237u,
    };
    memcpy(&cursor_info[9], peer_ref, sizeof peer_ref);
    expect_store(&rp, false, STORE_FRAME(info), od_span_make(cursor_info, sizeof cursor_info));
    s_slideshow_status.cursor.proof = 99u;
    s_slideshow_status.glass.proof = 100u;
    uint8_t glass_info[] = {
        0x00u, 0x58u, 0x0Fu, 0x01u, 0x03u, 0x07u, 0xFEu, 0x02u, OD_SLIDESHOW_STATUS_GLASS,
        [18] = 238u, 0x40u, 0x30u, 0x20u, 0x10u, 0x6du, 0x7cu, 0x8bu, 0x9au,
    };
    memcpy(&glass_info[9], peer_ref, sizeof peer_ref);
    expect_store(&rp, false, STORE_FRAME(info), od_span_make(glass_info, sizeof glass_info));
    CHECK(s_inventory_snapshots == snapshots_before && s_inventory_opens == opens_before);

    CASE("the first slideshow INFO on a new SEC2 session issues a fresh store binding");
    rp = ble;
    s_sealed = true;
    ++s_inventory_session_generation;
    CHECK(send_store(&rp, true, STORE_FRAME(info)) == OD_CMD_OK);
    CHECK(s_reply_len == sizeof glass_info + OD_SEC2_D2H_OVERHEAD);
    uint8_t new_ref[OD_STORE_REF_SIZE];
    memcpy(new_ref, &s_reply[OD_SEC2_D2H_OVERHEAD + 9u], sizeof new_ref);
    CHECK(new_ref[0] == peer_ref[0] && memcmp(new_ref, peer_ref, sizeof new_ref) != 0);
    CHECK(s_inventory_snapshots == snapshots_before && s_inventory_opens == opens_before);
    CHECK(send_store(&rp, true, STORE_FRAME("\x00\x58\x02\x07")) == OD_CMD_OK);
    CHECK(memcmp(new_ref + 1u, &s_reply[OD_SEC2_D2H_OVERHEAD + 26u], OD_STORE_BINDING_SIZE) == 0);

    CASE("replacing SEC2 on the same BLE link invalidates the previous slideshow binding");
    memcpy(&list_peer[3], new_ref, sizeof new_ref);
    ++s_inventory_session_generation;
    CHECK(send_store(&rp, true, STORE_FRAME(info)) == OD_CMD_OK);
    CHECK(s_reply_len == sizeof glass_info + OD_SEC2_D2H_OVERHEAD);
    const uint8_t *next_ref = &s_reply[OD_SEC2_D2H_OVERHEAD + 9u];
    CHECK(next_ref[0] == new_ref[0] && memcmp(next_ref, new_ref, sizeof new_ref) != 0);
    expect_store(&rp, true, od_span_make(list_peer, sizeof list_peer),
                 STORE_FRAME("\xFF\x58\x05\x03"));
    memset(&s_slideshow_status, 0, sizeof s_slideshow_status);

    CASE("failed return to LEGACY keeps the ordered preference and playback state");
    const char return_to_legacy[] = "\x00\x58\x10\x00\x00";
    s_slideshow_write_fail = true;
    STORE_EXCHANGE(return_to_legacy, "\xFF\x58\x0A\x10");
    STORE_EXCHANGE(info, reorder_info);
    CHECK(s_slideshow_changes == 2u);
    s_slideshow_write_fail = false;

    CASE("the owner can return to implicit legacy selection");
    STORE_EXCHANGE(return_to_legacy, return_to_legacy);
    STORE_EXCHANGE(info, legacy);
    test_unusable_slideshow_records(rp);
    s_sealed = false;
    s_claimed = false;

    CASE("an unclaimed display does not use the owner's order, and takes one over plaintext BLE");
    const char pair[] = "\x00\x58\x10\x01\x02\xFE\x07";
    const char pair_info[] = "\x00\x58\x0F\x01\x02\xFE\x07\x00";
    STORE_EXCHANGE(info, legacy);
    STORE_EXCHANGE(pair, pair);
    STORE_EXCHANGE(info, pair_info);
    expect_store(&lan, false, STORE_FRAME(return_to_legacy), STORE_FRAME("\xFF\x58\x06\x10"));
    STORE_EXCHANGE(info, pair_info);

    CASE("a claimed display does not use the order set while unclaimed");
    s_claimed = true;
    expect_store(&lan, false, STORE_FRAME(info), STORE_FRAME(legacy));
    s_locked = true;
    expect_store(&lan, false, STORE_FRAME(info), STORE_FRAME(legacy));
    s_locked = s_claimed = false;
    STORE_EXCHANGE(info, pair_info);
    STORE_EXCHANGE(return_to_legacy, return_to_legacy);
    STORE_EXCHANGE(info, legacy);
}
#endif
#else
static void test_slideshow_sources(od_reply_t rp)
{
    CASE("disabled slideshow preserves request syntax and authority refusal precedence");
    STORE_EXCHANGE("\x00\x58\x0F\x00", "\xFF\x58\x01\x0F");
    STORE_EXCHANGE("\x00\x58\x0F", "\xFF\x58\x02\x0F");
    s_sealed = true;
    expect_store(&rp, false, STORE_FRAME("\x00\x58\x10"), STORE_FRAME("\xFF\x58\x06\x10"));
    STORE_EXCHANGE("\x00\x58\x10\x01\x00", "\xFF\x58\x01\x10");
    STORE_EXCHANGE("\x00\x58\x10\x01\x01\x03", "\xFF\x58\x02\x10");
    s_sealed = false;
}
#endif
