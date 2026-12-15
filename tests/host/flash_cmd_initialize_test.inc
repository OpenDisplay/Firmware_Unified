/* INITIALIZE over the fake NOR. The format hook models the target's SECTION 12 sequence with a
 * one-byte route recovery record; the durable store record is the real F7 journal used by
 * adoption. A cut stops the sequence at the named step, as a power loss would. Refusal codes
 * follow initialization_refusals in opendisplay-protocol/tests/store_vectors.json. */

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
    INIT_REQUEST_SIZE = 13u,
    INIT_SECTOR_EVIDENCE = 16u,
};

static od_store_evidence_t s_init_evidence;
static enum init_cut s_init_cut;
static uint8_t s_init_record, s_init_open_error, s_init_recheck_error;
static uint32_t s_init_retire_bytes, s_init_commit_bytes;
static bool s_init_recheck_new_session, s_init_recheck_claim_mode, s_init_recovery_full;
static unsigned s_init_opens, s_init_rechecks, s_init_formats, s_init_finishes;
static uint64_t s_init_nonce;
static bool s_init_invalidated;
static uint8_t s_init_region[INIT_REGION_BYTES];
/* What the current evidence binding stands for: the inspected format sector and the route's
 * recovery record. */
static uint8_t s_init_bound_sector[INIT_SECTOR_EVIDENCE], s_init_bound_record;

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

/* The adapter retires a proof it can no longer stand behind; INFO then issues a new one. */
static void retire_init_proof(void)
{
    ++s_inventory_raw.proof;
}

