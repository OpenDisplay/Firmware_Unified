/* STORE WRITE_START: qualified Direct and PIPE uploads bound to one adopted store.
 *
 * Two adopted stores, 7 (raw, SLOT_DETAIL) and 0xFE (SLOT_LIST projection only), each with a
 * four-slot model of the medium. Every erase or program reaches the model through the write
 * lease, so a count per store shows exactly where each write went. */
#include "od_store_write.h"
#include "od_xfer.h"

enum { WRITE_SLOTS = 4u, WRITE_FRAME = 2u };
#define WRITE_FRAME_DIGEST UINT32_C(0x37A3EF38)

typedef struct {
    uint8_t bytes[WRITE_FRAME];
    uint32_t digest;
    uint32_t fingerprint;
    uint8_t state;
    uint8_t role;
    uint8_t availability;
} write_slot_t;

static write_slot_t s_write_slots[2][WRITE_SLOTS];
/* Per medium: the adopted incarnation published with the proof, and the mark the medium holds. */
static uint64_t s_write_nonce[2], s_write_mark[2];
static unsigned s_write_media[2];
static unsigned s_write_acquires, s_write_opens, s_write_releases, s_write_commits;
static unsigned s_write_cleanups;
static uint8_t s_write_acquire_error, s_write_open_error;
static bool s_write_commit_fail, s_write_lost, s_write_invalidated, s_write_committed;
static bool s_write_disconnect_in_current, s_write_disconnect_in_peek, s_write_expire_in_commit;
static unsigned s_write_expire_after_peeks;
static uint8_t s_write_leased;
static int s_write_slot = -1;
static uint32_t s_write_offset;

static unsigned write_index(uint8_t id)
{
    CHECK(id == 7u || id == 0xFEu);
    return id == 7u ? 0u : 1u;
}

static od_store_inventory_snapshot_t *write_snapshot(uint8_t id)
{
    return write_index(id) == 0u ? &s_inventory_raw : &s_write_peer;
}

static write_slot_t *leased_slot(uint8_t index)
{
    CHECK(s_write_held && index < WRITE_SLOTS);
    return &s_write_slots[write_index(s_write_leased)][index];
}

static bool write_fixture_slot(uint8_t index, od_store_slot_t *out)
{
    const write_slot_t *slot = leased_slot(index);
#if OD_IMGSTORE_GROUPS
    if (s_write_leased == 7u) {
        return grouped_raw_slot(index, out);
    }
#endif
    *out = (od_store_slot_t){ .state = slot->state };
    out->digest = slot->state == OD_SLOT_VALID ? slot->digest :
                  slot->state == OD_SLOT_WRITING ? UINT32_MAX : 0u;
    return true;
}

static bool write_fixture_detail(uint8_t index, uint8_t out[OD_STORE_INDEX_DETAIL_SIZE])
{
    if (index >= WRITE_SLOTS) {
        return false;
    }
    const write_slot_t *slot = s_write_held ? leased_slot(index) : &s_write_slots[0][index];
    const uint8_t detail[OD_STORE_INDEX_DETAIL_SIZE] = {
        index, slot->state, slot->role, index, 0u, 1u, OD_COLOR_SCHEME_MONO, slot->availability,
        (uint8_t)slot->digest, (uint8_t)(slot->digest >> 8u), (uint8_t)(slot->digest >> 16u),
        (uint8_t)(slot->digest >> 24u), (uint8_t)slot->fingerprint,
        (uint8_t)(slot->fingerprint >> 8u), (uint8_t)(slot->fingerprint >> 16u),
        (uint8_t)(slot->fingerprint >> 24u), 0x7Fu, 0x7Fu,
    };
    memcpy(out, detail, sizeof detail);
    return true;
}

uint8_t od_store_write_app_acquire(const od_store_binding_t *binding, uint64_t proof,
                                   od_store_write_lease_t *out)
{
    CHECK(!s_write_held && !s_inventory_open && !s_adopt_held);
    if (s_write_acquire_error != 0u) {
        return s_write_acquire_error;
    }
    ++s_write_acquires;
    const unsigned i = write_index(binding->id);
    CHECK(proof == write_snapshot(binding->id)->proof);
    s_write_held = true;
    s_write_leased = binding->id;
    s_write_slot = -1;
    s_write_committed = false;
    *out = (od_store_write_lease_t){
        .nonce = s_write_nonce[i], .mark = s_write_mark[i],
    };
    return 0u;
}

/* The side-effect-free session read: like the snapshot fake, but expiry only reads as gone. */
bool od_sec2_session_peek(const od_reply_t *rp, uint8_t sid[16])
{
    if (s_write_disconnect_in_peek) {
        /* The RX thread advances the link generation while the session is read. */
        s_live = false;
        opendisplay_pipe_on_connection_closed();
    }
    if (rp->origin != OD_ORIGIN_BLE || !s_sealed || s_session_expired) {
        return false;
    }
    memset(sid, s_inventory_session_generation, 16u);
    if (s_write_expire_after_peeks != 0u && --s_write_expire_after_peeks == 0u) {
        /* The session expires just after this read reported it live. */
        s_session_expired = true;
    }
    return true;
}

/* A lost medium is the replaced one: shared code must not reach open, write or commit on it. */
bool od_store_write_app_current(void)
{
    CHECK(s_write_held);
    if (s_write_disconnect_in_current) {
        /* The link drops while the medium is being checked; Nordic cleans up on the next pump. */
        s_live = false;
        opendisplay_pipe_on_connection_closed();
    }
    return !s_write_lost;
}

uint8_t od_store_write_app_open(uint8_t slot, uint32_t frame_bytes)
{
    CHECK(s_write_held && s_write_slot < 0 && frame_bytes == WRITE_FRAME && !s_write_lost);
    ++s_write_opens;
    if (s_write_open_error != 0u) {
        return s_write_open_error;
    }
    write_slot_t *target = leased_slot(slot);
    ++s_write_media[write_index(s_write_leased)];
    *target = (write_slot_t){ .bytes = { 0xFFu, 0xFFu }, .state = OD_SLOT_WRITING };
    s_write_slot = slot;
    s_write_offset = 0u;
    return 0u;
}

bool od_store_write_app_write(od_span_t data)
{
    CHECK(s_write_held && s_write_slot >= 0 && !s_write_committed && data.n != 0u && !s_write_lost);
    CHECK(s_write_offset + data.n <= WRITE_FRAME);
    memcpy(leased_slot((uint8_t)s_write_slot)->bytes + s_write_offset, data.p, data.n);
    s_write_offset += (uint32_t)data.n;
    ++s_write_media[write_index(s_write_leased)];
    return true;
}

bool od_store_write_app_commit(void)
{
    CHECK(s_write_held && s_write_slot >= 0 && !s_write_committed && !s_inventory_open &&
          !s_write_lost);
    ++s_write_commits;
    if (s_write_commit_fail || s_write_offset != WRITE_FRAME) {
        return false;
    }
    if (s_write_expire_in_commit) {
        s_session_expired = true;
    }
    write_slot_t *slot = leased_slot((uint8_t)s_write_slot);
    CHECK(memcmp(slot->bytes, s_frame, WRITE_FRAME) == 0);
    slot->state = OD_SLOT_VALID;
    slot->digest = WRITE_FRAME_DIGEST;
    ++s_write_media[write_index(s_write_leased)];
    s_write_committed = true;
    return true;
}

void od_store_write_app_release(bool cleanup, bool invalidate)
{
    CHECK(s_write_held && cleanup == !s_write_lost);
    ++s_write_releases;
    if (cleanup && s_write_slot >= 0 && !s_write_committed) {
        ++s_write_cleanups;
        ++s_write_media[write_index(s_write_leased)];
    }
    s_write_invalidated = invalidate;
    if (invalidate) {
        ++write_snapshot(s_write_leased)->proof;
    }
    s_write_held = false;
    s_write_slot = -1;
}

/* A request of the canonical form: [00][58][08][R][slot][guard][D][K][cmd BE][body]. */
typedef struct {
    uint8_t bytes[3u + OD_STORE_WRITE_FIXED_SIZE + 24u];
    size_t len;
} write_request_t;

static write_request_t write_request(uint8_t id, const uint8_t token[OD_STORE_BINDING_SIZE],
                                     uint8_t slot, uint8_t guard, uint32_t digest,
                                     uint16_t cmd, const uint8_t *body, size_t body_len)
{
    write_request_t request = { .bytes = { 0u, 0x58u, OD_STORE_WRITE_START, id } };
    memcpy(request.bytes + 4u, token, OD_STORE_BINDING_SIZE);
    request.bytes[12] = slot;
    request.bytes[13] = guard;
    for (unsigned i = 0u; i < 4u; ++i) {
        request.bytes[14u + i] = (uint8_t)(digest >> (8u * i));
    }
    request.bytes[22] = (uint8_t)(cmd >> 8u);
    request.bytes[23] = (uint8_t)cmd;
    CHECK(body_len <= sizeof request.bytes - 24u);
    if (body_len != 0u) {
        memcpy(request.bytes + 24u, body, body_len);
    }
    request.len = 24u + body_len;
    return request;
}

static od_span_t request_span(const write_request_t *request)
{
    return od_span_make(request->bytes, request->len);
}

static void read_write_binding(const od_reply_t *rp, uint8_t id, uint8_t token[OD_STORE_BINDING_SIZE],
                               uint16_t flags)
{
    const uint8_t info[] = { 0u, 0x58u, OD_STORE_INFO, id };
    CHECK(send_store(rp, s_sealed, od_span_make(info, sizeof info)) == OD_CMD_OK);
    CHECK(s_reply_calls == 1u && s_reply_len == 34u + seal_overhead());
    const uint8_t *reply = s_reply + seal_overhead();
    CHECK(reply[3] == id && (uint16_t)(reply[7] | reply[8] << 8u) == flags);
    memcpy(token, reply + 26u, OD_STORE_BINDING_SIZE);
}

