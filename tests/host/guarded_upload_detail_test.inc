/* Diagnostic wire fixtures over production NOR metadata reads. */
#include "od_named_store_diag.h"

static bool detail_snapshot_ready = true;
static bool detail_indexed = true;
static bool detail_staging = true;
static uint8_t detail_reason, detail_arg;
static uint16_t detail_mtu = 247u;
static od_named_group_evidence_t detail_evidence;
static od_named_temperature_t detail_temperature;
static unsigned detail_samples, detail_qualifications, detail_staging_checks;

bool od_named_app_store_snapshot(od_named_store_snapshot_t *out)
{
    if (!detail_snapshot_ready) {
        return false;
    }
    *out = (od_named_store_snapshot_t){
        .info = *od_imgstore_status(),
        .reason = detail_reason,
        .arg = detail_arg,
        .indexed = detail_indexed,
    };
    return true;
}

bool od_named_app_group_evidence(const od_imgstore_group_t *group, od_named_group_evidence_t *out)
{
    CHECK(group->mode != 0u);
    ++detail_qualifications;
    *out = detail_evidence;
#if OD_CAP_SLOT_HINTS
    out->payload_failed |= od_slot_hint_contains(group->head, group->digest, group->key);
#endif
    return true;
}

od_named_temperature_t od_named_app_sample_temperature(void)
{
    ++detail_samples;
    return detail_temperature;
}

bool od_named_app_group_staging(const od_imgstore_group_t *group)
{
    CHECK(group->passes >= 2u);
    ++detail_staging_checks;
    return detail_staging;
}

uint16_t od_named_app_att_mtu(const od_reply_t *owner)
{
    CHECK(owner->origin == OD_ORIGIN_BLE);
    return detail_mtu;
}

#define DETAIL_EXPECT(op, body, sealed, ...)                                               \
    do {                                                                                  \
        const uint8_t expected[] = { __VA_ARGS__ };                                         \
        (void)upload_command(op, &UPLOAD_OWNER, body, sealed);                              \
        CHECK(upload_reply_count == 1u && upload_reply_is(0u, expected, sizeof expected));   \
    } while (0)

static const uint8_t detail_group_headers[][32] = {
    { 0x4F, 0x44, 0x4D, 0x31, 0xFC, 0x0A, 0x03, 0x00, 0xA8, 0, 0x80, 0x01, 0, 0x3F, 0, 0,
      0x0C, 0xDA, 0x8D, 0x35, 0xFC, 0xD9, 0x02, 0x9A, 0x02, 0x01, 0, 0, 0xC2, 0x71, 0xBE, 0x9A },
    { 0x4F, 0x44, 0x4D, 0x31, 0xFC, 0x0A, 0x03, 0x01, 0xA8, 0, 0x80, 0x01, 0, 0x3F, 0, 0,
      0x0C, 0xDA, 0x8D, 0x35, 0xFC, 0xD9, 0x02, 0x9A, 0x02, 0x01, 0, 0, 0x5C, 0xF2, 0x64, 0x05 },
    { 0x4F, 0x44, 0x4D, 0x31, 0xFC, 0x0A, 0x03, 0x02, 0xA8, 0, 0x80, 0x01, 0, 0x3F, 0, 0,
      0x0C, 0xDA, 0x8D, 0x35, 0xFC, 0xD9, 0x02, 0x9A, 0x02, 0x01, 0, 0, 0xBF, 0x70, 0x7A, 0x7E },
};

static void detail_setup_fixture(void)
{
    upload_setup(false);
    od_imgstore_unmount();
    sim_power_on(128u * 1024u, 0x11u);
    CHECK(od_imgstore_mount(&PINS, GEOM, 24000u));
    CHECK(od_imgstore_status()->slot_count == 5u);
    for (uint8_t i = 0u; i < 3u; ++i) {
        const uint32_t address = group_slot_address((uint8_t)(2u + i));
        memcpy(s_mem + address, detail_group_headers[i], sizeof detail_group_headers[i]);
        memset(s_mem + address + HDR, (uint8_t)(0x55u * i), 16128u);
    }
    detail_temperature = (od_named_temperature_t){ .source = 0u, .celsius = 26 };
    detail_evidence = (od_named_group_evidence_t){
        .match = OD_NAMED_GROUP_MATCH,
        .restricted = true,
        .glass_min = 18,
        .glass_max = 30,
        .error_low = 1u,
        .error_high = 2u,
    };
}

