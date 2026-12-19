/* The lease models read-only qualification of the selected store and its live mark. The mark
 * hook is the target's page-log or OWNER.ODM write; this fake checks what shared code hands it. */
#include "od_store_adopt.h"
#include "od_store_mark.h"

static const uint8_t s_adopt_uid[8] = { 0xD1u, 0xD2u, 0xD3u, 0xD4u, 0xD5u, 0xD6u, 0xD7u, 0xD8u };
static od_store_mark_live_t s_adopt_live;
static uint8_t s_adopt_id;
static uint8_t s_adopt_mark[OD_STORE_MARK_SIZE];
static unsigned s_adopt_writes, s_adopt_opens, s_adopt_rechecks, s_adopt_finishes;
static uint64_t s_adopt_nonce;
static uint8_t s_adopt_open_error, s_adopt_recheck_error, s_adopt_mark_error;
/* A failing mark write that still reached the medium: a cut after the program completed. */
static bool s_adopt_mark_lands;
static bool s_adopt_held, s_adopt_verified, s_adopt_invalidated;
static bool s_adopt_replace_session, s_adopt_claim;
static od_legacy_mark_t s_legacy_mark = OD_LEGACY_MARK_UNADOPTED;

void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, s_adopt_uid, sizeof s_adopt_uid); }

od_legacy_mark_t od_store_adopt_app_legacy_mark(bool erase)
{
    (void)erase;
    return s_legacy_mark;
}

static od_store_inventory_snapshot_t *adoption_snapshot(void)
{
    return s_adopt_id == 2u ? &s_inventory_sd : &s_inventory_raw;
}

/* A fresh medium in store id, carrying no mark of this device. */
static void adopt_medium(uint8_t id, uint8_t tag)
{
    s_adopt_id = id;
    s_adopt_live = (od_store_mark_live_t){ .bind = 0x1000u + tag, .room = true };
    memset(s_adopt_live.medium, tag, sizeof s_adopt_live.medium);
}

static void describe_adoption(bool adopted)
{
    od_store_inventory_snapshot_t *snapshot = adoption_snapshot();
    snapshot->state = adopted ? OD_STORE_STATE_AVAILABLE : OD_STORE_STATE_READ_ONLY;
    snapshot->flags = OD_STORE_FLAG_SLOT_LIST;
    if (s_adopt_id != 2u) {
#if OD_STORE_ORDERED_NAV
        snapshot->flags |= s_display_fixture ? OD_STORE_FLAG_DISPLAY : OD_STORE_FLAG_SLOT_DETAIL;
#else
        snapshot->flags |= OD_STORE_FLAG_SLOT_DETAIL;
#endif
    }
    snapshot->flags |= adopted ? OD_STORE_FLAG_ADOPTED : OD_STORE_FLAG_ADOPT;
}