/* A refusal leaves the media, the marks and any active transfer untouched. */
static void refuse_write(const od_reply_t *rp, const write_request_t *request, uint8_t error)
{
    const uint8_t expected[] = { RESP_NACK, 0x58u, error, OD_STORE_WRITE_START };
    const unsigned media[2] = { s_write_media[0], s_write_media[1] };
    const unsigned nvs = s_adopt_writes, opens = s_write_opens, acquires = s_write_acquires;
    const unsigned releases = s_write_releases;
    const bool active = od_xfer_active(), bound = od_store_write_active();

    expect_store(rp, s_sealed, request_span(request), od_span_make(expected, sizeof expected));
    CHECK(s_write_media[0] == media[0] && s_write_media[1] == media[1] && s_adopt_writes == nvs);
    CHECK(s_write_opens == opens || (s_write_opens == opens + 1u && s_write_open_error != 0u));
    CHECK(s_write_held == bound && s_write_releases - releases == s_write_acquires - acquires);
    CHECK(od_xfer_active() == active && od_store_write_active() == bound && !od_store_storing());
}

static void accept_write(const od_reply_t *rp, const write_request_t *request,
                         const uint8_t *ack_data, size_t ack_len)
{
    uint8_t expected[3u + OD_STORE_REF_SIZE + 3u + OD_STORE_WRITE_ACK_DATA_MAX] = {
        RESP_ACK, 0x58u, OD_STORE_WRITE_START,
    };
    memcpy(expected + 3u, request->bytes + 3u, OD_STORE_REF_SIZE + 1u);
    memcpy(expected + 3u + OD_STORE_REF_SIZE + 1u, request->bytes + 22u, 2u);
    if (ack_len != 0u) {
        memcpy(expected + 3u + OD_STORE_REF_SIZE + 3u, ack_data, ack_len);
    }
    expect_store(rp, s_sealed, request_span(request),
                 od_span_make(expected, 3u + OD_STORE_REF_SIZE + 3u + ack_len));
    CHECK(s_write_held && s_write_slot == request->bytes[12] && od_xfer_active() &&
          od_store_write_active());
}

/* The reply's opcode bytes, inside the record when sealed. */
static void expect_plain(const uint8_t *expected, size_t len)
{
    CHECK(s_reply_len == seal_overhead() + len &&
          memcmp(s_reply + seal_overhead(), expected, len) == 0);
}

static void send_direct_payload(const od_reply_t *rp, od_span_t payload, bool expect_commit)
{
    const od_span_t empty = od_span_make(NULL, 0u);
    s_reply_calls = 0u;
    CHECK(run(od_xfer_data, rp, payload) == OD_CMD_OK);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x71u }, 2u);
    s_reply_calls = 0u;
    CHECK(run(od_xfer_end, rp, empty) == OD_CMD_OK);
    CHECK(s_reply_calls == 2u);
    expect_plain((const uint8_t[]){ RESP_ACK, expect_commit ? 0x73u : 0x74u }, 2u);
    CHECK(!od_xfer_active() && !od_store_write_active() && !s_write_held);
}

static void send_direct_frame(const od_reply_t *rp, bool expect_commit)
{
    send_direct_payload(rp, od_span_make(s_frame, sizeof s_frame), expect_commit);
}

/* DATA and an END whose ACK is the last reply: the completion is not sent. */
static void send_direct_unanswered(const od_reply_t *rp)
{
    CHECK(run(od_xfer_data, rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    s_reply_calls = 0u;
    CHECK(run(od_xfer_end, rp, od_span_make(NULL, 0u)) == OD_CMD_OK);
    CHECK(s_reply_calls == 1u);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x72u }, 2u);
    CHECK(!od_xfer_active() && !od_store_write_active() && !s_write_held);
}

/* send_direct_unanswered() with the radio held, so the queue shows that the END ACK is the only
 * reply queued at all. */
static void send_direct_held(const od_reply_t *rp)
{
    CHECK(run(od_xfer_data, rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    s_radio_retry = true;
    s_reply_calls = 0u;
    CHECK(run(od_xfer_end, rp, od_span_make(NULL, 0u)) == OD_CMD_OK);
    CHECK(s_reply_calls == 0u && od_txq_depth() == 1u);
    s_radio_retry = false;
    CHECK(od_txq_process() == 1u && s_reply_calls == 1u);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x72u }, 2u);
    CHECK(!od_xfer_active() && !od_store_write_active() && !s_write_held);
}

/* Put back the slot an accepted upload published, for the next EMPTY-guarded request. */
static void unpublish_slot(uint8_t index)
{
    s_write_slots[0][index] = (write_slot_t){ .bytes = { 0xFFu, 0xFFu }, .state = OD_SLOT_WRITING };
}

static void recover_lost_end(od_reply_t *rp, write_request_t request, uint16_t flags,
                             od_span_t pipe_payload, od_span_t start_ack)
{
    const bool pipe = pipe_payload.n != 0u;
    const unsigned opens = s_write_opens, commits = s_write_commits;
    const unsigned raw = s_write_media[0], peer = s_write_media[1];
    accept_write(rp, &request, start_ack.p, start_ack.n);
    if (pipe) {
        CHECK(run(od_pipe_data, rp, pipe_payload) == OD_CMD_OK);
    } else {
        CHECK(run(od_xfer_data, rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    }

    /* Only the PIPE tail SACK reaches the client. The completion stays queued. */
    s_lost_end_ack = 0u;
    s_reply_calls = 0u;
    s_hold_completion = true;
    CHECK(run(pipe ? od_pipe_end : od_xfer_end, rp, od_span_none()) == OD_CMD_OK);
    s_hold_completion = false;
    CHECK(s_lost_end_ack == (pipe ? 0x82u : 0x72u));
    CHECK(s_reply_calls == (pipe ? 1u : 0u) && od_txq_depth() == 1u);
    if (pipe) {
        CHECK(s_reply_len == OD_SEC2_D2H_OVERHEAD + 7u);
        CHECK(memcmp(s_reply + OD_SEC2_D2H_OVERHEAD, "\x00\x81", 2u) == 0);
    }
    CHECK(s_write_committed && !s_write_held && !od_store_write_active() && !od_xfer_active());

    const uint32_t old_tag = rp->tag;
    opendisplay_pipe_on_connection_closed();
    s_reply_calls = 0u;
    opendisplay_pipe_process();
    rp->tag = od_pipe_conn_gen();
    CHECK(rp->tag != old_tag && od_txq_depth() == 0u && s_reply_calls == 0u);

    uint8_t detail[13] = { 0u, 0x58u, OD_STORE_SLOT_DETAIL, 7u, [12] = 1u };
    read_write_binding(rp, 7u, detail + 4u, flags);
    CHECK(memcmp(detail + 4u, request.bytes + 4u, OD_STORE_BINDING_SIZE) != 0);
    CHECK(send_store(rp, true, od_span_make(detail, sizeof detail)) == OD_CMD_OK);
    const uint8_t *reply = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(s_reply_calls == 1u && s_reply_len == 30u + OD_SEC2_D2H_OVERHEAD);
    CHECK(memcmp(reply, detail, sizeof detail) == 0 && reply[13] == OD_SLOT_VALID);
    for (unsigned i = 0u; i < 4u; ++i) {
        CHECK(reply[20u + i] == (uint8_t)(WRITE_FRAME_DIGEST >> (8u * i)));
    }
    CHECK(memcmp(s_write_slots[0][1].bytes, s_frame, sizeof s_frame) == 0);

    /* Even a repeated EMPTY request with the fresh reference cannot overwrite the image. */
    memcpy(request.bytes + 4u, detail + 4u, OD_STORE_BINDING_SIZE);
    refuse_write(rp, &request, OD_ERR_STORE_CONFLICT);
    CHECK(s_write_opens == opens + 1u && s_write_commits == commits + 1u);
    CHECK(s_write_media[0] == raw + 3u && s_write_media[1] == peer);
    unpublish_slot(1u);
}

#if OD_IMGSTORE_GROUPS
static uint32_t prepare_raw_group(void)
{
    const uint8_t pixels[] = { 0xA5u, 0x27u, 0x55u, 0xAAu };
    const od_imgstore_group_t group = {
        .head = 2u, .passes = 2u, .mode = 1u, .scheme = OD_COLOR_SCHEME_MONO,
        .width = 8u, .height = 2u, .frame_bytes = WRITE_FRAME, .key = 0x50607080u,
        .digest = od_imgstore_crc32(0u, pixels, sizeof pixels),
    };
    uint32_t lease = 0u;
    uint8_t buffer[WRITE_FRAME];
    const od_mut_span_t scratch = od_mut_span_make(buffer, sizeof buffer);
    od_imgstore_group_chunk_t chunk;
    od_flash_store_wake();
    CHECK(od_imgstore_group_begin(&group, &lease));
    CHECK(od_imgstore_group_write(lease, od_span_make(pixels, sizeof pixels)));
    CHECK(od_imgstore_group_verify_begin(lease));
    for (unsigned pass = 0; pass < group.passes; ++pass) {
        CHECK(od_imgstore_group_next(lease, scratch, &chunk) == OD_IMGSTORE_GROUP_CHUNK);
        CHECK(od_imgstore_group_accept(lease, true));
    }
    CHECK(od_imgstore_group_next(lease, scratch, &chunk) == OD_IMGSTORE_GROUP_DONE);
    CHECK(od_imgstore_group_finish(lease, scratch) == OD_IMGSTORE_GROUP_COMMITTED);
    od_imgstore_group_abort(lease);

    /* A misplaced copy of the head at slot zero is protected BAD. */
    memcpy(s_nor + OD_NOR_SECTOR_SIZE, s_nor + 3u * OD_NOR_SECTOR_SIZE, OD_NOR_PAGE_SIZE);
    CHECK(od_imgstore_group_inspect(0u, NULL) == OD_IMGSTORE_GROUP_BAD);
    CHECK(od_imgstore_group_inspect(2u, NULL) == OD_IMGSTORE_GROUP_HEAD);
    CHECK(od_imgstore_group_inspect(3u, NULL) == OD_IMGSTORE_GROUP_MEMBER);
    od_flash_store_sleep();
    return group.digest;
}
#endif

/* Uploads from a plaintext BLE client of an unclaimed display, into raw slot 1. */
static void test_unclaimed_write(od_reply_t rp, uint16_t flags, od_span_t pipe_body,
                                 od_span_t pipe_ack, od_span_t pipe_data)
{
    uint8_t token[OD_STORE_BINDING_SIZE];
    const od_span_t empty = od_span_make(NULL, 0u);
    write_request_t request;

    s_sealed = false;
    od_store_inventory_invalidate_bindings();
    unpublish_slot(1u);

    CASE("an unclaimed display refuses a plaintext upload to an unadopted store or a guarded slot");
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_ADOPTED;
    read_write_binding(&rp, 7u, token, OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL);
    request = write_request(7u, token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START, NULL, 0u);
    refuse_write(&rp, &request, OD_ERR_STORE_FORBIDDEN);
    s_inventory_raw.flags |= OD_STORE_FLAG_ADOPTED;
    read_write_binding(&rp, 7u, token, flags);
    request = write_request(7u, token, 0u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START, NULL, 0u);
    refuse_write(&rp, &request, OD_ERR_STORE_CONFLICT);

    CASE("a plaintext Direct upload publishes, and its START, END and completion are all sent");
    request = write_request(7u, token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START, NULL, 0u);
    accept_write(&rp, &request, NULL, 0u);
    send_direct_frame(&rp, true);
    CHECK(s_write_slots[0][1].state == OD_SLOT_VALID &&
          memcmp(s_write_slots[0][1].bytes, s_frame, sizeof s_frame) == 0);
    unpublish_slot(1u);

    CASE("a plaintext PIPE upload publishes and sends its completion");
    read_write_binding(&rp, 7u, token, flags);
    request = write_request(7u, token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_PIPE_WRITE_START,
                            pipe_body.p, pipe_body.n);
    accept_write(&rp, &request, pipe_ack.p, pipe_ack.n);
    s_reply_calls = 0u;
    CHECK(run(od_pipe_data, &rp, pipe_data) == OD_CMD_OK);
    CHECK(s_reply_calls == 3u);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x73u }, 2u);
    CHECK(s_write_slots[0][1].state == OD_SLOT_VALID && !od_xfer_active() && !s_write_held);
    unpublish_slot(1u);

    CASE("a claim that begins before END acceptance publishes nothing and sends no completion");
    read_write_binding(&rp, 7u, token, flags);
    request = write_request(7u, token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START, NULL, 0u);
    accept_write(&rp, &request, NULL, 0u);
    unsigned commits = s_write_commits;
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    s_claim_at_barrier = true;
    s_reply_calls = 0u;
    (void)run(od_xfer_end, &rp, empty);
    CHECK(s_locked && s_reply_calls == 1u);
    s_claim_at_barrier = s_locked = false;
    expect_plain((const uint8_t[]){ RESP_ACK, 0x72u }, 2u);
    CHECK(s_write_commits == commits && !s_write_committed && !s_write_held && !od_xfer_active());
    CHECK(s_write_slots[0][1].state == OD_SLOT_WRITING);

    CASE("the bindings a claim expires take the upload with them");
    read_write_binding(&rp, 7u, token, flags);
    request = write_request(7u, token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START, NULL, 0u);
    accept_write(&rp, &request, NULL, 0u);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    od_store_inventory_invalidate_bindings();
    CHECK(!od_xfer_active() && !od_store_write_active() && !s_write_held && !s_write_committed);
    refuse_write(&rp, &request, OD_ERR_STORE_STALE);

    CASE("a disconnect deferred past the END barrier publishes nothing in plaintext");
    read_write_binding(&rp, 7u, token, flags);
    request = write_request(7u, token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START, NULL, 0u);
    accept_write(&rp, &request, NULL, 0u);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    commits = s_write_commits;
    s_disconnect_at_barrier = true;
    (void)run(od_xfer_end, &rp, empty);
    s_disconnect_at_barrier = false;
    CHECK(s_write_commits == commits && !s_write_committed && !s_write_held && !od_xfer_active());
    CHECK(s_write_slots[0][1].state == OD_SLOT_WRITING);
    s_live = true;
    opendisplay_pipe_process();
}

