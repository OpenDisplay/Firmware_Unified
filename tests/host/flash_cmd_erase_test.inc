/* Qualified ERASE and ERASE_ALL over store 7's slot model, with adoption read from the store's
 * live mark. The legacy NOR and the other configured stores must never change. */
#include "od_store_erase.h"

enum {
    ERASE_REQUEST_SIZE = 22u,
    ERASE_ALL_REQUEST_SIZE = 12u,
    ERASE_DIGEST_1 = 0x11111111u,
    ERASE_DIGEST_2 = 0x22222222u,
    ERASE_FINGERPRINT_2 = 0x2A2A2A2Au,
    ERASE_DIGEST_4 = 0x44444444u,
};

static uint8_t s_erase_open_error, s_erase_check_error, s_erase_hook_error, s_erase_finish_error;
static uint8_t s_erase_fail_index = UINT8_MAX;
static unsigned s_erase_opens, s_erase_slot_calls, s_erase_all_calls, s_erase_finishes;
static uint64_t s_erase_nonce;
#if OD_CAP_STORE_WRITE
/* An open that would admit an erase alongside a bound upload, to test shared exclusion. */
static bool s_erase_open_admits_upload;
#endif
#if OD_CAP_STORE_DISPLAY
/* Whether glass naming an erased slot of store 7, or any pending draw, remained when the medium
 * was first touched. */
static bool s_erase_saw_glass, s_erase_saw_pending;
#endif

static void erase_note_evidence(uint8_t slot)
{
#if OD_CAP_STORE_DISPLAY
    od_store_display_identity_t glass;
    s_erase_saw_glass = od_store_display_glass(&glass) && glass.ref.store_id == 7u &&
                        (slot == OD_STORE_ERASE_EVERY || glass.ref.slot == slot);
    s_erase_saw_pending = od_store_display_pending();
#else
    (void)slot;
#endif
}

uint8_t od_store_erase_app_open(const od_store_binding_t *binding, uint64_t proof,
                                od_store_erase_lease_t *out)
{
    ++s_erase_opens;
#if OD_CAP_STORE_WRITE
    /* The target's exclusive open excludes a transfer holding the store. */
    if (s_write_held && !s_erase_open_admits_upload) {
        return OD_ERR_STORE_BUSY;
    }
#endif
    CHECK(s_erase_fixture && !s_erase_held && !s_inventory_open && binding->id == 7u &&
          proof == s_inventory_raw.proof);
    if (s_erase_open_error != 0u) {
        return s_erase_open_error;
    }
    s_erase_held = true;
    *out = (od_store_erase_lease_t){
        .nonce = s_erase_nonce, .mark = s_adopt_live.nonce,
    };
    return 0u;
}

static void erase_model_slot(uint8_t slot)
{
    if (s_erase_slots[slot].role == 1u) {
        for (uint8_t i = 0u; i < ERASE_TEST_SLOTS; ++i) {
            if (s_erase_slots[i].role == 2u && s_erase_slots[i].head == slot) {
                s_erase_slots[i] = (erase_test_slot_t){ .state = OD_SLOT_WRITING, .head = i };
            }
        }
    }
    s_erase_slots[slot] = (erase_test_slot_t){ .state = OD_SLOT_FREE, .head = slot };
}

uint8_t od_store_erase_app_check(const od_store_binding_t *binding, uint8_t slot)
{
    CHECK(s_erase_held && binding->id == 7u &&
          (slot < ERASE_TEST_SLOTS || slot == OD_STORE_ERASE_EVERY));
    return s_erase_check_error;
}

uint8_t od_store_erase_app_slot(const od_store_binding_t *binding, uint8_t slot)
{
    ++s_erase_slot_calls;
    CHECK(s_erase_held && binding->id == 7u && slot < ERASE_TEST_SLOTS);
    erase_note_evidence(slot);
    if (s_erase_hook_error != 0u) {
        return s_erase_hook_error;
    }
    erase_model_slot(slot);
    return 0u;
}

uint8_t od_store_erase_app_all(const od_store_binding_t *binding)
{
    ++s_erase_all_calls;
    CHECK(s_erase_held && binding->id == 7u);
    erase_note_evidence(OD_STORE_ERASE_EVERY);
    for (uint8_t i = 0u; i < ERASE_TEST_SLOTS; ++i) {
        if (i == s_erase_fail_index) {
            return s_erase_hook_error != 0u ? s_erase_hook_error : OD_ERR_STORE_IO;
        }
        s_erase_slots[i] = (erase_test_slot_t){ .state = OD_SLOT_FREE, .head = i };
    }
    return 0u;
}

uint8_t od_store_erase_app_finish(const od_store_binding_t *binding)
{
    ++s_erase_finishes;
    CHECK(s_erase_held && binding->id == 7u);
    s_erase_held = false;
    return s_erase_finish_error;
}

static void seed_erase_slots(void)
{
    for (uint8_t i = 0u; i < ERASE_TEST_SLOTS; ++i) {
        s_erase_slots[i] = (erase_test_slot_t){
            .state = OD_SLOT_VALID, .head = i, .digest = 0x11111111u * i,
        };
    }
    s_erase_slots[0] = (erase_test_slot_t){ .state = OD_SLOT_FREE };
    s_erase_slots[2].role = 1u;
    s_erase_slots[2].fingerprint = ERASE_FINGERPRINT_2;
    s_erase_slots[3] = s_erase_slots[2];
    s_erase_slots[3].state = OD_FLASH_SLOT_MEMBER;
    s_erase_slots[3].role = 2u;
    s_erase_slots[5] = (erase_test_slot_t){ .state = OD_SLOT_WRITING, .head = 5u };
}