uint8_t od_store_initialize_app_open(const od_store_binding_t *binding, uint64_t proof,
                                     od_store_initialize_lease_t *out)
{
    CHECK(!s_adopt_held && !s_inventory_open && binding->id == INIT_ID &&
          proof == s_inventory_raw.proof);
    ++s_init_opens;
    if (s_init_open_error == OD_ERR_STORE_BUSY || s_init_open_error == OD_ERR_STORE_IO) {
        return s_init_open_error;
    }
    if (s_init_open_error == OD_ERR_STORE_STALE ||
        memcmp(s_nor, s_init_bound_sector, sizeof s_init_bound_sector) != 0 ||
        s_init_record != s_init_bound_record) {
        retire_init_proof();
        return OD_ERR_STORE_STALE;
    }
    s_adopt_held = true;
    s_adopt_verified = false;
    *out = (od_store_initialize_lease_t){
        .records = &s_adopt_records, .evidence = s_init_evidence, .next_proof = proof + 1u,
    };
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
    /* The session or the claim state can move while the medium is re-proven. */
    if (s_init_recheck_new_session) {
        ++s_inventory_session_generation;
    }
    if (s_init_recheck_claim_mode) {
        s_inventory_claim_mode = true;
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
        retire_init_proof();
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

/* Bind a fresh proof to the format sector and recovery record as they read now. */
static void bind_init_evidence(void)
{
    ++s_inventory_raw.proof;
    memcpy(s_init_bound_sector, s_nor, sizeof s_init_bound_sector);
    s_init_bound_record = s_init_record;
}

/* Rediscovery of an unusable raw layout that the board approves for initialization. */
static void describe_initializable(uint8_t state)
{
    bind_init_evidence();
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
    bind_init_evidence();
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

/* The owner's INFO for store 7: copies R into request[3..11] and returns the INFO flags. */
static uint16_t init_info(const od_reply_t *rp, char request[INIT_REQUEST_SIZE])
{
    read_store_binding(rp, request + 4u);
    const uint8_t *info = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(info[3] == INIT_ID && info[6] == s_inventory_raw.state);
    return (uint16_t)(info[7] | (info[8] << 8u));
}

/* An INFO that grants an offer for the R it copies into request. */
static void init_offer(const od_reply_t *rp, char request[INIT_REQUEST_SIZE])
{
    CHECK((init_info(rp, request) & OD_STORE_FLAG_INITIALIZE) != 0u);
}

static void refuse_init(const od_reply_t *rp, od_span_t request, uint8_t error)
{
    const uint8_t expected[] = { RESP_NACK, 0x58u, error, request.n > 2u ? request.p[2] : 0u };
    const unsigned erases = s_erase_attempts, programs = s_program_attempts;
    const unsigned writes = s_adopt_writes, formats = s_init_formats;
    const uint8_t record = s_init_record;
    expect_store(rp, true, request, od_span_make(expected, sizeof expected));
    CHECK(!s_adopt_held && !s_inventory_open && s_erase_attempts == erases &&
          s_program_attempts == programs);
    CHECK(s_adopt_writes == writes && s_init_formats == formats && s_init_nonce == 0u);
    CHECK(s_init_record == record);
    CHECK(memcmp(s_nor, s_init_region, sizeof s_init_region) == 0);
}

/* The offer is still held: a short reply budget refuses at step 8, which only an attempt with a
 * matching offer reaches. The probe consumes the offer. */
static void expect_offer_held(const od_reply_t *rp, od_span_t request)
{
    s_mtu = 12u + 3u + OD_SEC2_D2H_OVERHEAD - 1u;
    refuse_init(rp, request, OD_ERR_STORE_MTU);
    s_mtu = 247u;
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

/* The ACK for request is [06][id][new R]; returns the new R. */
static void expect_init_ack(const od_reply_t *rp, od_span_t request,
                            char new_binding[OD_STORE_BINDING_SIZE])
{
    CHECK(send_store(rp, true, request) == OD_CMD_OK);
    const uint8_t *ack = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(s_reply_calls == 1u && s_reply_len == OD_SEC2_D2H_OVERHEAD + 12u);
    CHECK(ack[0] == RESP_ACK && ack[1] == 0x58u && ack[2] == OD_STORE_INITIALIZE &&
          ack[3] == INIT_ID && memcmp(ack + 4u, request.p + 4u, OD_STORE_BINDING_SIZE) != 0);
    memcpy(new_binding, ack + 4u, OD_STORE_BINDING_SIZE);
}

#define INIT_FRAME(bytes, size) od_span_make((const uint8_t *)(bytes), (size))

static void test_initialize_offer_lifecycle(od_reply_t rp, char *init, od_span_t frame)
{
    CASE("owner authorization failure leaves the offer, before shape or media checks");
    init_offer(&rp, init);
    const unsigned snapshots = s_inventory_snapshots, opens = s_init_opens;
    s_sealed = false;
    STORE_EXCHANGE("\x00\x58\x06", "\xFF\x58\x06\x06");
    s_sealed = true;
    s_inventory_claim_mode = true;
    STORE_EXCHANGE("\x00\x58\x06", "\xFF\x58\x06\x06");
    refuse_init(&rp, frame, OD_ERR_STORE_FORBIDDEN);
    s_inventory_claim_mode = false;
    CHECK(s_inventory_snapshots == snapshots && s_init_opens == opens);
    expect_offer_held(&rp, frame);

    CASE("a malformed attempt consumes the offer without consulting media");
    static const char *const malformed[] = {
        "\x00\x58\x06\x07\x11\x22\x33\x44\x55\x66\x77\x88",         /* nine-byte body */
        "\x00\x58\x06\x07\x11\x22\x33\x44\x55\x66\x77\x88\x01\x00", /* trailing byte */
        "\x00\x58\x06\xFF\x11\x22\x33\x44\x55\x66\x77\x88\x01",     /* reserved ID */
        "\x00\x58\x06\x07\x00\x00\x00\x00\x00\x00\x00\x00\x01",     /* zero binding */
        "\x00\x58\x06",
    };
    static const size_t malformed_len[] = { 12u, 14u, 13u, 13u, 3u };
    for (size_t i = 0u; i < sizeof malformed_len / sizeof malformed_len[0]; ++i) {
        init_offer(&rp, init);
        const unsigned before = s_inventory_snapshots;
        refuse_init(&rp, INIT_FRAME(malformed[i], malformed_len[i]), OD_ERR_STORE_MALFORMED);
        CHECK(s_inventory_snapshots == before);
        refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    }
    static const uint8_t bad_states[] = {
        OD_STORE_STATE_ABSENT, OD_STORE_STATE_AVAILABLE, OD_STORE_STATE_READ_ONLY,
        OD_STORE_STATE_QUARANTINED, OD_STORE_STATE_UNKNOWN, 0xFFu,
    };
    for (size_t i = 0u; i < sizeof bad_states; ++i) {
        init_offer(&rp, init);
        init[12] = (char)bad_states[i];
        refuse_init(&rp, frame, OD_ERR_STORE_MALFORMED);
        init[12] = OD_STORE_STATE_FOREIGN;
        refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    }

    CASE("0x07 is reserved for every peer; it and other subcommands leave the offer");
    init_offer(&rp, init);
    STORE_EXCHANGE("\x00\x58\x07\x07\x11\x22\x33\x44\x55\x66\x77\x88"
                   "\x0D\x1C\x2B\x3A\x49\x58\x67\x76", "\xFF\x58\x02\x07");
    STORE_EXCHANGE("\x00\x58\x07", "\xFF\x58\x02\x07");
    s_inventory_claim_mode = true;
    STORE_EXCHANGE("\x00\x58\x07", "\xFF\x58\x02\x07");
    s_inventory_claim_mode = false;
    CHECK(send_store(&rp, true, STORE_FRAME("\x00\x58\x01\x00\x02")) == OD_CMD_OK);
    char other[OD_STORE_REF_SIZE + 5u] = "\x00\x58\x03";
    memcpy(other + 3u, init + 3u, OD_STORE_REF_SIZE);
    other[12] = 0;
    other[13] = 1;
    refuse_init(&rp, INIT_FRAME(other, 14u), OD_ERR_STORE_UNAVAILABLE);
    other[2] = OD_STORE_ADOPT;
    refuse_init(&rp, INIT_FRAME(other, 12u), OD_ERR_STORE_UNAVAILABLE);
    expect_offer_held(&rp, frame);

    CASE("any INFO clears the offer: another store, a refusal, or the same store unoffered");
    init_offer(&rp, init);
    CHECK(send_store(&rp, true, STORE_FRAME("\x00\x58\x02\xFE")) == OD_CMD_OK);
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    init_offer(&rp, init);
    STORE_EXCHANGE("\x00\x58\x02\x03", "\xFF\x58\x03\x02");
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    init_offer(&rp, init);
    STORE_EXCHANGE("\x00\x58\x02\xFF", "\xFF\x58\x01\x02");
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    init_offer(&rp, init);
    s_inventory_snapshot_error = OD_ERR_STORE_BUSY;
    STORE_EXCHANGE("\x00\x58\x02\x07", "\xFF\x58\x07\x02");
    s_inventory_snapshot_error = 0u;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    init_offer(&rp, init);
    s_inventory_claim_mode = true;
    CHECK((init_info(&rp, init) & OD_STORE_FLAG_INITIALIZE) == 0u);
    s_inventory_claim_mode = false;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    init_offer(&rp, init);
    s_write_peer = s_inventory_raw;
    ++s_write_peer.proof;
    CHECK(send_store(&rp, true, STORE_FRAME("\x00\x58\x02\xFE")) == OD_CMD_OK);
    CHECK(s_reply[OD_SEC2_D2H_OVERHEAD + 3u] == 0xFEu &&
          (s_reply[OD_SEC2_D2H_OVERHEAD + 7u] & OD_STORE_FLAG_INITIALIZE) != 0u);
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    s_write_peer = (od_store_inventory_snapshot_t){ 0 };

    CASE("one offer per session: a repeated INFO for the same store grants it again");
    init_offer(&rp, init);
    init_offer(&rp, init);
    expect_offer_held(&rp, frame);

    CASE("sleep clears the offer");
    init_offer(&rp, init);
    od_store_initialize_cancel();
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);

    CASE("session end clears the offer; another session's R needs its own offer");
    init_offer(&rp, init);
    ++s_inventory_session_generation;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    s_inventory_claim_mode = true;
    CHECK((init_info(&rp, init) & OD_STORE_FLAG_INITIALIZE) == 0u);
    s_inventory_claim_mode = false;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    init_offer(&rp, init);
    ++s_inventory_session_generation;
    s_inventory_claim_mode = true;
    CHECK((init_info(&rp, init) & OD_STORE_FLAG_INITIALIZE) == 0u);
    s_inventory_claim_mode = false;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);

    CASE("invalidating bindings, as a config change does, clears the offer");
    init_offer(&rp, init);
    char kept[OD_STORE_BINDING_SIZE];
    memcpy(kept, init + 4u, sizeof kept);
    od_store_inventory_invalidate_bindings();
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    init_offer(&rp, init);
    CHECK(memcmp(kept, init + 4u, sizeof kept) != 0);
    od_store_initialize_cancel();
}

static void test_initialize_refusal_order(od_reply_t rp, char *init, od_span_t frame,
                                          const od_store_evidence_t *proven)
{
    CASE("a reference already known stale refuses before ownership, even while busy");
    init_offer(&rp, init);
    s_init_open_error = OD_ERR_STORE_BUSY;
    unsigned opens = s_init_opens;
    ++init[4];
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    --init[4];
    CHECK(s_init_opens == opens);
    refuse_init(&rp, frame, OD_ERR_STORE_BUSY);
    init[3] = 2;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    init[3] = INIT_ID;
    retire_init_proof();
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    s_init_open_error = 0u;
    CHECK(s_init_opens == opens + 1u);
    describe_initializable(OD_STORE_STATE_FOREIGN);

    CASE("known recovery evidence refuses with RECOVERY before BUSY and leaves R current");
    init_offer(&rp, init);
    s_inventory_raw.state = OD_STORE_STATE_QUARANTINED;
    s_init_open_error = OD_ERR_STORE_BUSY;
    opens = s_init_opens;
    refuse_init(&rp, frame, OD_ERR_STORE_RECOVERY);
    CHECK(s_init_opens == opens);
    s_init_open_error = 0u;
    s_inventory_raw.state = OD_STORE_STATE_FOREIGN;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);

    CASE("a temporarily unavailable medium with proven continuity leaves R current");
    init_offer(&rp, init);
    s_inventory_raw.state = OD_STORE_STATE_UNKNOWN;
    refuse_init(&rp, frame, OD_ERR_STORE_UNAVAILABLE);
    s_inventory_raw.state = OD_STORE_STATE_ABSENT;
    refuse_init(&rp, frame, OD_ERR_STORE_UNAVAILABLE);
    s_inventory_raw.state = OD_STORE_STATE_FOREIGN;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);

    CASE("unavailability that leaves continuity uncertain invalidates R");
    init_offer(&rp, init);
    s_inventory_raw.state = OD_STORE_STATE_UNKNOWN;
    retire_init_proof();
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    describe_initializable(OD_STORE_STATE_FOREIGN);
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);

    CASE("a raw region no longer approved for initialization is UNSUPPORTED before BUSY");
    init_offer(&rp, init);
    s_inventory_raw.flags = 0u;
    s_init_open_error = OD_ERR_STORE_BUSY;
    opens = s_init_opens;
    refuse_init(&rp, frame, OD_ERR_STORE_UNSUPPORTED);
    CHECK(s_init_opens == opens);
    s_init_open_error = 0u;
    s_inventory_raw.flags = OD_STORE_FLAG_INITIALIZE;

    CASE("BUSY precedes a difference the locked re-proof would find, and leaves R current");
    init_offer(&rp, init);
    s_init_open_error = OD_ERR_STORE_BUSY;
    s_nor[1] = 'X';
    s_init_region[1] = 'X';
    refuse_init(&rp, frame, OD_ERR_STORE_BUSY);
    s_nor[1] = 'U';
    s_init_region[1] = 'U';
    s_init_open_error = 0u;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);

    CASE("a failed read under the lock with proven continuity gives IO before CONFLICT");
    init_offer(&rp, init);
    s_init_open_error = OD_ERR_STORE_IO;
    init[12] = OD_STORE_STATE_BLANK;
    refuse_init(&rp, frame, OD_ERR_STORE_IO);
    init[12] = OD_STORE_STATE_FOREIGN;
    s_init_open_error = 0u;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);

    CASE("a failed read that loses continuity invalidates R");
    init_offer(&rp, init);
    s_init_open_error = OD_ERR_STORE_STALE;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    s_init_open_error = 0u;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    describe_initializable(OD_STORE_STATE_FOREIGN);

    CASE("a changed format sector under the same state invalidates R before CONFLICT");
    init_offer(&rp, init);
    s_nor[1] = 'X';
    s_init_region[1] = 'X';
    init[12] = OD_STORE_STATE_BLANK;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    init[12] = OD_STORE_STATE_FOREIGN;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    describe_initializable(OD_STORE_STATE_FOREIGN);

    CASE("new recovery evidence under the lock invalidates R: route record, overlap, pending reset");
    init_offer(&rp, init);
    s_init_record = INIT_RECORD_CLEARING;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    s_init_record = INIT_RECORD_CLEAN;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    describe_initializable(OD_STORE_STATE_FOREIGN);
    od_store_evidence_t neighbour = *proven;
    neighbour.id = 0xFEu;
    neighbour.start = proven->length - OD_NOR_SECTOR_SIZE;
    neighbour.length = 2u * OD_NOR_SECTOR_SIZE;
    (void)init_journal(&neighbour, false, 0u);
    init_offer(&rp, init);
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    CHECK(s_init_invalidated);
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    describe_initializable(OD_STORE_STATE_FOREIGN);
    s_adopt_len = 0u;
    s_adopt_held = s_adopt_verified = true;
    CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_reset_begin(&s_adopt_records, NULL, 0u) == OD_STORE_RECORD_OK);
    s_adopt_held = false;
    init_offer(&rp, init);
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    CHECK(s_init_invalidated);
    s_adopt_len = 0u;
    describe_initializable(OD_STORE_STATE_FOREIGN);

    CASE("bounds that no longer match the approved region under the lock invalidate R");
    init_offer(&rp, init);
    s_init_evidence.length += OD_NOR_SECTOR_SIZE;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    CHECK(s_init_invalidated);
    s_init_evidence = *proven;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    describe_initializable(OD_STORE_STATE_FOREIGN);

    CASE("a state other than expected_state is CONFLICT before an absent offer");
    init_offer(&rp, init);
    init[12] = OD_STORE_STATE_BLANK;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFLICT);
    refuse_init(&rp, frame, OD_ERR_STORE_CONFLICT);
    init[12] = OD_STORE_STATE_FOREIGN;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    CHECK(!s_init_invalidated);

    CASE("an absent offer is CONFIRMATION before CAPACITY; CAPACITY precedes MTU");
    s_adopt_nvs_room = 0u;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    init_offer(&rp, init);
    s_mtu = 12u + 3u + OD_SEC2_D2H_OVERHEAD - 1u;
    refuse_init(&rp, frame, OD_ERR_STORE_CAPACITY);
    s_mtu = 247u;
    s_adopt_nvs_room = UINT32_MAX;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    init_offer(&rp, init);
    expect_offer_held(&rp, frame);
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
}

