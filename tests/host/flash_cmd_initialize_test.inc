/* INITIALIZE over the fake NOR. The format hook models the target's sequence: an optional scrub
 * of the whole region, then the format sector, the slot headers, the layout prefix and the mark
 * in page 1 of the format sector. A cut stops the sequence at the named step, as a power loss
 * would; reboot requalifies from the medium alone. Refusal codes follow initialization_refusals
 * in opendisplay-protocol/tests/store_vectors.json. */

enum init_cut {
    INIT_NO_CUT,
    INIT_CUT_SCRUB,   /* scrub requested: after its first erase */
    INIT_CUT_FORMAT,  /* format sector erased, nothing programmed */
    INIT_CUT_HEADERS, /* format and header sectors erased */
    INIT_CUT_PREFIX,  /* layout prefix programmed, no mark */
    INIT_CUT_MARK,    /* mark programmed, readback failed */
    INIT_CUT_END
};

enum {
    INIT_ID = 7u,
    INIT_HEADERS = 2u,
    INIT_BIND = 0x494E4954u,
    INIT_REGION_BYTES = (1u + INIT_HEADERS) * OD_NOR_SECTOR_SIZE,
    INIT_REQUEST_SIZE = 14u,
    INIT_SECTOR_EVIDENCE = 16u,
    INIT_MARK_ADDR = OD_STORE_MARK_PAGE_FIRST * OD_STORE_MARK_PAGE_SIZE,
    /* A payload sector past the layout sectors: only a scrub erases it. */
    INIT_PAYLOAD_ADDR = 5u * OD_NOR_SECTOR_SIZE,
};

static enum init_cut s_init_cut;
static uint8_t s_init_open_error, s_init_recheck_error;
static bool s_init_recheck_new_session, s_init_recheck_claim_mode, s_init_scrub;
static bool s_init_recheck_disconnect, s_init_recheck_claim;
static unsigned s_init_opens, s_init_rechecks, s_init_formats, s_init_finishes;
static uint64_t s_init_nonce, s_init_live_nonce;
static bool s_init_invalidated;
static uint8_t s_init_region[INIT_REGION_BYTES];
static uint8_t s_init_medium[OD_STORE_MARK_ID_SIZE];
/* The format sector bytes the current evidence binding stands for. */
static uint8_t s_init_bound_sector[INIT_SECTOR_EVIDENCE];

static const uint8_t s_init_prefix[32] = { 'I', 'D', 'I', 'S', 2u, INIT_HEADERS, 0u, 0u,
                                          0x00u, 0x10u, 0u, 0u, 0x5Au, 0xA5u, 0x5Au, 0xA5u };

/* A foreign format sector over existing header bytes. */
static void write_foreign_region(void)
{
    memset(s_nor, 0xFF, INIT_REGION_BYTES);
    memcpy(s_nor, "JUNK", 4u);
    s_nor[OD_NOR_SECTOR_SIZE] = 0x42u;
    s_nor[2u * OD_NOR_SECTOR_SIZE] = 0x43u;
    memcpy(s_init_region, s_nor, sizeof s_init_region);
}

/* An earlier layout this device adopted: its prefix differs in the layout byte, and page 1
 * holds this device's mark for the same medium. Returns that mark's nonce. */
static uint64_t write_old_layout(void)
{
    uint8_t mark[OD_STORE_MARK_SIZE];
    uint64_t nonce = 0u;
    memset(s_nor, 0xFF, INIT_REGION_BYTES);
    memcpy(s_nor, s_init_prefix, sizeof s_init_prefix);
    s_nor[4] = 1u;
    CHECK(od_store_mark_new(s_init_medium, INIT_BIND, mark, &nonce));
    memcpy(s_nor + INIT_MARK_ADDR, mark, sizeof mark);
    s_nor[OD_NOR_SECTOR_SIZE] = 0x42u;
    memcpy(s_init_region, s_nor, sizeof s_init_region);
    return nonce;
}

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
        memcmp(s_nor, s_init_bound_sector, sizeof s_init_bound_sector) != 0) {
        retire_init_proof();
        return OD_ERR_STORE_STALE;
    }
    s_adopt_held = true;
    s_adopt_verified = false;
    *out = (od_store_initialize_lease_t){ .bind = INIT_BIND, .next_proof = proof + 1u };
    memcpy(out->medium, s_init_medium, sizeof out->medium);
    return 0u;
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
    if (s_init_recheck_disconnect) {
        s_live = false;
    }
    if (s_init_recheck_claim) {
        s_locked = true;
    }
    s_adopt_verified = s_init_recheck_error == 0u;
    return s_init_recheck_error;
}