static void test_lan_write(uint32_t tag, uint16_t flags, od_span_t pipe_body)
{
    uint8_t token[OD_STORE_BINDING_SIZE];
    const uint16_t lan_flags = flags & (uint16_t)~OD_STORE_FLAG_WRITE_PIPE;
    for (unsigned claimed = 0u; claimed < 2u; ++claimed) {
        CASE("LAN, with TLS once claimed, offers and takes Direct uploads but not PIPE");
        s_claimed = claimed != 0u;
        const od_reply_t lan = { s_claimed ? OD_ORIGIN_LAN_TLS : OD_ORIGIN_LAN_PLAIN, tag };
        od_store_inventory_invalidate_bindings();
        read_write_binding(&lan, 7u, token, lan_flags);
        write_request_t request = write_request(7u, token, 1u, OD_STORE_GUARD_EMPTY, 0u,
                                                CMD_PIPE_WRITE_START, pipe_body.p, pipe_body.n);
        refuse_write(&lan, &request, OD_ERR_STORE_UNSUPPORTED);
        request = write_request(7u, token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START, NULL, 0u);
        accept_write(&lan, &request, NULL, 0u);
        send_direct_frame(&lan, true);
        CHECK(s_write_slots[0][1].state == OD_SLOT_VALID &&
              memcmp(s_write_slots[0][1].bytes, s_frame, sizeof s_frame) == 0);
        unpublish_slot(1u);

        CASE("a LAN upload publishes nothing once ownership changes before END acceptance");
        for (unsigned settled = 0u; settled < 2u; ++settled) {
            read_write_binding(&lan, 7u, token, lan_flags);
            request = write_request(7u, token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                                    NULL, 0u);
            accept_write(&lan, &request, NULL, 0u);
            const unsigned commits = s_write_commits;
            s_claim_at_barrier = settled == 0u;
            s_claimed = settled != 0u ? claimed == 0u : claimed != 0u;
            send_direct_unanswered(&lan);
            s_claim_at_barrier = s_locked = false;
            s_claimed = claimed != 0u;
            CHECK(s_write_commits == commits && s_write_slots[0][1].state == OD_SLOT_WRITING);
            unpublish_slot(1u);
        }
    }
    s_claimed = false;
}

