/* INITIALIZE over the fake NOR. The format hook models the target's SECTION 12 sequence with a
 * one-byte route recovery record; the durable store record is the real F7 journal used by
 * adoption. A cut stops the sequence at the named step, as a power loss would. */

#include "od_config_store.h"

enum init_cut {
    INIT_NO_CUT,
    INIT_CUT_CLEARING,   /* CLEARING not durable: no erase */
    INIT_CUT_BEFORE_ERASE, /* CLEARING durable, nothing erased */
    INIT_CUT_ERASE,      /* after the first erase */
    INIT_CUT_PUBLISHING, /* all erased, PUBLISHING not durable */
    INIT_CUT_PREFIX,     /* prefix programmed, record still PUBLISHING */
    INIT_CUT_CLEAR,      /* record clear failed */
    INIT_CUT_COMMIT,     /* layout verified, adopted record not committed */
    INIT_CUT_AFTER_COMMIT, /* adopted record committed, readback failed */
    INIT_CUT_END
};

enum {
    INIT_ID = 7u,
    INIT_HEADERS = 2u,
    INIT_LAYOUT = 2u,
    INIT_RECORD_CLEAN = 0u,
    INIT_RECORD_CLEARING = 1u,
    INIT_RECORD_PUBLISHING = 2u,
    INIT_REGION_BYTES = (1u + INIT_HEADERS) * OD_NOR_SECTOR_SIZE,
};

static od_store_evidence_t s_init_evidence;
static enum init_cut s_init_cut;
static uint8_t s_init_record, s_init_open_error, s_init_recheck_error;
static uint32_t s_init_recheck_advance_ms, s_init_retire_bytes, s_init_commit_bytes;
static bool s_init_recheck_new_session, s_init_recovery_full;
static unsigned s_init_opens, s_init_rechecks, s_init_formats, s_init_finishes;
static uint64_t s_init_nonce;
static bool s_init_invalidated;
static uint8_t s_init_region[INIT_REGION_BYTES];

/* A foreign format sector over existing header bytes. */
static void write_foreign_region(void)
{
    memset(s_nor, 0xFF, INIT_REGION_BYTES);
    memcpy(s_nor, "JUNK", 4u);
    s_nor[OD_NOR_SECTOR_SIZE] = 0x42u;
    s_nor[2u * OD_NOR_SECTOR_SIZE] = 0x43u;
    memcpy(s_init_region, s_nor, sizeof s_init_region);
}

static const uint8_t s_init_prefix[32] = { 'I', 'D', 'I', 'S', 2u, INIT_HEADERS, 0u, 0u,
                                          0x00u, 0x10u, 0u, 0u, 0x5Au, 0xA5u, 0x5Au, 0xA5u };

uint8_t od_store_initialize_app_open(const od_store_binding_t *binding, uint64_t proof,
                                     od_store_initialize_lease_t *out)
{
    CHECK(!s_adopt_held && !s_inventory_open && binding->id == INIT_ID &&
          proof == s_inventory_raw.proof);
    ++s_init_opens;
    if (s_init_open_error != 0u) {
        return s_init_open_error;
    }
    s_adopt_held = true;
    s_adopt_verified = false;
    *out = (od_store_initialize_lease_t){
        .records = &s_adopt_records, .evidence = s_init_evidence, .next_proof = proof + 1u,
    };
    /* The fake digest covers the format sector bytes the tests disturb and the record. */
    memcpy(out->snapshot, s_nor, sizeof out->snapshot - 1u);
    out->snapshot[sizeof out->snapshot - 1u] = s_init_record;
    return 0u;
}

bool od_store_initialize_app_reserve(const od_store_binding_t *binding, uint32_t retire_bytes,
                                     uint32_t commit_bytes)
{
    CHECK(s_adopt_held && binding->id == INIT_ID && commit_bytes != 0u);
    s_init_retire_bytes = retire_bytes;
    s_init_commit_bytes = commit_bytes;
    return !s_init_recovery_full && s_adopt_nvs_room >= retire_bytes &&
           s_adopt_nvs_room - retire_bytes >= commit_bytes;
}

uint8_t od_store_initialize_app_recheck(const od_store_binding_t *binding, uint64_t proof)
{
    CHECK(s_adopt_held && binding->id == INIT_ID && proof == s_inventory_raw.proof);
    ++s_init_rechecks;
    /* Time and the session can move while the medium is re-proven. */
    s_inventory_now_ms += s_init_recheck_advance_ms;
    if (s_init_recheck_new_session) {
        ++s_inventory_session_generation;
    }
    s_adopt_verified = s_init_recheck_error == 0u;
    return s_init_recheck_error;
}

