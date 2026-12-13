#include "od_check.h"
#include "od_claim_mode.h"
#include "od_config_store.h"
#include "od_config_tlv.h"
#include "od_hal_crypto.h"
#include "od_hal_nvs.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_store_records.h"

#include <string.h>

enum write_failure {
    NO_FAILURE, CUT_BEFORE_COMMIT, CUT_AFTER_COMMIT, SIZE_AFTER_COMMIT, READBACK_MISMATCH
};

static uint8_t evidence_blob[OD_STORE_RECORD_BYTES];
static uint32_t evidence_len;
static unsigned evidence_writes;
static enum write_failure write_failure;
static bool read_fails;

int od_hal_nvs_store_size(uint32_t *len)
{
    const bool failed = read_fails || write_failure == SIZE_AFTER_COMMIT;
    *len = failed ? 0u : evidence_len;
    return failed ? OD_HAL_NVS_EIO : evidence_len ? OD_HAL_NVS_OK : OD_HAL_NVS_ENOENT;
}

int od_hal_nvs_store_read(uint32_t offset, void *buf, uint32_t len)
{
    if (read_fails) return OD_HAL_NVS_EIO;
    if (evidence_len == 0u) return OD_HAL_NVS_ENOENT;
    if (offset > evidence_len || len > evidence_len - offset) return OD_HAL_NVS_E2BIG;
    memcpy(buf, evidence_blob + offset, len);
    if (write_failure == READBACK_MISMATCH && len != 0u && offset + len == evidence_len) {
        ((uint8_t *)buf)[len - 1u] ^= 1u;
    }
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_store_write(const void *record, uint32_t len)
{
    ++evidence_writes;
    CHECK(len <= sizeof evidence_blob);
    if (len > sizeof evidence_blob || write_failure == CUT_BEFORE_COMMIT) return OD_HAL_NVS_EIO;
    memcpy(evidence_blob, record, len);
    evidence_len = len;
    return write_failure == CUT_AFTER_COMMIT ? OD_HAL_NVS_EIO : OD_HAL_NVS_OK;
}

static void reset_medium(void)
{
    evidence_len = 0u;
    evidence_writes = 0u;
    write_failure = NO_FAILURE;
    read_fails = false;
}

static uint8_t config_blob[OD_CONFIG_STORE_MAX_RECORD];
static uint32_t config_len;

int od_hal_nvs_init(void) { return OD_HAL_NVS_OK; }

int od_hal_nvs_size(uint32_t *len)
{
    *len = config_len;
    return config_len ? OD_HAL_NVS_OK : OD_HAL_NVS_ENOENT;
}

int od_hal_nvs_read(uint32_t offset, void *buf, uint32_t len)
{
    if (config_len == 0u) return OD_HAL_NVS_ENOENT;
    if (offset > config_len || len > config_len - offset) return OD_HAL_NVS_E2BIG;
    memcpy(buf, config_blob + offset, len);
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_write(const void *record, uint32_t len)
{
    if (len > sizeof config_blob) return OD_HAL_NVS_E2BIG;
    memcpy(config_blob, record, len);
    config_len = len;
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_erase(void)
{
    config_len = 0u;
    return OD_HAL_NVS_OK;
}

/* Only the real unclaim scrub runs in this fixture. The other SEC2 and claim entry points
 * share its objects and must resolve when linked with sanitizer instrumentation. */
enum od_hal_crypto_status od_hal_crypto_cmac(const uint8_t key[16], const uint8_t *msg,
                                             uint32_t len, uint8_t out[16])
{
    (void)key;
    (void)msg;
    (void)len;
    (void)out;
    CHECK(false);
    return OD_HAL_CRYPTO_ERROR;
}

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    (void)buf;
    (void)len;
    CHECK(false);
    return OD_HAL_CRYPTO_ERROR;
}

const struct SecurityConfig *od_sec2_app_security(void) { CHECK(false); return NULL; }
enum od_sec2_state od_sec2_state(void) { CHECK(false); return OD_SEC2_UNCLAIMED; }
bool od_sec2_key_is(const uint8_t key[16]) { (void)key; CHECK(false); return false; }
bool od_sec2_legacy_secrets(void) { CHECK(false); return false; }
bool od_sec2_k_v1(uint8_t out[16]) { (void)out; CHECK(false); return false; }
bool od_sec2_k_dev(uint8_t out[16]) { (void)out; CHECK(false); return false; }
void od_claim_mode_status(struct od_sec2_claim_mode *out) { (void)out; CHECK(false); }
void od_claim_mode_event(enum od_sec2_claim_event ev, uint32_t arg)
{
    (void)ev;
    (void)arg;
    CHECK(false);
}

static od_store_evidence_t raw(uint8_t id, uint8_t serial)
{
    return (od_store_evidence_t){
        .capacity = 0x40000u, .start = 0x1000u, .length = 0x10000u, .layout = 0x22464621u,
        .identity = {serial}, .id = id, .backend = OD_STORE_BACKEND_RAW,
        .proven = true, .compatible = true,
    };
}

static od_store_evidence_t card(uint8_t id, uint8_t serial)
{
    return (od_store_evidence_t){
        .capacity = 2ull << 30, .layout = 1u, .identity = {serial},
        .id = id, .backend = OD_STORE_BACKEND_SD, .proven = true, .compatible = true,
    };
}

static od_store_record_report_t report(const od_store_records_t *records)
{
    od_store_record_report_t out = {0};
    CHECK(od_store_records_report(records, &out) == OD_STORE_RECORD_OK);
    return out;
}

static void expect_item(const od_store_records_t *records, uint16_t index,
                        const od_store_evidence_t *media, uint8_t outcome)
{
    const od_store_record_report_t current = report(records);
    od_store_record_item_t item = {0};
    CHECK(od_store_records_report_entry(records, current.epoch, index, &item) == OD_STORE_RECORD_OK);
    CHECK(item.id == media->id);
    CHECK(item.backend == media->backend);
    CHECK(item.outcome == outcome);
}

enum operation { ADOPT, REMEMBER_LEGACY, BEGIN, RECORD, FINISH, RETIRE };

struct update {
    enum operation operation;
    const od_store_evidence_t *media;
    uint16_t index;
    uint8_t outcome;
    bool retry;
};

static od_store_record_result_t update_record(od_store_records_t *records, struct update update)
{
    uint64_t nonce = 0u;
    switch (update.operation) {
    case ADOPT:
        return od_store_records_adopt(records, update.media, &nonce);
    case REMEMBER_LEGACY:
        return od_store_records_remember_legacy(records, update.media);
    case BEGIN:
        return od_store_records_reset_begin(records, update.media, update.media ? 1u : 0u);
    case RECORD:
        return od_store_records_reset_record(records, report(records).epoch, update.index,
                                            update.outcome, update.retry, update.media);
    case FINISH:
        return od_store_records_reset_finish(records, report(records).epoch);
    case RETIRE:
        return od_store_records_retire(records, report(records).epoch, update.index, true, true);
    }
    CHECK(false);
    return OD_STORE_RECORD_IO;
}

/* Exercise loss of power on both sides of the durable update and readback failures after
 * the commit. A failed publication with a complete new record can be recovered by reloading. */
static void atomic_update(od_store_records_t *records, struct update update)
{
    uint8_t before[sizeof evidence_blob];
    const uint32_t before_len = evidence_len;
    memcpy(before, evidence_blob, before_len);

    unsigned writes = evidence_writes;
    CHECK(update_record(records, update) == OD_STORE_RECORD_OK);
    CHECK(evidence_writes == writes + 1u);
    uint8_t after[sizeof evidence_blob];
    const uint32_t after_len = evidence_len;
    memcpy(after, evidence_blob, after_len);

    for (enum write_failure fault = CUT_BEFORE_COMMIT; fault <= READBACK_MISMATCH; ++fault) {
        memcpy(evidence_blob, before, before_len);
        evidence_len = before_len;
        CHECK(od_store_records_load(records) == OD_STORE_RECORD_OK);
        write_failure = fault;
        writes = evidence_writes;
        CHECK(update_record(records, update) == OD_STORE_RECORD_IO);
        CHECK(evidence_writes == writes + 1u);
        const od_store_evidence_t probe = card(1u, 1u);
        CHECK(od_store_records_lookup(records, &probe, NULL) == OD_STORE_RECORD_BLOCKED);

        write_failure = NO_FAILURE;
        memset(records, 0, sizeof *records);
        CHECK(od_store_records_load(records) == OD_STORE_RECORD_OK);
        const bool committed = fault != CUT_BEFORE_COMMIT;
        CHECK(evidence_len == (committed ? after_len : before_len));
        CHECK(memcmp(evidence_blob, committed ? after : before, evidence_len) == 0);
        CHECK(evidence_writes == writes + 1u);
    }
}

static void test_adoption_and_reset(void)
{
    CASE("adoption and reset inventory survive power cuts and a removed socket");
    reset_medium();
    od_store_records_t records = {0};
    const od_store_evidence_t first = raw(14u, 1u);
    const od_store_evidence_t second = card(27u, 2u);
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(report(&records).epoch == 0u);
    CHECK(od_store_records_lookup(&records, &first, NULL) == OD_STORE_RECORD_UNADOPTED);
    atomic_update(&records, (struct update){.operation = ADOPT, .media = &first});
    atomic_update(&records, (struct update){.operation = ADOPT, .media = &second});
    uint64_t first_nonce = 0u, second_nonce = 0u;
    CHECK(od_store_records_lookup(&records, &first, &first_nonce) == OD_STORE_RECORD_ADOPTED);
    CHECK(od_store_records_lookup(&records, &second, &second_nonce) == OD_STORE_RECORD_ADOPTED);
    CHECK(first_nonce != 0u && second_nonce != 0u && first_nonce != second_nonce);
    unsigned writes = evidence_writes;
    CHECK(od_store_records_adopt(&records, &first, &first_nonce) == OD_STORE_RECORD_CONFLICT);
    CHECK(evidence_writes == writes);

    /* No current config or socket list is supplied. Both saved identities still enter reset. */
    atomic_update(&records, (struct update){.operation = BEGIN});
    const od_store_record_report_t begun = report(&records);
    CHECK(begun.epoch != 0u && begun.count == 2u);
    CHECK((begun.flags & OD_STORE_REPORT_IN_PROGRESS) != 0u);
    expect_item(&records, 0u, &first, OD_STORE_RESET_PENDING);
    expect_item(&records, 1u, &second, OD_STORE_RESET_PENDING);

    CASE("absence, unrelated replacements and bounds never imply successful scrub");
    od_store_evidence_t observed = first;
    observed.proven = false;
    writes = evidence_writes;
    CHECK(!od_store_records_reset_matches(&records, begun.epoch, 0u, NULL));
    CHECK(!od_store_records_reset_matches(&records, begun.epoch, 0u, &observed));
    CHECK(od_store_records_reset_record(&records, begun.epoch, 0u, OD_STORE_RESET_VERIFIED,
                                       false, &observed) != OD_STORE_RECORD_OK);
    observed = first;
    observed.identity[0] = 3u;
    CHECK(!od_store_records_reset_matches(&records, begun.epoch, 0u, &observed));
    CHECK(od_store_records_reset_record(&records, begun.epoch, 0u, OD_STORE_RESET_VERIFIED,
                                       false, &observed) != OD_STORE_RECORD_OK);
    observed = first;
    observed.length /= 2u;
    CHECK(!od_store_records_reset_matches(&records, begun.epoch, 0u, &observed));
    CHECK(od_store_records_reset_record(&records, begun.epoch, 0u, OD_STORE_RESET_VERIFIED,
                                       false, &observed) != OD_STORE_RECORD_OK);
    observed = first;
    observed.start *= 2u;
    CHECK(!od_store_records_reset_matches(&records, begun.epoch, 0u, &observed));
    observed = first;
    observed.capacity *= 2u;
    CHECK(!od_store_records_reset_matches(&records, begun.epoch, 0u, &observed));
    CHECK(evidence_writes == writes);

    CASE("missing evidence and interrupted reset remain reportable and quarantined");
    atomic_update(&records, (struct update){.operation = RECORD, .index = 1u,
                                            .outcome = OD_STORE_RESET_ABSENT});
    const od_store_record_report_t updated = report(&records);
    CHECK(updated.epoch != begun.epoch);
    od_store_record_item_t item = {0};
    CHECK(od_store_records_report_entry(&records, begun.epoch, 1u, &item) == OD_STORE_RECORD_STALE);
    CHECK(od_store_records_lookup(&records, &second, NULL) == OD_STORE_RECORD_BLOCKED);
    atomic_update(&records, (struct update){.operation = FINISH});
    const od_store_record_report_t finished = report(&records);
    CHECK(finished.epoch != updated.epoch && finished.count == 2u);
    CHECK(finished.flags == OD_STORE_REPORT_INCOMPLETE);
    expect_item(&records, 0u, &first, OD_STORE_RESET_UNPROVEN);
    expect_item(&records, 1u, &second, OD_STORE_RESET_ABSENT);

    CASE("verified retry re-proves original identity and bounds, and retains incomplete history");
    observed = first;
    observed.id = 43u;
    observed.layout = 0u;
    observed.compatible = false;
    CHECK(od_store_records_lookup(&records, &observed, NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(od_store_records_reset_matches(&records, finished.epoch, 0u, &observed));
    writes = evidence_writes;
    CHECK(od_store_records_reset_record(&records, finished.epoch, 0u, OD_STORE_RESET_VERIFIED,
                                       false, &observed) != OD_STORE_RECORD_OK);
    CHECK(evidence_writes == writes);
    atomic_update(&records, (struct update){.operation = RECORD, .media = &observed, .index = 0u,
                                            .outcome = OD_STORE_RESET_VERIFIED, .retry = true});
    expect_item(&records, 0u, &first, OD_STORE_RESET_VERIFIED_AFTER_INCOMPLETE);
    expect_item(&records, 1u, &second, OD_STORE_RESET_ABSENT);
    CHECK(report(&records).flags == OD_STORE_REPORT_INCOMPLETE);

    atomic_update(&records, (struct update){.operation = RECORD, .media = &second, .index = 1u,
                                            .outcome = OD_STORE_RESET_VERIFIED, .retry = true});
    CHECK(report(&records).flags == 0u);
    atomic_update(&records, (struct update){.operation = BEGIN});
    atomic_update(&records, (struct update){.operation = FINISH});
    CHECK(report(&records).flags == 0u);
    expect_item(&records, 0u, &first, OD_STORE_RESET_VERIFIED_AFTER_INCOMPLETE);
    expect_item(&records, 1u, &second, OD_STORE_RESET_VERIFIED_AFTER_INCOMPLETE);
}

static void test_reboot_during_reset(void)
{
    CASE("reboot leaves pending media blocked until an independently proved retry and finish");
    reset_medium();
    od_store_records_t records = {0};
    const od_store_evidence_t media = raw(14u, 1u);
    const od_store_evidence_t unrelated = raw(20u, 2u);
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_reset_begin(&records, &media, 1u) == OD_STORE_RECORD_OK);
    const uint64_t epoch = report(&records).epoch;

    od_store_records_t rebooted = {0};
    CHECK(od_store_records_load(&rebooted) == OD_STORE_RECORD_OK);
    CHECK(report(&rebooted).epoch == epoch);
    CHECK((report(&rebooted).flags & OD_STORE_REPORT_IN_PROGRESS) != 0u);
    expect_item(&rebooted, 0u, &media, OD_STORE_RESET_PENDING);
    CHECK(od_store_records_lookup(&rebooted, &media, NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(od_store_records_lookup(&rebooted, &unrelated, NULL) == OD_STORE_RECORD_BLOCKED);
    const unsigned writes = evidence_writes;
    CHECK(od_store_records_reset_begin(&rebooted, &media, 1u) == OD_STORE_RECORD_CONFLICT);
    CHECK(od_store_records_reset_record(&rebooted, epoch, 0u, OD_STORE_RESET_VERIFIED,
                                       true, NULL) == OD_STORE_RECORD_UNPROVEN);
    CHECK(evidence_writes == writes);
    CHECK(od_store_records_reset_matches(&rebooted, epoch, 0u, &media));
    CHECK(od_store_records_reset_record(&rebooted, epoch, 0u, OD_STORE_RESET_VERIFIED,
                                       true, &media) == OD_STORE_RECORD_OK);
    expect_item(&rebooted, 0u, &media, OD_STORE_RESET_VERIFIED_AFTER_INCOMPLETE);
    CHECK(od_store_records_reset_finish(&rebooted, report(&rebooted).epoch) == OD_STORE_RECORD_OK);
    CHECK(report(&rebooted).flags == 0u);
    CHECK(od_store_records_lookup(&rebooted, &unrelated, NULL) == OD_STORE_RECORD_UNADOPTED);
    expect_item(&rebooted, 0u, &media, OD_STORE_RESET_VERIFIED_AFTER_INCOMPLETE);
}

static void test_raw_regions(void)
{
    CASE("one raw chip supports adjacent distinct regions with independent evidence");
    reset_medium();
    od_store_records_t records = {0};
    od_store_evidence_t regions[] = {raw(14u, 1u), raw(15u, 1u)};
    regions[1].start = regions[0].start + regions[0].length;
    od_store_evidence_t overlapping = regions[1];
    overlapping.start -= 0x1000u;
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_adopt(&records, &regions[0], NULL) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_lookup(&records, &overlapping, NULL) == OD_STORE_RECORD_BLOCKED);
    const unsigned writes = evidence_writes;
    CHECK(od_store_records_adopt(&records, &overlapping, NULL) == OD_STORE_RECORD_RECOVERY);
    CHECK(evidence_writes == writes);
    CHECK(od_store_records_adopt(&records, &regions[1], NULL) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_lookup(&records, &regions[0], NULL) == OD_STORE_RECORD_ADOPTED);
    CHECK(od_store_records_lookup(&records, &regions[1], NULL) == OD_STORE_RECORD_ADOPTED);

    CASE("reset inventory refuses overlapping regions and duplicate IDs atomically");
    reset_medium();
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    const od_store_evidence_t overlaps[] = {regions[0], overlapping};
    CHECK(od_store_records_reset_begin(&records, overlaps, 2u) == OD_STORE_RECORD_CONFLICT);
    od_store_evidence_t duplicate[] = {regions[0], regions[1]};
    duplicate[1].id = duplicate[0].id;
    CHECK(od_store_records_reset_begin(&records, duplicate, 2u) == OD_STORE_RECORD_CONFLICT);
    CHECK(evidence_writes == 0u);
    CHECK(od_store_records_reset_begin(&records, regions, 2u) == OD_STORE_RECORD_OK);
    CHECK(report(&records).count == 2u);
    expect_item(&records, 0u, &regions[0], OD_STORE_RESET_PENDING);
    expect_item(&records, 1u, &regions[1], OD_STORE_RESET_PENDING);
}

static void test_legacy_inventory(void)
{
    CASE("legacy migration requires live identity, qualified bounds and a checked layout");
    reset_medium();
    od_store_records_t records = {0};
    od_store_evidence_t legacy = {0};
    od_raw_media_t media = {
        .proof = OD_RAW_MEDIA_IDENTIFIED, .board = {1u}, .serial = {2u}, .medium = 1u,
        .capacity = 0x40000u, .start = 0x2000u, .length = 0x18000u, .continuity = 1u,
        .fixed = true,
    };
    od_raw_recovery_result_t inspected = {.status = OD_RAW_MOUNT_WRITABLE};
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
    CHECK(!od_store_records_legacy_raw(&legacy, 4u, &media, inspected, 1u));
    media.proof = OD_RAW_MEDIA_IDENTIFIED;
    media.continuity = 0u;
    CHECK(!od_store_records_legacy_raw(&legacy, 4u, &media, inspected, 1u));
    media.continuity = 1u;
    inspected.status = OD_RAW_FORMAT_REQUIRED;
    CHECK(!od_store_records_legacy_raw(&legacy, 4u, &media, inspected, 1u));
    inspected.status = OD_RAW_MOUNT_WRITABLE;
    inspected.ordinary_only = true;
    CHECK(!od_store_records_legacy_raw(&legacy, 4u, &media, inspected, 1u));
    inspected.ordinary_only = false;
    CHECK(od_store_records_legacy_raw(&legacy, 4u, &media, inspected, 1u));
    CHECK(legacy.capacity == media.capacity && legacy.start == media.start && legacy.length == media.length);
    CHECK(evidence_writes == 0u);

    CASE("a remembered legacy store survives removal without becoming adopted");
    atomic_update(&records, (struct update){.operation = REMEMBER_LEGACY, .media = &legacy});
    CHECK(od_store_records_lookup(&records, &legacy, NULL) == OD_STORE_RECORD_UNADOPTED);

    CASE("changed legacy bounds or layout cannot overwrite remembered evidence");
    const unsigned writes = evidence_writes;
    od_store_evidence_t changed = legacy;
    changed.length /= 2u;
    CHECK(od_store_records_lookup(&records, &changed, NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(od_store_records_remember_legacy(&records, &changed) == OD_STORE_RECORD_RECOVERY);
    changed = legacy;
    ++changed.layout;
    CHECK(od_store_records_lookup(&records, &changed, NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(od_store_records_remember_legacy(&records, &changed) == OD_STORE_RECORD_RECOVERY);
    CHECK(evidence_writes == writes);
    CHECK(od_store_records_lookup(&records, &legacy, NULL) == OD_STORE_RECORD_UNADOPTED);
    atomic_update(&records, (struct update){.operation = BEGIN});
    CHECK(report(&records).count == 1u);
    expect_item(&records, 0u, &legacy, OD_STORE_RESET_PENDING);

    CASE("first reset can migrate an implicit legacy store atomically with intent");
    reset_medium();
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    atomic_update(&records, (struct update){.operation = BEGIN, .media = &legacy});
    CHECK(report(&records).count == 1u);
    expect_item(&records, 0u, &legacy, OD_STORE_RESET_PENDING);
}

static void test_retirement_and_capacity(void)
{
    CASE("full active inventory refuses provisioning and keeps existing media usable");
    reset_medium();
    od_store_records_t records = {0};
    const od_store_evidence_t original = card(9u, 1u);
    const od_store_evidence_t extra = card(17u, 0x80u);
    const od_store_evidence_t replacement = card(9u, 0x80u);
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_adopt(&records, &original, NULL) == OD_STORE_RECORD_OK);
    for (uint8_t n = 1u; n < OD_STORE_RECORD_ACTIVE_MAX; ++n) {
        const od_store_evidence_t other = card((uint8_t)(original.id + n), (uint8_t)(1u + n));
        CHECK(od_store_records_adopt(&records, &other, NULL) == OD_STORE_RECORD_OK);
    }
    unsigned writes = evidence_writes;
    CHECK(od_store_records_adopt(&records, &extra, NULL) == OD_STORE_RECORD_CAPACITY);
    CHECK(evidence_writes == writes);
    CHECK(od_store_records_lookup(&records, &original, NULL) == OD_STORE_RECORD_ADOPTED);
    CHECK(od_store_records_reset_begin(&records, NULL, 0u) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_reset_record(&records, report(&records).epoch, 0u,
                                       OD_STORE_RESET_ABSENT, false, NULL) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_reset_finish(&records, report(&records).epoch) == OD_STORE_RECORD_OK);
    const uint64_t epoch = report(&records).epoch;
    writes = evidence_writes;
    CHECK(od_store_records_retire(&records, epoch, 0u, false, true) != OD_STORE_RECORD_OK);
    CHECK(od_store_records_retire(&records, epoch, 0u, true, false) != OD_STORE_RECORD_OK);
    CHECK(evidence_writes == writes);

    CASE("retirement frees active capacity and preserves original identity across locations");
    od_store_evidence_t returning = original;
    returning.id = 19u;
    CHECK(od_store_records_lookup(&records, &returning, NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(od_store_records_lookup(&records, &replacement, NULL) == OD_STORE_RECORD_UNADOPTED);
    atomic_update(&records, (struct update){.operation = RETIRE});
    expect_item(&records, 0u, &original, OD_STORE_RESET_RETIRED_UNSANITIZED);
    CHECK(report(&records).flags == OD_STORE_REPORT_INCOMPLETE);
    CHECK(od_store_records_lookup(&records, &returning, NULL) == OD_STORE_RECORD_BLOCKED);
    od_store_evidence_t ambiguous = replacement;
    ambiguous.proven = false;
    CHECK(od_store_records_lookup(&records, &ambiguous, NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(od_store_records_lookup(&records, &replacement, NULL) == OD_STORE_RECORD_UNADOPTED);
    CHECK(od_store_records_adopt(&records, &replacement, NULL) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_lookup(&records, &replacement, NULL) == OD_STORE_RECORD_ADOPTED);
    CHECK(od_store_records_lookup(&records, &returning, NULL) == OD_STORE_RECORD_BLOCKED);
}

static void test_report_capacity(void)
{
    CASE("full durable history refuses new entries without evicting retired media");
    reset_medium();
    od_store_records_t records = {0};
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    for (uint8_t n = 0u; n < OD_STORE_RECORD_MAX - 1u; ++n) {
        const od_store_evidence_t medium = card(9u, (uint8_t)(n + 1u));
        CHECK(od_store_records_adopt(&records, &medium, NULL) == OD_STORE_RECORD_OK);
        CHECK(od_store_records_reset_begin(&records, NULL, 0u) == OD_STORE_RECORD_OK);
        CHECK(od_store_records_reset_record(&records, report(&records).epoch, n,
                                           OD_STORE_RESET_ABSENT, false, NULL) == OD_STORE_RECORD_OK);
        CHECK(od_store_records_reset_finish(&records, report(&records).epoch) == OD_STORE_RECORD_OK);
        CHECK(od_store_records_retire(&records, report(&records).epoch, n, true, true) == OD_STORE_RECORD_OK);
    }

    const od_store_evidence_t current = card(9u, OD_STORE_RECORD_MAX);
    const od_store_evidence_t new_card = card(9u, OD_STORE_RECORD_MAX + 1u);
    const od_store_evidence_t retired = card(9u, 1u);
    CHECK(od_store_records_adopt(&records, &current, NULL) == OD_STORE_RECORD_OK);
    const unsigned writes = evidence_writes;
    CHECK(od_store_records_adopt(&records, &new_card, NULL) == OD_STORE_RECORD_CAPACITY);
    CHECK(od_store_records_reset_begin(&records, &new_card, 1u) == OD_STORE_RECORD_CAPACITY);
    CHECK(evidence_writes == writes);
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_lookup(&records, &current, NULL) == OD_STORE_RECORD_ADOPTED);
    CHECK(od_store_records_lookup(&records, &retired, NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(report(&records).count == OD_STORE_RECORD_MAX - 1u);
    expect_item(&records, 0u, &retired, OD_STORE_RESET_RETIRED_UNSANITIZED);
}

static void test_corrupt_record(void)
{
    CASE("corrupt, truncated and inaccessible metadata block access and writes");
    reset_medium();
    od_store_records_t records = {0};
    const od_store_evidence_t original = card(9u, 1u);
    const od_store_evidence_t candidate = card(12u, 2u);
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_adopt(&records, &original, NULL) == OD_STORE_RECORD_OK);
    CHECK(evidence_len > 0u);
    if (evidence_len == 0u) return;
    const uint32_t valid_len = evidence_len;
    const unsigned writes = evidence_writes;
    evidence_blob[valid_len - 1u] ^= 1u;
    CHECK(od_store_records_load(&records) != OD_STORE_RECORD_OK);
    CHECK(od_store_records_lookup(&records, &original, NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(od_store_records_adopt(&records, &candidate, NULL) != OD_STORE_RECORD_OK);
    CHECK(od_store_records_reset_begin(&records, NULL, 0u) != OD_STORE_RECORD_OK);
    evidence_blob[valid_len - 1u] ^= 1u;
    --evidence_len;
    CHECK(od_store_records_load(&records) != OD_STORE_RECORD_OK);
    CHECK(od_store_records_lookup(&records, &candidate, NULL) == OD_STORE_RECORD_BLOCKED);
    evidence_len = valid_len;
    read_fails = true;
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_IO);
    CHECK(od_store_records_lookup(&records, &original, NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(evidence_writes == writes);
    read_fails = false;
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_lookup(&records, &original, NULL) == OD_STORE_RECORD_ADOPTED);
}

/* OSIR v1 offsets used to create structurally invalid records with a correct checksum. */
enum {
    V1_VERSION = 4u, V1_FLAGS = 5u, V1_COUNT = 6u, V1_RESERVED = 7u, V1_CRC = 16u,
    V1_HEADER_SIZE = 20u, V1_ENTRY_SIZE = 48u,
    V1_ENTRY_ID = 0u, V1_ENTRY_RESERVED = 3u, V1_ENTRY_IDENTITY = 4u
};

static void checksum_fixture(void)
{
    const uint32_t prefix = od_config_store_crc32(evidence_blob, V1_CRC);
    const uint32_t crc = od_config_store_crc32_update(prefix, evidence_blob + V1_HEADER_SIZE,
                                                     evidence_len - V1_HEADER_SIZE);
    for (unsigned i = 0; i < 4u; ++i) {
        evidence_blob[V1_CRC + i] = (uint8_t)(crc >> (8u * i));
    }
}

static void test_invalid_structure(void)
{
    CASE("checksum-valid records with an invalid header or entry fail closed");
    reset_medium();
    od_store_records_t records = {0};
    od_store_evidence_t media[OD_STORE_RECORD_ACTIVE_MAX];
    for (uint8_t i = 0u; i < OD_STORE_RECORD_ACTIVE_MAX; ++i) {
        media[i] = card((uint8_t)(10u + i), (uint8_t)(1u + i));
    }
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_reset_begin(&records, media, OD_STORE_RECORD_ACTIVE_MAX) == OD_STORE_RECORD_OK);
    const unsigned writes = evidence_writes;
    const uint32_t valid_len = V1_HEADER_SIZE + OD_STORE_RECORD_ACTIVE_MAX * V1_ENTRY_SIZE;
    CHECK(evidence_len == valid_len);
    uint8_t valid_record[sizeof evidence_blob];
    memcpy(valid_record, evidence_blob, valid_len);
    checksum_fixture();
    CHECK(memcmp(evidence_blob, valid_record, valid_len) == 0);
    const struct {
        size_t offset;
        uint8_t toggle;
    } invalid[] = {
        {V1_VERSION, 3u}, /* unknown version 2 */
        {V1_FLAGS, OD_STORE_REPORT_IN_PROGRESS}, /* PENDING requires IN_PROGRESS */
        {V1_FLAGS, 0x80u}, /* unknown flag */
        {V1_RESERVED, 1u},
        {V1_HEADER_SIZE + V1_ENTRY_RESERVED, 1u},
    };
    for (size_t i = 0u; i < sizeof invalid / sizeof invalid[0]; ++i) {
        memcpy(evidence_blob, valid_record, valid_len);
        evidence_blob[invalid[i].offset] ^= invalid[i].toggle;
        checksum_fixture();
        CHECK(od_store_records_load(&records) == OD_STORE_RECORD_RECOVERY);
        CHECK(od_store_records_lookup(&records, &media[0], NULL) == OD_STORE_RECORD_BLOCKED);
    }

    CASE("checksum-valid table with too many active entries fails closed");
    memcpy(evidence_blob, valid_record, valid_len);
    memcpy(evidence_blob + valid_len, valid_record + V1_HEADER_SIZE, V1_ENTRY_SIZE);
    ++evidence_blob[V1_COUNT];
    evidence_blob[valid_len + V1_ENTRY_ID] = 30u;
    evidence_blob[valid_len + V1_ENTRY_IDENTITY] = 30u;
    evidence_len += V1_ENTRY_SIZE;
    checksum_fixture();
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_RECOVERY);
    CHECK(od_store_records_lookup(&records, &media[0], NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(od_store_records_reset_begin(&records, NULL, 0u) == OD_STORE_RECORD_RECOVERY);
    CHECK(evidence_writes == writes);
}

static void test_config_clear_and_unclaim(void)
{
    CASE("unclaim scrub and CONFIG_CLEAR leave reset evidence in device storage");
    reset_medium();
    od_store_records_t records = {0};
    const od_store_evidence_t original = card(9u, 1u);
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_adopt(&records, &original, NULL) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_reset_begin(&records, NULL, 0u) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_reset_record(&records, report(&records).epoch, 0u,
                                       OD_STORE_RESET_ABSENT, false, NULL) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_reset_finish(&records, report(&records).epoch) == OD_STORE_RECORD_OK);
    const uint64_t epoch = report(&records).epoch;
    const unsigned writes = evidence_writes;

    uint8_t workspace[OD_CONFIG_STORE_MAX_RECORD];
    uint8_t config[OD_CFG_TLV_HEADER_LEN + 2u + sizeof(struct SecurityConfig) + OD_CFG_TLV_CRC_LEN] =
        {0u, 0u, 1u, 0u, 0x27u, 1u, 0x5au};
    const uint16_t crc = od_config_tlv_crc16(od_span_make(config, sizeof config - OD_CFG_TLV_CRC_LEN));
    config[sizeof config - 2u] = (uint8_t)crc;
    config[sizeof config - 1u] = (uint8_t)(crc >> 8);
    CHECK(od_config_store_save(workspace, sizeof workspace, config, sizeof config) == OD_CONFIG_STORE_OK);
    CHECK(od_sec2_app_scrub());
    uint32_t len = sizeof config;
    CHECK(od_config_store_load(config, &len) == OD_CONFIG_STORE_OK);
    CHECK(len == sizeof config && config[5] == 0u && config[6] == 0u);
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(report(&records).epoch == epoch);
    expect_item(&records, 0u, &original, OD_STORE_RESET_ABSENT);

    CHECK(od_config_store_clear() == OD_CONFIG_STORE_OK);
    CHECK(od_config_store_load(config, &len) == OD_CONFIG_STORE_EMPTY);
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(report(&records).epoch == epoch);
    expect_item(&records, 0u, &original, OD_STORE_RESET_ABSENT);
    CHECK(od_store_records_lookup(&records, &original, NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(evidence_writes == writes);
}

int main(void)
{
    test_adoption_and_reset();
    test_reboot_during_reset();
    test_raw_regions();
    test_legacy_inventory();
    test_retirement_and_capacity();
    test_report_capacity();
    test_corrupt_record();
    test_invalid_structure();
    test_config_clear_and_unclaim();
    return OD_CHECK_REPORT("store_records");
}