static void erase_frame(uint8_t frame[ERASE_REQUEST_SIZE], const uint8_t binding[8], uint8_t slot,
                        uint8_t state, uint32_t digest, uint32_t fingerprint)
{
    const uint8_t prefix[] = { 0u, 0x58u, OD_STORE_ERASE, 7u };
    memcpy(frame, prefix, sizeof prefix);
    memcpy(frame + 4u, binding, OD_STORE_BINDING_SIZE);
    frame[12] = slot;
    frame[13] = state;
    for (unsigned i = 0u; i < 4u; ++i) {
        frame[14u + i] = (uint8_t)(digest >> (8u * i));
        frame[18u + i] = (uint8_t)(fingerprint >> (8u * i));
    }
}

static void erase_all_frame(uint8_t frame[ERASE_ALL_REQUEST_SIZE], const uint8_t binding[8])
{
    const uint8_t prefix[] = { 0u, 0x58u, OD_STORE_ERASE_ALL, 7u };
    memcpy(frame, prefix, sizeof prefix);
    memcpy(frame + 4u, binding, OD_STORE_BINDING_SIZE);
}

static void expect_erase(const od_reply_t *rp, bool protected, const uint8_t *request, size_t len,
                         uint8_t error)
{
    const size_t ack_len = len == ERASE_REQUEST_SIZE ? 13u : 12u;
    uint8_t reply[13] = { RESP_NACK, 0x58u, error, request[2] };
    if (error == 0u) {
        memcpy(reply, request, ack_len);
    }
    expect_store(rp, protected, od_span_make(request, len),
                 od_span_make(reply, error == 0u ? ack_len : 4u));
}

/* A refusal changes neither the slot model, the legacy NOR, config nor device metadata. */
static void refuse_erase(const od_reply_t *rp, bool protected, const uint8_t *request, size_t len,
                         uint8_t error)
{
    erase_test_slot_t before[ERASE_TEST_SLOTS];
    memcpy(before, s_erase_slots, sizeof before);
    const unsigned slot_calls = s_erase_slot_calls, all_calls = s_erase_all_calls;
    const unsigned writes = s_adopt_writes, nor_erases = s_erase_attempts;
    const unsigned programs = s_program_attempts, saves = s_saves;
    expect_erase(rp, protected, request, len, error);
    CHECK(s_erase_slot_calls == slot_calls && s_erase_all_calls == all_calls);
    CHECK(memcmp(before, s_erase_slots, sizeof before) == 0 && !s_erase_held);
    CHECK(s_adopt_writes == writes && s_erase_attempts == nor_erases &&
          s_program_attempts == programs && s_saves == saves);
}

static const uint8_t *erase_info(const od_reply_t *rp, uint8_t binding[8])
{
    CHECK(send_store(rp, s_sealed, STORE_FRAME("\x00\x58\x02\x07")) == OD_CMD_OK);
    CHECK(s_reply_calls == 1u && s_reply_len == 34u + seal_overhead());
    const uint8_t *info = s_reply + seal_overhead();
    memcpy(binding, info + 26u, OD_STORE_BINDING_SIZE);
    return info;
}

/* A fresh medium in store 7 described as an unadopted raw store offering both erase forms. */
static void erase_fixture_start(uint8_t legacy_id, uint64_t proof)
{
    CHECK(od_store_registry_init(&s_inventory_registry, s_inventory_bindings,
                                 sizeof s_inventory_bindings / sizeof s_inventory_bindings[0],
                                 legacy_id));
    od_store_inventory_invalidate_bindings();
    const od_store_binding_t *binding = od_store_registry_find(&s_inventory_registry, 7u);
    CHECK(binding != NULL);
    adopt_medium(7u, 0x45u);
    s_inventory_raw = (od_store_inventory_snapshot_t){
        .proof = proof, .frame_bytes = 2u, .stride_bytes = OD_NOR_SECTOR_SIZE,
        .region_bytes = binding->length, .erase_bytes = OD_NOR_SECTOR_SIZE,
        .location = OD_STORE_LOCATION_MODULE, .slot_count = ERASE_TEST_SLOTS,
    };
    describe_adoption(false);
    s_inventory_raw.flags |= OD_STORE_FLAG_ERASE | OD_STORE_FLAG_ERASE_ALL;
    seed_erase_slots();
    s_erase_fixture = true;
    s_sealed = true;
}

/* ADOPT through the wire; returns the ACK binding. */
static void erase_adopt(const od_reply_t *rp, uint8_t binding[8])
{
    uint8_t adopt[12] = { 0u, 0x58u, OD_STORE_ADOPT, 7u };
    memcpy(adopt + 4u, binding, OD_STORE_BINDING_SIZE);
    CHECK(send_store(rp, s_sealed, od_span_make(adopt, sizeof adopt)) == OD_CMD_OK);
    CHECK(s_adopt_nonce != 0u);
    memcpy(binding, s_reply + seal_overhead() + 4u, OD_STORE_BINDING_SIZE);
    s_erase_nonce = s_adopt_nonce;
    s_inventory_raw.flags |= OD_STORE_FLAG_ERASE | OD_STORE_FLAG_ERASE_ALL;
}

static void erase_fixture_end(void)
{
    s_erase_fixture = false;
    s_inventory_raw = (od_store_inventory_snapshot_t){ 0 };
    od_store_inventory_invalidate_bindings();
    s_sealed = false;
}