uint8_t od_store_initialize_app_format(const od_store_binding_t *binding,
                                       const od_store_initialize_lease_t *lease)
{
    CHECK(s_adopt_held && s_adopt_verified && binding->id == INIT_ID &&
          lease->evidence.layout == INIT_LAYOUT && s_init_record == INIT_RECORD_CLEAN);
    ++s_init_formats;
    const bool awake = s_awake;
    uint8_t error = OD_ERR_STORE_IO;
    s_awake = true;
    if (s_init_cut == INIT_CUT_CLEARING) {
        goto cleanup;
    }
    s_init_record = INIT_RECORD_CLEARING;
    if (s_init_cut == INIT_CUT_BEFORE_ERASE) {
        goto cleanup;
    }
    for (uint32_t i = 0u; i <= INIT_HEADERS; ++i) {
        CHECK(od_flash_nor_erase_sector_sync(binding->offset + i * OD_NOR_SECTOR_SIZE, 400u));
        if (s_init_cut == INIT_CUT_ERASE) {
            goto cleanup;
        }
    }
    if (s_init_cut == INIT_CUT_PUBLISHING) {
        goto cleanup;
    }
    s_init_record = INIT_RECORD_PUBLISHING;
    CHECK(od_flash_nor_program_page_sync(binding->offset, s_init_prefix, sizeof s_init_prefix, 10u));
    if (s_init_cut == INIT_CUT_PREFIX || s_init_cut == INIT_CUT_CLEAR) {
        goto cleanup;
    }
    s_init_record = INIT_RECORD_CLEAN;
    error = 0u;
    if (s_init_cut == INIT_CUT_COMMIT) {
        s_adopt_fault = ADOPT_CUT_BEFORE_COMMIT;
    } else if (s_init_cut == INIT_CUT_AFTER_COMMIT) {
        s_adopt_fault = ADOPT_CUT_AFTER_COMMIT;
    }

cleanup:
    s_awake = awake;
    return error;
}

void od_store_initialize_app_finish(const od_store_binding_t *binding, uint64_t nonce,
                                    bool invalidate)
{
    CHECK(s_adopt_held && binding->id == INIT_ID && !(nonce != 0u && invalidate));
    ++s_init_finishes;
    s_init_nonce = nonce;
    s_init_invalidated = invalidate;
    s_adopt_fault = ADOPT_NO_CUT;
    if (invalidate || nonce != 0u) {
        ++s_inventory_raw.proof;
    }
    if (nonce != 0u) {
        s_inventory_raw.state = OD_STORE_STATE_AVAILABLE;
        s_inventory_raw.flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPTED;
        s_inventory_raw.slot_count = INIT_HEADERS;
    } else if (invalidate) {
        s_inventory_raw.state = OD_STORE_STATE_UNKNOWN;
        s_inventory_raw.flags = 0u;
    }
    s_adopt_held = false;
}

/* Rediscovery of an unusable raw layout that the board approves for initialization. */
static void describe_initializable(uint8_t state)
{
    ++s_inventory_raw.proof;
    s_inventory_raw.state = state;
    s_inventory_raw.flags = OD_STORE_FLAG_INITIALIZE;
    s_inventory_raw.slot_count = 0u;
}

static bool sector_is(uint32_t offset, const uint8_t *prefix, size_t prefix_len)
{
    if (prefix_len != 0u && memcmp(s_nor + offset, prefix, prefix_len) != 0) {
        return false;
    }
    for (size_t i = prefix_len; i < OD_NOR_SECTOR_SIZE; ++i) {
        if (s_nor[offset + i] != 0xFFu) {
            return false;
        }
    }
    return true;
}

/* Reboot and read-only requalification as a target adapter performs it: SECTION 12 retires a
 * recovery record only over a blank or published format sector, any other interrupted record
 * keeps the store offline, and the durable store record decides adoption. */
static void requalify_after_reboot(const od_store_evidence_t *proven)
{
    od_store_inventory_invalidate_bindings();
    memset(&s_adopt_records, 0, sizeof s_adopt_records);
    CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
    const bool blank = sector_is(0u, NULL, 0u);
    const bool published = sector_is(0u, s_init_prefix, sizeof s_init_prefix);
    if (s_init_record != INIT_RECORD_CLEAN && (blank || published)) {
        s_init_record = INIT_RECORD_CLEAN;
    }
    ++s_inventory_raw.proof;
    s_inventory_raw.flags = 0u;
    s_inventory_raw.slot_count = 0u;
    s_inventory_raw.state = OD_STORE_STATE_QUARANTINED;
    if (s_init_record != INIT_RECORD_CLEAN) {
        return;
    }
    if (published) {
        switch (od_store_records_lookup(&s_adopt_records, proven, NULL)) {
        case OD_STORE_RECORD_ADOPTED:
            s_inventory_raw.state = OD_STORE_STATE_AVAILABLE;
            s_inventory_raw.flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPTED;
            s_inventory_raw.slot_count = INIT_HEADERS;
            break;
        case OD_STORE_RECORD_UNADOPTED:
            s_inventory_raw.state = OD_STORE_STATE_READ_ONLY;
            s_inventory_raw.flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPT;
            s_inventory_raw.slot_count = INIT_HEADERS;
            break;
        default:
            break;
        }
        return;
    }
    uint32_t retire_bytes, commit_bytes;
    if (od_store_records_initialize_check(&s_adopt_records, proven, &retire_bytes,
                                          &commit_bytes) == OD_STORE_RECORD_OK) {
        s_inventory_raw.state = blank ? OD_STORE_STATE_BLANK : OD_STORE_STATE_FOREIGN;
        s_inventory_raw.flags = OD_STORE_FLAG_INITIALIZE;
    }
}