static void test_store_write(od_reply_t rp)
{
    const od_span_t empty = od_span_make(NULL, 0u);
    const od_store_binding_t *raw = od_store_registry_find(&s_inventory_registry, 7u);
    static uint8_t nor_before[sizeof s_nor];
    uint8_t raw_token[OD_STORE_BINDING_SIZE], peer_token[OD_STORE_BINDING_SIZE];
    const uint16_t write_flags = OD_STORE_FLAG_WRITE_DIRECT | OD_STORE_FLAG_WRITE_PIPE;
    const uint16_t raw_flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL |
                               OD_STORE_FLAG_ADOPTED | write_flags;
    const uint16_t peer_flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPTED | write_flags;
    CHECK(raw != NULL);
    if (!od_store_status()->mounted) {
        od_flash_store_mount();
    }

    /* Both media carry this device's mark, as STORE ADOPT leaves them. */
    od_store_inventory_invalidate_bindings();
    s_write_nonce[0] = s_write_mark[0] = 0x7171717171717171u;
    s_write_nonce[1] = s_write_mark[1] = 0xFEFEFEFEFEFEFEFEu;

    s_inventory_raw = (od_store_inventory_snapshot_t){
        .proof = 0x700u, .frame_bytes = WRITE_FRAME, .stride_bytes = OD_NOR_SECTOR_SIZE,
        .region_bytes = raw->length, .erase_bytes = OD_NOR_SECTOR_SIZE, .flags = raw_flags,
        .location = OD_STORE_LOCATION_MODULE, .state = OD_STORE_STATE_AVAILABLE,
        .slot_count = WRITE_SLOTS,
    };
    s_write_peer = (od_store_inventory_snapshot_t){
        .proof = 0xFE00u, .frame_bytes = WRITE_FRAME, .flags = peer_flags,
        .location = OD_STORE_LOCATION_INTERNAL, .state = OD_STORE_STATE_AVAILABLE,
        .slot_count = WRITE_SLOTS,
    };
    for (unsigned s = 0u; s < 2u; ++s) {
        for (unsigned i = 0u; i < WRITE_SLOTS; ++i) {
            s_write_slots[s][i] = (write_slot_t){ .bytes = { 0xFFu, 0xFFu }, .state = OD_SLOT_FREE };
        }
    }
    /* Raw: slot 0 VALID ordinary, slot 2 a named head with its member in slot 3. */
    s_write_slots[0][0] = (write_slot_t){ .bytes = { 0xA5u, 0x27u }, .digest = WRITE_FRAME_DIGEST,
                                          .state = OD_SLOT_VALID };
    s_write_slots[0][2] = (write_slot_t){ .digest = WRITE_FRAME_DIGEST, .fingerprint = 0x50607080u,
                                          .state = OD_SLOT_VALID, .role = 1u };
    s_write_slots[0][3] = (write_slot_t){ .state = 0xF8u, .role = 2u };
    s_write_slots[1][3] = (write_slot_t){ .state = OD_SLOT_BAD };
#if OD_IMGSTORE_GROUPS
    const uint32_t group_digest = prepare_raw_group();
#endif
    memcpy(nor_before, s_nor, sizeof nor_before);
    const unsigned nor_programs = s_program_attempts, nor_erases = s_erase_attempts;

    s_sealed = true;
    CASE("INFO advertises Direct and PIPE writes only on an adopted, available store");
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    read_write_binding(&rp, 0xFEu, peer_token, peer_flags);
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_ADOPTED;
    read_write_binding(&rp, 7u, raw_token, OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL);
    s_inventory_raw.flags |= OD_STORE_FLAG_ADOPTED;
    const od_reply_t lan = { OD_ORIGIN_LAN_TLS, rp.tag };
    const uint8_t lan_info[] = { 0u, 0x58u, OD_STORE_INFO, 7u };
    CHECK(send_store(&lan, false, od_span_make(lan_info, sizeof lan_info)) == OD_CMD_OK);
    CHECK(s_reply_len == 34u && s_reply[0] == RESP_ACK &&
          (uint16_t)(s_reply[7] | s_reply[8] << 8u) == (raw_flags & ~OD_STORE_FLAG_WRITE_PIPE));
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    read_write_binding(&rp, 0xFEu, peer_token, peer_flags);

    const uint8_t size_only[] = { WRITE_FRAME, 0u, 0u, 0u };
    uint8_t pipe_body[] = { PIPE_VERSION, 0u, 4u, 2u, 0xC8u, 0u, WRITE_FRAME, 0u, 0u, 0u };
    write_request_t request;

    CASE("canonical shape refusals precede the reference and touch nothing");
    const unsigned acquires = s_write_acquires, snapshots = s_inventory_snapshots;
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x01\x00\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x00\x70\xC0\x0F\x00\x00\x78", "\xFF\x58\x01\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x01\x00\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x70\x00", "\xFF\x58\x02\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x02\x00\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x00\x80\x01\x02\x04\x02\xC8\x00\xC0\x0F\x00\x00",
                   "\xFF\x58\x01\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x02\x00\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x00\x80\x01\x02\x04\x02\xC8\x00\x02\x00\x00\x00\x09\x00"
                   "\x00\x00\x00\x00\x00\x00\x08\x00\x01\x00", "\xFF\x58\x02\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x0A\x00\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x00\x85\x01\x00\x00\x00\x00", "\xFF\x58\x02\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x0A\x00\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x00\x85\x01\x00\x01\x00\x00", "\xFF\x58\x02\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x0A\x00\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x00\x85\x01\x00\x20\x0B\x02\x12\x34\x56\x78",
                   "\xFF\x58\x01\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x01\x00\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x00", "\xFF\x58\x01\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x00\x70", "\xFF\x58\x01\x08");
    STORE_EXCHANGE("\x00\x58\x08\xFF\x11\x22\x33\x44\x55\x66\x77\x88\x01\x00\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x00\x70", "\xFF\x58\x01\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\xF0\x00\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x00\x70", "\xFF\x58\x01\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x01\x03\x00\x00\x00\x00"
                   "\x00\x00\x00\x00\x00\x70", "\xFF\x58\x01\x08");
    /* EMPTY with an old digest, EXACT with a fingerprint, RESTART on an ordinary form. */
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x01\x00\x01\x00\x00\x00"
                   "\x00\x00\x00\x00\x00\x70", "\xFF\x58\x01\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x01\x01\x01\x00\x00\x00"
                   "\x01\x00\x00\x00\x00\x70", "\xFF\x58\x01\x08");
    STORE_EXCHANGE("\x00\x58\x08\x07\x11\x22\x33\x44\x55\x66\x77\x88\x01\x02\x00\x00\x00\x00"
                   "\x01\x00\x00\x00\x00\x70", "\xFF\x58\x01\x08");
    /* PIPE: wrong version, unknown flag, length, and a frame limit below one sealed byte. */
    pipe_body[0] = 2u;
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_PIPE_WRITE_START,
                            pipe_body, sizeof pipe_body);
    refuse_write(&rp, &request, OD_ERR_STORE_MALFORMED);
    pipe_body[0] = PIPE_VERSION;
    pipe_body[1] = 0x04u;
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_PIPE_WRITE_START,
                            pipe_body, sizeof pipe_body);
    refuse_write(&rp, &request, OD_ERR_STORE_MALFORMED);
    pipe_body[1] = 0u;
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_PIPE_WRITE_START,
                            pipe_body, sizeof pipe_body - 1u);
    refuse_write(&rp, &request, OD_ERR_STORE_MALFORMED);
    pipe_body[4] = PIPE_FRAME_OVERHEAD + OD_SEC2_H2D_MIN;
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_PIPE_WRITE_START,
                            pipe_body, sizeof pipe_body);
    refuse_write(&rp, &request, OD_ERR_STORE_MALFORMED);
    pipe_body[4] = 0xC8u;
    CHECK(s_write_acquires == acquires && s_inventory_snapshots == snapshots);

    CASE("owner authorization precedes shape, and a foreign token is stale");
    expect_store(&rp, false, STORE_FRAME("\x00\x58\x08"), STORE_FRAME("\xFF\x58\x06\x08"));
    request = write_request(7u, peer_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                            NULL, 0u);
    refuse_write(&rp, &request, OD_ERR_STORE_STALE);
    CHECK(s_write_acquires == acquires && s_inventory_snapshots == snapshots);

    CASE("marked named storage is recognized but not offered");
    const unsigned starts = s_panel_starts;
    const uint8_t named[] = { 1u, 0u, 0x20u, 1u, 2u, 0x12u, 0x34u, 0x56u, 0x78u };
    const uint8_t restart[] = { 1u, 0u, 0x21u, 1u, 2u, 0x80u, 0x1Fu, 0u, 0u,
                                0x12u, 0x34u, 0x56u, 0x78u };
    s_inventory_raw.flags |= OD_STORE_FLAG_WRITE_NAMED;
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DRIVE_WRITE_START,
                            named, sizeof named);
    refuse_write(&rp, &request, OD_ERR_STORE_UNSUPPORTED);
    request.bytes[13] = OD_STORE_GUARD_EXACT;
    refuse_write(&rp, &request, OD_ERR_STORE_MALFORMED);
    request.bytes[13] = OD_STORE_GUARD_EMPTY;
    request.bytes[26] |= 0x80u;
    refuse_write(&rp, &request, OD_ERR_STORE_MALFORMED);
    /* RECT_LIST is a live flag: marked storage refuses it, and without STORE_ONLY a START is not
     * storage at all, under any guard. */
    request.bytes[26] = 0x20u | DRIVE_WRITE_FLAG_RECT_LIST;
    refuse_write(&rp, &request, OD_ERR_STORE_MALFORMED);
    request.bytes[13] = OD_STORE_GUARD_EXACT;
    request.bytes[26] = DRIVE_WRITE_FLAG_RECT_LIST;
    refuse_write(&rp, &request, OD_ERR_STORE_UNSUPPORTED);
    request.bytes[13] = OD_STORE_GUARD_EMPTY;
    request.bytes[26] = 0x20u;
    --request.len;
    refuse_write(&rp, &request, OD_ERR_STORE_MALFORMED);
    s_inventory_raw.flags = raw_flags;

    const od_store_inventory_snapshot_t saved_sd = s_inventory_sd;
    s_inventory_sd = (od_store_inventory_snapshot_t){
        .proof = 0x200u, .frame_bytes = WRITE_FRAME, .flags = peer_flags | OD_STORE_FLAG_WRITE_NAMED,
        .location = OD_STORE_LOCATION_REMOVABLE, .state = OD_STORE_STATE_AVAILABLE,
        .slot_count = WRITE_SLOTS,
    };
    uint8_t sd_token[OD_STORE_BINDING_SIZE];
    read_write_binding(&rp, 2u, sd_token, peer_flags | OD_STORE_FLAG_LEGACY);
    request = write_request(2u, sd_token, 1u, OD_STORE_GUARD_RESTART, 0u, CMD_DRIVE_WRITE_START,
                            restart, sizeof restart);
    memcpy(request.bytes + 18u, "\xA0\x90\x70\x50", 4u);
    refuse_write(&rp, &request, OD_ERR_STORE_UNSUPPORTED);
    CHECK(od_cmd_flash_take_arm(&rp) == OD_FLASH_ARM_NONE && s_panel_starts == starts);
    s_inventory_sd = saved_sd;
    CHECK(s_write_acquires == acquires);

    CASE("store state gives UNAVAILABLE and FORBIDDEN before contention");
    write_request_t direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u,
                                           CMD_DIRECT_WRITE_START, NULL, 0u);
    s_inventory_raw.state = OD_STORE_STATE_UNKNOWN;
    refuse_write(&rp, &direct, OD_ERR_STORE_UNAVAILABLE);
    s_inventory_raw.state = OD_STORE_STATE_AVAILABLE;
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_ADOPTED;
    CHECK(run(od_xfer_direct_start, &rp, empty) == OD_CMD_OK && od_xfer_active());
    refuse_write(&rp, &direct, OD_ERR_STORE_FORBIDDEN);
    od_xfer_reset();
    refuse_write(&rp, &direct, OD_ERR_STORE_FORBIDDEN);
    s_inventory_raw.flags |= OD_STORE_FLAG_ADOPTED;
    CHECK(s_write_acquires == acquires);

    CASE("an unsupported store or form is refused before contention");
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_WRITE_DIRECT;
    refuse_write(&rp, &direct, OD_ERR_STORE_UNSUPPORTED);
    s_inventory_raw.flags |= OD_STORE_FLAG_WRITE_DIRECT;
    s_inventory_raw.state = OD_STORE_STATE_READ_ONLY;
    refuse_write(&rp, &direct, OD_ERR_STORE_UNSUPPORTED);
    s_inventory_raw.state = OD_STORE_STATE_AVAILABLE;
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                            size_only, sizeof size_only);
    refuse_write(&rp, &request, OD_ERR_STORE_UNSUPPORTED);
    CHECK(s_write_acquires == acquires);

    CASE("a competing transfer or the requester's arm is BUSY and survives");
    CHECK(run(od_xfer_direct_start, &rp, empty) == OD_CMD_OK && od_xfer_active());
    refuse_write(&rp, &direct, OD_ERR_STORE_BUSY);
    CHECK(od_xfer_active());
    od_xfer_reset();
    uint8_t arm_slot = 1u;
    const od_span_t arm = od_span_make(&arm_slot, 1u);
    const od_legacy_mark_t marks[] = { OD_LEGACY_MARK_ADOPTED, OD_LEGACY_MARK_UNREADABLE };
    for (unsigned i = 0u; i < sizeof marks / sizeof marks[0]; ++i) {
        s_legacy_mark = marks[i];
        CHECK(run_legacy(od_cmd_app_flash_preload, &rp, arm, false) == OD_CMD_OK);
        CHECK(legacy_reply_is((const uint8_t[]){ RESP_ACK, 0x4Au, RESP_AUTH_REQUIRED }, 3u));
        CHECK(!od_cmd_flash_has_arm(&rp));
        CHECK(run(od_cmd_app_flash_preload, &rp, arm) == OD_CMD_OK);
        expect_plain((const uint8_t[]){ RESP_ACK, 0x4Au, 1u }, 3u);
        CHECK(!od_cmd_flash_has_arm(&lan));
        CHECK(!od_cmd_flash_has_arm(&(od_reply_t){ rp.origin, rp.tag + 1u }));
        refuse_write(&rp, &direct, OD_ERR_STORE_BUSY);
        CHECK(od_cmd_flash_take_arm(&rp) == 1);
    }
    CHECK(run(od_cmd_app_flash_preload, &rp, arm) == OD_CMD_OK);
    const uint8_t malformed[] = { 1u, 0u };
    CHECK(run(od_cmd_app_flash_preload, &rp, od_span_make(malformed, sizeof malformed)) == OD_CMD_NACK);
    expect_plain((const uint8_t[]){ RESP_NACK, 0x4Au }, 2u);
    od_cmd_flash_invalidate_arms();
    refuse_write(&rp, &direct, OD_ERR_STORE_BUSY);
    CHECK(od_cmd_flash_take_arm(&rp) == OD_FLASH_ARM_INVALID);
    CHECK(run(od_cmd_app_flash_preload, &rp, arm) == OD_CMD_OK);
    s_legacy_mark = OD_LEGACY_MARK_UNPROVEN;
    const uint8_t disarm = 0xFFu;
    CHECK(run(od_cmd_app_flash_preload, &rp, od_span_make(&disarm, 1u)) == OD_CMD_OK);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x4Au }, 2u);
    CHECK(!od_cmd_flash_has_arm(&rp));
    CHECK(run(od_cmd_app_flash_preload, &rp, arm) == OD_CMD_NACK);
    s_legacy_mark = OD_LEGACY_MARK_UNADOPTED;
    CHECK(s_write_acquires == acquires);

    CASE("slot range and frame size conflicts precede media access");
    request = write_request(7u, raw_token, WRITE_SLOTS, OD_STORE_GUARD_EMPTY, 0u,
                            CMD_DIRECT_WRITE_START, NULL, 0u);
    refuse_write(&rp, &request, OD_ERR_STORE_CONFLICT);
    pipe_body[6] = WRITE_FRAME + 1u;
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_PIPE_WRITE_START,
                            pipe_body, sizeof pipe_body);
    refuse_write(&rp, &request, OD_ERR_STORE_CONFLICT);
    pipe_body[6] = WRITE_FRAME;
    s_inventory_raw.frame_bytes = WRITE_FRAME * 2u;
    refuse_write(&rp, &direct, OD_ERR_STORE_CONFLICT);
    s_inventory_raw.frame_bytes = WRITE_FRAME;
    CHECK(s_write_opens == 0u);

    CASE("backend contention is BUSY before the slot range CONFLICT");
    request = write_request(7u, raw_token, WRITE_SLOTS, OD_STORE_GUARD_EMPTY, 0u,
                            CMD_DIRECT_WRITE_START, NULL, 0u);
    s_write_acquire_error = OD_ERR_STORE_BUSY;
    refuse_write(&rp, &request, OD_ERR_STORE_BUSY);
    s_write_acquire_error = 0u;

    CASE("an open SPI raw session holds the panel path and is BUSY");
    CHECK(opendisplay_display_spi_raw_open(false) == 0 && s_raw_spi_active);
    refuse_write(&rp, &direct, OD_ERR_STORE_BUSY);
    opendisplay_display_spi_raw_close();
    CHECK(!s_raw_spi_active);