static void detail_expect_group(uint8_t index, uint8_t state, uint8_t flags, uint8_t status,
                                uint8_t sensor_min, uint8_t sensor_max)
{
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, od_span_make(&index, 1u), false,
                  0, 0x4E, index, state, flags, 2, 1, 3, 0x0A, status, 0x0C, 0xDA, 0x8D, 0x35,
                  0xFC, 0xD9, 0x02, 0x9A, sensor_min, sensor_max);
}

#if OD_CAP_SLOT_HINTS
static void detail_expect_hint_projection(const od_imgstore_group_t *group, uint8_t index,
                                          uint8_t state, uint8_t status)
{
    const uint8_t role = index == group->head ? 1u : 2u;
    uint8_t expected[] = { 0u, 0x4Eu, index, state, role, group->head,
                           group->mode, group->passes, group->scheme, status,
                           0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0x7Fu, 0x7Fu };
    group_put32(expected + 10u, group->digest);
    group_put32(expected + 14u, group->key);
    CHECK(UPLOAD_COMMAND(CMD_FLASH_SLOT_DETAIL, &UPLOAD_OWNER, index) == OD_CMD_OK);
    CHECK(upload_reply_count == 1u && upload_reply_is(0u, expected, sizeof expected));
}

static void test_flash_detail_payload_hint(void)
{
    CASE("confirmed raw corruption projects BAD and leaves the group reserved for explicit recheck");
    upload_setup(false);
    detail_evidence = (od_named_group_evidence_t){ .match = OD_NAMED_GROUP_MATCH };
    const od_imgstore_group_t group = upload_group;
    const uint8_t member = group.head + 1u;
    const uint32_t total = group.passes * group.frame_bytes;
    CHECK(write_group(&group));
    detail_expect_hint_projection(&group, group.head, 0xFCu, 0u);

    const unsigned mutations = s_ops;
    const uint32_t payload = group_slot_address(group.head) + HDR;
    s_mem[payload] ^= 1u;
    uint32_t lease = 0u;
    CHECK(od_imgstore_group_replay_begin(&group, &lease));
    CHECK(!group_scan(lease, NULL, total) && raw_owned);
    CHECK(!od_slot_hint_contains(group.head, group.digest, group.key));
    CHECK(!group_scan(lease, NULL, total) && !raw_owned);
    CHECK(od_slot_hint_contains(group.head, group.digest, group.key));

    CHECK(od_imgstore_group_inspect_playable(group.head, false, NULL) == OD_IMGSTORE_GROUP_BAD);
    od_imgstore_group_t recheck;
    CHECK(od_imgstore_group_inspect_playable(group.head, true, &recheck) == OD_IMGSTORE_GROUP_HEAD &&
          same_group(&group, &recheck));
    CHECK(od_imgstore_group_inspect_playable(member, false, NULL) == OD_IMGSTORE_GROUP_MEMBER);
    detail_expect_hint_projection(&group, group.head, 0u, 1u);
    detail_expect_hint_projection(&group, member, 0xF8u, 1u);
    CHECK(UPLOAD_COMMAND(CMD_FLASH_ERASE, &UPLOAD_OWNER, member) == OD_CMD_NACK);
    UPLOAD_REPLY(0u, 0xFFu, 0x49u);
    CHECK(s_ops == mutations);

    CASE("a guarded overwrite retires the hint even when the stored identity is identical");
    check_arm();
    CHECK(named_start(&UPLOAD_OWNER, false, false) == OD_CMD_OK);
    CHECK(!od_slot_hint_contains(group.head, group.digest, group.key));
    CHECK(upload_all(group_data, total, false));
    CHECK(UPLOAD_COMMAND(CMD_DIRECT_WRITE_END, &UPLOAD_OWNER, 0u) == OD_CMD_OK);
    CHECK(upload_reply_count == 2u);
    UPLOAD_REPLY(0u, 0u, 0x72u);
    UPLOAD_REPLY(1u, 0u, 0x73u);
    CHECK(od_imgstore_group_inspect_playable(group.head, false, NULL) == OD_IMGSTORE_GROUP_HEAD);
    detail_expect_hint_projection(&group, group.head, 0xFCu, 0u);
    detail_expect_hint_projection(&group, member, 0xF8u, 0u);
    check_no_panel();
    detail_evidence = (od_named_group_evidence_t){0};
    od_imgstore_unmount();
}
#endif

