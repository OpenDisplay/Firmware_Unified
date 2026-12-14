/* The lease models read-only qualification of the selected store. The independent NVS
 * object takes the real F7 journal through an atomic replacement and readback. */
#include "od_hal_nvs.h"
#include "od_store_adopt.h"

enum adopt_fault { ADOPT_NO_CUT, ADOPT_CUT_BEFORE_COMMIT, ADOPT_CUT_AFTER_COMMIT };

static uint8_t s_adopt_blob[OD_STORE_RECORD_BYTES];
static uint32_t s_adopt_len;
static unsigned s_adopt_writes, s_adopt_opens, s_adopt_rechecks, s_adopt_finishes;
static od_store_records_t s_adopt_records;
static od_store_evidence_t s_adopt_evidence;
static uint64_t s_adopt_nonce;
static enum adopt_fault s_adopt_fault;
static uint8_t s_adopt_open_error, s_adopt_recheck_error;
static bool s_adopt_held, s_adopt_verified, s_adopt_invalidated, s_adopt_write_attempted;
static bool s_adopt_replace_session;
/* Free NVS space; each replacement consumes its length, as in a log-structured store. */
static uint32_t s_adopt_nvs_room = UINT32_MAX;

static od_store_inventory_snapshot_t *adoption_snapshot(void)
{
    return s_adopt_evidence.id == 2u ? &s_inventory_sd : &s_inventory_raw;
}

int od_hal_nvs_store_size(uint32_t *len)
{
    *len = s_adopt_len;
    return s_adopt_len == 0u ? OD_HAL_NVS_ENOENT : OD_HAL_NVS_OK;
}