static void init_info(const od_reply_t *rp, char binding[OD_STORE_BINDING_SIZE])
{
    read_store_binding(rp, binding);
    const uint8_t *info = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(info[6] == s_inventory_raw.state);
}

static void refuse_init(const od_reply_t *rp, od_span_t request, uint8_t error)
{
    const uint8_t expected[] = { RESP_NACK, 0x58u, error, request.p[2] };
    const unsigned erases = s_erase_attempts, programs = s_program_attempts;
    const unsigned writes = s_adopt_writes, formats = s_init_formats;
    const uint8_t record = s_init_record;
    expect_store(rp, true, request, od_span_make(expected, sizeof expected));
    CHECK(!s_adopt_held && s_erase_attempts == erases && s_program_attempts == programs);
    CHECK(s_adopt_writes == writes && s_init_formats == formats && s_init_nonce == 0u);
    CHECK(s_init_record == record);
    CHECK(memcmp(s_nor, s_init_region, sizeof s_init_region) == 0);
}

/* Returns the PREPARE ACK token in confirm[12..19]; confirm[4..11] carries the reference. */
static void init_prepare(const od_reply_t *rp, char prepare[13], char confirm[21])
{
    const unsigned erases = s_erase_attempts, programs = s_program_attempts;
    const unsigned writes = s_adopt_writes;
    CHECK(send_store(rp, true, od_span_make((const uint8_t *)prepare, 12u)) == OD_CMD_OK);
    const uint8_t *ack = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(s_reply_calls == 1u && s_reply_len == OD_SEC2_D2H_OVERHEAD + 20u);
    CHECK(ack[0] == RESP_ACK && ack[1] == 0x58u && ack[2] == OD_STORE_INITIALIZE_PREPARE);
    CHECK(memcmp(ack + 3u, prepare + 3u, OD_STORE_REF_SIZE) == 0);
    const uint8_t zero[OD_STORE_BINDING_SIZE] = { 0 };
    CHECK(memcmp(ack + 12u, zero, sizeof zero) != 0 && memcmp(ack + 12u, ack + 4u, sizeof zero) != 0);
    memcpy(confirm + 3u, prepare + 3u, OD_STORE_REF_SIZE);
    memcpy(confirm + 12u, ack + 12u, OD_STORE_BINDING_SIZE);
    CHECK(s_erase_attempts == erases && s_program_attempts == programs && s_adopt_writes == writes);
}

/* Replace the journal with one entry for old, adopted or not, then move its epoch when
 * nonzero. */
static uint64_t init_journal(const od_store_evidence_t *old, bool adopt, uint64_t epoch)
{
    uint64_t nonce = 0u;
    s_adopt_len = 0u;
    s_adopt_held = s_adopt_verified = true;
    CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
    CHECK((adopt ? od_store_records_adopt(&s_adopt_records, old, &nonce)
                 : od_store_records_remember_legacy(&s_adopt_records, old)) == OD_STORE_RECORD_OK);
    s_adopt_held = false;
    if (epoch != 0u) {
        for (unsigned i = 0u; i < 8u; ++i) {
            s_adopt_blob[8u + i] = (uint8_t)(epoch >> (8u * i));
        }
        uint32_t crc = od_config_store_crc32_update(0u, s_adopt_blob, 16u);
        crc = od_config_store_crc32_update(crc, s_adopt_blob + 20u, s_adopt_len - 20u);
        for (unsigned i = 0u; i < 4u; ++i) {
            s_adopt_blob[16u + i] = (uint8_t)(crc >> (8u * i));
        }
        CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
    }
    return nonce;
}

#define INIT_FRAME(bytes, size) od_span_make((const uint8_t *)(bytes), (size))