#if !OD_STORE_ORDERED_NAV
#if OD_CAP_SLIDESHOW
bool od_action_app_display_busy(void) { return opendisplay_display_config_busy(); }
#endif

/* Adoption and both erase forms for a plaintext BLE client of an unclaimed display. */
/* Rp needs no SEC2 session: any peer of an unclaimed display, or the owner over LAN TLS. */
static void test_direct_erase(od_reply_t rp)
{
    uint8_t binding[OD_STORE_BINDING_SIZE];
    uint8_t erase[ERASE_REQUEST_SIZE], all[ERASE_ALL_REQUEST_SIZE];

    CASE("a peer that needs no session adopts, then erases one slot and all slots");
    erase_fixture_start(2u, 0x5000u);
    s_sealed = false;
    s_claimed = rp.origin == OD_ORIGIN_LAN_TLS;
    CHECK((erase_info(&rp, binding)[7] & OD_STORE_FLAG_ADOPT) != 0u);
    erase_frame(erase, binding, 1u, OD_SLOT_VALID, ERASE_DIGEST_1, 0u);
    refuse_erase(&rp, false, erase, sizeof erase, OD_ERR_STORE_FORBIDDEN);
    erase_adopt(&rp, binding);
    erase_frame(erase, binding, 1u, OD_SLOT_VALID, ERASE_DIGEST_1 ^ 1u, 0u);
    refuse_erase(&rp, false, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    erase_frame(erase, binding, 1u, OD_SLOT_VALID, ERASE_DIGEST_1, 0u);
    const unsigned slot_calls = s_erase_slot_calls, all_calls = s_erase_all_calls;
    expect_erase(&rp, false, erase, sizeof erase, 0u);
    CHECK(s_erase_slot_calls == slot_calls + 1u && s_erase_slots[1].state == OD_SLOT_FREE);
    erase_info(&rp, binding);
    erase_all_frame(all, binding);
    expect_erase(&rp, false, all, sizeof all, 0u);
    CHECK(s_erase_all_calls == all_calls + 1u);

    CASE("its binding does not outlive a change of ownership");
    erase_info(&rp, binding);
    erase_all_frame(all, binding);
    od_store_inventory_invalidate_bindings();
    refuse_erase(&rp, false, all, sizeof all, OD_ERR_STORE_STALE);
    s_claimed = false;
    erase_fixture_end();
}

static void test_store_erase(od_reply_t rp, const od_hal_spi_pins_t *pins)
{
    uint8_t binding[OD_STORE_BINDING_SIZE];
    uint8_t erase[ERASE_REQUEST_SIZE], all[ERASE_ALL_REQUEST_SIZE];
    static uint8_t nor_before[sizeof s_nor];
    memcpy(nor_before, s_nor, sizeof nor_before);
    const unsigned nor_erases = s_erase_attempts, programs = s_program_attempts;

    erase_fixture_start(2u, 0x3000u);
    const unsigned snapshots = s_inventory_snapshots, marks = s_adopt_writes;

    CASE("a claimed display's ERASE and ERASE_ALL over BLE need the sealed owner before the body is examined");
    erase_frame(erase, (const uint8_t *)"\x11\x22\x33\x44\x55\x66\x77\x88", 1u, OD_SLOT_VALID,
                ERASE_DIGEST_1, 0u);
    erase_all_frame(all, (const uint8_t *)"\x11\x22\x33\x44\x55\x66\x77\x88");
    refuse_erase(&rp, false, erase, sizeof erase, OD_ERR_STORE_FORBIDDEN);
    refuse_erase(&rp, false, all, sizeof all, OD_ERR_STORE_FORBIDDEN);
    s_inventory_claim_mode = true;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_FORBIDDEN);
    s_inventory_claim_mode = false;
    const od_reply_t lan = { OD_ORIGIN_LAN_TLS, 1u };
    refuse_erase(&lan, true, all, sizeof all, OD_ERR_STORE_FORBIDDEN);

    CASE("malformed ERASE frames are refused before any media or reference lookup");
    refuse_erase(&rp, true, erase, sizeof erase - 1u, OD_ERR_STORE_MALFORMED);
    refuse_erase(&rp, true, erase, 3u, OD_ERR_STORE_MALFORMED);
    erase[12] = 0xF0u;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_MALFORMED);
    erase[12] = 1u;
    erase[3] = 0xFFu;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_MALFORMED);
    erase[3] = 7u;
    memset(all + 4u, 0, OD_STORE_BINDING_SIZE);
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_MALFORMED);
    const uint8_t all_long[13] = { 0u, 0x58u, OD_STORE_ERASE_ALL, 7u, 1u };
    refuse_erase(&rp, true, all_long, sizeof all_long, OD_ERR_STORE_MALFORMED);
    CHECK(s_inventory_snapshots == snapshots && s_erase_opens == 0u);

    CASE("an unadopted store hides both erase flags and refuses erase with zero writes");
    const uint8_t *info = erase_info(&rp, binding);
    CHECK(info[6] == OD_STORE_STATE_READ_ONLY &&
          (info[8] & ((OD_STORE_FLAG_ERASE | OD_STORE_FLAG_ERASE_ALL) >> 8u)) == 0u);
    erase_frame(erase, binding, 1u, OD_SLOT_VALID, ERASE_DIGEST_1, 0u);
    erase_all_frame(all, binding);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_FORBIDDEN);
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_FORBIDDEN);
    CHECK(s_erase_opens == 0u && s_adopt_writes == marks);

    CASE("adoption offers both erase operations on the ACK binding");
    erase_adopt(&rp, binding);
    const uint8_t adopted_flags = (OD_STORE_FLAG_ERASE | OD_STORE_FLAG_ERASE_ALL |
                                   OD_STORE_FLAG_ADOPTED) >> 8u;
    uint8_t current[OD_STORE_BINDING_SIZE];
    info = erase_info(&rp, current);
    CHECK(memcmp(current, binding, sizeof current) == 0);
    CHECK(info[6] == OD_STORE_STATE_AVAILABLE && (info[8] & adopted_flags) == adopted_flags);
    erase_frame(erase, binding, 1u, OD_SLOT_VALID, ERASE_DIGEST_1, 0u);
    erase_all_frame(all, binding);

    CASE("a wrong or unconfigured store ID, or a changed binding, is stale without media access");
    erase[3] = 0xFEu;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_STALE);
    erase[3] = 3u;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_STALE);
    erase[3] = 7u;
    all[4] ^= 1u;
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_STALE);
    all[4] ^= 1u;
    CHECK(s_erase_opens == 0u);

    CASE("unavailability, read-only and missing flags refuse before ownership");
    s_inventory_raw.state = OD_STORE_STATE_AVAILABLE;
    s_inventory_snapshot_error = OD_ERR_STORE_UNAVAILABLE;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_UNAVAILABLE);
    s_inventory_snapshot_error = 0u;
    s_inventory_raw.state = OD_STORE_STATE_READ_ONLY;
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_UNSUPPORTED);
    s_inventory_raw.state = OD_STORE_STATE_AVAILABLE;
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_ERASE;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_UNSUPPORTED);
    s_inventory_raw.flags |= OD_STORE_FLAG_ERASE;
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_ERASE_ALL;
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_UNSUPPORTED);
    s_inventory_raw.flags |= OD_STORE_FLAG_ERASE_ALL;
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_ADOPTED;
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_FORBIDDEN);
    s_inventory_raw.flags |= OD_STORE_FLAG_ADOPTED;
    CHECK(s_erase_opens == 0u);

    CASE("contention, a missing mark and another incarnation's mark refuse under ownership");
    s_erase_open_error = OD_ERR_STORE_BUSY;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_BUSY);
    s_erase_open_error = 0u;
    const uint64_t live_nonce = s_adopt_live.nonce;
    s_adopt_live.nonce = 0u;
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_FORBIDDEN);
    s_adopt_live.nonce = live_nonce ^ 1u;
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_STALE);
    s_adopt_live.nonce = live_nonce;
    CHECK(s_erase_opens == 3u && s_erase_finishes == 2u);
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_STALE);
    CHECK(s_erase_opens == 3u);
    erase_info(&rp, binding);
    erase_all_frame(all, binding);

    CASE("ERASE guards the exact state, digest and fingerprint of the addressed slot");
    erase_frame(erase, binding, ERASE_TEST_SLOTS, OD_SLOT_VALID, 0u, 0u);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    erase_frame(erase, binding, 1u, OD_SLOT_WRITING, ERASE_DIGEST_1, 0u);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    erase_frame(erase, binding, 1u, OD_SLOT_VALID, ERASE_DIGEST_1 + 1u, 0u);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    erase_frame(erase, binding, 2u, OD_SLOT_VALID, ERASE_DIGEST_2, 0u);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);

    CASE("a FREE slot and a reserved continuation are never erased by index");
    erase_frame(erase, binding, 0u, OD_SLOT_FREE, 0u, 0u);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    erase_frame(erase, binding, 3u, OD_FLASH_SLOT_MEMBER, ERASE_DIGEST_2, ERASE_FINGERPRINT_2);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);

    CASE("a DETAIL member role is a reservation whatever its state byte says");
    s_erase_slots[3].state = OD_SLOT_VALID;
    erase_frame(erase, binding, 3u, OD_SLOT_VALID, ERASE_DIGEST_2, ERASE_FINGERPRINT_2);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    s_erase_slots[3].state = OD_FLASH_SLOT_MEMBER;

    CASE("invalid DETAIL role 3 metadata is an IO failure, not a protected slot");
    s_erase_slots[6].role = 3u;
    erase_frame(erase, binding, 6u, OD_SLOT_VALID, 0x66666666u, 0u);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_IO);
    s_erase_slots[6].role = 0u;

    CASE("a short reply budget refuses before any erase");
    erase_frame(erase, binding, 1u, OD_SLOT_VALID, ERASE_DIGEST_1, 0u);
    s_mtu = 13u + 3u + OD_SEC2_D2H_OVERHEAD - 1u;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_MTU);
    ++s_mtu;
    CHECK(s_erase_slot_calls == 0u && s_erase_all_calls == 0u);

    CASE("an ordinary slot erase changes that slot only and keeps the binding and adoption");
    const unsigned writes = s_adopt_writes;
    expect_erase(&rp, true, erase, sizeof erase, 0u);
    s_mtu = 247u;
    CHECK(s_erase_slot_calls == 1u && s_erase_slots[1].state == OD_SLOT_FREE);
    CHECK(s_erase_slots[4].state == OD_SLOT_VALID && s_erase_slots[4].digest == ERASE_DIGEST_4);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);

    CASE("a named head erase releases its continuation, and the guard projection is SLOT_DETAIL");
    erase_frame(erase, binding, 2u, OD_SLOT_VALID, ERASE_DIGEST_2, ERASE_FINGERPRINT_2);
    expect_erase(&rp, true, erase, sizeof erase, 0u);
    CHECK(s_erase_slots[2].state == OD_SLOT_FREE && s_erase_slots[3].state == OD_SLOT_WRITING &&
          s_erase_slots[3].role == 0u);

    CASE("a protected index refused by the adapter check is a conflict without an erase");
    erase_frame(erase, binding, 4u, OD_SLOT_VALID, ERASE_DIGEST_4, 0u);
    s_erase_check_error = OD_ERR_STORE_CONFLICT;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_CONFLICT);
    s_erase_check_error = 0u;
    CHECK(s_erase_slots[4].state == OD_SLOT_VALID);