int od_hal_nvs_store_read(uint32_t offset, void *buf, uint32_t len)
{
    if (offset > s_adopt_len || len > s_adopt_len - offset) {
        return OD_HAL_NVS_E2BIG;
    }
    memcpy(buf, s_adopt_blob + offset, len);
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_store_write(const void *record, uint32_t len)
{
    CHECK(s_adopt_held && s_adopt_verified && len <= sizeof s_adopt_blob);
    ++s_adopt_writes;
    s_adopt_write_attempted = true;
    if (s_adopt_fault == ADOPT_CUT_BEFORE_COMMIT || len > sizeof s_adopt_blob ||
        len > s_adopt_nvs_room) {
        return OD_HAL_NVS_EIO;
    }
    if (s_adopt_nvs_room != UINT32_MAX) {
        s_adopt_nvs_room -= len;
    }
    memcpy(s_adopt_blob, record, len);
    s_adopt_len = len;
    return s_adopt_fault == ADOPT_CUT_AFTER_COMMIT ? OD_HAL_NVS_EIO : OD_HAL_NVS_OK;
}

static void describe_adoption(od_store_record_access_t access)
{
    od_store_inventory_snapshot_t *snapshot = adoption_snapshot();
    snapshot->state = OD_STORE_STATE_READ_ONLY;
    snapshot->flags = OD_STORE_FLAG_SLOT_LIST;
    if (s_adopt_evidence.backend == OD_STORE_BACKEND_RAW) {
#if OD_STORE_ORDERED_NAV
        snapshot->flags |= s_display_fixture ? OD_STORE_FLAG_DISPLAY : OD_STORE_FLAG_SLOT_DETAIL;
#else
        snapshot->flags |= OD_STORE_FLAG_SLOT_DETAIL;
#endif
    }
    if (access == OD_STORE_RECORD_BLOCKED) {
        snapshot->state = OD_STORE_STATE_QUARANTINED;
        snapshot->flags = 0u;
    } else if (access == OD_STORE_RECORD_ADOPTED) {
        snapshot->state = OD_STORE_STATE_AVAILABLE;
        snapshot->flags |= OD_STORE_FLAG_ADOPTED;
    } else {
        snapshot->flags |= OD_STORE_FLAG_ADOPT;
    }
}

uint8_t od_store_adopt_app_open(const od_store_binding_t *binding, uint64_t proof,
                               od_store_adopt_lease_t *out)
{
    CHECK(!s_adopt_held && !s_inventory_open && binding->id == s_adopt_evidence.id &&
          proof == adoption_snapshot()->proof);
    ++s_adopt_opens;
    if (s_adopt_open_error != 0u) {
        return s_adopt_open_error;
    }
    if (binding->id == 2u) {
        CHECK(memcmp(s_inventory_sd_image[0], "OD\x01", 3u) == 0);
    }
    s_adopt_held = true;
    s_adopt_verified = false;
    s_adopt_write_attempted = false;
    *out = (od_store_adopt_lease_t){
        .records = &s_adopt_records,
        .evidence = s_adopt_evidence,
        .next_proof = proof + 1u,
    };
    return 0u;
}

uint8_t od_store_adopt_app_recheck(const od_store_binding_t *binding, uint64_t proof)
{
    CHECK(s_adopt_held && binding->id == s_adopt_evidence.id && proof == adoption_snapshot()->proof);
    ++s_adopt_rechecks;
    if (s_adopt_recheck_error == OD_ERR_STORE_STALE) {
        /* A replacement can have identical layout and image bytes. */
        ++s_adopt_evidence.identity[0];
    }
    s_adopt_verified = s_adopt_recheck_error == 0u;
    return s_adopt_recheck_error;
}

void od_store_adopt_app_finish(const od_store_binding_t *binding, uint64_t nonce, bool invalidate)
{
    CHECK(s_adopt_held && binding->id == s_adopt_evidence.id && !(nonce != 0u && invalidate));
    ++s_adopt_finishes;
    s_adopt_nonce = nonce;
    s_adopt_invalidated = invalidate;
    if (invalidate || nonce != 0u) {
        ++adoption_snapshot()->proof;
        if (nonce != 0u) {
            describe_adoption(OD_STORE_RECORD_ADOPTED);
            if (s_adopt_replace_session) {
                ++s_inventory_session_generation;
            }
        } else if (s_adopt_write_attempted) {
            describe_adoption(OD_STORE_RECORD_BLOCKED);
        }
    }
    s_adopt_held = false;
}

static void refuse_adoption(const od_reply_t *rp, bool protected, od_span_t request, uint8_t error)
{
    const uint8_t expected[] = { RESP_NACK, 0x58u, error, OD_STORE_ADOPT };
    const unsigned writes = s_adopt_writes;
    const unsigned finishes = s_adopt_finishes;
    expect_store(rp, protected, request, od_span_make(expected, sizeof expected));
    CHECK(!s_adopt_held && s_adopt_writes == writes);
    if (s_adopt_finishes != finishes) {
        CHECK(s_adopt_finishes == finishes + 1u && s_adopt_nonce == 0u);
        CHECK(s_adopt_invalidated == (error == OD_ERR_STORE_STALE));
    }
}

static void remember_legacy_medium(void)
{
    CHECK(!s_adopt_held);
    s_adopt_held = true;
    s_adopt_verified = true;
    CHECK(od_store_records_remember_legacy(&s_adopt_records, &s_adopt_evidence) == OD_STORE_RECORD_OK);
    s_adopt_held = false;
    uint64_t nonce = 1u;
    CHECK(od_store_records_lookup(&s_adopt_records, &s_adopt_evidence, &nonce) ==
          OD_STORE_RECORD_UNADOPTED);
    CHECK(nonce == 0u);
}

static void test_store_adoption(od_reply_t rp, const od_hal_spi_pins_t *pins)
{
    CASE("legacy listing and guarded writes work before adoption");
    CHECK(od_imgstore_mount(pins, 2u, sizeof s_frame));
    const uint8_t slot = od_store_status()->slot_count - 1u;
    const od_span_t operand = od_span_make(&slot, 1u);
    CHECK(od_store_begin(slot, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof s_frame));
    CHECK(od_store_write(s_frame, sizeof s_frame) && od_store_finish(NULL));
    EXPECT(od_cmd_app_flash_list, operand, OD_CMD_OK, 0, 0x48, 1,
           slot, 0xFC, 0x38, 0xEF, 0xA3, 0x37);

    static uint8_t image_before[sizeof s_nor];
    memcpy(image_before, s_nor, sizeof image_before);
    const unsigned programs = s_program_attempts, erases = s_erase_attempts, saves = s_saves;
    const od_store_binding_t *binding = od_store_registry_find(&s_inventory_registry, 7u);
    CHECK(binding != NULL);

    s_inventory_raw = (od_store_inventory_snapshot_t){
        .proof = 0x100u, .frame_bytes = 2u, .stride_bytes = OD_NOR_SECTOR_SIZE,
        .region_bytes = binding->length, .erase_bytes = OD_NOR_SECTOR_SIZE,
        .location = OD_STORE_LOCATION_MODULE, .slot_count = 8u,
    };
    const od_store_evidence_t proven = {
        .capacity = sizeof s_nor, .start = binding->offset, .length = binding->length,
        .layout = 1u, .identity = {0x31u, 0x32u}, .id = 7u, .backend = OD_STORE_BACKEND_RAW,
        .proven = true, .compatible = true,
    };
    s_adopt_evidence = proven;
    describe_adoption(OD_STORE_RECORD_UNADOPTED);

    char request[] = "\x00\x58\x05\x07\x00\x00\x00\x00\x00\x00\x00\x00";
    CASE("ADOPT owner authorization precedes shape validation and media access");
    const unsigned snapshots = s_inventory_snapshots, unauth_opens = s_adopt_opens;
    refuse_adoption(&rp, false, STORE_FRAME("\x00\x58\x05"), OD_ERR_STORE_FORBIDDEN);
    s_sealed = true;
    refuse_adoption(&rp, false, STORE_FRAME("\x00\x58\x05"), OD_ERR_STORE_FORBIDDEN);
    s_inventory_claim_mode = true;
    refuse_adoption(&rp, true, STORE_FRAME("\x00\x58\x05"), OD_ERR_STORE_FORBIDDEN);
    s_inventory_claim_mode = false;
    CHECK(s_inventory_snapshots == snapshots && s_adopt_opens == unauth_opens);
    refuse_adoption(&rp, true, STORE_FRAME("\x00\x58\x05"), OD_ERR_STORE_MALFORMED);
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_MALFORMED);
    CHECK(s_inventory_snapshots == snapshots && s_adopt_opens == unauth_opens);

    CASE("INFO offers read-only adoption before any write authority");
    read_store_binding(&rp, request + 4u);
    const uint8_t *info = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(info[6] == OD_STORE_STATE_READ_ONLY);
    CHECK(info[7] == (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL | OD_STORE_FLAG_ADOPT));
    CHECK(info[8] == 0u);

    CASE("ADOPT requires the INFO offer from the current sealed session");
    ++s_inventory_session_generation;
    const unsigned opens_before_session_change = s_adopt_opens;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
    CHECK(s_adopt_opens == opens_before_session_change);
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_ADOPT;
    read_store_binding(&rp, request + 4u);
    s_inventory_raw.flags |= OD_STORE_FLAG_ADOPT;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_UNSUPPORTED);
    CHECK(s_adopt_opens == opens_before_session_change);
    read_store_binding(&rp, request + 4u);

    CASE("ADOPT refuses contention and a short reply budget before publication");
    s_adopt_open_error = OD_ERR_STORE_BUSY;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_BUSY);
    s_adopt_open_error = 0u;
    s_mtu = 31u;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_MTU);
    s_mtu = 247u;

    CASE("current quarantine blocks adoption and a stale token takes precedence");
    describe_adoption(OD_STORE_RECORD_BLOCKED);
    const unsigned quarantine_opens = s_adopt_opens;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_RECOVERY);
    ++request[4];
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
    --request[4];
    CHECK(s_adopt_opens == quarantine_opens);
    describe_adoption(OD_STORE_RECORD_UNADOPTED);

    CASE("ADOPT checks compatible layout, physical proof and the approved raw region");
    s_adopt_evidence.compatible = false;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_UNSUPPORTED);
    s_adopt_evidence = proven;
    s_adopt_evidence.proven = false;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
    read_store_binding(&rp, request + 4u);
    s_adopt_evidence = proven;
    s_adopt_evidence.length -= OD_NOR_SECTOR_SIZE;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
    s_adopt_evidence = proven;
    read_store_binding(&rp, request + 4u);

    CASE("replacement between qualification and commit invalidates the binding with zero writes");
    s_adopt_recheck_error = OD_ERR_STORE_STALE;
    const unsigned rechecks = s_adopt_rechecks;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
    CHECK(s_adopt_rechecks == rechecks + 1u);
    s_adopt_recheck_error = 0u;
    const unsigned opens_after_swap = s_adopt_opens;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
    CHECK(s_adopt_opens == opens_after_swap);
    read_store_binding(&rp, request + 4u);

    CASE("the mutation guard denies an unadopted medium, including a zero nonce");
    CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
    CHECK(od_store_mutation_guard(&s_adopt_records, &s_adopt_evidence, 0u) == OD_ERR_STORE_FORBIDDEN);
    CHECK(od_store_mutation_guard(&s_adopt_records, &s_adopt_evidence, 1u) == OD_ERR_STORE_FORBIDDEN);

    CASE("an unreadable durable record refuses adoption before a metadata write");
    s_adopt_len = 1u;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_RECOVERY);
    CHECK(s_adopt_len == 1u);
    s_adopt_len = 0u;

    CASE("a cut on either side of commit invalidates the live token and preserves complete metadata");
    for (s_adopt_fault = ADOPT_CUT_BEFORE_COMMIT; s_adopt_fault <= ADOPT_CUT_AFTER_COMMIT;
         ++s_adopt_fault) {
        const unsigned writes = s_adopt_writes;
        const uint8_t io[] = { RESP_NACK, 0x58u, OD_ERR_STORE_IO, OD_STORE_ADOPT };
        expect_store(&rp, true, STORE_FRAME(request), od_span_make(io, sizeof io));
        CHECK(s_adopt_writes == writes + 1u && !s_adopt_held && s_adopt_invalidated &&
              s_adopt_nonce == 0u);
        CHECK(od_store_mutation_guard(&s_adopt_records, &s_adopt_evidence, 1u) ==
              OD_ERR_STORE_RECOVERY);
        const unsigned opens_after_cut = s_adopt_opens;
        refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
        CHECK(s_adopt_opens == opens_after_cut);

        /* Reboot with an empty RAM workspace, then independently identify the medium. */
        memset(&s_adopt_records, 0, sizeof s_adopt_records);
        od_store_inventory_invalidate_bindings();
        CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
        const od_store_record_access_t access = s_adopt_fault == ADOPT_CUT_BEFORE_COMMIT ?
                                              OD_STORE_RECORD_UNADOPTED : OD_STORE_RECORD_ADOPTED;
        uint64_t nonce = 0u;
        CHECK(od_store_records_lookup(&s_adopt_records, &s_adopt_evidence, &nonce) == access);
        CHECK((access == OD_STORE_RECORD_ADOPTED) == (nonce != 0u));
        CHECK(s_adopt_writes == writes + 1u);
        describe_adoption(access);
        read_store_binding(&rp, request + 4u);
    }
    s_adopt_fault = ADOPT_NO_CUT;

    CASE("rediscovery after a lost commit refuses automatic re-adoption");
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_CONFLICT);

    CASE("successful adoption preserves the journal for another medium and ACKs a new binding");
    od_store_evidence_t committed = s_adopt_evidence;
    uint64_t committed_nonce = 0u;
    CHECK(od_store_records_lookup(&s_adopt_records, &committed, &committed_nonce) ==
          OD_STORE_RECORD_ADOPTED);
    ++s_adopt_evidence.identity[0];
    ++s_inventory_raw.proof;
    describe_adoption(OD_STORE_RECORD_UNADOPTED);
    read_store_binding(&rp, request + 4u);
    const unsigned writes = s_adopt_writes;
    CHECK(send_store(&rp, true, STORE_FRAME(request)) == OD_CMD_OK);
    CHECK(s_adopt_writes == writes + 1u && !s_adopt_held && !s_adopt_invalidated &&
          s_adopt_nonce != 0u && s_adopt_nonce != committed_nonce);
    const uint8_t *ack = s_reply + OD_SEC2_D2H_OVERHEAD;
    const uint8_t prefix[] = { RESP_ACK, 0x58u, OD_STORE_ADOPT, 7u };
    CHECK(s_reply_calls == 1u && s_reply_len == OD_SEC2_D2H_OVERHEAD + sizeof request - 1u);
    CHECK(memcmp(ack, prefix, sizeof prefix) == 0);
    CHECK(memcmp(ack + 4u, request + 4u, OD_STORE_BINDING_SIZE) != 0);
    char new_binding[OD_STORE_BINDING_SIZE];
    memcpy(new_binding, ack + 4u, sizeof new_binding);
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
    read_store_binding(&rp, request + 4u);
    CHECK(memcmp(new_binding, request + 4u, sizeof new_binding) == 0);
    CHECK(info[6] == OD_STORE_STATE_AVAILABLE && (info[8] & 0x08u) != 0u);
    CHECK((info[7] & OD_STORE_FLAG_ADOPT) == 0u);
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_CONFLICT);

    CASE("the mutation guard binds the current nonce and denies ambiguous bounds");
    CHECK(od_store_mutation_guard(&s_adopt_records, &s_adopt_evidence, s_adopt_nonce) == 0u);
    CHECK(od_store_mutation_guard(&s_adopt_records, &committed, committed_nonce) == 0u);
    CHECK(od_store_mutation_guard(&s_adopt_records, &s_adopt_evidence, committed_nonce) ==
          OD_ERR_STORE_STALE);
    CHECK(od_store_mutation_guard(&s_adopt_records, &s_adopt_evidence, 0u) == OD_ERR_STORE_STALE);
    od_store_evidence_t ambiguous = s_adopt_evidence;
    ambiguous.length -= OD_NOR_SECTOR_SIZE;
    CHECK(od_store_mutation_guard(&s_adopt_records, &ambiguous, s_adopt_nonce) ==
          OD_ERR_STORE_RECOVERY);
    CHECK(s_adopt_writes == writes + 1u);

    CASE("a current manifest conflicting with durable bounds is refused under ownership");
    s_adopt_evidence.capacity -= OD_NOR_SECTOR_SIZE;
    ++s_inventory_raw.proof;
    describe_adoption(OD_STORE_RECORD_UNADOPTED);
    read_store_binding(&rp, request + 4u);
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_RECOVERY);

    CASE("losing the sealed session after a durable commit suppresses the ACK");
    s_adopt_evidence.capacity = proven.capacity;
    for (unsigned i = 2u; i + 1u < OD_STORE_RECORD_ACTIVE_MAX; ++i) {
        ++s_adopt_evidence.identity[0];
        ++s_inventory_raw.proof;
        describe_adoption(OD_STORE_RECORD_UNADOPTED);
        read_store_binding(&rp, request + 4u);
        s_adopt_replace_session = true;
        const unsigned writes_before_session_loss = s_adopt_writes;
        CHECK(send_store(&rp, true, STORE_FRAME(request)) == OD_CMD_NACK && s_reply_calls == 0u);
        s_adopt_replace_session = false;
        CHECK(s_adopt_writes == writes_before_session_loss + 1u && s_adopt_nonce != 0u);
        refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
        read_store_binding(&rp, request + 4u);
        CHECK(info[6] == OD_STORE_STATE_AVAILABLE);
        refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_CONFLICT);
    }
    CASE("full metadata refuses a new medium and keeps existing incarnations usable");
    ++s_adopt_evidence.identity[0];
    const od_store_evidence_t last = s_adopt_evidence;
    remember_legacy_medium();
    ++s_adopt_evidence.identity[0];
    ++s_inventory_raw.proof;
    describe_adoption(OD_STORE_RECORD_UNADOPTED);
    read_store_binding(&rp, request + 4u);
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_CAPACITY);
    CHECK(od_store_mutation_guard(&s_adopt_records, &committed, committed_nonce) == 0u);

    CASE("a full table still permits adopting a remembered legacy medium in place");
    s_adopt_evidence = last;
    ++s_inventory_raw.proof;
    read_store_binding(&rp, request + 4u);
    const unsigned legacy_writes = s_adopt_writes;
    const uint32_t legacy_len = s_adopt_len;
    CHECK(send_store(&rp, true, STORE_FRAME(request)) == OD_CMD_OK && s_adopt_nonce != 0u);
    const uint64_t last_nonce = s_adopt_nonce;
    CHECK(s_adopt_writes == legacy_writes + 1u && s_adopt_len == legacy_len);
    CHECK(od_store_mutation_guard(&s_adopt_records, &last, last_nonce) == 0u);
    CHECK(od_store_mutation_guard(&s_adopt_records, &committed, committed_nonce) == 0u);

    CASE("ADOPT refuses with zero writes after reboot into a pending F7 reset");
    s_adopt_held = true;
    s_adopt_verified = true;
    CHECK(od_store_records_reset_begin(&s_adopt_records, NULL, 0u) == OD_STORE_RECORD_OK);
    s_adopt_held = false;
    memset(&s_adopt_records, 0, sizeof s_adopt_records);
    od_store_inventory_invalidate_bindings();
    ++s_inventory_raw.proof;
    describe_adoption(OD_STORE_RECORD_UNADOPTED);
    read_store_binding(&rp, request + 4u);
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_RECOVERY);
    od_store_record_report_t report;
    CHECK(od_store_records_report(&s_adopt_records, &report) == OD_STORE_RECORD_OK);
    CHECK((report.flags & OD_STORE_REPORT_IN_PROGRESS) != 0u);

    CASE("unresolved F7 evidence blocks the same medium at a different location");
    s_adopt_held = true;
    s_adopt_verified = true;
    CHECK(od_store_records_reset_finish(&s_adopt_records, report.epoch) == OD_STORE_RECORD_OK);
    s_adopt_held = false;
    od_store_evidence_t moved = last;
    moved.id = 0xFEu;
    CHECK(od_store_mutation_guard(&s_adopt_records, &moved, last_nonce) == OD_ERR_STORE_RECOVERY);
    s_adopt_evidence = last;
    ++s_inventory_raw.proof;
    describe_adoption(OD_STORE_RECORD_UNADOPTED);
    read_store_binding(&rp, request + 4u);
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_RECOVERY);

    CASE("adoption and every refusal preserve all existing media bytes and config");
    CHECK(memcmp(s_nor, image_before, sizeof image_before) == 0);
    CHECK(s_program_attempts == programs && s_erase_attempts == erases && s_saves == saves);
    s_sealed = false;
    EXPECT(od_cmd_app_flash_list, operand, OD_CMD_OK, 0, 0x48, 1,
           slot, 0xFC, 0x38, 0xEF, 0xA3, 0x37);
    od_imgstore_unmount();
}