static void test_store_initialization(od_reply_t rp)
{
    char prepare[] = "\x00\x58\x06\x07\x00\x00\x00\x00\x00\x00\x00\x00";
    char confirm[] = "\x00\x58\x07\x07\x00\x00\x00\x00\x00\x00\x00\x00"
                     "\x00\x00\x00\x00\x00\x00\x00\x00";
    const od_span_t prepare_frame = INIT_FRAME(prepare, 12u);
    const od_span_t confirm_frame = INIT_FRAME(confirm, 20u);
    const od_store_binding_t *binding = od_store_registry_find(&s_inventory_registry, INIT_ID);
    CHECK(binding != NULL && binding->offset == 0u);
    static uint8_t nor_before[sizeof s_nor];
    memcpy(nor_before, s_nor, sizeof nor_before);

    write_foreign_region();
    s_adopt_len = 0u;
    memset(&s_adopt_records, 0, sizeof s_adopt_records);
    od_store_inventory_invalidate_bindings();
    const od_store_evidence_t proven = {
        .capacity = sizeof s_nor, .start = binding->offset, .length = binding->length,
        .layout = INIT_LAYOUT, .identity = {0x49u, 0x4Eu}, .id = INIT_ID,
        .backend = OD_STORE_BACKEND_RAW, .proven = true, .compatible = true,
    };
    s_init_evidence = proven;
    s_inventory_raw = (od_store_inventory_snapshot_t){
        .proof = 0x700u, .region_bytes = binding->length, .erase_bytes = OD_NOR_SECTOR_SIZE,
        .location = OD_STORE_LOCATION_MODULE,
    };
    describe_initializable(OD_STORE_STATE_FOREIGN);
    const unsigned erases = s_erase_attempts, programs = s_program_attempts;
    const unsigned saves = s_saves;

    CASE("INITIALIZE owner authorization precedes shape, reference and media checks");
    const unsigned snapshots = s_inventory_snapshots;
    s_sealed = false;
    STORE_EXCHANGE("\x00\x58\x06", "\xFF\x58\x06\x06");
    STORE_EXCHANGE("\x00\x58\x07", "\xFF\x58\x06\x07");
    s_sealed = true;
    s_inventory_claim_mode = true;
    STORE_EXCHANGE("\x00\x58\x07", "\xFF\x58\x06\x07");
    s_inventory_claim_mode = false;
    CHECK(s_inventory_snapshots == snapshots && s_init_opens == 0u);

    CASE("INITIALIZE shape refusals do not consult media");
    STORE_EXCHANGE("\x00\x58\x06\x07\x11\x22\x33\x44\x55\x66\x77", "\xFF\x58\x01\x06");
    STORE_EXCHANGE("\x00\x58\x06\xFF\x11\x22\x33\x44\x55\x66\x77\x88", "\xFF\x58\x01\x06");
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_MALFORMED);
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_MALFORMED);
    STORE_EXCHANGE("\x00\x58\x07\x07\x11\x22\x33\x44\x55\x66\x77\x88\x01",
                   "\xFF\x58\x01\x07");
    CHECK(s_inventory_snapshots == snapshots && s_init_opens == 0u);

    CASE("the owner's INFO offers INITIALIZE with a read-only evidence binding");
    s_sealed = false;
    read_store_binding(&rp, prepare + 4u);
    CHECK(s_reply[7] == 0u && s_reply[8] == 0u && s_reply[6] == OD_STORE_STATE_FOREIGN);
    s_sealed = true;
    init_info(&rp, prepare + 4u);
    const uint8_t *info = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(info[7] == OD_STORE_FLAG_INITIALIZE && info[8] == 0u && info[9] == 0u);
    CHECK(info[18] == 0x00u && info[19] == 0x00u && info[20] == 0x0Fu && info[23] == 0x10u);

    CASE("PREPARE refuses references the session's INFO did not offer, before opening");
    s_inventory_claim_mode = true;
    init_info(&rp, prepare + 4u);
    CHECK(info[7] == 0u);
    s_inventory_claim_mode = false;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_UNSUPPORTED);
    init_info(&rp, prepare + 4u);
    ++prepare[4];
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_STALE);
    --prepare[4];
    prepare[3] = 2u;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_STALE);
    prepare[3] = INIT_ID;
    CHECK(s_init_opens == 0u);

    CASE("recovery, absence and a compatible layout refuse PREPARE before opening");
    s_inventory_raw.state = OD_STORE_STATE_QUARANTINED;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_RECOVERY);
    s_inventory_raw.state = OD_STORE_STATE_UNKNOWN;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_UNAVAILABLE);
    s_inventory_raw.state = OD_STORE_STATE_READ_ONLY;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_CONFLICT);
    s_inventory_raw.state = OD_STORE_STATE_FOREIGN;
    CHECK(s_init_opens == 0u);

    CASE("CONFIRM without a preparation, or with a zero token, needs confirmation");
    memcpy(confirm + 4u, prepare + 4u, OD_STORE_BINDING_SIZE);
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);
    CHECK(s_init_opens == 1u && s_init_formats == 0u);

    CASE("PREPARE refuses contention, a short reply budget and out-of-bounds evidence");
    s_init_open_error = OD_ERR_STORE_BUSY;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_BUSY);
    s_init_open_error = 0u;
    s_mtu = 20u + 3u + OD_SEC2_D2H_OVERHEAD - 1u;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_MTU);
    s_mtu = 247u;
    s_init_evidence.length += OD_NOR_SECTOR_SIZE;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_STALE);
    CHECK(s_init_invalidated);
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_STALE);
    s_init_evidence = proven;
    s_init_evidence.capacity = binding->length - OD_NOR_SECTOR_SIZE;
    describe_initializable(OD_STORE_STATE_FOREIGN);
    init_info(&rp, prepare + 4u);
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_STALE);
    s_init_evidence = proven;
    describe_initializable(OD_STORE_STATE_FOREIGN);
    init_info(&rp, prepare + 4u);

    CASE("an overlapping durable region or a pending reset refuses with RECOVERY");
    od_store_evidence_t neighbour = proven;
    neighbour.id = 0xFEu;
    neighbour.start = binding->length - OD_NOR_SECTOR_SIZE;
    neighbour.length = 2u * OD_NOR_SECTOR_SIZE;
    s_adopt_held = s_adopt_verified = true;
    CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_remember_legacy(&s_adopt_records, &neighbour) == OD_STORE_RECORD_OK);
    s_adopt_held = false;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_RECOVERY);
    s_adopt_len = 0u;
    s_adopt_held = s_adopt_verified = true;
    CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_reset_begin(&s_adopt_records, NULL, 0u) == OD_STORE_RECORD_OK);
    s_adopt_held = false;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_RECOVERY);
    s_adopt_len = 0u;

    CASE("PREPARE refuses when metadata cannot hold the new incarnation");
    s_adopt_held = s_adopt_verified = true;
    CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
    for (uint8_t i = 0u; i < OD_STORE_RECORD_ACTIVE_MAX; ++i) {
        od_store_evidence_t other = proven;
        other.identity[0] = (uint8_t)(0x60u + i);
        CHECK(od_store_records_remember_legacy(&s_adopt_records, &other) == OD_STORE_RECORD_OK);
    }
    s_adopt_held = false;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_CAPACITY);
    s_adopt_len = 0u;
    CHECK(s_erase_attempts == erases && s_program_attempts == programs);

    CASE("PREPARE writes nothing and binds a fresh token to the reference");
    init_prepare(&rp, prepare, confirm);
    char first_token[OD_STORE_BINDING_SIZE];
    memcpy(first_token, confirm + 12u, sizeof first_token);

    CASE("a wrong token consumes the preparation, so the right one cannot be replayed");
    ++confirm[12];
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);
    --confirm[12];
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);

    CASE("a malformed CONFIRM also consumes the preparation");
    init_prepare(&rp, prepare, confirm);
    CHECK(memcmp(first_token, confirm + 12u, sizeof first_token) != 0);
    refuse_init(&rp, INIT_FRAME(confirm, 19u), OD_ERR_STORE_MALFORMED);
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);

    CASE("a replacing PREPARE cancels the earlier token");
    init_prepare(&rp, prepare, confirm);
    memcpy(first_token, confirm + 12u, sizeof first_token);
    init_prepare(&rp, prepare, confirm);
    memcpy(confirm + 12u, first_token, sizeof first_token);
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);

    CASE("a preparation expires after 30 seconds");
    init_prepare(&rp, prepare, confirm);
    s_inventory_now_ms = 30000u;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);
    s_inventory_now_ms = 0u;

    CASE("a different session refuses the old token on a current reference");
    init_prepare(&rp, prepare, confirm);
    ++s_inventory_session_generation;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
    init_info(&rp, confirm + 4u);
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);
    memcpy(prepare + 4u, confirm + 4u, OD_STORE_BINDING_SIZE);

    CASE("sleep cancels the preparation");
    init_prepare(&rp, prepare, confirm);
    od_store_initialize_cancel();
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);

    CASE("a swapped medium, changed bounds or a swapped reference give STALE before the token");
    init_prepare(&rp, prepare, confirm);
    ++s_inventory_raw.proof;
    const unsigned opens = s_init_opens;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
    CHECK(s_init_opens == opens);
    init_info(&rp, prepare + 4u);
    init_prepare(&rp, prepare, confirm);
    s_init_evidence.length -= OD_NOR_SECTOR_SIZE;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
    CHECK(s_init_invalidated);
    s_init_evidence = proven;
    describe_initializable(OD_STORE_STATE_FOREIGN);
    init_info(&rp, prepare + 4u);
    init_prepare(&rp, prepare, confirm);
    confirm[3] = 2u;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
    confirm[3] = INIT_ID;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);

    CASE("a changed identity under the same proof invalidates the reference before the token");
    init_prepare(&rp, prepare, confirm);
    ++s_init_evidence.identity[0];
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
    CHECK(s_init_invalidated);
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
    s_init_evidence = proven;
    describe_initializable(OD_STORE_STATE_FOREIGN);
    init_info(&rp, prepare + 4u);
    init_prepare(&rp, prepare, confirm);
    s_init_evidence.capacity -= OD_NOR_SECTOR_SIZE;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
    s_init_evidence = proven;
    describe_initializable(OD_STORE_STATE_FOREIGN);
    init_info(&rp, prepare + 4u);

    CASE("a changed format sector or recovery state under the same reference needs consent");
    init_prepare(&rp, prepare, confirm);
    s_nor[1] = 'X';
    s_init_region[1] = 'X';
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);
    init_prepare(&rp, prepare, confirm);
    s_init_record = INIT_RECORD_CLEARING;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);
    s_init_record = INIT_RECORD_CLEAN;

    CASE("contention, a replaced medium at recheck and a short reply refuse before any erase");
    init_prepare(&rp, prepare, confirm);
    s_init_open_error = OD_ERR_STORE_BUSY;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_BUSY);
    s_init_open_error = 0u;
    init_prepare(&rp, prepare, confirm);
    s_init_recheck_error = OD_ERR_STORE_STALE;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
    CHECK(s_init_invalidated);
    s_init_recheck_error = 0u;
    describe_initializable(OD_STORE_STATE_FOREIGN);
    init_info(&rp, prepare + 4u);
    init_prepare(&rp, prepare, confirm);
    s_mtu = 12u + 3u + OD_SEC2_D2H_OVERHEAD - 1u;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_MTU);
    s_mtu = 247u;

    CASE("a deadline passing while the medium is re-proven refuses before the first write");
    init_prepare(&rp, prepare, confirm);
    s_inventory_now_ms = 29999u;
    s_init_recheck_advance_ms = 1u;
    const unsigned rechecks = s_init_rechecks;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);
    CHECK(s_init_rechecks == rechecks + 1u && !s_init_invalidated);
    s_init_recheck_advance_ms = 0u;
    s_inventory_now_ms = 0u;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CONFIRMATION);

    CASE("a session ending while the medium is re-proven refuses silently before the first write");
    init_prepare(&rp, prepare, confirm);
    s_init_recheck_new_session = true;
    const unsigned session_writes = s_adopt_writes;
    CHECK(send_store(&rp, true, confirm_frame) == OD_CMD_NACK && s_reply_calls == 0u);
    s_init_recheck_new_session = false;
    CHECK(s_init_rechecks == rechecks + 2u && !s_adopt_held && s_adopt_writes == session_writes);
    CHECK(memcmp(s_nor, s_init_region, sizeof s_init_region) == 0);
    init_info(&rp, prepare + 4u);

    CASE("space for every durable write is proven before the first erase");
    s_adopt_nvs_room = 0u;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_CAPACITY);
    /* An empty journal needs no retirement and grows to its 20-byte header and one 48-byte
     * entry. */
    CHECK(s_init_retire_bytes == 0u && s_init_commit_bytes == 68u);
    s_adopt_nvs_room = 67u;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_CAPACITY);
    s_adopt_nvs_room = UINT32_MAX;
    s_init_recovery_full = true;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_CAPACITY);
    s_init_recovery_full = false;
    init_prepare(&rp, prepare, confirm);
    s_adopt_nvs_room = 67u;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CAPACITY);
    s_adopt_nvs_room = UINT32_MAX;
    init_prepare(&rp, prepare, confirm);
    s_init_recovery_full = true;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CAPACITY);
    s_init_recovery_full = false;
    CHECK(s_erase_attempts == erases && s_program_attempts == programs && s_init_formats == 0u);

    CASE("a cut at each stage fails closed, reboot requalifies from media and records, and "
         "an earlier incarnation's nonce never matches");
    for (unsigned journal = 0u; journal < 2u; ++journal) {
        for (s_init_cut = INIT_CUT_CLEARING; s_init_cut < INIT_CUT_END; ++s_init_cut) {
            write_foreign_region();
            s_init_record = INIT_RECORD_CLEAN;
            s_adopt_len = 0u;
            uint64_t old_nonce = 0u;
            s_adopt_held = s_adopt_verified = true;
            CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
            if (journal != 0u) {
                /* A damaged region whose earlier adoption recorded the layout about to be
                 * published again. */
                CHECK(od_store_records_adopt(&s_adopt_records, &proven, &old_nonce) ==
                      OD_STORE_RECORD_OK);
            }
            s_adopt_held = false;
            describe_initializable(OD_STORE_STATE_FOREIGN);
            init_info(&rp, prepare + 4u);
            init_prepare(&rp, prepare, confirm);
            const unsigned cut_erases = s_erase_attempts, cut_writes = s_adopt_writes;
            const uint8_t io[] = { RESP_NACK, 0x58u, OD_ERR_STORE_IO, 0x07u };
            expect_store(&rp, true, confirm_frame, od_span_make(io, sizeof io));
            CHECK(!s_adopt_held && s_init_invalidated && s_init_nonce == 0u);
            CHECK(s_erase_attempts - cut_erases ==
                  (s_init_cut <= INIT_CUT_BEFORE_ERASE ? 0u : s_init_cut == INIT_CUT_ERASE ? 1u : 3u));
            CHECK(s_adopt_writes - cut_writes == journal + (s_init_cut >= INIT_CUT_COMMIT ? 1u : 0u));
            CHECK(s_init_record == (s_init_cut == INIT_CUT_CLEARING ? INIT_RECORD_CLEAN :
                                    s_init_cut <= INIT_CUT_PUBLISHING ? INIT_RECORD_CLEARING :
                                    s_init_cut <= INIT_CUT_CLEAR ? INIT_RECORD_PUBLISHING :
                                    INIT_RECORD_CLEAN));
            memcpy(s_init_region, s_nor, sizeof s_init_region);
            refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);

            requalify_after_reboot(&proven);
            const uint8_t expected =
                s_init_cut == INIT_CUT_CLEARING ? OD_STORE_STATE_FOREIGN :
                s_init_cut == INIT_CUT_BEFORE_ERASE ? OD_STORE_STATE_QUARANTINED :
                s_init_cut <= INIT_CUT_PUBLISHING ? OD_STORE_STATE_BLANK :
                s_init_cut <= INIT_CUT_COMMIT ? OD_STORE_STATE_READ_ONLY : OD_STORE_STATE_AVAILABLE;
            CHECK(s_inventory_raw.state == expected);
            uint64_t nonce = 0u;
            (void)od_store_records_lookup(&s_adopt_records, &proven, &nonce);
            CHECK((nonce != 0u) == (s_init_cut == INIT_CUT_AFTER_COMMIT));
            if (journal != 0u) {
                CHECK(nonce != old_nonce &&
                      od_store_mutation_guard(&s_adopt_records, &proven, old_nonce) != 0u);
            }

            /* Fresh authorization is required: the old token never reaches an erase. */
            if (expected == OD_STORE_STATE_QUARANTINED) {
                refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
                CHECK(send_store(&rp, true, STORE_FRAME("\x00\x58\x02\x07")) == OD_CMD_OK);
                const uint8_t none[OD_STORE_BINDING_SIZE] = { 0 };
                CHECK(info[6] == OD_STORE_STATE_QUARANTINED && info[7] == 0u &&
                      memcmp(info + 26u, none, sizeof none) == 0);
            } else {
                init_info(&rp, confirm + 4u);
                CHECK(((info[7] & OD_STORE_FLAG_INITIALIZE) != 0u) ==
                      (expected == OD_STORE_STATE_FOREIGN || expected == OD_STORE_STATE_BLANK));
                refuse_init(&rp, confirm_frame,
                            (info[7] & OD_STORE_FLAG_INITIALIZE) != 0u ? OD_ERR_STORE_CONFIRMATION
                                                                       : OD_ERR_STORE_CONFLICT);
                memcpy(prepare + 4u, confirm + 4u, OD_STORE_BINDING_SIZE);
            }
        }
    }
    s_init_cut = INIT_NO_CUT;
    s_init_record = INIT_RECORD_CLEAN;
    describe_initializable(OD_STORE_STATE_FOREIGN);

    CASE("an earlier adoption needs space for its retirement and the commit before any erase");
    od_store_evidence_t old_layout = proven;
    old_layout.layout = 1u;
    const uint64_t old_nonce = init_journal(&old_layout, true, 0u);
    describe_initializable(OD_STORE_STATE_INCOMPATIBLE);
    init_info(&rp, prepare + 4u);
    s_adopt_nvs_room = 135u;
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_CAPACITY);
    CHECK(s_init_retire_bytes == 68u && s_init_commit_bytes == 68u);
    s_adopt_nvs_room = UINT32_MAX;
    init_prepare(&rp, prepare, confirm);
    s_adopt_nvs_room = 135u;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CAPACITY);

    CASE("CONFIRM replaces an adopted incompatible layout and ACKs a new adopted binding");
    s_adopt_nvs_room = 136u;
    init_prepare(&rp, prepare, confirm);
    const unsigned ok_erases = s_erase_attempts, ok_programs = s_program_attempts;
    const unsigned ok_writes = s_adopt_writes;
    CHECK(send_store(&rp, true, confirm_frame) == OD_CMD_OK);
    CHECK(s_adopt_nvs_room == 0u);
    s_adopt_nvs_room = UINT32_MAX;
    const uint8_t *ack = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(s_reply_calls == 1u && s_reply_len == OD_SEC2_D2H_OVERHEAD + 12u);
    CHECK(ack[0] == RESP_ACK && ack[1] == 0x58u && ack[2] == OD_STORE_INITIALIZE_CONFIRM &&
          ack[3] == INIT_ID && memcmp(ack + 4u, confirm + 4u, OD_STORE_BINDING_SIZE) != 0);
    char new_binding[OD_STORE_BINDING_SIZE];
    memcpy(new_binding, ack + 4u, sizeof new_binding);
    CHECK(s_erase_attempts == ok_erases + 1u + INIT_HEADERS && s_program_attempts == ok_programs + 1u);
    /* One write retires the old incarnation before the erase, one commits the new one. */
    CHECK(s_adopt_writes == ok_writes + 2u && !s_init_invalidated && s_init_nonce > old_nonce);
    CHECK(memcmp(s_nor, s_init_prefix, sizeof s_init_prefix) == 0 &&
          s_nor[OD_NOR_SECTOR_SIZE] == 0xFFu && s_nor[2u * OD_NOR_SECTOR_SIZE] == 0xFFu);
    uint64_t nonce = 0u;
    CHECK(od_store_records_lookup(&s_adopt_records, &proven, &nonce) == OD_STORE_RECORD_ADOPTED &&
          nonce == s_init_nonce);
    CHECK(od_store_records_lookup(&s_adopt_records, &old_layout, &nonce) == OD_STORE_RECORD_BLOCKED);
    CHECK(od_store_mutation_guard(&s_adopt_records, &proven, s_init_nonce) == 0u);
    s_init_nonce = 0u;

    CASE("the replaced reference is stale; INFO reports the adopted layout with the ACK binding");
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
    init_info(&rp, prepare + 4u);
    CHECK(memcmp(prepare + 4u, new_binding, sizeof new_binding) == 0);
    CHECK(info[6] == OD_STORE_STATE_AVAILABLE && (info[8] & (OD_STORE_FLAG_ADOPTED >> 8u)) != 0u &&
          (info[7] & OD_STORE_FLAG_INITIALIZE) == 0u);
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_CONFLICT);
    CHECK(s_saves == saves);

    CASE("admission spends the journal epoch for every publication, and nothing after the erase "
         "refuses what admission accepted");
    for (uint64_t left = 3u; left >= 1u; --left) {
        write_foreign_region();
        (void)init_journal(&old_layout, true, UINT64_MAX - left);
        describe_initializable(OD_STORE_STATE_INCOMPATIBLE);
        init_info(&rp, prepare + 4u);
        if (left == 1u) {
            refuse_init(&rp, prepare_frame, OD_ERR_STORE_CAPACITY);
            break;
        }
        init_prepare(&rp, prepare, confirm);
        const unsigned epoch_writes = s_adopt_writes;
        CHECK(send_store(&rp, true, confirm_frame) == OD_CMD_OK);
        CHECK(s_adopt_writes == epoch_writes + 2u && s_init_nonce == UINT64_MAX - left + 2u);
        CHECK(od_store_records_lookup(&s_adopt_records, &proven, &nonce) ==
                  OD_STORE_RECORD_ADOPTED && nonce == s_init_nonce);
        s_init_nonce = 0u;
    }
    /* An epoch spent between PREPARE and CONFIRM refuses before the first write. */
    write_foreign_region();
    (void)init_journal(&old_layout, true, UINT64_MAX - 2u);
    describe_initializable(OD_STORE_STATE_INCOMPATIBLE);
    init_info(&rp, prepare + 4u);
    init_prepare(&rp, prepare, confirm);
    (void)init_journal(&old_layout, true, UINT64_MAX - 1u);
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_CAPACITY);
    /* With nothing to retire one publication is enough. */
    (void)init_journal(&proven, false, UINT64_MAX - 1u);
    describe_initializable(OD_STORE_STATE_FOREIGN);
    init_info(&rp, prepare + 4u);
    init_prepare(&rp, prepare, confirm);
    CHECK(s_init_retire_bytes == 0u);
    const unsigned one_write = s_adopt_writes;
    CHECK(send_store(&rp, true, confirm_frame) == OD_CMD_OK);
    CHECK(s_adopt_writes == one_write + 1u && s_init_nonce == UINT64_MAX);
    s_init_nonce = 0u;

    CASE("a medium changed after PREPARE is stale before the journal is consulted");
    write_foreign_region();
    (void)init_journal(&old_layout, true, 0u);
    describe_initializable(OD_STORE_STATE_INCOMPATIBLE);
    init_info(&rp, prepare + 4u);
    init_prepare(&rp, prepare, confirm);
    s_init_evidence.capacity = proven.capacity * 2u;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
    CHECK(s_init_invalidated);
    s_init_evidence = proven;
    refuse_init(&rp, confirm_frame, OD_ERR_STORE_STALE);
    refuse_init(&rp, prepare_frame, OD_ERR_STORE_STALE);

    memcpy(s_nor, nor_before, sizeof s_nor);
    s_inventory_raw = (od_store_inventory_snapshot_t){ 0 };
    s_adopt_len = 0u;
    memset(&s_adopt_records, 0, sizeof s_adopt_records);
    od_store_inventory_invalidate_bindings();
    s_sealed = false;
}

#undef INIT_FRAME