#if OD_CAP_STORE_DISPLAY
    CASE("a slot erase keeps another slot's glass and pending draw; erasing the glass slot drops "
         "only the glass");
    od_store_display_identity_t glass;
    s_display_fixture = true;
    s_inventory_raw.flags |= OD_STORE_FLAG_DISPLAY;
    s_erase_slots[DISPLAY_TEST_SLOT] = (erase_test_slot_t){
        .state = OD_SLOT_VALID, .head = DISPLAY_TEST_SLOT, .digest = DISPLAY_TEST_DIGEST,
    };
    const od_store_display_identity_t shown = {
        .ref = { 7u, DISPLAY_TEST_SLOT }, .proof = s_inventory_raw.proof,
        .digest = DISPLAY_TEST_DIGEST, .role = OD_STORE_DISPLAY_ORDINARY,
    };
    od_store_display_queue(&(od_store_display_request_t){ .image = shown, .passes = 1u });
    CHECK(od_store_display_service() && od_store_display_glass(&glass) &&
          glass.ref.store_id == 7u && glass.ref.slot == DISPLAY_TEST_SLOT);
    od_store_display_identity_t queued = shown;
    queued.ref.slot = 4u;
    queued.digest = ERASE_DIGEST_4;
    od_store_display_queue(&(od_store_display_request_t){ .image = queued, .passes = 1u });
    s_erase_check_error = OD_ERR_STORE_CONFLICT;
    erase_frame(erase, binding, 4u, OD_SLOT_VALID, ERASE_DIGEST_4, 0u);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    erase_frame(erase, binding, DISPLAY_TEST_SLOT, OD_SLOT_VALID, DISPLAY_TEST_DIGEST, 0u);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    s_erase_check_error = 0u;
    CHECK(od_store_display_pending() && od_store_display_glass(&glass) &&
          glass.ref.slot == DISPLAY_TEST_SLOT);
    erase_frame(erase, binding, 6u, OD_SLOT_VALID, 0x66666666u, 0u);
    expect_erase(&rp, true, erase, sizeof erase, 0u);
    CHECK(od_store_display_pending() && od_store_display_glass(&glass) &&
          glass.ref.slot == DISPLAY_TEST_SLOT);
    erase_frame(erase, binding, DISPLAY_TEST_SLOT, OD_SLOT_VALID, DISPLAY_TEST_DIGEST, 0u);
    expect_erase(&rp, true, erase, sizeof erase, 0u);
    CHECK(!s_erase_saw_glass && od_store_display_pending() && !od_store_display_glass(&glass));

    CASE("ERASE_ALL drops this store's pending draw but not the peer store's");
    od_store_display_identity_t peer_image = shown;
    peer_image.ref.store_id = 0xFEu;
    od_store_display_queue(&(od_store_display_request_t){ .image = peer_image, .passes = 1u });
    expect_erase(&rp, true, all, sizeof all, 0u);
    CHECK(od_store_display_pending());
    od_store_display_drop();
    od_store_display_queue(&(od_store_display_request_t){ .image = queued, .passes = 1u });
    expect_erase(&rp, true, all, sizeof all, 0u);
    CHECK(!s_erase_saw_pending && !od_store_display_pending());
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_DISPLAY;
    s_display_fixture = false;
    seed_erase_slots();