#if OD_IMGSTORE_GROUPS
    CASE("RAW SLOT_LIST protects a bad header, a live head and its member");
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_SLOT_DETAIL;
    const uint8_t protected_slots[] = { 0u, 2u, 3u };
    for (unsigned i = 0u; i < sizeof protected_slots; ++i) {
        const uint8_t slot = protected_slots[i];
        CHECK(run(od_cmd_app_flash_preload, &rp, od_span_make(&slot, 1u)) == OD_CMD_NACK);
        CHECK(!od_cmd_flash_has_arm(&rp));
        uint8_t list[] = { 0u, 0x58u, OD_STORE_SLOT_LIST, 7u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
                           slot, 1u };
        memcpy(list + 4u, raw_token, sizeof raw_token);
        CHECK(send_store(&rp, true, od_span_make(list, sizeof list)) == OD_CMD_OK);
        const uint8_t *reply = s_reply + OD_SEC2_D2H_OVERHEAD;
        CHECK(s_reply_calls == 1u && s_reply_len == OD_SEC2_D2H_OVERHEAD + sizeof list + 6u);
        CHECK(memcmp(reply, list, sizeof list) == 0);
        const uint8_t *row = reply + sizeof list;
        CHECK(row[0] == slot && row[1] == (slot == 3u ? OD_FLASH_SLOT_MEMBER : OD_SLOT_BAD));
        const uint32_t digest = (uint32_t)row[2] | (uint32_t)row[3] << 8u |
                                (uint32_t)row[4] << 16u | (uint32_t)row[5] << 24u;
        CHECK(digest == (slot == 2u ? group_digest : 0u));
        request = write_request(7u, raw_token, slot, OD_STORE_GUARD_EMPTY, 0u,
                                CMD_DIRECT_WRITE_START, NULL, 0u);
        refuse_write(&rp, &request, OD_ERR_STORE_CONFLICT);
        request = write_request(7u, raw_token, slot, OD_STORE_GUARD_EXACT, digest,
                                CMD_DIRECT_WRITE_START, NULL, 0u);
        refuse_write(&rp, &request, OD_ERR_STORE_CONFLICT);
    }
    s_inventory_raw.flags = raw_flags;
