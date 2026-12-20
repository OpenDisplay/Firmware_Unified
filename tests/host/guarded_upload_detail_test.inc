/* Diagnostic wire fixtures over production NOR metadata reads. */
#include "od_named_store_diag.h"

static bool detail_snapshot_ready = true;
static bool detail_indexed = true;
static bool detail_staging = true;
static uint8_t detail_reason, detail_arg;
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

#define DETAIL_EXPECT(op, body, sealed, ...)                                               \
    do {                                                                                  \
        const uint8_t expected[] = { __VA_ARGS__ };                                         \
        (void)upload_command(op, &UPLOAD_OWNER, body, sealed);                              \
        CHECK(upload_reply_count == 1u && upload_reply_is(0u, expected, sizeof expected));   \
    } while (0)

static void test_flash_diagnostic_wire(void)
{
    upload_setup(false);
    const od_span_t empty = od_span_make(NULL, 0u);
    const unsigned samples = detail_samples, qualifications = detail_qualifications;
    const unsigned staging = detail_staging_checks, mutations = s_ops;

    CASE("INFO and LIST use the evaluated snapshot without touching NOR or the panel");
    od_imgstore_unmount();
    s_log_n = 0u;
    const uint8_t reasons[][2] = { { 2, 0xE4 }, { 4, 1 }, { 8, 0x7E }, { 2, 0 }, { 2, 0xFF } };
    for (size_t i = 0u; i < sizeof reasons / sizeof reasons[0]; ++i) {
        detail_reason = reasons[i][0];
        detail_arg = reasons[i][1];
        DETAIL_EXPECT(CMD_FLASH_INFO, empty, false, 0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        DETAIL_EXPECT(CMD_FLASH_LIST, empty, false, 0xFF, 0x48);
    }
    CHECK(s_log_n == 0u && s_ops == mutations && detail_samples == samples &&
          detail_qualifications == qualifications && detail_staging_checks == staging);

    CASE("during reevaluation INFO ACKs with inaccessible geometry and LIST is busy");
    detail_snapshot_ready = false;
    CHECK(od_imgstore_mount(&PINS, GEOM, PAYLOAD_MAX));
    s_log_n = 0u;
    DETAIL_EXPECT(CMD_FLASH_INFO, empty, false, 0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    DETAIL_EXPECT(CMD_FLASH_LIST, empty, false, 0xFF, 0x48);
    CHECK(s_log_n == 0u);

    CASE("INFO geometry reflects the newly published snapshot");
    detail_snapshot_ready = true;
    detail_reason = 7u;
    detail_arg = 0u;
    detail_indexed = false;
    DETAIL_EXPECT(CMD_FLASH_INFO, empty, false, 0, 0x47, 1, 7, 0, 0x20, 0, 0, 0, 0, 1, 0);
    CHECK(s_log_n == 0u);
    detail_indexed = true;
    detail_reason = 0u;

    CASE("LIST refuses while an upload is busy or a store transaction is open");
    upload_setup(false);
    upload_busy = true;
    DETAIL_EXPECT(CMD_FLASH_LIST, empty, false, 0xFF, 0x48);
    upload_busy = false;
    CHECK(od_imgstore_begin(0u, 8u, 1u, 0u, 1u, 1u));
    DETAIL_EXPECT(CMD_FLASH_LIST, empty, false, 0xFF, 0x48);
    CHECK(od_imgstore_storing());
    od_imgstore_abort();
    od_imgstore_unmount();
}

#undef DETAIL_EXPECT