#endif

    CASE("a partial ERASE_ALL reports IO, SLOT_LIST shows what was erased, and a retry completes");
    s_erase_fail_index = 5u;
    expect_erase(&rp, true, all, sizeof all, OD_ERR_STORE_IO);
    char list[] = "\x00\x58\x03\x07\x00\x00\x00\x00\x00\x00\x00\x00\x00\x08";
    memcpy(list + 4u, binding, sizeof binding);
    CHECK(send_store(&rp, true, STORE_FRAME(list)) == OD_CMD_OK);
    const uint8_t *page = s_reply + OD_SEC2_D2H_OVERHEAD + 14u;
    CHECK(s_reply_len == OD_SEC2_D2H_OVERHEAD + 14u + 8u * 6u);
    CHECK(page[4u * 6u + 1u] == OD_SLOT_FREE && page[5u * 6u + 1u] == OD_SLOT_WRITING &&
          page[6u * 6u + 1u] == OD_SLOT_VALID);
    s_erase_fail_index = UINT8_MAX;
    expect_erase(&rp, true, all, sizeof all, 0u);
    for (uint8_t i = 0u; i < ERASE_TEST_SLOTS; ++i) {
        CHECK(s_erase_slots[i].state == OD_SLOT_FREE);
    }

    CASE("ERASE_ALL is not a factory reset: adoption, binding, mark and config survive");
    CHECK(s_adopt_live.nonce == s_erase_nonce && s_adopt_writes == writes);
    info = erase_info(&rp, current);
    CHECK(memcmp(current, binding, sizeof current) == 0 && info[6] == OD_STORE_STATE_AVAILABLE);

    CASE("a cleanup failure after a complete erase is reported");
    seed_erase_slots();
    s_erase_finish_error = OD_ERR_STORE_IO;
    expect_erase(&rp, true, all, sizeof all, OD_ERR_STORE_IO);
    s_erase_finish_error = 0u;

    CASE("replaced media and a mark of another incarnation are stale before any erase");
    const unsigned opens_before_stale = s_erase_opens;
    ++s_inventory_raw.proof;
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_STALE);
    CHECK(s_erase_opens == opens_before_stale);
    erase_info(&rp, binding);
    erase_all_frame(all, binding);
    s_adopt_live.nonce ^= 2u;
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_STALE);
    s_adopt_live.nonce ^= 2u;
    CHECK(s_erase_opens == opens_before_stale + 1u);
    erase_info(&rp, binding);
    erase_all_frame(all, binding);

    CASE("lost continuity during an erase is stale and expires the binding");
    seed_erase_slots();
    s_erase_fail_index = 2u;
    s_erase_hook_error = OD_ERR_STORE_STALE;
    expect_erase(&rp, true, all, sizeof all, OD_ERR_STORE_STALE);
    s_erase_fail_index = UINT8_MAX;
    s_erase_hook_error = 0u;
    const unsigned opens = s_erase_opens;
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_STALE);
    CHECK(s_erase_opens == opens);
    ++s_inventory_raw.proof;
    erase_info(&rp, binding);
    erase_all_frame(all, binding);

    CASE("qualified erase never touches the legacy NOR or another store");
    CHECK(memcmp(s_nor, nor_before, sizeof s_nor) == 0);
    CHECK(s_erase_attempts == nor_erases && s_program_attempts == programs);