#endif
    CASE("guards protect occupied, named and reserved slots with zero writes");
    const uint8_t guarded[][3] = {
        { 0u, OD_STORE_GUARD_EMPTY, 0u },   /* VALID ordinary */
        { 2u, OD_STORE_GUARD_EMPTY, 0u },   /* named head */
        { 3u, OD_STORE_GUARD_EMPTY, 0u },   /* reserved member */
        { 2u, OD_STORE_GUARD_EXACT, 1u },   /* named head with its digest */
        { 0u, OD_STORE_GUARD_EXACT, 2u },   /* wrong digest */
        { 1u, OD_STORE_GUARD_EXACT, 1u },   /* FREE */
        { 3u, OD_STORE_GUARD_EXACT, 0u },   /* member */
    };
    for (size_t i = 0u; i < sizeof guarded / sizeof guarded[0]; ++i) {
        const uint32_t digest = guarded[i][2] == 1u ? WRITE_FRAME_DIGEST :
                                guarded[i][2] == 2u ? WRITE_FRAME_DIGEST + 1u : 0u;
        request = write_request(7u, raw_token, guarded[i][0], guarded[i][1], digest,
                                CMD_DIRECT_WRITE_START, NULL, 0u);
        refuse_write(&rp, &request, OD_ERR_STORE_CONFLICT);
    }
    /* A zero fingerprint cannot make a named role ordinary. */
    s_write_slots[0][2].fingerprint = 0u;
    request = write_request(7u, raw_token, 2u, OD_STORE_GUARD_EXACT, WRITE_FRAME_DIGEST,
                            CMD_DIRECT_WRITE_START, NULL, 0u);
    refuse_write(&rp, &request, OD_ERR_STORE_CONFLICT);
    /* EXACT needs a compatible image: 1, 2, 7, 8 and reserved availability refuse. */
    const uint8_t incompatible[] = { 1u, 2u, 7u, 8u, 9u, 0xFFu };
    request = write_request(7u, raw_token, 0u, OD_STORE_GUARD_EXACT, WRITE_FRAME_DIGEST,
                            CMD_DIRECT_WRITE_START, NULL, 0u);
    for (size_t i = 0u; i < sizeof incompatible; ++i) {
        s_write_slots[0][0].availability = incompatible[i];
        refuse_write(&rp, &request, OD_ERR_STORE_CONFLICT);
    }
    s_write_slots[0][0].availability = 0u;
    /* The SLOT_LIST projection: BAD and a matching VALID with the wrong digest. */
    request = write_request(0xFEu, peer_token, 3u, OD_STORE_GUARD_EMPTY, 0u,
                            CMD_DIRECT_WRITE_START, NULL, 0u);
    refuse_write(&rp, &request, OD_ERR_STORE_CONFLICT);
    CHECK(s_write_opens == 0u);

    CASE("an unadopted medium behind an adopted snapshot is FORBIDDEN by the mutation guard");
    s_write_mark[0] = 0u;
    refuse_write(&rp, &direct, OD_ERR_STORE_FORBIDDEN);
    CHECK(!s_write_invalidated);
    s_write_mark[0] = s_write_nonce[0];

    CASE("another incarnation's mark or contention refuse before any write");
    ++s_write_nonce[0];
    refuse_write(&rp, &direct, OD_ERR_STORE_STALE);
    CHECK(s_write_invalidated);
    --s_write_nonce[0];
    refuse_write(&rp, &direct, OD_ERR_STORE_STALE);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);
    ++s_write_mark[0];
    refuse_write(&rp, &direct, OD_ERR_STORE_STALE);
    --s_write_mark[0];
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);
    s_write_acquire_error = OD_ERR_STORE_BUSY;
    refuse_write(&rp, &direct, OD_ERR_STORE_BUSY);
    s_write_acquire_error = OD_ERR_STORE_STALE;
    refuse_write(&rp, &direct, OD_ERR_STORE_STALE);
    s_write_acquire_error = 0u;
    const unsigned stale_acquires = s_write_acquires;
    refuse_write(&rp, &direct, OD_ERR_STORE_STALE);
    CHECK(s_write_acquires == stale_acquires);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("a medium lost between the lease and open is STALE and never erased");
    s_write_lost = true;
    refuse_write(&rp, &direct, OD_ERR_STORE_STALE);
    s_write_lost = false;
    CHECK(s_write_invalidated && s_write_opens == 0u);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    request = write_request(7u, raw_token, WRITE_SLOTS, OD_STORE_GUARD_EMPTY, 0u,
                            CMD_DIRECT_WRITE_START, NULL, 0u);
    s_write_lost = true;
    refuse_write(&rp, &request, OD_ERR_STORE_STALE);
    s_write_lost = false;
    CHECK(s_write_invalidated && s_write_opens == 0u);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("the reply budget and a failed open refuse without registering a transfer");
    s_mtu = 3u + OD_SEC2_D2H_OVERHEAD + 3u + OD_STORE_REF_SIZE + 3u - 1u;
    refuse_write(&rp, &direct, OD_ERR_STORE_MTU);
    s_mtu = 247u;
    s_write_open_error = OD_ERR_STORE_IO;
    refuse_write(&rp, &direct, OD_ERR_STORE_IO);
    s_write_open_error = 0u;
    CHECK(s_write_media[0] == 0u && s_write_media[1] == 0u);

    CASE("an accepted Direct upload lands in the bound slot while legacy requests interleave");
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(s_write_slots[0][1].state == OD_SLOT_WRITING && s_write_media[0] == 1u);
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DRIVE_WRITE_START,
                            named, sizeof named);
    refuse_write(&rp, &request, OD_ERR_STORE_UNSUPPORTED);
    CHECK(run(od_cmd_app_flash_info, &rp, empty) == OD_CMD_OK);
    CHECK(s_reply[OD_SEC2_D2H_OVERHEAD] == RESP_ACK && s_reply[OD_SEC2_D2H_OVERHEAD + 1u] == 0x47u);
    CHECK(run(od_xfer_direct_start, &rp, empty) == OD_CMD_NACK);
    expect_plain((const uint8_t[]){ RESP_NACK, 0x70u, OD_ERR_STORE_FAILED, 0u }, 4u);
    CHECK(run(od_pipe_start, &rp, od_span_make(pipe_body, sizeof pipe_body)) == OD_CMD_NACK);
    expect_plain((const uint8_t[]){ RESP_NACK, 0x80u, OD_ERR_STORE_FAILED, 0u }, 4u);
    CHECK(run(od_xfer_partial_start, &rp, empty) == OD_CMD_NACK);
    expect_plain((const uint8_t[]){ RESP_NACK, 0x76u, OD_ERR_PARTIAL_STREAM, 0u }, 4u);
    const uint8_t raw_open[] = { SPI_RAW_SUB_OPEN };
    CHECK(run(od_cmd_app_spi_raw, &rp, od_span_make(raw_open, sizeof raw_open)) == OD_CMD_NACK);
    CHECK(!s_raw_spi_active && od_store_write_active());
    refuse_write(&rp, &direct, OD_ERR_STORE_BUSY);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    CHECK(od_store_write_active() && s_write_media[0] == 1u && s_write_media[1] == 0u);
    send_direct_frame(&rp, true);
    CHECK(s_write_slots[0][1].state == OD_SLOT_VALID && s_write_media[1] == 0u);
    CHECK(memcmp(s_write_slots[0][1].bytes, s_frame, sizeof s_frame) == 0);

    CASE("EXACT replaces the current ordinary image, also while a sample is unknown");
    s_write_slots[0][1].availability = 4u;
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EXACT, WRITE_FRAME_DIGEST,
                            CMD_DIRECT_WRITE_START, NULL, 0u);
    accept_write(&rp, &request, NULL, 0u);
    send_direct_frame(&rp, true);
    CHECK(s_write_media[1] == 0u);

    CASE("compressed Direct inflates into the selected adopted store");
    /* PIPE sequence zero followed by the zlib stream shared with Direct. */
    const uint8_t compressed[] = { 0u, 0x18u, 0x95u, 0x5bu, 0xaau, 0x0eu, 0x00u,
                                   0x01u, 0x73u, 0x00u, 0xcdu };
    s_cfg.displays[0].transmission_modes = OD_TRANSMISSION_MODE_STREAMING_DECOMPRESSION;
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EXACT, WRITE_FRAME_DIGEST,
                            CMD_DIRECT_WRITE_START, size_only, sizeof size_only);
    accept_write(&rp, &request, NULL, 0u);
    send_direct_payload(&rp, od_span_make(compressed + 1u, sizeof compressed - 1u), true);
    CHECK(s_write_slots[0][1].state == OD_SLOT_VALID && s_write_media[1] == 0u);
    CHECK(memcmp(s_write_slots[0][1].bytes, s_frame, sizeof s_frame) == 0);
    s_cfg.displays[0].transmission_modes = 0u;

    CASE("a split frame lands like any other, and is refused for a panel with a second chip select");
    const struct DisplayConfig whole = s_cfg.displays[0];
    s_cfg.displays[0].pixel_width = 16u;        /* two halves of 8x1: as many bytes as s_frame */
    s_cfg.displays[0].pixel_height = 1u;
    s_cfg.displays[0].frame_split = OD_FRAME_SPLIT_HALVES;
    s_cfg.displays[0].cs_pin_2 = 0xFFu;
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EXACT, WRITE_FRAME_DIGEST,
                            CMD_DIRECT_WRITE_START, NULL, 0u);
    accept_write(&rp, &request, NULL, 0u);
    send_direct_frame(&rp, true);
    s_cfg.displays[0].cs_pin_2 = (uint8_t)(s_cfg.displays[0].cs_pin + 1u);
    refuse_write(&rp, &request, OD_ERR_STORE_UNAVAILABLE);
    s_cfg.displays[0] = whole;

    CASE("PIPE into the peer store uses the ordinary projection and its own medium only");
    const unsigned raw_media = s_write_media[0];
    /* The canonical write_pipe vector's negotiated START ACK body. */
    const uint8_t pipe_ack[] = { 0x01u, 0x04u, 0x02u, 0xC8u, 0x00u, 0x01u };
    request = write_request(0xFEu, peer_token, 2u, OD_STORE_GUARD_EMPTY, 0u, CMD_PIPE_WRITE_START,
                            pipe_body, sizeof pipe_body);
    accept_write(&rp, &request, pipe_ack, sizeof pipe_ack);
    const uint8_t pipe_frame[] = { 0u, 0xA5u, 0x27u };
    s_reply_calls = 0u;
    CHECK(run(od_pipe_data, &rp, od_span_make(pipe_frame, sizeof pipe_frame)) == OD_CMD_OK);
    CHECK(s_reply_calls == 3u);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x73u }, 2u);
    CHECK(s_write_slots[1][2].state == OD_SLOT_VALID && s_write_media[0] == raw_media);
    CHECK(!od_xfer_active() && !s_write_held);

    CASE("compressed PIPE inflates into the bound store");
    pipe_body[1] = PIPE_FLAG_COMPRESSED;
    request = write_request(0xFEu, peer_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_PIPE_WRITE_START,
                            pipe_body, sizeof pipe_body);
    accept_write(&rp, &request, pipe_ack, sizeof pipe_ack);
    CHECK(run(od_pipe_data, &rp, od_span_make(compressed, sizeof compressed)) == OD_CMD_OK);
    s_reply_calls = 0u;
    CHECK(run(od_pipe_end, &rp, empty) == OD_CMD_OK);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x73u }, 2u);
    CHECK(s_write_slots[1][1].state == OD_SLOT_VALID && s_write_media[0] == raw_media);
    pipe_body[1] = 0u;

    CASE("PIPE keeps its tail SACK before the END ACK, and publishes without a completion once "
         "the session ends after acceptance");
    request = write_request(0xFEu, peer_token, 0u, OD_STORE_GUARD_EMPTY, 0u, CMD_PIPE_WRITE_START,
                            pipe_body, sizeof pipe_body);
    accept_write(&rp, &request, pipe_ack, sizeof pipe_ack);
    s_write_expire_in_commit = true;
    s_reply_calls = 0u;
    CHECK(run(od_pipe_data, &rp, od_span_make(pipe_frame, sizeof pipe_frame)) == OD_CMD_OK);
    s_write_expire_in_commit = false;
    s_session_expired = false;
    CHECK(s_reply_calls == 2u);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x82u }, 2u);
    CHECK(s_write_slots[1][0].state == OD_SLOT_VALID && s_write_media[0] == raw_media);
    CHECK(!od_xfer_active() && !s_write_held);
    s_write_slots[1][0] = (write_slot_t){ .bytes = { 0xFFu, 0xFFu }, .state = OD_SLOT_FREE };

    CASE("a short stream, abort and disconnect release the destination without a commit");
    request = write_request(7u, raw_token, 3u - 2u, OD_STORE_GUARD_EXACT, WRITE_FRAME_DIGEST,
                            CMD_DIRECT_WRITE_START, NULL, 0u);
    accept_write(&rp, &request, NULL, 0u);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, 1u)) == OD_CMD_OK);
    CHECK(run(od_xfer_end, &rp, empty) == OD_CMD_NACK);
    CHECK(!od_xfer_active() && !s_write_held && !s_write_committed);
    CHECK(s_write_slots[0][1].state == OD_SLOT_WRITING);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);
    accept_write(&rp, &direct, NULL, 0u);
    od_xfer_reset();
    CHECK(!od_store_write_active() && !s_write_held && !s_write_committed);
    accept_write(&rp, &direct, NULL, 0u);
    opendisplay_pipe_on_connection_closed();
    opendisplay_pipe_process();
    const od_reply_t old_link = rp;
    rp.tag = od_pipe_conn_gen();
    CHECK(rp.tag != old_link.tag);
    CHECK(!od_store_write_active() && !s_write_held && !s_write_committed);
    const unsigned after_disconnect = s_write_media[0];
    CHECK(run(od_xfer_data, &old_link, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_NACK);
    CHECK(s_write_media[0] == after_disconnect);

    CASE("SEC2 teardown aborts the upload");
    od_store_inventory_invalidate_bindings();
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);
    accept_write(&rp, &direct, NULL, 0u);
    od_store_inventory_invalidate_bindings();
    CHECK(!od_xfer_active() && !s_write_held && !s_write_committed);
    refuse_write(&rp, &direct, OD_ERR_STORE_STALE);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("discovery from LAN or another session does not cancel the upload");
    accept_write(&rp, &direct, NULL, 0u);
    const uint8_t lan_list[] = { 0u, 0x58u, OD_STORE_LIST, 0u, 2u };
    CHECK(send_store(&lan, false, od_span_make(lan_list, sizeof lan_list)) == OD_CMD_OK);
    CHECK(od_store_write_active() && s_write_held);
    send_direct_frame(&rp, true);
    CHECK(s_write_slots[0][1].state == OD_SLOT_VALID);

    CASE("a new SEC2 session on the link before END acceptance prevents publication and its reply");
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EXACT, WRITE_FRAME_DIGEST,
                            CMD_DIRECT_WRITE_START, NULL, 0u);
    accept_write(&rp, &request, NULL, 0u);
    ++s_inventory_session_generation;
    read_write_binding(&rp, 0xFEu, peer_token, peer_flags);
    CHECK(od_store_write_active());
    unsigned commits = s_write_commits;
    send_direct_unanswered(&rp);
    CHECK(s_write_commits == commits && s_write_slots[0][1].state == OD_SLOT_WRITING);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("a disconnect deferred past the END barrier publishes nothing");
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    commits = s_write_commits;
    s_disconnect_at_barrier = true;
    (void)run(od_xfer_end, &rp, empty);
    s_disconnect_at_barrier = false;
    CHECK(s_write_commits == commits && !s_write_committed && !s_write_held);
    CHECK(s_write_slots[0][1].state == OD_SLOT_WRITING && !od_xfer_active());
    s_live = true;
    opendisplay_pipe_process();
    rp.tag = od_pipe_conn_gen();
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("a disconnect after END acceptance still publishes, and sends no completion");
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    commits = s_write_commits;
    s_write_disconnect_in_current = true;
    s_reply_calls = 0u;
    CHECK(run(od_xfer_end, &rp, empty) == OD_CMD_OK);
    s_write_disconnect_in_current = false;
    CHECK(s_reply_calls == 1u);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x72u }, 2u);
    CHECK(s_write_commits == commits + 1u && s_write_committed && !s_write_held);
    CHECK(s_write_slots[0][1].state == OD_SLOT_VALID && !od_xfer_active());

    CASE("the same client reconnecting gets no stale completion");
    s_live = true;
    s_reply_calls = 0u;
    opendisplay_pipe_process();
    CHECK(s_reply_calls == 0u);
    rp.tag = od_pipe_conn_gen();
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    unpublish_slot(1u);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("a disconnect while the owner session is read publishes nothing");
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    commits = s_write_commits;
    s_write_disconnect_in_peek = true;
    (void)run(od_xfer_end, &rp, empty);
    s_write_disconnect_in_peek = false;
    CHECK(s_write_commits == commits && !s_write_committed && !s_write_held);
    CHECK(s_write_slots[0][1].state == OD_SLOT_WRITING && !od_xfer_active());
    s_live = true;
    opendisplay_pipe_process();
    rp.tag = od_pipe_conn_gen();
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("session expiry after END acceptance publishes, releases once, and sends no completion");
    accept_write(&rp, &direct, NULL, 0u);
    commits = s_write_commits;
    const unsigned releases = s_write_releases;
    s_write_expire_in_commit = true;
    send_direct_unanswered(&rp);
    s_write_expire_in_commit = false;
    s_session_expired = false;
    CHECK(s_write_commits == commits + 1u && s_write_committed && !s_write_held);
    CHECK(s_write_releases == releases + 1u && s_write_slots[0][1].state == OD_SLOT_VALID);
    unpublish_slot(1u);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("a session that expires after the completion's owner check drops it, never a plain NACK");
    accept_write(&rp, &direct, NULL, 0u);
    /* The first read is END acceptance, the second the completion's owner check. */
    s_write_expire_after_peeks = 2u;
    send_direct_held(&rp);
    CHECK(s_write_expire_after_peeks == 0u && s_session_expired);
    s_session_expired = false;
    CHECK(s_write_committed && s_write_slots[0][1].state == OD_SLOT_VALID);
    unpublish_slot(1u);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("a completion held by TX backpressure is purged by a SEC2 renewal on the same link");
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    CHECK(od_txq_depth() == 0u);
    s_radio_retry = true;
    s_reply_calls = 0u;
    CHECK(run(od_xfer_end, &rp, empty) == OD_CMD_OK);
    CHECK(s_reply_calls == 0u && od_txq_depth() == 2u);
    CHECK(s_write_committed && s_write_slots[0][1].state == OD_SLOT_VALID);
    /* What od_sec2's session open does for the renewed session. */
    ++s_inventory_session_generation;
    od_txq_drop_store_ble();
    CHECK(od_txq_depth() == 1u);
    s_radio_retry = false;
    CHECK(od_txq_process() == 1u && s_reply_calls == 1u);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x72u }, 2u);
    unpublish_slot(1u);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("a completion held by TX backpressure past its session's expiry is dropped, not sent");
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    s_radio_retry = true;
    s_reply_calls = 0u;
    CHECK(run(od_xfer_end, &rp, empty) == OD_CMD_OK);
    CHECK(s_reply_calls == 0u && od_txq_depth() == 2u);
    CHECK(s_write_committed && s_write_slots[0][1].state == OD_SLOT_VALID);
    s_session_expired = true;
    s_radio_retry = false;
    CHECK(od_txq_process() == 1u && od_txq_depth() == 0u && s_reply_calls == 1u);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x72u }, 2u);
    s_session_expired = false;
    unpublish_slot(1u);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("a completion sealed with the session's last counter value is dropped, not sent");
    accept_write(&rp, &direct, NULL, 0u);
    /* The DATA ACK and END ACK take the next two seals, the completion the third: the last. */
    s_seals_to_last = 3u;
    send_direct_held(&rp);
    CHECK(s_seals_to_last == 0u && s_session_expired);
    s_session_expired = false;
    CHECK(s_write_committed && s_write_slots[0][1].state == OD_SLOT_VALID);
    unpublish_slot(1u);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("a medium swap after the last DATA publishes nothing on either medium");
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_OK);
    unsigned media[2] = { s_write_media[0], s_write_media[1] };
    commits = s_write_commits;
    s_write_lost = true;
    s_reply_calls = 0u;
    CHECK(run(od_xfer_end, &rp, empty) == OD_CMD_OK);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x74u }, 2u);
    s_write_lost = false;
    CHECK(s_write_commits == commits && !s_write_held && !s_write_committed);
    CHECK(s_write_media[0] == media[0] && s_write_media[1] == media[1]);
    CHECK(s_write_slots[0][1].state == OD_SLOT_WRITING);
    refuse_write(&rp, &direct, OD_ERR_STORE_STALE);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("a medium swap before abort cleanup leaves both media untouched");
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, 1u)) == OD_CMD_OK);
    media[0] = s_write_media[0];
    media[1] = s_write_media[1];
    const unsigned cleanups = s_write_cleanups;
    s_write_lost = true;
    od_xfer_reset();
    s_write_lost = false;
    CHECK(!s_write_held && s_write_cleanups == cleanups && s_write_invalidated);
    CHECK(s_write_media[0] == media[0] && s_write_media[1] == media[1]);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);
    accept_write(&rp, &direct, NULL, 0u);
    od_xfer_reset();
    CHECK(!s_write_held && s_write_cleanups == cleanups + 1u && !s_write_invalidated);

    CASE("malformed PIPE STARTs keep their legacy parse error and path, never 0A");
    uint8_t bad_pipe[sizeof pipe_body];
    memcpy(bad_pipe, pipe_body, sizeof bad_pipe);
    bad_pipe[0] = 2u;
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(run(od_pipe_start, &rp, od_span_make(bad_pipe, sizeof bad_pipe)) == OD_CMD_NACK);
    expect_plain((const uint8_t[]){ RESP_NACK, 0x80u, OD_ERR_PIPE_START_BAD_HEADER, 0u }, 4u);
    CHECK(!od_store_write_active() && !s_write_held && !s_write_committed);
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(run(od_pipe_start, &rp, od_span_make(bad_pipe, 1u)) == OD_CMD_NACK);
    expect_plain((const uint8_t[]){ RESP_NACK, 0x80u, OD_ERR_PIPE_START_BAD_HEADER, 0u }, 4u);
    CHECK(!od_store_write_active() && !s_write_held);
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(run(od_pipe_start, &rp, od_span_make(pipe_body, 5u)) == OD_CMD_NACK);
    expect_plain((const uint8_t[]){ RESP_NACK, 0x80u, OD_ERR_PIPE_START_BAD_HEADER, 0u }, 4u);
    CHECK(!od_store_write_active() && !s_write_held);

    CASE("a well-formed partial PIPE START is refused and the upload continues");
    const uint8_t partial_pipe[] = { PIPE_VERSION, PIPE_FLAG_PARTIAL, 4u, 2u, 0xC8u, 0u,
                                     4u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
                                     8u, 0u, 1u, 0u };
    accept_write(&rp, &direct, NULL, 0u);
    CHECK(run(od_pipe_start, &rp, od_span_make(partial_pipe, sizeof partial_pipe)) == OD_CMD_NACK);
    expect_plain((const uint8_t[]){ RESP_NACK, 0x80u, OD_ERR_PIPE_START_PARTIAL_UNSUPPORTED, 0u },
                 4u);
    CHECK(od_store_write_active() && s_write_held && od_xfer_active());
    send_direct_frame(&rp, true);
    CHECK(s_write_slots[0][1].state == OD_SLOT_VALID);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EXACT, WRITE_FRAME_DIGEST,
                           CMD_DIRECT_WRITE_START, NULL, 0u);

    CASE("a replaced medium refuses the next write and no byte reaches it");
    accept_write(&rp, &direct, NULL, 0u);
    const unsigned before_swap = s_write_media[0];
    s_write_lost = true;
    ++s_inventory_raw.proof;
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_NACK);
    CHECK(!od_xfer_active() && !s_write_held && !s_write_committed);
    CHECK(s_write_media[0] == before_swap);
    s_write_lost = false;
    refuse_write(&rp, &direct, OD_ERR_STORE_STALE);
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("rediscovery of a replaced medium aborts the upload bound to the old one");
    accept_write(&rp, &direct, NULL, 0u);
    ++s_inventory_raw.proof;
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    CHECK(!od_xfer_active() && !s_write_held && !s_write_committed);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_NACK);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);

    CASE("a failed commit reports 0x74 and a lost ACK leaves nothing open");
    accept_write(&rp, &direct, NULL, 0u);
    s_write_commit_fail = true;
    send_direct_frame(&rp, false);
    s_write_commit_fail = false;
    CHECK(s_write_slots[0][1].state == OD_SLOT_WRITING);
    s_live = false;
    CHECK(send_store(&rp, true, request_span(&direct)) == OD_CMD_NACK);
    s_live = true;
    CHECK(!od_xfer_active() && !s_write_held && s_write_slots[0][1].state == OD_SLOT_WRITING);

    CASE("Direct reconnect finds the published image after losing both END replies");
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);
    recover_lost_end(&rp, direct, raw_flags, empty, empty);

    CASE("PIPE reconnect finds the published image after losing both END replies");
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    pipe_body[1] = PIPE_FLAG_COMPRESSED; /* Require an explicit END. */
    request = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_PIPE_WRITE_START,
                            pipe_body, sizeof pipe_body);
    recover_lost_end(&rp, request, raw_flags, od_span_make(compressed, sizeof compressed),
                     od_span_make(pipe_ack, sizeof pipe_ack));

    CASE("legacy 0x49 erase of the store an upload is bound to is refused");
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);
    accept_write(&rp, &direct, NULL, 0u);
    const uint8_t legacy_id = s_inventory_registry.legacy_id;
    s_inventory_registry.legacy_id = 7u;
    const uint8_t legacy_slots[] = { 0u, 0xFFu };
    for (unsigned i = 0u; i < sizeof legacy_slots; ++i) {
        CHECK(run(od_cmd_app_flash_erase, &rp, od_span_make(&legacy_slots[i], 1u)) == OD_CMD_NACK);
        expect_plain((const uint8_t[]){ RESP_NACK, 0x49u }, 2u);
    }
    CHECK(!od_store_storing() && s_erase_attempts == nor_erases);
    CHECK(od_store_write_active() && s_write_held && od_xfer_active());
    s_inventory_registry.legacy_id = legacy_id;
    od_store_write_cancel();
    CHECK(!od_xfer_active() && !s_write_held && s_write_slots[0][1].state == OD_SLOT_WRITING);

    CASE("legacy 0x49 erase of the legacy store while an upload is bound to another erases it");
    read_write_binding(&rp, 0xFEu, peer_token, peer_flags);
    direct = write_request(0xFEu, peer_token, 1u, OD_STORE_GUARD_EXACT, WRITE_FRAME_DIGEST,
                           CMD_DIRECT_WRITE_START, NULL, 0u);
    accept_write(&rp, &direct, NULL, 0u);
    s_inventory_registry.legacy_id = 7u;
    const unsigned legacy_erases = s_erase_attempts;
    CHECK(run(od_cmd_app_flash_erase, &rp, od_span_make(&legacy_slots[0], 1u)) == OD_CMD_OK);
    expect_plain((const uint8_t[]){ RESP_ACK, 0x49u, legacy_slots[0] }, 3u);
    s_inventory_registry.legacy_id = legacy_id;
    const unsigned legacy_erased = s_erase_attempts - legacy_erases;
    CHECK(legacy_erased != 0u);
    memcpy(nor_before, s_nor, sizeof nor_before);
    CHECK(od_store_write_active() && s_write_held && od_xfer_active());
    send_direct_frame(&rp, true);
    CHECK(s_write_slots[1][1].state == OD_SLOT_VALID);