static void test_flash_detail_wire(void)
{
    detail_setup_fixture();
    uint8_t index = 2u;
    const od_span_t op = od_span_make(&index, 1u);
    const od_span_t empty = od_span_make(NULL, 0u);
    s_read_start = group_slot_address(2u) + HDR;
    s_read_end = s_read_start + 16128u;
    s_read_bytes = 0u;
    const unsigned mutations = s_ops;
    const unsigned samples = detail_samples, qualifications = detail_qualifications;

    CASE("qualified raw LIST and indexed DETAIL match the canonical wire vectors");
    DETAIL_EXPECT(CMD_FLASH_INFO, empty, false, 0, 0x47, 1, 5, 0, 0x60, 0, 0, 0, 0, 2, 0);
    DETAIL_EXPECT(CMD_FLASH_LIST, op, false, 0, 0x48, 3,
                  2, 0xFC, 0x0C, 0xDA, 0x8D, 0x35, 3, 0xF8, 0, 0, 0, 0, 4, 0xF8, 0, 0, 0, 0);
    CHECK(detail_samples == samples && detail_qualifications == qualifications + 1u);
    detail_expect_group(2, 0xFC, 1, 0, 0x14, 0x1D);
    detail_expect_group(3, 0xF8, 2, 0, 0x14, 0x1D);
    CHECK(detail_samples == samples + 2u && s_read_bytes == 0u && s_ops == mutations);

    CASE("temporary ineligibility preserves metadata, bounds and reservations");
    detail_temperature.celsius = 19;
    detail_expect_group(2, 0xFC, 1, 3, 0x14, 0x1D);
    detail_temperature.source = 1u;
    detail_expect_group(3, 0xF8, 0x42, 4, 0x14, 0x1D);
    detail_temperature = (od_named_temperature_t){ .source = 0u, .celsius = 29 };
    detail_staging = false;
    detail_expect_group(2, 0xFC, 1, 6, 0x14, 0x1D);
    detail_staging = true;
    detail_evidence.match = OD_NAMED_GROUP_PENDING;
    detail_expect_group(2, 0xFC, 1, 5, 0x7F, 0x7F);

    CASE("remembered failure outranks binding and keeps the member reserved");
    detail_evidence.payload_failed = true;
    detail_expect_group(3, 0xF8, 2, 1, 0x7F, 0x7F);
    index = 2u;
    DETAIL_EXPECT(CMD_FLASH_LIST, op, false, 0, 0x48, 3,
                  2, 0, 0, 0, 0, 0, 3, 0xF8, 0, 0, 0, 0, 4, 0xF8, 0, 0, 0, 0);
    detail_evidence.match = OD_NAMED_GROUP_BOUND_MISMATCH;
    detail_expect_group(2, 0, 1, 1, 0x7F, 0x7F);
    detail_evidence.payload_failed = false;
    detail_expect_group(2, 0, 1, 2, 0x7F, 0x7F);
    detail_evidence.match = OD_NAMED_GROUP_NO_POSSIBLE_MATCH;
    detail_evidence.payload_failed = true;
    detail_expect_group(2, 0, 1, 2, 0x7F, 0x7F);
    CHECK(s_read_bytes == 0u && s_ops == mutations && upload_panel_calls == 0u);

    CASE("legacy readers see named space as BAD, and indexed read-only status overrides FREE");
    const uint8_t ordinary[] = { 0xA5, 0x27 };
    CHECK(od_imgstore_begin(1u, 8u, 2u, 0u, 1u, sizeof ordinary));
    CHECK(od_imgstore_write(ordinary, sizeof ordinary) && od_imgstore_finish(NULL));
    detail_reason = 1u;
    detail_temperature.source = 2u;
    index = 0u;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false,
                  0, 0x4E, 0, 0xFF, 0x80, 0, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0x7F, 0x7F);
    index = 1u;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false,
                  0, 0x4E, 1, 0xFC, 0x80, 1, 0, 1, 0, 8, 0x38, 0xEF, 0xA3, 0x37,
                  0, 0, 0, 0, 0x7F, 0x7F);
    index = 3u;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false,
                  0, 0x4E, 3, 0, 0x80, 3, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0x7F, 0x7F);
    index = 2u;
    DETAIL_EXPECT(CMD_FLASH_LIST, op, false, 0, 0x48, 3,
                  2, 0, 0, 0, 0, 0, 3, 0, 0, 0, 0, 0, 4, 0, 0, 0, 0, 0);
    detail_indexed = false;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0xFF, 0x4E);
    index = 0xFFu;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0, 0x4E, 0xFF, 1, 0);
    detail_indexed = true;
    detail_reason = 0u;
    detail_evidence = (od_named_group_evidence_t){0};
    detail_temperature = (od_named_temperature_t){0};
    od_imgstore_unmount();
#if OD_CAP_SLOT_HINTS
    test_flash_detail_payload_hint();