uint8_t od_store_initialize_app_format(const od_store_binding_t *binding,
                                       const od_store_initialize_lease_t *lease, bool scrub,
                                       const uint8_t mark[OD_STORE_MARK_SIZE])
{
    od_store_mark_t decoded;
    uint8_t device[OD_STORE_MARK_ID_SIZE];

    CHECK(s_adopt_held && s_adopt_verified && binding->id == INIT_ID && binding->offset == 0u);
    CHECK(memcmp(lease->medium, s_init_medium, sizeof s_init_medium) == 0 &&
          lease->bind == INIT_BIND);
    CHECK(od_store_mark_decode(mark, &decoded) && decoded.nonce != 0u &&
          memcmp(decoded.medium, lease->medium, sizeof decoded.medium) == 0 &&
          decoded.bind == lease->bind);
    od_store_mark_device(device);
    CHECK(memcmp(decoded.device, device, sizeof device) == 0);
    ++s_init_formats;
    s_init_scrub = scrub;
    const bool awake = s_awake;
    uint8_t error = OD_ERR_STORE_IO;
    s_awake = true;
    if (scrub) {
        for (uint32_t addr = 0u; addr < binding->length; addr += OD_NOR_SECTOR_SIZE) {
            CHECK(od_flash_nor_erase_sector_sync(addr, 400u));
            if (s_init_cut == INIT_CUT_SCRUB) {
                goto cleanup;
            }
        }
    }
    CHECK(od_flash_nor_erase_sector_sync(0u, 400u));
    if (s_init_cut == INIT_CUT_FORMAT) {
        goto cleanup;
    }
    for (uint32_t i = 1u; i <= INIT_HEADERS; ++i) {
        CHECK(od_flash_nor_erase_sector_sync(i * OD_NOR_SECTOR_SIZE, 400u));
    }
    if (s_init_cut == INIT_CUT_HEADERS) {
        goto cleanup;
    }
    CHECK(od_flash_nor_program_page_sync(0u, s_init_prefix, sizeof s_init_prefix, 10u));
    if (s_init_cut == INIT_CUT_PREFIX) {
        goto cleanup;
    }
    CHECK(od_flash_nor_program_page_sync(INIT_MARK_ADDR, mark, OD_STORE_MARK_SIZE, 10u));
    if (s_init_cut == INIT_CUT_MARK) {
        goto cleanup;
    }
    error = 0u;

cleanup:
    s_awake = awake;
    return error;
}

bool od_store_initialize_app_finish(const od_store_binding_t *binding, uint64_t nonce,
                                    bool invalidate)
{
    CHECK(s_adopt_held && binding->id == INIT_ID && !(nonce != 0u && invalidate));
    ++s_init_finishes;
    s_init_nonce = nonce;
    s_init_invalidated = invalidate;
    if (invalidate || nonce != 0u) {
        retire_init_proof();
    }
    if (nonce != 0u) {
        s_init_live_nonce = nonce;
        s_inventory_raw.state = OD_STORE_STATE_AVAILABLE;
        s_inventory_raw.flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPTED;
        s_inventory_raw.slot_count = INIT_HEADERS;
    } else if (invalidate) {
        s_inventory_raw.state = OD_STORE_STATE_UNKNOWN;
        s_inventory_raw.flags = 0u;
    }
    s_adopt_held = false;
    return true;
}

/* Bind a fresh proof to the format sector as it reads now. */
static void bind_init_evidence(void)
{
    ++s_inventory_raw.proof;
    memcpy(s_init_bound_sector, s_nor, sizeof s_init_bound_sector);
}

/* Rediscovery of an unusable raw layout that the board approves for initialization. */
static void describe_initializable(uint8_t state)
{
    bind_init_evidence();
    s_inventory_raw.state = state;
    s_inventory_raw.flags = OD_STORE_FLAG_INITIALIZE;
    s_inventory_raw.slot_count = 0u;
}