uint8_t od_store_adopt_app_open(const od_store_binding_t *binding, uint64_t proof,
                               od_store_adopt_lease_t *out)
{
    CHECK(!s_adopt_held && !s_inventory_open && binding->id == s_adopt_id &&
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
    *out = (od_store_adopt_lease_t){ .live = s_adopt_live, .next_proof = proof + 1u };
    return 0u;
}

uint8_t od_store_adopt_app_recheck(const od_store_binding_t *binding, uint64_t proof)
{
    CHECK(s_adopt_held && binding->id == s_adopt_id && proof == adoption_snapshot()->proof);
    ++s_adopt_rechecks;
    if (s_adopt_recheck_error == OD_ERR_STORE_STALE) {
        /* A replacement can have identical layout and image bytes. */
        ++s_adopt_live.medium[0];
    }
    s_adopt_verified = s_adopt_recheck_error == 0u;
    return s_adopt_recheck_error;
}

uint8_t od_store_adopt_app_mark(const od_store_binding_t *binding,
                                const uint8_t mark[OD_STORE_MARK_SIZE])
{
    od_store_mark_t decoded;
    uint8_t device[OD_STORE_MARK_ID_SIZE];

    CHECK(s_adopt_held && s_adopt_verified && binding->id == s_adopt_id);
    CHECK(od_store_mark_decode(mark, &decoded) && decoded.nonce != 0u);
    od_store_mark_device(device);
    CHECK(memcmp(decoded.device, device, sizeof device) == 0);
    CHECK(memcmp(decoded.medium, s_adopt_live.medium, sizeof decoded.medium) == 0 &&
          decoded.bind == s_adopt_live.bind);
    ++s_adopt_writes;
    if (s_adopt_mark_error == 0u || s_adopt_mark_lands) {
        memcpy(s_adopt_mark, mark, sizeof s_adopt_mark);
        s_adopt_live.nonce = decoded.nonce;
    }
    return s_adopt_mark_error;
}

bool od_store_adopt_app_finish(const od_store_binding_t *binding, uint64_t nonce, bool invalidate)
{
    CHECK(s_adopt_held && binding->id == s_adopt_id && !(nonce != 0u && invalidate));
    ++s_adopt_finishes;
    s_adopt_nonce = nonce;
    s_adopt_invalidated = invalidate;
    if (invalidate || nonce != 0u) {
        ++adoption_snapshot()->proof;
        describe_adoption(s_adopt_live.nonce != 0u);
        if (nonce != 0u && s_adopt_replace_session) {
            ++s_inventory_session_generation;
        }
        if (nonce != 0u && s_adopt_claim) {
            s_locked = true;
        }
    }
    s_adopt_held = false;
    return true;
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

/* Run a legacy slot handler with an explicit was_protected; the reply is read as plaintext. */
static od_cmd_result_t run_legacy(od_cmd_result_t (*handler)(const od_cmd_ctx_t *, od_span_t),
                                  const od_reply_t *owner, od_span_t body, bool protected)
{
    od_tx_reservation_t reservation;

    s_reply_calls = 0u;
    CHECK(od_txq_reserve(2u, &reservation) == OD_TXQ_OK);
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(*owner, &reservation, (uint16_t)(body.n + 2u),
                                             protected);
    const od_cmd_result_t result = handler(&ctx, body);
    od_txq_release(&reservation);
    (void)od_txq_process();
    return result;
}

static bool legacy_reply_is(const uint8_t *expected, size_t len)
{
    const size_t offset = s_sealed ? OD_SEC2_D2H_OVERHEAD : 0u;
    return s_reply_calls == 1u && s_reply_len == offset + len &&
           memcmp(s_reply + offset, expected, len) == 0;
}

/* Legacy ERASE, PRELOAD and an armed START on an adopted store, with a mark in page 1 of the
 * format sector that none of them may touch. */
static void test_legacy_owner(od_reply_t rp, uint8_t slot)
{
    const od_span_t operand = od_span_make(&slot, 1u);
    const od_span_t empty = od_span_make(NULL, 0u);
    const uint8_t refused_erase[] = { RESP_ACK, 0x49u, RESP_AUTH_REQUIRED };
    const uint8_t refused_preload[] = { RESP_ACK, 0x4Au, RESP_AUTH_REQUIRED };
    const uint32_t mark_page = (uint32_t)OD_STORE_MARK_PAGE_FIRST * OD_STORE_MARK_PAGE_SIZE;
    static uint8_t mark_pages[OD_STORE_MARK_PAGES * OD_STORE_MARK_PAGE_SIZE];

    memset(s_nor + mark_page, 0xFF, sizeof mark_pages);
    memcpy(s_nor + mark_page, s_adopt_mark, sizeof s_adopt_mark);
    memcpy(mark_pages, s_nor + mark_page, sizeof mark_pages);
    s_legacy_mark = OD_LEGACY_MARK_ADOPTED;

    const uint8_t armed[] = { RESP_ACK, 0x4Au, slot };
    const uint8_t erased[] = { RESP_ACK, 0x49u, slot };
    const uint8_t all = 0xFFu;
    const uint8_t erased_all[] = { RESP_ACK, 0x49u, 0xFFu };

    CASE("an unclaimed device admits legacy ERASE and PRELOAD on an adopted store in plaintext");
    s_sealed = false;
    CHECK(run_legacy(od_cmd_app_flash_preload, &rp, operand, false) == OD_CMD_OK &&
          legacy_reply_is(armed, sizeof armed));
    CHECK(od_cmd_flash_take_arm(&rp) == slot);
    CHECK(run_legacy(od_cmd_app_flash_erase, &rp, operand, false) == OD_CMD_OK &&
          legacy_reply_is(erased, sizeof erased));
    CHECK(run_legacy(od_cmd_app_flash_erase, &rp, od_span_make(&all, 1u), false) == OD_CMD_OK &&
          legacy_reply_is(erased_all, sizeof erased_all));
    CHECK(memcmp(s_nor + mark_page, mark_pages, sizeof mark_pages) == 0);

    CASE("an unreadable or unproven mark, and a LOCKED device, still refuse");
    s_legacy_mark = OD_LEGACY_MARK_UNREADABLE;
    CHECK(run_legacy(od_cmd_app_flash_erase, &rp, operand, false) == OD_CMD_OK &&
          legacy_reply_is(refused_erase, sizeof refused_erase));
    CHECK(run_legacy(od_cmd_app_flash_preload, &rp, operand, false) == OD_CMD_OK &&
          legacy_reply_is(refused_preload, sizeof refused_preload));
    s_legacy_mark = OD_LEGACY_MARK_ADOPTED;
    CHECK(od_cmd_flash_owner_allows(OD_LEGACY_MARK_ADOPTED, false));
    CHECK(!od_cmd_flash_owner_allows(OD_LEGACY_MARK_UNREADABLE, false));
    CHECK(!od_cmd_flash_owner_allows(OD_LEGACY_MARK_UNPROVEN, false));
    s_locked = true;
    CHECK(!od_cmd_flash_owner_allows(OD_LEGACY_MARK_ADOPTED, false));
    s_locked = false;

    CASE("a claimed device refuses them outside the owner's session, and admits them inside it");
    s_sealed = true;
    CHECK(run_legacy(od_cmd_app_flash_erase, &rp, operand, false) == OD_CMD_OK &&
          legacy_reply_is(refused_erase, sizeof refused_erase));
    CHECK(run_legacy(od_cmd_app_flash_erase, &rp, empty, false) == OD_CMD_OK &&
          legacy_reply_is(refused_erase, sizeof refused_erase));
    CHECK(run_legacy(od_cmd_app_flash_erase, &rp, od_span_make(&all, 1u), false) == OD_CMD_OK &&
          legacy_reply_is(refused_erase, sizeof refused_erase));
    CHECK(run_legacy(od_cmd_app_flash_preload, &rp, operand, false) == OD_CMD_OK &&
          legacy_reply_is(refused_preload, sizeof refused_preload));
    CHECK(od_cmd_flash_take_arm(&rp) == OD_FLASH_ARM_NONE);
    CHECK(run_legacy(od_cmd_app_flash_preload, &rp, operand, true) == OD_CMD_OK &&
          legacy_reply_is(armed, sizeof armed));

    CASE("an armed START rechecks the owner before opening the slot");
    s_sealed = false;
    s_claimed = true;
    const unsigned programs = s_program_attempts, erases = s_erase_attempts;
    CHECK(run_legacy(od_xfer_direct_start, &rp, empty, false) == OD_CMD_NACK);
    CHECK(s_reply_calls == 1u && s_reply[0] == RESP_NACK && s_reply[1] == 0x70u);
    CHECK(!od_store_storing() && !od_xfer_active());
    CHECK(s_program_attempts == programs && s_erase_attempts == erases);
    CHECK(od_cmd_flash_take_arm(&rp) == OD_FLASH_ARM_NONE);

    CASE("the owner's legacy ERASE_ALL clears slots and leaves the format sector's mark pages");
    s_claimed = false;
    s_sealed = true;
    CHECK(run_legacy(od_cmd_app_flash_erase, &rp, od_span_make(&all, 1u), true) == OD_CMD_OK &&
          legacy_reply_is(erased_all, sizeof erased_all));
    CHECK(memcmp(s_nor + mark_page, mark_pages, sizeof mark_pages) == 0);
#if OD_STORE_SLIDESHOW && !OD_STORE_ORDERED_NAV
    s_slideshow_legacy_erases = 0u; /* test_slideshow_sources counts its own legacy erases */
#endif
    s_sealed = false;
    s_legacy_mark = OD_LEGACY_MARK_UNADOPTED;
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
    adopt_medium(7u, 0x31u);
    describe_adoption(false);

    char request[] = "\x00\x58\x05\x07\x00\x00\x00\x00\x00\x00\x00\x00";
    CASE("ADOPT authorization precedes shape validation and media access");
    const unsigned snapshots = s_inventory_snapshots, unauth_opens = s_adopt_opens;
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

    CASE("ADOPT refuses contention and a short reply budget before any mark");
    s_adopt_open_error = OD_ERR_STORE_BUSY;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_BUSY);
    s_adopt_open_error = 0u;
    s_mtu = 31u;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_MTU);
    s_mtu = 247u;

    CASE("a full mark log is CAPACITY, and a live mark of this device is CONFLICT, before any mark");
    s_adopt_live.room = false;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_CAPACITY);
    s_adopt_live.room = true;
    s_adopt_live.nonce = 0x5A5A5A5Au;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_CONFLICT);
    s_adopt_live.nonce = 0u;

    CASE("replacement between qualification and commit invalidates the binding with no mark");
    s_adopt_recheck_error = OD_ERR_STORE_STALE;
    const unsigned rechecks = s_adopt_rechecks;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
    CHECK(s_adopt_rechecks == rechecks + 1u);
    s_adopt_recheck_error = 0u;
    const unsigned opens_after_swap = s_adopt_opens;
    refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
    CHECK(s_adopt_opens == opens_after_swap);
    read_store_binding(&rp, request + 4u);

    CASE("the mutation guard admits only the mark nonce the lease expects");
    CHECK(od_store_mutation_guard(0u, 0u) == OD_ERR_STORE_FORBIDDEN);
    CHECK(od_store_mutation_guard(0u, 5u) == OD_ERR_STORE_FORBIDDEN);
    CHECK(od_store_mutation_guard(5u, 5u) == 0u);
    CHECK(od_store_mutation_guard(5u, 6u) == OD_ERR_STORE_STALE);
    CHECK(od_store_mutation_guard(5u, 0u) == OD_ERR_STORE_STALE);

    CASE("a cut on either side of the mark write invalidates the token; the medium decides after");
    for (int landed = 0; landed < 2; ++landed) {
        const unsigned writes = s_adopt_writes;
        const uint8_t io[] = { RESP_NACK, 0x58u, OD_ERR_STORE_IO, OD_STORE_ADOPT };
        s_adopt_mark_error = OD_ERR_STORE_IO;
        s_adopt_mark_lands = landed != 0;
        expect_store(&rp, true, STORE_FRAME(request), od_span_make(io, sizeof io));
        s_adopt_mark_error = 0u;
        s_adopt_mark_lands = false;
        CHECK(s_adopt_writes == writes + 1u && !s_adopt_held && s_adopt_invalidated &&
              s_adopt_nonce == 0u);
        const unsigned opens_after_cut = s_adopt_opens;
        refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_STALE);
        CHECK(s_adopt_opens == opens_after_cut);

        /* Reboot: adoption is whatever the medium's mark says. */
        od_store_inventory_invalidate_bindings();
        CHECK((s_adopt_live.nonce != 0u) == (landed != 0));
        read_store_binding(&rp, request + 4u);
        CHECK(info[6] == (landed ? OD_STORE_STATE_AVAILABLE : OD_STORE_STATE_READ_ONLY));
        if (landed) {
            CASE("rediscovery of a mark that landed refuses re-adoption");
            refuse_adoption(&rp, true, STORE_FRAME(request), OD_ERR_STORE_CONFLICT);
        }
    }

    CASE("successful adoption writes this device's mark naming the live medium and ACKs a new binding");
    const uint64_t landed_nonce = s_adopt_live.nonce;
    adopt_medium(7u, 0x32u);
    ++s_inventory_raw.proof;
    describe_adoption(false);
    read_store_binding(&rp, request + 4u);
    const unsigned writes = s_adopt_writes;
    CHECK(send_store(&rp, true, STORE_FRAME(request)) == OD_CMD_OK);
    CHECK(s_adopt_writes == writes + 1u && !s_adopt_held && !s_adopt_invalidated &&
          s_adopt_nonce != 0u && s_adopt_nonce == s_adopt_live.nonce &&
          s_adopt_nonce != landed_nonce);
    od_store_mark_t written;
    CHECK(od_store_mark_decode(s_adopt_mark, &written) && written.nonce == s_adopt_nonce);
    const uint8_t zero_pad[OD_STORE_MARK_ID_SIZE - sizeof s_adopt_uid] = { 0 };
    CHECK(memcmp(written.device, s_adopt_uid, sizeof s_adopt_uid) == 0 &&
          memcmp(written.device + sizeof s_adopt_uid, zero_pad, sizeof zero_pad) == 0);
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
    CHECK(od_store_mutation_guard(s_adopt_live.nonce, s_adopt_nonce) == 0u);

    CASE("losing the sealed session after a durable mark suppresses the ACK");
    adopt_medium(7u, 0x33u);
    ++s_inventory_raw.proof;
    describe_adoption(false);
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

    CASE("adoption and every refusal preserve all existing media bytes and config");
    CHECK(memcmp(s_nor, image_before, sizeof image_before) == 0);
    CHECK(s_program_attempts == programs && s_erase_attempts == erases && s_saves == saves);
    s_sealed = false;
    EXPECT(od_cmd_app_flash_list, operand, OD_CMD_OK, 0, 0x48, 1,
           slot, 0xFC, 0x38, 0xEF, 0xA3, 0x37);
    test_legacy_owner(rp, slot);
    od_imgstore_unmount();
}