static void test_sd_adoption(od_reply_t rp)
{
    CASE("an upgraded SD card is readable and retains its remembered legacy evidence");
    uint8_t image_before[sizeof s_inventory_sd_image];
    memcpy(image_before, s_inventory_sd_image, sizeof image_before);
    s_adopt_len = 0u;
    CHECK(od_store_records_load(&s_adopt_records) == OD_STORE_RECORD_OK);
    s_adopt_evidence = (od_store_evidence_t){
        .capacity = sizeof s_inventory_sd_image, .layout = 1u, .identity = {0x52u, 0x13u},
        .id = 2u, .backend = OD_STORE_BACKEND_SD, .proven = true, .compatible = true,
    };
    remember_legacy_medium();
    s_inventory_sd.proof = 0x200u;
    s_inventory_sd.frame_bytes = 2u;
    s_inventory_sd.slot_count = 1u;
    describe_adoption(OD_STORE_RECORD_UNADOPTED);
    const char info_request[] = "\x00\x58\x02\x02";
    CHECK(send_store(&rp, false, STORE_FRAME(info_request)) == OD_CMD_OK);
    CHECK(s_reply[7] == (OD_STORE_FLAG_LEGACY | OD_STORE_FLAG_SLOT_LIST));

    s_sealed = true;
    s_inventory_claim_mode = true;
    CHECK(send_store(&rp, true, STORE_FRAME(info_request)) == OD_CMD_OK);
    const uint8_t *info = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(info[7] == (OD_STORE_FLAG_LEGACY | OD_STORE_FLAG_SLOT_LIST));
    s_inventory_claim_mode = false;
    CHECK(send_store(&rp, true, STORE_FRAME(info_request)) == OD_CMD_OK);
    CHECK(info[4] == OD_STORE_BACKEND_SD && info[6] == OD_STORE_STATE_READ_ONLY);
    CHECK(info[7] == (OD_STORE_FLAG_LEGACY | OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPT));
    const uint8_t no_raw_geometry[12] = {0};
    CHECK(memcmp(info + 14u, no_raw_geometry, sizeof no_raw_geometry) == 0);
    char request[] = "\x00\x58\x05\x02\x00\x00\x00\x00\x00\x00\x00\x00";
    memcpy(request + 4u, info + 26u, OD_STORE_BINDING_SIZE);

    char list[] = "\x00\x58\x03\x02\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01";
    memcpy(list + 4u, request + 4u, OD_STORE_BINDING_SIZE);
    CHECK(send_store(&rp, true, STORE_FRAME(list)) == OD_CMD_OK);
    const uint8_t slot[] = { 0u, OD_SLOT_VALID, 0x38u, 0xEFu, 0xA3u, 0x37u };
    CHECK(s_reply_len == OD_SEC2_D2H_OVERHEAD + 14u + sizeof slot);
    CHECK(memcmp(s_reply + OD_SEC2_D2H_OVERHEAD + 14u, slot, sizeof slot) == 0);
    CHECK(od_store_mutation_guard(&s_adopt_records, &s_adopt_evidence, 0u) == OD_ERR_STORE_FORBIDDEN);

    CASE("ADOPT rejects an SD lease with forbidden raw bounds and leaves the card unchanged");
    s_adopt_evidence.length = 512u;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
    s_adopt_evidence.length = 0u;
    CHECK(memcmp(image_before, s_inventory_sd_image, sizeof image_before) == 0);

    CASE("SD adoption upgrades the existing device record in place and preserves the card image");
    CHECK(send_store(&rp, true, STORE_FRAME(info_request)) == OD_CMD_OK);
    memcpy(request + 4u, info + 26u, OD_STORE_BINDING_SIZE);
    const uint32_t length_before = s_adopt_len;
    const unsigned writes_before = s_adopt_writes;
    CHECK(send_store(&rp, true, STORE_FRAME(request)) == OD_CMD_OK && s_adopt_nonce != 0u);
    CHECK(s_reply_calls == 1u && s_reply_len == OD_SEC2_D2H_OVERHEAD + sizeof request - 1u);
    CHECK(memcmp(info, request, 4u) == 0);
    CHECK(memcmp(info + 4u, request + 4u, OD_STORE_BINDING_SIZE) != 0);
    CHECK(s_adopt_len == length_before && s_adopt_writes == writes_before + 1u);
    CHECK(od_store_mutation_guard(&s_adopt_records, &s_adopt_evidence, s_adopt_nonce) == 0u);
    CHECK(memcmp(image_before, s_inventory_sd_image, sizeof image_before) == 0);
    s_inventory_sd = (od_store_inventory_snapshot_t){ .location = OD_STORE_LOCATION_REMOVABLE,
                                                     .state = OD_STORE_STATE_ABSENT };
    od_store_inventory_invalidate_bindings();
    s_adopt_len = 0u;
    memset(&s_adopt_records, 0, sizeof s_adopt_records);
    s_sealed = false;
}