#if OD_CAP_SLIDESHOW
    CASE("erasing a legacy slot removes it from PREV history, so a refilled slot is new");
    s_sealed = false;
    CHECK(od_imgstore_mount(pins, 2u, sizeof s_frame) && od_store_status()->slot_count > 4u);
    for (uint8_t i = 1u; i <= 4u; i = (uint8_t)(i + 3u)) {
        CHECK(od_store_begin(i, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof s_frame));
        CHECK(od_store_write(s_frame, sizeof s_frame) && od_store_finish(NULL));
    }
    CHECK(od_store_registry_init(&s_inventory_registry, s_inventory_bindings,
                                 sizeof s_inventory_bindings / sizeof s_inventory_bindings[0], 7u));
    od_slideshow_reset();
    od_slideshow_note_slot(1u);
    od_slideshow_note_slot(4u);
    seed_erase_slots();
    s_sealed = true;
    erase_frame(erase, binding, 1u, OD_SLOT_VALID, ERASE_DIGEST_1, 0u);
    expect_erase(&rp, true, erase, sizeof erase, 0u);
    CHECK(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV) && od_slideshow_cursor() == 4u);

    CASE("an adapter refusal leaves legacy PREV history in place");
    od_slideshow_note_slot(1u);
    od_slideshow_note_slot(4u);
    seed_erase_slots();
    s_erase_check_error = OD_ERR_STORE_CONFLICT;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    s_erase_check_error = 0u;
    CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV) && od_slideshow_cursor() == 1u);
    opendisplay_display_service();
    CHECK(od_store_registry_init(&s_inventory_registry, s_inventory_bindings,
                                 sizeof s_inventory_bindings / sizeof s_inventory_bindings[0], 2u));
    od_slideshow_reset();
    od_imgstore_unmount();
    memcpy(s_nor, nor_before, sizeof s_nor);
    s_sealed = true;