#endif
}

static void test_flash_diagnostic_wire(void)
{
    upload_setup(false);
    uint8_t index = 0xFFu;
    const od_span_t op = od_span_make(&index, 1u);
    const od_span_t empty = od_span_make(NULL, 0u);
    const unsigned samples = detail_samples, qualifications = detail_qualifications;
    const unsigned staging = detail_staging_checks, mutations = s_ops;

    CASE("diagnostics use the evaluated snapshot without touching NOR or the panel");
    od_imgstore_unmount();
    s_log_n = 0u;
    const uint8_t reasons[][2] = { { 2, 0xE4 }, { 4, 1 }, { 8, 0x7E }, { 2, 0 }, { 2, 0xFF } };
    for (size_t i = 0u; i < sizeof reasons / sizeof reasons[0]; ++i) {
        detail_reason = reasons[i][0];
        detail_arg = reasons[i][1];
        DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0, 0x4E, 0xFF, reasons[i][0], reasons[i][1]);
    }
    DETAIL_EXPECT(CMD_FLASH_INFO, empty, false, 0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    DETAIL_EXPECT(CMD_FLASH_LIST, empty, false, 0xFF, 0x48);
    CHECK(s_log_n == 0u && s_ops == mutations && detail_samples == samples &&
          detail_qualifications == qualifications && detail_staging_checks == staging);

    CASE("during reevaluation DETAIL is busy and INFO ACKs with inaccessible geometry");
    detail_snapshot_ready = false;
    CHECK(od_imgstore_mount(&PINS, GEOM, PAYLOAD_MAX));
    s_log_n = 0u;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0xFF, 0x4E);
    DETAIL_EXPECT(CMD_FLASH_INFO, empty, false, 0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    DETAIL_EXPECT(CMD_FLASH_LIST, empty, false, 0xFF, 0x48);
    index = 0u;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0xFF, 0x4E);
    CHECK(s_log_n == 0u);

    CASE("INFO geometry and the diagnostic both reflect the newly published snapshot");
    detail_snapshot_ready = true;
    detail_reason = 7u;
    detail_arg = 0u;
    detail_indexed = false;
    index = 0xFFu;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0, 0x4E, 0xFF, 7, 0);
    DETAIL_EXPECT(CMD_FLASH_INFO, empty, false, 0, 0x47, 1, 7, 0, 0x20, 0, 0, 0, 0, 1, 0);
    CHECK(s_log_n == 0u);
    detail_indexed = true;
    detail_reason = 0u;

    CASE("indexed DETAIL rejects wrong lengths, indexes, read failure and active stores");
    upload_setup(false);
    uint8_t extra[] = { 0xFFu, 0 };
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, empty, false, 0xFF, 0x4E);
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, od_span_make(extra, sizeof extra), false, 0xFF, 0x4E);
    index = 0xF0u;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0xFF, 0x4E);
    index = 0u;
    s_read_error_addr = group_slot_address(index);
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0xFF, 0x4E);
    s_read_error_addr = UINT32_MAX;
    upload_busy = true;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0xFF, 0x4E);
    DETAIL_EXPECT(CMD_FLASH_LIST, empty, false, 0xFF, 0x48);
    index = 0xFFu;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0, 0x4E, 0xFF, 0, 0);
    upload_busy = false;
    index = 0u;
    CHECK(od_imgstore_begin(0u, 8u, 1u, 0u, 1u, 1u));
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0xFF, 0x4E);
    DETAIL_EXPECT(CMD_FLASH_LIST, empty, false, 0xFF, 0x48);
    index = 0xFFu;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0, 0x4E, 0xFF, 0, 0);
    CHECK(od_imgstore_storing());
    od_imgstore_abort();

    CASE("indexed DETAIL requires whole plaintext and sealed frame budgets");
    index = 1u;
    detail_mtu = 22u;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0xFF, 0x4E);
    detail_mtu = 23u;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false,
                  0, 0x4E, 1, 0xFF, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0x7F, 0x7F);
    upload_setup(true);
    const unsigned before_gate = detail_samples;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, false, 0xFF, 0x4E, OD_SEC_NACK_RECORD);
    CHECK(detail_samples == before_gate);
    detail_mtu = 39u;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, true, 0xFF, 0x4E);
    detail_mtu = 40u;
    DETAIL_EXPECT(CMD_FLASH_SLOT_DETAIL, op, true,
                  0, 0x4E, 1, 0xFF, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0x7F, 0x7F);
    detail_mtu = 247u;
    od_imgstore_unmount();
}

#undef DETAIL_EXPECT