static void test_sd_adoption(od_reply_t rp)
{
    CASE("an unmarked SD card is readable and offers adoption");
    uint8_t image_before[sizeof s_inventory_sd_image];
    memcpy(image_before, s_inventory_sd_image, sizeof image_before);
    adopt_medium(2u, 0x52u);
    s_inventory_sd.proof = 0x200u;
    s_inventory_sd.frame_bytes = 2u;
    s_inventory_sd.slot_count = 1u;
    describe_adoption(false);
    const char info_request[] = "\x00\x58\x02\x02";
    CHECK(send_store(&rp, false, STORE_FRAME(info_request)) == OD_CMD_OK);
    CHECK(s_reply[7] == (OD_STORE_FLAG_LEGACY | OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPT));

    s_sealed = true;
    CHECK(send_store(&rp, false, STORE_FRAME(info_request)) == OD_CMD_OK);
    CHECK(s_reply[OD_SEC2_D2H_OVERHEAD + 7u] == (OD_STORE_FLAG_LEGACY | OD_STORE_FLAG_SLOT_LIST));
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

    CASE("SD adoption writes this device's mark for the card and leaves the card image unchanged");
    const unsigned writes_before = s_adopt_writes;
    CHECK(send_store(&rp, true, STORE_FRAME(request)) == OD_CMD_OK && s_adopt_nonce != 0u);
    CHECK(s_reply_calls == 1u && s_reply_len == OD_SEC2_D2H_OVERHEAD + sizeof request - 1u);
    CHECK(memcmp(info, request, 4u) == 0);
    CHECK(memcmp(info + 4u, request + 4u, OD_STORE_BINDING_SIZE) != 0);
    CHECK(s_adopt_writes == writes_before + 1u && s_adopt_live.nonce == s_adopt_nonce);
    CHECK(memcmp(image_before, s_inventory_sd_image, sizeof image_before) == 0);

    CASE("an unclaimed display adopts a card for a plaintext BLE client and ACKs the new binding");
    s_sealed = false;
    od_store_inventory_invalidate_bindings();
    adopt_medium(2u, 0x53u);
    ++s_inventory_sd.proof;
    describe_adoption(false);
    CHECK(send_store(&rp, false, STORE_FRAME(info_request)) == OD_CMD_OK);
    memcpy(request + 4u, s_reply + 26u, OD_STORE_BINDING_SIZE);
    const unsigned plain_writes = s_adopt_writes;
    CHECK(send_store(&rp, false, STORE_FRAME(request)) == OD_CMD_OK);
    CHECK(s_reply_calls == 1u && s_reply_len == sizeof request - 1u &&
          memcmp(s_reply, request, 4u) == 0 &&
          memcmp(s_reply + 4u, request + 4u, OD_STORE_BINDING_SIZE) != 0);
    CHECK(s_adopt_writes == plain_writes + 1u && s_adopt_live.nonce == s_adopt_nonce);

    CASE("a claim that begins during the mark write suppresses the plaintext ACK");
    od_store_inventory_invalidate_bindings();
    adopt_medium(2u, 0x54u);
    ++s_inventory_sd.proof;
    describe_adoption(false);
    CHECK(send_store(&rp, false, STORE_FRAME(info_request)) == OD_CMD_OK);
    memcpy(request + 4u, s_reply + 26u, OD_STORE_BINDING_SIZE);
    s_adopt_claim = true;
    CHECK(send_store(&rp, false, STORE_FRAME(request)) == OD_CMD_NACK && s_reply_calls == 0u);
    s_adopt_claim = s_locked = false;
    s_inventory_sd = (od_store_inventory_snapshot_t){ .location = OD_STORE_LOCATION_REMOVABLE,
                                                     .state = OD_STORE_STATE_ABSENT };
    od_store_inventory_invalidate_bindings();
    s_sealed = false;
}

#if OD_STORE_ORDERED_NAV
bool od_action_busy(void) { return false; }
bool od_action_app_display_busy(void) { return opendisplay_display_config_busy(); }

uint64_t od_slideshow_app_incarnation(const od_store_binding_t *binding, uint64_t proof)
{
    CHECK(s_inventory_open && binding->id == s_adopt_id && proof == adoption_snapshot()->proof);
    CHECK(s_adopt_live.nonce != 0u);
    return s_adopt_live.nonce;
}

static void test_ordered_adoption(od_reply_t rp)
{
    const od_store_binding_t *binding = od_store_registry_find(&s_inventory_registry, 7u);
    CHECK(binding != NULL);
    adopt_medium(7u, 0x42u);
    s_inventory_raw = (od_store_inventory_snapshot_t){
        .proof = 0x1000u, .location = OD_STORE_LOCATION_MODULE, .slot_count = DISPLAY_TEST_SLOT + 1u,
    };
    s_sealed = true;
    s_display_fixture = true;
    od_slideshow_reset();
    describe_adoption(false);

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