static bool erased_bytes(uint32_t offset, uint32_t len)
{
    for (uint32_t i = 0u; i < len; ++i) {
        if (s_nor[offset + i] != 0xFFu) {
            return false;
        }
    }
    return true;
}

/* The nonce of a valid mark of this device for this medium in page 1, or zero. */
static uint64_t init_page_mark(void)
{
    od_store_mark_t mark;
    uint8_t device[OD_STORE_MARK_ID_SIZE];
    od_store_mark_device(device);
    if (!od_store_mark_page_holds(s_nor + INIT_MARK_ADDR, s_nor + INIT_MARK_ADDR) ||
        !od_store_mark_decode(s_nor + INIT_MARK_ADDR, &mark) ||
        memcmp(mark.device, device, sizeof device) != 0 ||
        memcmp(mark.medium, s_init_medium, sizeof s_init_medium) != 0 || mark.bind != INIT_BIND) {
        return 0u;
    }
    return mark.nonce;
}

/* Reboot and read-only requalification as a target adapter performs it: the format sector
 * decides the state, and a valid mark of this device beside a layout decides adoption. */
static void requalify_after_reboot(void)
{
    od_store_inventory_invalidate_bindings();
    bind_init_evidence();
    const bool ours = memcmp(s_nor, s_init_prefix, 4u) == 0 &&
                      memcmp(s_nor + 5u, s_init_prefix + 5u, sizeof s_init_prefix - 5u) == 0;
    s_init_live_nonce = ours ? init_page_mark() : 0u;
    s_inventory_raw.slot_count = 0u;
    if (erased_bytes(0u, OD_NOR_SECTOR_SIZE)) {
        s_inventory_raw.state = OD_STORE_STATE_BLANK;
        s_inventory_raw.flags = OD_STORE_FLAG_INITIALIZE;
    } else if (ours && s_nor[4] == s_init_prefix[4]) {
        s_inventory_raw.state = s_init_live_nonce != 0u ? OD_STORE_STATE_AVAILABLE
                                                        : OD_STORE_STATE_READ_ONLY;
        s_inventory_raw.flags = OD_STORE_FLAG_SLOT_LIST |
                                (s_init_live_nonce != 0u ? OD_STORE_FLAG_ADOPTED
                                                         : OD_STORE_FLAG_ADOPT);
        s_inventory_raw.slot_count = INIT_HEADERS;
    } else if (ours) {
        s_inventory_raw.state = OD_STORE_STATE_INCOMPATIBLE;
        s_inventory_raw.flags = OD_STORE_FLAG_INITIALIZE |
                                (s_init_live_nonce != 0u ? OD_STORE_FLAG_ADOPTED : 0u);
    } else {
        s_inventory_raw.state = OD_STORE_STATE_FOREIGN;
        s_inventory_raw.flags = OD_STORE_FLAG_INITIALIZE;
    }
}

/* The owner's INFO for store 7: copies R into request[3..11] and returns the INFO flags. */
static uint16_t init_info(const od_reply_t *rp, char request[INIT_REQUEST_SIZE])
{
    read_store_binding(rp, request + 4u);
    const uint8_t *info = s_reply + seal_overhead();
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
    expect_store(rp, s_sealed, request, od_span_make(expected, sizeof expected));
    CHECK(!s_adopt_held && !s_inventory_open && s_erase_attempts == erases &&
          s_program_attempts == programs);
    CHECK(s_adopt_writes == writes && s_init_formats == formats && s_init_nonce == 0u);
    CHECK(memcmp(s_nor, s_init_region, sizeof s_init_region) == 0);
}

/* The offer is still held: a short reply budget refuses at step 8, which only an attempt with a
 * matching offer reaches. The probe consumes the offer. */
static void expect_offer_held(const od_reply_t *rp, od_span_t request)
{
    s_mtu = (uint16_t)(12u + 3u + seal_overhead() - 1u);
    refuse_init(rp, request, OD_ERR_STORE_MTU);
    s_mtu = 247u;
}