#endif

    CASE("legacy erase-all keeps its own store scope and leaves the qualified store alone");
    s_sealed = false;
    CHECK(od_imgstore_mount(pins, 2u, sizeof s_frame));
    const uint8_t slot = od_store_status()->slot_count - 1u;
    CHECK(od_store_begin(slot, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof s_frame));
    CHECK(od_store_write(s_frame, sizeof s_frame) && od_store_finish(NULL));
    erase_test_slot_t model[ERASE_TEST_SLOTS];
    memcpy(model, s_erase_slots, sizeof model);
    const unsigned slot_calls = s_erase_slot_calls, all_calls = s_erase_all_calls;
    const uint8_t every = FLASH_ERASE_ALL;
    EXPECT(od_cmd_app_flash_erase, od_span_make(&every, 1u), OD_CMD_OK, 0, 0x49, 0xFF);
    CHECK(s_erase_attempts != nor_erases);
    CHECK(memcmp(model, s_erase_slots, sizeof model) == 0);
    CHECK(s_erase_slot_calls == slot_calls && s_erase_all_calls == all_calls);
    od_imgstore_unmount();
    memcpy(s_nor, nor_before, sizeof s_nor);
    erase_fixture_end();
    test_direct_erase(rp);
    test_direct_erase((od_reply_t){ OD_ORIGIN_LAN_PLAIN, rp.tag });
    test_direct_erase((od_reply_t){ OD_ORIGIN_LAN_TLS, rp.tag });
}
#else
static void test_ordered_erase(od_reply_t rp)
{
    uint8_t binding[OD_STORE_BINDING_SIZE];
    uint8_t erase[ERASE_REQUEST_SIZE], all[ERASE_ALL_REQUEST_SIZE];
    od_store_display_identity_t glass;
    od_slideshow_retained_t saved;

    s_display_fixture = true;
    erase_fixture_start(2u, 0x4000u);
    od_slideshow_reset();
    const char config[] = "\x00\x58\x10\x01\x02\x07\xFE";
    STORE_EXCHANGE(config, config);
    erase_info(&rp, binding);
    erase_all_frame(all, binding);
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_FORBIDDEN);
    erase_adopt(&rp, binding);
    s_inventory_peer = (od_store_inventory_snapshot_t){
        .proof = 0x5000u, .slot_count = ERASE_TEST_SLOTS, .state = OD_STORE_STATE_AVAILABLE,
        .flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_DISPLAY | OD_STORE_FLAG_ADOPTED,
    };

    const od_store_display_identity_t erased = {
        .ref = { 7u, 1u }, .proof = s_inventory_raw.proof, .digest = ERASE_DIGEST_1,
        .role = OD_STORE_DISPLAY_ORDINARY, .incarnation = s_erase_nonce,
    };
    od_store_display_identity_t kept = erased;
    kept.ref.slot = 4u;
    kept.digest = ERASE_DIGEST_4;
    const od_store_display_identity_t peer = {
        .ref = { 0xFEu, 1u }, .proof = s_inventory_peer.proof, .digest = ERASE_DIGEST_1,
        .role = OD_STORE_DISPLAY_ORDINARY, .incarnation = 0x77u,
    };

    CASE("ERASE of one slot expires its cursor, pending draw and glass before touching media");
    od_slideshow_note_qualified(&kept);
    od_slideshow_note_qualified(&peer);
    od_store_display_queue(&(od_store_display_request_t){ .image = erased, .passes = 1u });
    od_store_display_note_glass(&erased);
    od_slideshow_status_t status;
    CHECK(od_slideshow_sources_app_snapshot(&status) == 0u && status.cursor.ref.slot == 1u &&
          status.glass.ref.store_id == 7u);
    erase_frame(erase, binding, 1u, OD_SLOT_VALID, ERASE_DIGEST_1, 0u);
    s_erase_check_error = OD_ERR_STORE_CONFLICT;
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    s_erase_check_error = 0u;
    CHECK(od_slideshow_sources_app_snapshot(&status) == 0u && status.cursor.ref.slot == 1u &&
          status.glass.ref.slot == 1u && od_store_display_pending());
    expect_erase(&rp, true, erase, sizeof erase, 0u);
    CHECK(!s_erase_saw_glass && !s_erase_saw_pending && !od_store_display_pending() &&
          !od_store_display_glass(&glass));

    CASE("other slots of the erased store and the peer store keep their history");
    CHECK(od_slideshow_save_qualified(&saved));
    CHECK(saved.cursor.incarnation == 0u && saved.glass.incarnation == 0u && saved.depth == 2u);
    CHECK(saved.history[0].ref.store_id == 7u && saved.history[0].ref.slot == 4u &&
          saved.history[0].incarnation == s_erase_nonce);
    CHECK(saved.history[1].ref.store_id == 0xFEu && saved.history[1].incarnation == 0x77u);

    CASE("without SLOT_DETAIL a WRITING slot is guarded with the projected all-ones digest");
    erase_frame(erase, binding, 5u, OD_SLOT_WRITING, 0u, 0u);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    erase_frame(erase, binding, 5u, OD_SLOT_WRITING, UINT32_MAX, 0u);
    expect_erase(&rp, true, erase, sizeof erase, 0u);
    CHECK(s_erase_slots[5].state == OD_SLOT_FREE);

    CASE("without SLOT_DETAIL a LIST MEMBER guard is refused before any evidence is dropped");
    od_store_display_identity_t member = erased;
    member.ref.slot = 3u;
    member.digest = ERASE_DIGEST_2;
    od_store_display_note_glass(&member);
    erase_frame(erase, binding, 3u, OD_FLASH_SLOT_MEMBER, 0u, 0u);
    refuse_erase(&rp, true, erase, sizeof erase, OD_ERR_STORE_CONFLICT);
    CHECK(od_store_display_glass(&glass) && glass.ref.slot == 3u);
    od_store_display_forget_glass();

    CASE("ERASE_ALL expires everything from the erased store and nothing from its peer");
    od_store_display_note_glass(&peer);
    erase_all_frame(all, binding);
    expect_erase(&rp, true, all, sizeof all, 0u);
    CHECK(od_store_display_glass(&glass) && glass.ref.store_id == 0xFEu);
    CHECK(od_slideshow_save_qualified(&saved));
    CHECK(saved.depth == 1u && saved.history[0].ref.store_id == 0xFEu &&
          saved.glass.ref.store_id == 0xFEu && saved.glass.incarnation == 0x77u);

    CASE("ERASE_ALL of the legacy store also resets legacy navigation");
    od_store_display_note_glass(&erased);
    CHECK(od_store_registry_init(&s_inventory_registry, s_inventory_bindings,
                                 sizeof s_inventory_bindings / sizeof s_inventory_bindings[0], 7u));
    expect_erase(&rp, true, all, sizeof all, 0u);
    CHECK(!s_erase_saw_glass && !od_store_display_glass(&glass));
    CHECK(od_slideshow_save_qualified(&saved) && saved.history[0].ref.store_id == 0xFEu);

    CASE("ERASE of a legacy slot in legacy mode drops the qualified PREV history");
    seed_erase_slots();
    STORE_EXCHANGE("\x00\x58\x10\x00\x00", "\x00\x58\x10\x00\x00");
    od_store_display_identity_t last = kept;
    last.ref.slot = 6u;
    last.digest = 0x66666666u;
    od_slideshow_note_qualified(&erased);
    od_slideshow_note_qualified(&kept);
    od_slideshow_note_qualified(&last);
    CHECK(od_slideshow_save_qualified(&saved) && saved.depth == 2u);
    erase_frame(erase, binding, 1u, OD_SLOT_VALID, ERASE_DIGEST_1, 0u);
    expect_erase(&rp, true, erase, sizeof erase, 0u);
    CHECK(od_slideshow_cursor() == 6u);
    CHECK(od_slideshow_save_qualified(&saved) && saved.depth == 0u);

    CASE("legacy single-slot erase by qualified command keeps the preceding visit");
    seed_erase_slots();
    od_slideshow_reset();
    od_slideshow_note_qualified(&kept);
    od_slideshow_note_qualified(&erased);
    expect_erase(&rp, true, erase, sizeof erase, 0u);
    od_slideshow_note_qualified(&last);
    CHECK(od_slideshow_save_qualified(&saved) && saved.depth == 1u &&
          saved.history[0].ref.slot == kept.ref.slot);

    CASE("a retired but still cached proof is stale for ERASE without opening the store");
    const unsigned opens_before_retire = s_erase_opens;
    od_store_display_invalidate(7u, s_inventory_raw.proof);
    refuse_erase(&rp, true, all, sizeof all, OD_ERR_STORE_STALE);
    CHECK(s_erase_held == false && s_erase_opens == opens_before_retire);

    od_store_display_forget_glass();
    od_slideshow_reset();
    s_inventory_peer = (od_store_inventory_snapshot_t){ 0 };
    s_display_fixture = false;
    erase_fixture_end();
}
#endif