static void test_initialize_sd_and_adopted(od_reply_t rp, char *init, od_span_t frame)
{
    CASE("an SD store is UNSUPPORTED before BUSY, even with a current R, and is never offered");
    const od_store_inventory_snapshot_t sd = s_inventory_sd;
    s_inventory_sd = (od_store_inventory_snapshot_t){
        .proof = 0x2000u, .flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPT,
        .location = OD_STORE_LOCATION_REMOVABLE, .state = OD_STORE_STATE_READ_ONLY,
        .slot_count = 2u,
    };
    CHECK(send_store(&rp, true, STORE_FRAME("\x00\x58\x02\x02")) == OD_CMD_OK);
    char sd_init[INIT_REQUEST_SIZE] = "\x00\x58\x06\x02";
    memcpy(sd_init + 4u, s_reply + OD_SEC2_D2H_OVERHEAD + 26u, OD_STORE_BINDING_SIZE);
    sd_init[12] = OD_STORE_STATE_BLANK;
    s_inventory_open_error = OD_ERR_STORE_BUSY;
    const unsigned inventory_opens = s_inventory_opens;
    refuse_init(&rp, INIT_FRAME(sd_init, INIT_REQUEST_SIZE), OD_ERR_STORE_UNSUPPORTED);
    CHECK(s_inventory_opens == inventory_opens);
    s_inventory_open_error = 0u;
    s_inventory_sd.state = OD_STORE_STATE_BLANK;
    s_inventory_sd.flags = OD_STORE_FLAG_INITIALIZE;
    CHECK(send_store(&rp, true, STORE_FRAME("\x00\x58\x02\x02")) == OD_CMD_OK);
    CHECK((s_reply[OD_SEC2_D2H_OVERHEAD + 7u] & OD_STORE_FLAG_INITIALIZE) == 0u);
    s_inventory_sd = sd;

    CASE("a current adoption is never offered and is CONFLICT after BUSY and the re-proof");
    const od_store_inventory_snapshot_t raw = s_inventory_raw;
    const unsigned init_opens = s_init_opens;
    s_inventory_raw.state = OD_STORE_STATE_AVAILABLE;
    s_inventory_raw.flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPTED |
                            OD_STORE_FLAG_INITIALIZE;
    s_inventory_raw.slot_count = INIT_HEADERS;
    ++s_inventory_raw.proof;
    CHECK((init_info(&rp, init) & OD_STORE_FLAG_INITIALIZE) == 0u);
    const unsigned opens = s_inventory_opens, closes = s_inventory_closes;
    s_inventory_open_error = OD_ERR_STORE_BUSY;
    refuse_init(&rp, frame, OD_ERR_STORE_BUSY);
    s_inventory_open_error = 0u;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFLICT);
    init[12] = OD_STORE_STATE_BLANK;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFLICT);
    CHECK(s_inventory_opens == opens + 3u && s_inventory_closes == closes + 2u);
    s_inventory_close_error = OD_ERR_STORE_STALE;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    s_inventory_close_error = 0u;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    init[12] = OD_STORE_STATE_FOREIGN;

    CASE("an adopted compatible READ_ONLY layout, or an unadopted one, is CONFLICT");
    s_inventory_raw.state = OD_STORE_STATE_READ_ONLY;
    CHECK((init_info(&rp, init) & OD_STORE_FLAG_INITIALIZE) == 0u);
    refuse_init(&rp, frame, OD_ERR_STORE_CONFLICT);
    s_inventory_raw.flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPT;
    CHECK((init_info(&rp, init) & OD_STORE_FLAG_INITIALIZE) == 0u);
    refuse_init(&rp, frame, OD_ERR_STORE_CONFLICT);
    s_inventory_open_error = OD_ERR_STORE_STALE;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    s_inventory_open_error = 0u;
    CHECK(s_init_opens == init_opens);
    s_inventory_raw = raw;
    describe_initializable(OD_STORE_STATE_FOREIGN);
}