/* The ACK for request is [06][id][new R]; returns the new R. */
static void expect_init_ack(const od_reply_t *rp, od_span_t request,
                            char new_binding[OD_STORE_BINDING_SIZE])
{
    CHECK(send_store(rp, s_sealed, request) == OD_CMD_OK);
    const uint8_t *ack = s_reply + seal_overhead();
    CHECK(s_reply_calls == 1u && s_reply_len == seal_overhead() + 12u);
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
    expect_store(&rp, false, STORE_FRAME("\x00\x58\x06"), STORE_FRAME("\xFF\x58\x06\x06"));
    s_inventory_claim_mode = true;
    STORE_EXCHANGE("\x00\x58\x06", "\xFF\x58\x06\x06");
    refuse_init(&rp, frame, OD_ERR_STORE_FORBIDDEN);
    s_inventory_claim_mode = false;
    CHECK(s_inventory_snapshots == snapshots && s_init_opens == opens);
    expect_offer_held(&rp, frame);

    CASE("a malformed attempt, a reserved option bit included, consumes the offer without media");
    static const char *const malformed[] = {
        "\x00\x58\x06\x07\x11\x22\x33\x44\x55\x66\x77\x88",             /* nine-byte body */
        "\x00\x58\x06\x07\x11\x22\x33\x44\x55\x66\x77\x88\x02",         /* ten-byte body */
        "\x00\x58\x06\x07\x11\x22\x33\x44\x55\x66\x77\x88\x02\x00\x00", /* trailing byte */
        "\x00\x58\x06\xFF\x11\x22\x33\x44\x55\x66\x77\x88\x02\x00",     /* reserved ID */
        "\x00\x58\x06\x07\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00",     /* zero binding */
        "\x00\x58\x06\x07\x11\x22\x33\x44\x55\x66\x77\x88\x02\x02",     /* reserved option */
        "\x00\x58\x06\x07\x11\x22\x33\x44\x55\x66\x77\x88\x02\x81",     /* SCRUB + reserved */
        "\x00\x58\x06",
    };
    static const size_t malformed_len[] = { 12u, 13u, 15u, 14u, 14u, 14u, 14u, 3u };
    for (size_t i = 0u; i < sizeof malformed_len / sizeof malformed_len[0]; ++i) {
        init_offer(&rp, init);
        const unsigned before = s_inventory_snapshots;
        refuse_init(&rp, INIT_FRAME(malformed[i], malformed_len[i]), OD_ERR_STORE_MALFORMED);
        CHECK(s_inventory_snapshots == before);
        refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    }
    static const uint8_t bad_states[] = {
        OD_STORE_STATE_ABSENT, OD_STORE_STATE_AVAILABLE, OD_STORE_STATE_READ_ONLY,
        0x06u, OD_STORE_STATE_UNKNOWN, 0xFFu,
    };
    for (size_t i = 0u; i < sizeof bad_states; ++i) {
        init_offer(&rp, init);
        init[12] = (char)bad_states[i];
        refuse_init(&rp, frame, OD_ERR_STORE_MALFORMED);
        init[12] = OD_STORE_STATE_FOREIGN;
        refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    }
    for (unsigned bit = 1u; bit < 8u; ++bit) {
        init_offer(&rp, init);
        init[13] = (char)(1u << bit);
        refuse_init(&rp, frame, OD_ERR_STORE_MALFORMED);
        init[13] = 0;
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

static void test_initialize_refusal_order(od_reply_t rp, char *init, od_span_t frame)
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

    CASE("a state other than expected_state is CONFLICT before an absent offer");
    init_offer(&rp, init);
    init[12] = OD_STORE_STATE_BLANK;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFLICT);
    refuse_init(&rp, frame, OD_ERR_STORE_CONFLICT);
    init[12] = OD_STORE_STATE_FOREIGN;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    CHECK(!s_init_invalidated);

    CASE("an absent offer is CONFIRMATION before MTU");
    s_mtu = 12u + 3u + OD_SEC2_D2H_OVERHEAD - 1u;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    s_mtu = 247u;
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

static void test_initialize_capacity(od_reply_t rp)
{
    CASE("INITIALIZE needs a replacement token even when INFO can reuse the current proof");
    CHECK(od_store_registry_init(&s_inventory_registry, s_inventory_bindings,
                                sizeof s_inventory_bindings / sizeof s_inventory_bindings[0], 2u));
    s_sealed = true;
    write_foreign_region();
    describe_initializable(OD_STORE_STATE_FOREIGN);
    const uint64_t proof = s_inventory_raw.proof;
    s_inventory_sd = (od_store_inventory_snapshot_t){
        .proof = 0x2000u, .flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPT,
        .location = OD_STORE_LOCATION_REMOVABLE, .state = OD_STORE_STATE_READ_ONLY,
        .slot_count = 2u,
    };

    uint8_t image_before[sizeof s_inventory_sd_image];
    memcpy(image_before, s_inventory_sd_image, sizeof image_before);
    char init[INIT_REQUEST_SIZE] = "\x00\x58\x06\x07";
    init[12] = OD_STORE_STATE_FOREIGN;
    const od_span_t frame = INIT_FRAME(init, sizeof init);
    s_seed_penultimate_token = true;
    init_offer(&rp, init);
    char target[OD_STORE_BINDING_SIZE];
    memcpy(target, init + 4u, sizeof target);
    CHECK(send_store(&rp, true, STORE_FRAME("\x00\x58\x02\x02")) == OD_CMD_OK);
    uint8_t peer[34];
    CHECK(s_reply_len == sizeof peer + OD_SEC2_D2H_OVERHEAD);
    memcpy(peer, s_reply + OD_SEC2_D2H_OVERHEAD, sizeof peer);
    for (unsigned i = 0u; i < OD_STORE_BINDING_SIZE; ++i) {
        CHECK(peer[26u + i] == 0xFFu);
    }

    init_offer(&rp, init);
    CHECK(memcmp(target, init + 4u, sizeof target) == 0);
    refuse_init(&rp, frame, OD_ERR_STORE_CAPACITY);
    CHECK(s_init_opens == 1u && s_init_finishes == 1u && !s_init_invalidated);
    CHECK(s_inventory_raw.proof == proof);
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    CHECK(s_init_opens == 2u && s_init_finishes == 2u && !s_init_invalidated);
    CHECK(s_inventory_raw.proof == proof);
    CHECK(s_inventory_sd.proof == 0x2000u);
    CHECK(memcmp(image_before, s_inventory_sd_image, sizeof image_before) == 0);
    expect_store(&rp, true, STORE_FRAME("\x00\x58\x02\x02"), od_span_make(peer, sizeof peer));
}

/* An unclaimed display: any live BLE client holds the authority, until it leaves or a claim
 * begins. The region is blank on entry. */
/* Rp needs no SEC2 session: any peer of an unclaimed display, or the owner over LAN TLS. */
static void test_initialize_direct(od_reply_t rp, char *init, od_span_t frame)
{
    char new_binding[OD_STORE_BINDING_SIZE];

    CASE("INFO offers INITIALIZE to a peer that needs no session, and the offer is required");
    s_sealed = false;
    s_claimed = rp.origin == OD_ORIGIN_LAN_TLS;
    memset(s_nor, 0xFF, INIT_REGION_BYTES);
    memcpy(s_init_region, s_nor, sizeof s_init_region);
    od_store_inventory_invalidate_bindings();
    describe_initializable(OD_STORE_STATE_BLANK);
    init[12] = OD_STORE_STATE_BLANK;
    init[13] = 0;
    init_offer(&rp, init);
    if (rp.origin == OD_ORIGIN_BLE) {
        expect_offer_held(&rp, frame);
    } else {
        od_store_initialize_cancel();    /* the ATT budget that probe needs does not bound LAN */
    }
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    init_offer(&rp, init);
    init[12] = OD_STORE_STATE_FOREIGN;
    refuse_init(&rp, frame, OD_ERR_STORE_CONFLICT);
    init[12] = OD_STORE_STATE_BLANK;
    init_offer(&rp, init);
    s_inventory_claim_mode = true;
    CHECK((init_info(&rp, init) & OD_STORE_FLAG_INITIALIZE) == 0u);
    s_inventory_claim_mode = false;

    CASE("a change of ownership expires the offer with its binding");
    init_offer(&rp, init);
    od_store_inventory_invalidate_bindings();
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);

    CASE("a disconnect or a claim while the medium is re-proven refuses before the first write");
    for (unsigned claim = 0u; claim < 2u; ++claim) {
        init_offer(&rp, init);
        const unsigned formats = s_init_formats, erases = s_erase_attempts;
        s_init_recheck_disconnect = claim == 0u;
        s_init_recheck_claim = claim != 0u;
        CHECK(send_store(&rp, false, frame) == OD_CMD_NACK && s_reply_calls == 0u);
        s_init_recheck_disconnect = s_init_recheck_claim = false;
        s_live = true;
        s_locked = false;
        CHECK(!s_adopt_held && s_init_formats == formats && s_erase_attempts == erases);
        CHECK(memcmp(s_nor, s_init_region, sizeof s_init_region) == 0 && !s_init_invalidated);
    }

    CASE("INITIALIZE without a session formats, adopts and ACKs the new binding");
    init_offer(&rp, init);
    const unsigned formats = s_init_formats;
    expect_init_ack(&rp, frame, new_binding);
    CHECK(s_init_formats == formats + 1u && s_init_nonce != 0u && init_page_mark() == s_init_nonce);
    const uint16_t flags = init_info(&rp, init);
    CHECK((flags & OD_STORE_FLAG_ADOPTED) != 0u && (flags & OD_STORE_FLAG_INITIALIZE) == 0u &&
          memcmp(init + 4u, new_binding, sizeof new_binding) == 0);
    s_init_nonce = 0u;
    s_claimed = false;
}