#if OD_STORE_ORDERED_NAV
bool od_action_busy(void) { return false; }
bool od_action_app_display_busy(void) { return opendisplay_display_config_busy(); }

uint64_t od_slideshow_app_incarnation(const od_store_binding_t *binding, uint64_t proof)
{
    uint64_t nonce = 0u;
    CHECK(s_inventory_open && binding->id == s_adopt_evidence.id &&
          proof == adoption_snapshot()->proof);
    CHECK(od_store_records_lookup(&s_adopt_records, &s_adopt_evidence, &nonce) ==
          OD_STORE_RECORD_ADOPTED);
    return nonce;
}

static void test_ordered_adoption(od_reply_t rp)
{
    const od_store_binding_t *binding = od_store_registry_find(&s_inventory_registry, 7u);
    CHECK(binding != NULL);
    s_adopt_evidence = (od_store_evidence_t){
        .capacity = sizeof s_nor, .start = binding->offset, .length = binding->length,
        .layout = 1u, .identity = {0x32u, 0x42u}, .id = 7u, .backend = OD_STORE_BACKEND_RAW,
        .proven = true, .compatible = true,
    };
    s_inventory_raw = (od_store_inventory_snapshot_t){
        .proof = 0x1000u, .location = OD_STORE_LOCATION_MODULE, .slot_count = DISPLAY_TEST_SLOT + 1u,
    };
    s_sealed = true;
    s_display_fixture = true;
    od_slideshow_reset();
    describe_adoption(OD_STORE_RECORD_UNADOPTED);

    char adopt[] = "\x00\x58\x05\x07\x00\x00\x00\x00\x00\x00\x00\x00";
    uint8_t display[DISPLAY_TEST_REQUEST_SIZE] = {
        0u, 0x58u, 0x09u, 7u, [12] = DISPLAY_TEST_SLOT, 0x40u, 0x30u, 0x20u, 0x10u,
    };
    const char config[] = "\x00\x58\x10\x01\x01\x07";
    const char slideshow_info[] = "\x00\x58\x0F";
    const char empty_status[] = "\x00\x58\x0F\x01\x01\x07\x00";

    CASE("an unadopted ordered source offers ADOPT but refuses DISPLAY and NEXT");
    STORE_EXCHANGE(config, config);
    read_display_binding(&rp, 7u, display + 4u, false);
    const uint8_t *info = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK((info[7] & OD_STORE_FLAG_ADOPT) != 0u);
    memcpy(adopt + 4u, display + 4u, OD_STORE_BINDING_SIZE);
    const unsigned opens_unadopted = s_inventory_opens;
    expect_display(&rp, display, OD_ERR_STORE_FORBIDDEN);
    CHECK(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && !od_store_display_pending());
    CHECK(s_inventory_opens == opens_unadopted);
    STORE_EXCHANGE(slideshow_info, empty_status);

    CASE("a stale adoption lease retires its proof for DISPLAY and ordered navigation");
    const uint64_t rejected_proof = s_inventory_raw.proof;
    s_adopt_recheck_error = OD_ERR_STORE_STALE;
    refuse_adoption(&rp, true, STORE_FRAME(adopt), OD_ERR_STORE_STALE);
    s_adopt_recheck_error = 0u;
    CHECK(od_store_display_proof_invalidated(7u, rejected_proof));
    expect_display(&rp, display, OD_ERR_STORE_STALE);
    CHECK(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && !od_store_display_pending());

    CASE("ADOPT retires the previous proof and enables DISPLAY using its ACK binding");
    read_display_binding(&rp, 7u, display + 4u, false);
    memcpy(adopt + 4u, display + 4u, OD_STORE_BINDING_SIZE);
    const uint64_t unadopted_proof = s_inventory_raw.proof;
    CHECK(send_store(&rp, true, STORE_FRAME(adopt)) == OD_CMD_OK);
    uint8_t adopted_binding[OD_STORE_BINDING_SIZE];
    memcpy(adopted_binding, info + 4u, sizeof adopted_binding);
    CHECK(od_store_display_proof_invalidated(7u, unadopted_proof));
    CHECK(!od_store_display_proof_invalidated(7u, s_inventory_raw.proof));
    expect_display(&rp, display, OD_ERR_STORE_STALE);
    memcpy(display + 4u, adopted_binding, sizeof adopted_binding);
    expect_display(&rp, display, 0u);
    CHECK(od_store_display_pending());
    od_store_display_drop();

    read_display_binding(&rp, 7u, display + 4u, true);
    CHECK(memcmp(adopted_binding, display + 4u, sizeof adopted_binding) == 0);
    CHECK((info[7] & OD_STORE_FLAG_ADOPT) == 0u &&
          (info[8] & (OD_STORE_FLAG_ADOPTED >> 8u)) != 0u);

    CASE("ordered NEXT publishes the new binding and the adopted incarnation");
    CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && od_store_display_pending());
    CHECK(od_store_display_service() && !od_store_display_pending());
    expect_glass(7u, OD_STORE_DISPLAY_ORDINARY, 0u);
    od_store_display_identity_t image;
    CHECK(od_store_display_glass(&image) && image.incarnation == s_adopt_nonce);
    CHECK(send_store(&rp, true, STORE_FRAME(slideshow_info)) == OD_CMD_OK);
    CHECK(info[6] == (OD_SLIDESHOW_STATUS_CURSOR | OD_SLIDESHOW_STATUS_GLASS));
    CHECK(memcmp(info + 8u, adopted_binding, sizeof adopted_binding) == 0);
    CHECK(memcmp(info + 18u, adopted_binding, sizeof adopted_binding) == 0);

    CASE("a retired but still cached adopted proof is unavailable to playback");
    od_store_display_invalidate(7u, s_inventory_raw.proof);
    const unsigned snapshots = s_inventory_snapshots, opens = s_inventory_opens;
    expect_display(&rp, display, OD_ERR_STORE_STALE);
    CHECK(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && !od_store_display_pending());
    CHECK(s_inventory_snapshots == snapshots && s_inventory_opens == opens);
    STORE_EXCHANGE(slideshow_info, empty_status);
    s_display_fixture = false;
    s_sealed = false;
}
#endif