static void test_store_initialization(od_reply_t rp)
{
    char init[INIT_REQUEST_SIZE] = "\x00\x58\x06\x07";
    const od_span_t frame = INIT_FRAME(init, INIT_REQUEST_SIZE);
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
    init[12] = OD_STORE_STATE_FOREIGN;
    const unsigned erases = s_erase_attempts, programs = s_program_attempts;
    const unsigned saves = s_saves;

    CASE("only the owner's INFO offers INITIALIZE, with a read-only evidence binding");
    s_sealed = false;
    read_store_binding(&rp, init + 4u);
    CHECK(s_reply[7] == 0u && s_reply[8] == 0u && s_reply[6] == OD_STORE_STATE_FOREIGN);
    s_sealed = true;
    CHECK(init_info(&rp, init) == OD_STORE_FLAG_INITIALIZE);
    const uint8_t *info = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(info[18] == 0x00u && info[19] == 0x00u && info[20] == 0x0Fu && info[23] == 0x10u);
    od_store_initialize_cancel();
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    CHECK(s_init_opens == 1u && s_init_formats == 0u && s_init_finishes == 1u);

    test_initialize_offer_lifecycle(rp, init, frame);
    test_initialize_refusal_order(rp, init, frame, &proven);
    test_initialize_sd_and_adopted(rp, init, frame);

    CASE("space for every durable write is proven before the first erase");
    init_offer(&rp, init);
    s_adopt_nvs_room = 0u;
    refuse_init(&rp, frame, OD_ERR_STORE_CAPACITY);
    /* An empty journal needs no retirement and grows to its 20-byte header and one 48-byte
     * entry. */
    CHECK(s_init_retire_bytes == 0u && s_init_commit_bytes == 68u);
    init_offer(&rp, init);
    s_adopt_nvs_room = 67u;
    refuse_init(&rp, frame, OD_ERR_STORE_CAPACITY);
    s_adopt_nvs_room = UINT32_MAX;
    init_offer(&rp, init);
    s_init_recovery_full = true;
    refuse_init(&rp, frame, OD_ERR_STORE_CAPACITY);
    s_init_recovery_full = false;
    s_adopt_held = s_adopt_verified = true;
    CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
    for (uint8_t i = 0u; i < OD_STORE_RECORD_ACTIVE_MAX; ++i) {
        od_store_evidence_t other = proven;
        other.identity[0] = (uint8_t)(0x60u + i);
        CHECK(od_store_records_remember_legacy(&s_adopt_records, &other) == OD_STORE_RECORD_OK);
    }
    s_adopt_held = false;
    init_offer(&rp, init);
    refuse_init(&rp, frame, OD_ERR_STORE_CAPACITY);
    s_adopt_len = 0u;
    CHECK(s_erase_attempts == erases && s_program_attempts == programs && s_init_formats == 0u);

    CASE("a replaced medium at the final recheck refuses before any erase");
    init_offer(&rp, init);
    s_init_recheck_error = OD_ERR_STORE_STALE;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    CHECK(s_init_invalidated);
    s_init_recheck_error = 0u;
    describe_initializable(OD_STORE_STATE_FOREIGN);

    CASE("a session ending while the medium is re-proven refuses silently before the first write");
    init_offer(&rp, init);
    s_init_recheck_new_session = true;
    const unsigned rechecks = s_init_rechecks, session_writes = s_adopt_writes;
    CHECK(send_store(&rp, true, frame) == OD_CMD_NACK && s_reply_calls == 0u);
    s_init_recheck_new_session = false;
    CHECK(s_init_rechecks == rechecks + 1u && !s_adopt_held && s_adopt_writes == session_writes);
    CHECK(memcmp(s_nor, s_init_region, sizeof s_init_region) == 0 && !s_init_invalidated);

    CASE("claim mode entered while the medium is re-proven refuses before the first write");
    init_offer(&rp, init);
    s_init_recheck_claim_mode = true;
    refuse_init(&rp, frame, OD_ERR_STORE_FORBIDDEN);
    s_init_recheck_claim_mode = false;
    s_inventory_claim_mode = false;
    CHECK(s_init_rechecks == rechecks + 2u && !s_init_invalidated);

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
            init[12] = OD_STORE_STATE_FOREIGN;
            init_offer(&rp, init);
            const unsigned cut_erases = s_erase_attempts, cut_writes = s_adopt_writes;
            const uint8_t io[] = { RESP_NACK, 0x58u, OD_ERR_STORE_IO, OD_STORE_INITIALIZE };
            expect_store(&rp, true, frame, od_span_make(io, sizeof io));
            CHECK(!s_adopt_held && s_init_invalidated && s_init_nonce == 0u);
            CHECK(s_erase_attempts - cut_erases ==
                  (s_init_cut <= INIT_CUT_BEFORE_ERASE ? 0u : s_init_cut == INIT_CUT_ERASE ? 1u : 3u));
            CHECK(s_adopt_writes - cut_writes == journal + (s_init_cut >= INIT_CUT_COMMIT ? 1u : 0u));
            CHECK(s_init_record == (s_init_cut == INIT_CUT_CLEARING ? INIT_RECORD_CLEAN :
                                    s_init_cut <= INIT_CUT_PUBLISHING ? INIT_RECORD_CLEARING :
                                    s_init_cut <= INIT_CUT_CLEAR ? INIT_RECORD_PUBLISHING :
                                    INIT_RECORD_CLEAN));
            memcpy(s_init_region, s_nor, sizeof s_init_region);
            refuse_init(&rp, frame, OD_ERR_STORE_STALE);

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

            /* The old reference never reaches an erase; a new one needs fresh INFO and consent. */
            refuse_init(&rp, frame, OD_ERR_STORE_STALE);
            if (expected == OD_STORE_STATE_QUARANTINED) {
                CHECK(send_store(&rp, true, STORE_FRAME("\x00\x58\x02\x07")) == OD_CMD_OK);
                const uint8_t none[OD_STORE_BINDING_SIZE] = { 0 };
                CHECK(info[6] == OD_STORE_STATE_QUARANTINED && info[7] == 0u &&
                      memcmp(info + 26u, none, sizeof none) == 0);
            } else {
                const bool offered = (init_info(&rp, init) & OD_STORE_FLAG_INITIALIZE) != 0u;
                CHECK(offered == (expected == OD_STORE_STATE_FOREIGN ||
                                  expected == OD_STORE_STATE_BLANK));
                if (offered) {
                    od_store_initialize_cancel();
                    init[12] = (char)expected;
                }
                refuse_init(&rp, frame, offered ? OD_ERR_STORE_CONFIRMATION
                                                : OD_ERR_STORE_CONFLICT);
            }
        }
    }
    s_init_cut = INIT_NO_CUT;
    s_init_record = INIT_RECORD_CLEAN;
    init[12] = OD_STORE_STATE_INCOMPATIBLE;

    CASE("an earlier incompatible adoption is offered with an evidence binding, and needs space "
         "for its retirement and the commit before any erase");
    write_foreign_region();
    od_store_evidence_t old_layout = proven;
    old_layout.layout = 1u;
    const uint64_t old_nonce = init_journal(&old_layout, true, 0u);
    describe_initializable(OD_STORE_STATE_INCOMPATIBLE);
    s_inventory_raw.flags |= OD_STORE_FLAG_ADOPTED;
    init_offer(&rp, init);
    s_adopt_nvs_room = 135u;
    refuse_init(&rp, frame, OD_ERR_STORE_CAPACITY);
    CHECK(s_init_retire_bytes == 68u && s_init_commit_bytes == 68u);
    init_offer(&rp, init);
    s_nor[2] = 'Q';
    s_init_region[2] = 'Q';
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    describe_initializable(OD_STORE_STATE_INCOMPATIBLE);

    CASE("INITIALIZE replaces an adopted incompatible layout and ACKs a new adopted binding");
    s_adopt_nvs_room = 136u;
    init_offer(&rp, init);
    const unsigned ok_erases = s_erase_attempts, ok_programs = s_program_attempts;
    const unsigned ok_writes = s_adopt_writes;
    char new_binding[OD_STORE_BINDING_SIZE];
    expect_init_ack(&rp, frame, new_binding);
    CHECK(s_adopt_nvs_room == 0u);
    s_adopt_nvs_room = UINT32_MAX;
    CHECK(s_erase_attempts == ok_erases + 1u + INIT_HEADERS && s_program_attempts == ok_programs + 1u);
    /* One write retires the old incarnation before the erase, one commits the new one. */
    CHECK(s_adopt_writes == ok_writes + 2u && !s_init_invalidated && s_init_nonce > old_nonce);
    CHECK(memcmp(s_nor, s_init_prefix, sizeof s_init_prefix) == 0 &&
          s_nor[OD_NOR_SECTOR_SIZE] == 0xFFu && s_nor[2u * OD_NOR_SECTOR_SIZE] == 0xFFu);
    memcpy(s_init_region, s_nor, sizeof s_init_region);
    uint64_t nonce = 0u;
    CHECK(od_store_records_lookup(&s_adopt_records, &proven, &nonce) == OD_STORE_RECORD_ADOPTED &&
          nonce == s_init_nonce);
    CHECK(od_store_records_lookup(&s_adopt_records, &old_layout, &nonce) == OD_STORE_RECORD_BLOCKED);
    CHECK(od_store_mutation_guard(&s_adopt_records, &proven, s_init_nonce) == 0u);
    s_init_nonce = 0u;

    CASE("after success the old R is STALE; INFO reports the adopted layout with the ACK binding");
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    const uint16_t flags = init_info(&rp, init);
    CHECK((flags & OD_STORE_FLAG_ADOPTED) != 0u && (flags & OD_STORE_FLAG_INITIALIZE) == 0u);
    CHECK(memcmp(init + 4u, new_binding, sizeof new_binding) == 0 &&
          info[6] == OD_STORE_STATE_AVAILABLE);
    refuse_init(&rp, frame, OD_ERR_STORE_CONFLICT);
    CHECK(s_saves == saves);

    CASE("the canonical exchange: a BLANK region offered by INFO initializes on one request");
    memset(s_nor, 0xFF, INIT_REGION_BYTES);
    memcpy(s_init_region, s_nor, sizeof s_init_region);
    s_adopt_len = 0u;
    describe_initializable(OD_STORE_STATE_BLANK);
    init_offer(&rp, init);
    CHECK(info[6] == OD_STORE_STATE_BLANK && info[9] == 0u);
    init[12] = OD_STORE_STATE_BLANK;
    expect_init_ack(&rp, frame, new_binding);
    CHECK(s_init_nonce != 0u && memcmp(s_nor, s_init_prefix, sizeof s_init_prefix) == 0);
    memcpy(s_init_region, s_nor, sizeof s_init_region);
    s_init_nonce = 0u;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);

    CASE("admission spends the journal epoch for every publication, and nothing after the erase "
         "refuses what admission accepted");
    init[12] = OD_STORE_STATE_INCOMPATIBLE;
    for (uint64_t left = 3u; left >= 1u; --left) {
        write_foreign_region();
        (void)init_journal(&old_layout, true, UINT64_MAX - left);
        describe_initializable(OD_STORE_STATE_INCOMPATIBLE);
        init_offer(&rp, init);
        if (left == 1u) {
            refuse_init(&rp, frame, OD_ERR_STORE_CAPACITY);
            break;
        }
        const unsigned epoch_writes = s_adopt_writes;
        expect_init_ack(&rp, frame, new_binding);
        CHECK(s_adopt_writes == epoch_writes + 2u && s_init_nonce == UINT64_MAX - left + 2u);
        CHECK(od_store_records_lookup(&s_adopt_records, &proven, &nonce) ==
                  OD_STORE_RECORD_ADOPTED && nonce == s_init_nonce);
        s_init_nonce = 0u;
    }
    /* With nothing to retire one publication is enough. */
    write_foreign_region();
    (void)init_journal(&proven, false, UINT64_MAX - 1u);
    describe_initializable(OD_STORE_STATE_FOREIGN);
    init[12] = OD_STORE_STATE_FOREIGN;
    init_offer(&rp, init);
    const unsigned one_write = s_adopt_writes;
    expect_init_ack(&rp, frame, new_binding);
    CHECK(s_init_retire_bytes == 0u && s_adopt_writes == one_write + 1u &&
          s_init_nonce == UINT64_MAX);
    s_init_nonce = 0u;

    memcpy(s_nor, nor_before, sizeof s_nor);
    s_inventory_raw = (od_store_inventory_snapshot_t){ 0 };
    s_adopt_len = 0u;
    memset(&s_adopt_records, 0, sizeof s_adopt_records);
    od_store_inventory_invalidate_bindings();
    s_sealed = false;
}

#undef INIT_FRAME