static void test_store_initialization(od_reply_t rp)
{
    char init[INIT_REQUEST_SIZE] = "\x00\x58\x06\x07";
    const od_span_t frame = INIT_FRAME(init, INIT_REQUEST_SIZE);
    const od_store_binding_t *binding = od_store_registry_find(&s_inventory_registry, INIT_ID);
    CHECK(binding != NULL && binding->offset == 0u);
    CHECK(INIT_PAYLOAD_ADDR + OD_NOR_SECTOR_SIZE <= binding->length);
    static uint8_t nor_before[sizeof s_nor];
    memcpy(nor_before, s_nor, sizeof nor_before);

    memset(s_init_medium, 0x49, sizeof s_init_medium);
    write_foreign_region();
    od_store_inventory_invalidate_bindings();
    s_inventory_raw = (od_store_inventory_snapshot_t){
        .proof = 0x700u, .region_bytes = binding->length, .erase_bytes = OD_NOR_SECTOR_SIZE,
        .location = OD_STORE_LOCATION_MODULE,
    };
    describe_initializable(OD_STORE_STATE_FOREIGN);
    init[12] = OD_STORE_STATE_FOREIGN;
    const unsigned saves = s_saves;

    CASE("a claimed display's INFO offers INITIALIZE only to the owner, with a read-only evidence binding");
    s_sealed = false;
    s_claimed = true;
    const od_reply_t lan = { .origin = OD_ORIGIN_LAN_PLAIN, .tag = rp.tag };
    read_store_binding(&lan, init + 4u);
    CHECK(s_reply[7] == 0u && s_reply[8] == 0u && s_reply[6] == OD_STORE_STATE_FOREIGN);
    s_claimed = false;
    s_sealed = true;
    CHECK(init_info(&rp, init) == OD_STORE_FLAG_INITIALIZE);
    const uint8_t *info = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(info[18] == 0x00u && info[19] == 0x00u && info[20] == 0x0Fu && info[23] == 0x10u);
    od_store_initialize_cancel();
    refuse_init(&rp, frame, OD_ERR_STORE_CONFIRMATION);
    CHECK(s_init_opens == 1u && s_init_formats == 0u && s_init_finishes == 1u);

    test_initialize_offer_lifecycle(rp, init, frame);
    test_initialize_refusal_order(rp, init, frame);
    test_initialize_sd_and_adopted(rp, init, frame);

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
    const unsigned rechecks = s_init_rechecks, formats = s_init_formats;
    CHECK(send_store(&rp, true, frame) == OD_CMD_NACK && s_reply_calls == 0u);
    s_init_recheck_new_session = false;
    CHECK(s_init_rechecks == rechecks + 1u && !s_adopt_held && s_init_formats == formats);
    CHECK(memcmp(s_nor, s_init_region, sizeof s_init_region) == 0 && !s_init_invalidated);

    CASE("claim mode entered while the medium is re-proven refuses before the first write");
    init_offer(&rp, init);
    s_init_recheck_claim_mode = true;
    refuse_init(&rp, frame, OD_ERR_STORE_FORBIDDEN);
    s_init_recheck_claim_mode = false;
    s_inventory_claim_mode = false;
    CHECK(s_init_rechecks == rechecks + 2u && !s_init_invalidated);

    CASE("a cut at each step fails closed; reboot requalifies from the medium, and no earlier "
         "mark survives the format sector erase");
    for (unsigned adopted = 0u; adopted < 2u; ++adopted) {
        for (s_init_cut = INIT_CUT_SCRUB; s_init_cut < INIT_CUT_END; ++s_init_cut) {
            const uint64_t old_nonce = adopted != 0u ? write_old_layout() : 0u;
            if (adopted == 0u) {
                write_foreign_region();
            }
            requalify_after_reboot();
            const uint8_t before = adopted != 0u ? OD_STORE_STATE_INCOMPATIBLE
                                                 : OD_STORE_STATE_FOREIGN;
            CHECK(s_inventory_raw.state == before && s_init_live_nonce == old_nonce);
            init[12] = (char)before;
            init[13] = s_init_cut == INIT_CUT_SCRUB ? OD_STORE_INITIALIZE_SCRUB : 0;
            init_offer(&rp, init);
            const unsigned cut_erases = s_erase_attempts, cut_programs = s_program_attempts;
            const uint8_t io[] = { RESP_NACK, 0x58u, OD_ERR_STORE_IO, OD_STORE_INITIALIZE };
            expect_store(&rp, true, frame, od_span_make(io, sizeof io));
            CHECK(!s_adopt_held && s_init_invalidated && s_init_nonce == 0u);
            CHECK(s_init_scrub == (s_init_cut == INIT_CUT_SCRUB));
            CHECK(s_erase_attempts - cut_erases ==
                  (s_init_cut <= INIT_CUT_FORMAT ? 1u : 1u + INIT_HEADERS));
            CHECK(s_program_attempts - cut_programs ==
                  (s_init_cut <= INIT_CUT_HEADERS ? 0u : s_init_cut == INIT_CUT_PREFIX ? 1u : 2u));
            memcpy(s_init_region, s_nor, sizeof s_init_region);
            refuse_init(&rp, frame, OD_ERR_STORE_STALE);

            requalify_after_reboot();
            const uint8_t expected =
                s_init_cut <= INIT_CUT_HEADERS ? OD_STORE_STATE_BLANK :
                s_init_cut == INIT_CUT_PREFIX ? OD_STORE_STATE_READ_ONLY : OD_STORE_STATE_AVAILABLE;
            CHECK(s_inventory_raw.state == expected);
            CHECK((s_init_live_nonce != 0u) == (s_init_cut == INIT_CUT_MARK));
            CHECK(s_init_live_nonce != old_nonce || old_nonce == 0u);
            if (old_nonce != 0u) {
                CHECK(od_store_mutation_guard(s_init_live_nonce, old_nonce) != 0u);
            }

            /* The old reference never reaches an erase; a new one needs fresh INFO and consent. */
            refuse_init(&rp, frame, OD_ERR_STORE_STALE);
            const bool offered = (init_info(&rp, init) & OD_STORE_FLAG_INITIALIZE) != 0u;
            CHECK(offered == (expected == OD_STORE_STATE_BLANK));
            if (offered) {
                od_store_initialize_cancel();
                init[12] = (char)expected;
            }
            refuse_init(&rp, frame, offered ? OD_ERR_STORE_CONFIRMATION : OD_ERR_STORE_CONFLICT);
        }
    }
    s_init_cut = INIT_NO_CUT;
    init[13] = 0;

    CASE("INITIALIZE without SCRUB replaces an adopted incompatible layout with a fresh mark, "
         "leaves payload sectors, and ACKs a new adopted binding");
    const uint64_t old_nonce = write_old_layout();
    s_nor[INIT_PAYLOAD_ADDR] = 0x55u;
    requalify_after_reboot();
    CHECK(s_inventory_raw.state == OD_STORE_STATE_INCOMPATIBLE &&
          (s_inventory_raw.flags & OD_STORE_FLAG_ADOPTED) != 0u);
    init[12] = OD_STORE_STATE_INCOMPATIBLE;
    init_offer(&rp, init);
    const unsigned ok_erases = s_erase_attempts, ok_programs = s_program_attempts;
    const unsigned ok_marks = s_adopt_writes;
    char new_binding[OD_STORE_BINDING_SIZE];
    expect_init_ack(&rp, frame, new_binding);
    CHECK(!s_init_scrub && s_init_nonce != 0u && s_init_nonce != old_nonce && !s_init_invalidated);
    CHECK(s_erase_attempts == ok_erases + 1u + INIT_HEADERS &&
          s_program_attempts == ok_programs + 2u && s_adopt_writes == ok_marks);
    CHECK(memcmp(s_nor, s_init_prefix, sizeof s_init_prefix) == 0 &&
          erased_bytes(OD_NOR_SECTOR_SIZE, INIT_HEADERS * OD_NOR_SECTOR_SIZE));
    CHECK(init_page_mark() == s_init_nonce && s_nor[INIT_PAYLOAD_ADDR] == 0x55u);
    CHECK(od_store_mutation_guard(init_page_mark(), s_init_nonce) == 0u);
    CHECK(od_store_mutation_guard(init_page_mark(), old_nonce) == OD_ERR_STORE_STALE);
    memcpy(s_init_region, s_nor, sizeof s_init_region);
    const uint64_t first_nonce = s_init_nonce;
    s_init_nonce = 0u;

    CASE("after success the old R is STALE; INFO reports the adopted layout with the ACK binding");
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    const uint16_t flags = init_info(&rp, init);
    CHECK((flags & OD_STORE_FLAG_ADOPTED) != 0u && (flags & OD_STORE_FLAG_INITIALIZE) == 0u);
    CHECK(memcmp(init + 4u, new_binding, sizeof new_binding) == 0 &&
          info[6] == OD_STORE_STATE_AVAILABLE);
    refuse_init(&rp, frame, OD_ERR_STORE_CONFLICT);

    CASE("reboot reads the same adoption back from the mark alone");
    requalify_after_reboot();
    CHECK(s_inventory_raw.state == OD_STORE_STATE_AVAILABLE && s_init_live_nonce == first_nonce);

    CASE("the canonical exchange with SCRUB: a BLANK region offered by INFO initializes on one "
         "request and the scrub reaches every sector of the region");
    memset(s_nor, 0xFF, INIT_REGION_BYTES);
    s_nor[INIT_PAYLOAD_ADDR] = 0x55u;
    s_nor[binding->length - 1u] = 0x66u;
    memcpy(s_init_region, s_nor, sizeof s_init_region);
    describe_initializable(OD_STORE_STATE_BLANK);
    init_offer(&rp, init);
    CHECK(info[6] == OD_STORE_STATE_BLANK && info[9] == 0u);
    init[12] = OD_STORE_STATE_BLANK;
    init[13] = OD_STORE_INITIALIZE_SCRUB;
    const unsigned scrub_erases = s_erase_attempts;
    expect_init_ack(&rp, frame, new_binding);
    CHECK(s_init_scrub && s_init_nonce != 0u && s_init_nonce != first_nonce);
    CHECK(s_erase_attempts == scrub_erases + binding->length / OD_NOR_SECTOR_SIZE + 1u +
                                  INIT_HEADERS);
    CHECK(s_nor[INIT_PAYLOAD_ADDR] == 0xFFu && s_nor[binding->length - 1u] == 0xFFu);
    CHECK(memcmp(s_nor, s_init_prefix, sizeof s_init_prefix) == 0 &&
          init_page_mark() == s_init_nonce);
    memcpy(s_init_region, s_nor, sizeof s_init_region);
    s_init_nonce = 0u;
    refuse_init(&rp, frame, OD_ERR_STORE_STALE);
    init[13] = 0;

    test_initialize_direct(rp, init, frame);
    test_initialize_direct((od_reply_t){ OD_ORIGIN_LAN_PLAIN, rp.tag }, init, frame);
    test_initialize_direct((od_reply_t){ OD_ORIGIN_LAN_TLS, rp.tag }, init, frame);
    CHECK(s_saves == saves);

    memcpy(s_nor, nor_before, sizeof s_nor);
    s_inventory_raw = (od_store_inventory_snapshot_t){ 0 };
    od_store_inventory_invalidate_bindings();
    s_sealed = false;
}

#undef INIT_FRAME