#if OD_CAP_SLIDESHOW
static void test_legacy_slot_erase(od_reply_t rp, const od_hal_spi_pins_t *pins)
{
    const uint8_t slot = 1u;
    const od_span_t operand = od_span_make(&slot, 1u);

    od_imgstore_unmount();
    memset(s_nor, 0xFF, sizeof s_nor);
    CHECK(od_imgstore_mount(pins, 2u, OD_NOR_SECTOR_SIZE));
    CHECK(od_store_status()->slot_stride == 2u * OD_NOR_SECTOR_SIZE);
    for (uint8_t i = 0u; i < 3u; ++i) {
        CHECK(od_store_begin(i, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof s_frame));
        CHECK(od_store_write(s_frame, sizeof s_frame) && od_store_finish(NULL));
    }
    od_flash_store_sleep();

    CASE("legacy single-slot erase refusal preserves PREV");
    od_slideshow_reset();
    od_slideshow_note_slot(1u);
    od_slideshow_note_slot(2u);
    s_claimed = true;
    rp.origin = OD_ORIGIN_LAN_PLAIN;
    s_legacy_mark = OD_LEGACY_MARK_UNREADABLE;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_OK, RESP_ACK, 0x49, RESP_AUTH_REQUIRED);
    s_legacy_mark = OD_LEGACY_MARK_UNADOPTED;
    rp.origin = OD_ORIGIN_BLE;
    s_claimed = false;
    CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV) && od_slideshow_cursor() == 1u);
    opendisplay_display_service();

    CASE("legacy single-slot erase refusal preserves the shuffle round");
    od_slideshow_reset();
    CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE) && od_slideshow_cursor() == 0u);
    opendisplay_display_service();
    CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE) && od_slideshow_cursor() == 1u);
    opendisplay_display_service();
    s_claimed = true;
    rp.origin = OD_ORIGIN_LAN_PLAIN;
    s_legacy_mark = OD_LEGACY_MARK_UNREADABLE;
    EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_OK, RESP_ACK, 0x49, RESP_AUTH_REQUIRED);
    s_legacy_mark = OD_LEGACY_MARK_UNADOPTED;
    rp.origin = OD_ORIGIN_BLE;
    s_claimed = false;
    od_slideshow_media_changed();
    CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE) && od_slideshow_cursor() == 2u);
    opendisplay_display_service();

    CASE("legacy single-slot erase and partial erase expire only the erased visit and shuffle mark");
    for (unsigned scenario = 0u; scenario < 4u; ++scenario) {
        const bool partial = (scenario & 1u) != 0u;
        const bool current = scenario >= 2u;
        od_slideshow_reset();
        CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE) && od_slideshow_cursor() == 0u);
        opendisplay_display_service();
        CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE) && od_slideshow_cursor() == 1u);
        opendisplay_display_service();
        if (!current) od_slideshow_note_slot(2u);
        if (partial) {
            s_fail_erase = 4u * OD_NOR_SECTOR_SIZE;
            EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_NACK, 0xFF, 0x49);
            s_fail_erase = UINT32_MAX;
        } else {
            EXPECT(od_cmd_app_flash_erase, operand, OD_CMD_OK, 0, 0x49, 1);
        }
        CHECK(od_slideshow_cursor() == (current ? 1u : 2u));
        if (current && partial) {
            CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && od_slideshow_cursor() == 2u);
            opendisplay_display_service();
        }
        od_flash_store_wake();
        od_store_slot_t metadata;
        CHECK(od_store_slot(slot, &metadata) && metadata.state == OD_SLOT_FREE);
        CHECK(od_store_begin(slot, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof s_frame));
        CHECK(od_store_write(s_frame, sizeof s_frame) && od_store_finish(NULL));
        od_flash_store_sleep();
        if (current && !partial) {
            CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && od_slideshow_cursor() == 2u);
            opendisplay_display_service();
        }
        CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV) && od_slideshow_cursor() == 0u);
        opendisplay_display_service();
        od_slideshow_media_changed();
        CHECK(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE) && od_slideshow_cursor() == 1u);
        opendisplay_display_service();
    }
}
#endif