#if OD_CAP_STORE_ERASE
    CASE("ERASE of the store an upload is bound to is BUSY, and the upload continues");
    read_write_binding(&rp, 7u, raw_token, raw_flags);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EMPTY, 0u, CMD_DIRECT_WRITE_START,
                           NULL, 0u);
    uint8_t erase[3u + OD_STORE_REF_SIZE + 10u] = { 0u, 0x58u, OD_STORE_ERASE, 7u };
    memcpy(erase + 4u, raw_token, OD_STORE_BINDING_SIZE);
    erase[12] = 0u;
    erase[13] = OD_SLOT_VALID;
    for (unsigned i = 0u; i < 4u; ++i) {
        erase[14u + i] = (uint8_t)(WRITE_FRAME_DIGEST >> (8u * i));
    }
    const uint8_t erase_busy[] = { RESP_NACK, 0x58u, OD_ERR_STORE_BUSY, OD_STORE_ERASE };
    accept_write(&rp, &direct, NULL, 0u);
    media[0] = s_write_media[0];
    media[1] = s_write_media[1];
    s_inventory_raw.flags |= OD_STORE_FLAG_ERASE;
    s_erase_fixture = true;
    s_erase_open_admits_upload = true;
    const unsigned erase_opens = s_erase_opens;
    expect_store(&rp, true, od_span_make(erase, sizeof erase),
                 od_span_make(erase_busy, sizeof erase_busy));
    s_erase_open_admits_upload = false;
    CHECK(s_erase_opens == erase_opens && !s_erase_held);
    CHECK(od_store_write_active() && s_write_held && od_xfer_active());
    CHECK(s_write_media[0] == media[0] && s_write_media[1] == media[1]);
    send_direct_frame(&rp, true);
    CHECK(s_write_slots[0][1].state == OD_SLOT_VALID && s_write_slots[0][0].state == OD_SLOT_VALID);

    CASE("an ERASE that finds the store replaced expires the binding and ends the upload");
    read_write_binding(&rp, 7u, raw_token, raw_flags | OD_STORE_FLAG_ERASE);
    direct = write_request(7u, raw_token, 1u, OD_STORE_GUARD_EXACT, WRITE_FRAME_DIGEST,
                           CMD_DIRECT_WRITE_START, NULL, 0u);
    memcpy(erase + 4u, raw_token, OD_STORE_BINDING_SIZE);
    accept_write(&rp, &direct, NULL, 0u);
    commits = s_write_commits;
    const unsigned stale_cleanups = s_write_cleanups;
    media[0] = s_write_media[0];
    media[1] = s_write_media[1];
    ++s_inventory_raw.proof;
    s_write_lost = true;
    const uint8_t erase_stale[] = { RESP_NACK, 0x58u, OD_ERR_STORE_STALE, OD_STORE_ERASE };
    expect_store(&rp, true, od_span_make(erase, sizeof erase),
                 od_span_make(erase_stale, sizeof erase_stale));
    s_write_lost = false;
    CHECK(s_erase_opens == erase_opens);
    CHECK(!od_store_write_active() && !s_write_held && !od_xfer_active());
    CHECK(s_write_commits == commits && !s_write_committed && s_write_cleanups == stale_cleanups);
    CHECK(s_write_media[0] == media[0] && s_write_media[1] == media[1]);
    CHECK(run(od_xfer_data, &rp, od_span_make(s_frame, sizeof s_frame)) == OD_CMD_NACK);

    CASE("ERASE_ALL of one store while an upload is bound to another erases it");
    s_inventory_raw.flags |= OD_STORE_FLAG_ERASE_ALL;
    read_write_binding(&rp, 7u, raw_token, raw_flags | OD_STORE_FLAG_ERASE | OD_STORE_FLAG_ERASE_ALL);
    read_write_binding(&rp, 0xFEu, peer_token, peer_flags);
    direct = write_request(0xFEu, peer_token, 1u, OD_STORE_GUARD_EXACT, WRITE_FRAME_DIGEST,
                           CMD_DIRECT_WRITE_START, NULL, 0u);
    accept_write(&rp, &direct, NULL, 0u);
    s_adopt_live.nonce = s_write_mark[0];
    s_erase_nonce = s_write_nonce[0];
    seed_erase_slots();
    const unsigned all_calls = s_erase_all_calls, finishes = s_erase_finishes;
    uint8_t erase_all[ERASE_ALL_REQUEST_SIZE];
    erase_all_frame(erase_all, raw_token);
    s_erase_open_admits_upload = true;
    expect_erase(&rp, true, erase_all, sizeof erase_all, 0u);
    s_erase_open_admits_upload = false;
    CHECK(s_erase_all_calls == all_calls + 1u && s_erase_finishes == finishes + 1u && !s_erase_held);
    for (uint8_t i = 0u; i < ERASE_TEST_SLOTS; ++i) {
        CHECK(s_erase_slots[i].state == OD_SLOT_FREE);
    }
    CHECK(od_store_write_active() && s_write_held && od_xfer_active());
    send_direct_frame(&rp, true);
    CHECK(s_write_slots[1][1].state == OD_SLOT_VALID);
    s_erase_all_calls = all_calls;
    s_erase_finishes = finishes;
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_ERASE_ALL;
    s_erase_fixture = false;
    s_erase_opens = erase_opens;   /* test_store_erase counts its own opens from zero */
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_ERASE;
#endif

    pipe_body[1] = 0u;
    test_unclaimed_write(rp, raw_flags, od_span_make(pipe_body, sizeof pipe_body),
                         od_span_make(pipe_ack, sizeof pipe_ack),
                         od_span_make(pipe_frame, sizeof pipe_frame));
    test_lan_write(rp.tag, raw_flags, od_span_make(pipe_body, sizeof pipe_body));

    CASE("no qualified write reached legacy media or durable metadata");
    CHECK(memcmp(s_nor, nor_before, sizeof s_nor) == 0);
    CHECK(s_program_attempts == nor_programs && s_erase_attempts == nor_erases + legacy_erased);
    CHECK(s_write_slots[1][0].state == OD_SLOT_FREE && s_write_slots[1][3].state == OD_SLOT_BAD);

    s_write_peer = (od_store_inventory_snapshot_t){ 0 };
    s_inventory_raw = (od_store_inventory_snapshot_t){ 0 };
    od_store_inventory_invalidate_bindings();
    s_sealed = false;
}
