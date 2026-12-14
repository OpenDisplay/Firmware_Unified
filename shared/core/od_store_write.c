#include "od_store_write.h"

#include <stdint.h>

#if OD_CAP_STORE_WRITE
#include "od_sec2.h"
#include "od_store_adopt.h"
#include "od_xfer.h"
#include "od_xfer_internal.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#include <string.h>

#if OD_CAP_IMGSTORE
#include "od_flash_app.h"
#endif
#if OD_CAP_PIPE
#include "od_pipe.h"
#endif
#if OD_CAP_SPI_RAW
#include "od_spi_raw_app.h"
#endif
#include "od_hal_radio.h"

#if defined(OD_IMGSTORE_GROUPS) && OD_IMGSTORE_GROUPS
#error "Qualified uploads do not coordinate with named group transfers"
#endif

/* Indexed SLOT_DETAIL starts at the echoed index (byte 2 of 0x004E). */
enum {
    DETAIL_INDEX = 0u,
    DETAIL_STATE = 1u,
    DETAIL_ROLE = 2u,
    DETAIL_AVAILABILITY = 7u,
    DETAIL_DIGEST = 8u,
    DETAIL_FINGERPRINT = 12u,
    /* SLOT_DETAIL availability: 0 eligible; 3..6 runtime conditions that keep an image VALID. */
    AVAILABLE_ELIGIBLE = 0u,
    AVAILABLE_RUNTIME_FIRST = 3u,
    AVAILABLE_RUNTIME_LAST = 6u,
    SLOT_AT = OD_STORE_REF_SIZE,
    GUARD_AT = SLOT_AT + 1u,
    DIGEST_AT = GUARD_AT + 1u,
    FINGERPRINT_AT = DIGEST_AT + 4u,
    START_CMD_AT = FINGERPRINT_AT + 4u,
    /* [00][58][08][R][slot][start_cmd:2 BE] before the START ACK data */
    ACK_HEAD_SIZE = 3u + OD_STORE_REF_SIZE + 1u + 2u,
    NAMED_PLAIN_SIZE = 9u,
    NAMED_COMPRESSED_SIZE = 13u,
};

_Static_assert(OD_STORE_WRITE_FIXED_SIZE == 21u && START_CMD_AT + 2u == OD_STORE_WRITE_FIXED_SIZE,
               "STORE WRITE_START request layout");
_Static_assert(ACK_HEAD_SIZE == 15u, "STORE WRITE_START ACK layout");
_Static_assert(OD_STORE_WRITE_ACK_DATA_MAX == sizeof(struct PipeStartRequest) - 4u,
               "PIPE START ACK data");

/* The upload bound to a store, and the session that admitted it, for its whole lifetime. */
static struct {
    uint64_t proof;
    od_reply_t owner;
    uint8_t sid[16];
    uint8_t id;
    bool bound;
} s_bound;

static uint32_t read_le(const uint8_t *p, unsigned size)
{
    uint32_t value = 0u;
    for (unsigned i = 0u; i < size; ++i) {
        value |= (uint32_t)p[i] << (8u * i);
    }
    return value;
}

static bool is_pipe(const od_store_write_request_t *request)
{
    return request->start_cmd == CMD_PIPE_WRITE_START;
}

uint8_t od_store_write_parse(const od_cmd_ctx_t *ctx, od_span_t fields,
                             od_store_write_request_t *out)
{
    if (fields.n < OD_STORE_WRITE_FIXED_SIZE || fields.p[0] == OD_STORE_ID_NONE ||
        (read_le(&fields.p[1], 4u) | read_le(&fields.p[5], 4u)) == 0u ||
        fields.p[SLOT_AT] >= OD_FLASH_SLOT_COUNT_MAX || fields.p[GUARD_AT] > OD_STORE_GUARD_RESTART) {
        return OD_ERR_STORE_MALFORMED;
    }
    *out = (od_store_write_request_t){
        .start_body = od_span_drop(fields, OD_STORE_WRITE_FIXED_SIZE),
        .old_digest = read_le(&fields.p[DIGEST_AT], 4u),
        .old_fingerprint = read_le(&fields.p[FINGERPRINT_AT], 4u),
        .start_cmd = (uint16_t)((fields.p[START_CMD_AT] << 8u) | fields.p[START_CMD_AT + 1u]),
        .id = fields.p[0],
        .slot = fields.p[SLOT_AT],
        .guard = fields.p[GUARD_AT],
    };
    const od_span_t body = out->start_body;
    switch (out->start_cmd) {
    case CMD_DIRECT_WRITE_START:
        /* The size-only compressed form; inline pixels are not part of a qualified START. */
        if (body.n != 0u && body.n != 4u) {
            return OD_ERR_STORE_MALFORMED;
        }
        out->compressed = body.n == 4u;
        out->size = out->compressed ? read_le(body.p, 4u) : 0u;
        break;
    case CMD_PIPE_WRITE_START: {
        if (body.n < 2u) {
            return OD_ERR_STORE_MALFORMED;
        }
        const uint8_t flags = body.p[1];
        const bool known = body.p[0] == PIPE_VERSION &&
                           (flags & (uint8_t)~(PIPE_FLAG_COMPRESSED | PIPE_FLAG_PARTIAL)) == 0u;
        if ((flags & PIPE_FLAG_PARTIAL) != 0u) {
            return known && body.n == sizeof(struct PipeStartRequest) + sizeof(struct PipePartialExt)
                   ? OD_ERR_STORE_UNSUPPORTED : OD_ERR_STORE_MALFORMED;
        }
        const uint32_t minimum_frame = PIPE_FRAME_OVERHEAD + 1u +
                                       (ctx->was_protected ? OD_SEC2_H2D_MIN : 0u);
        if (!known || body.n != sizeof(struct PipeStartRequest) ||
            read_le(body.p + 4u, 2u) < minimum_frame) {
            return OD_ERR_STORE_MALFORMED;
        }
        out->compressed = (flags & PIPE_FLAG_COMPRESSED) != 0u;
        out->size = read_le(body.p + 6u, 4u);
        break;
    }
    case CMD_DRIVE_WRITE_START: {
        if (body.n < 5u) {
            return OD_ERR_STORE_MALFORMED;
        }
        const uint8_t flags = body.p[2];
        if ((flags & DRIVE_WRITE_FLAG_STORE_ONLY) == 0u) {
            return OD_ERR_STORE_UNSUPPORTED;
        }
        out->compressed = (flags & DRIVE_WRITE_FLAG_COMPRESSED) != 0u;
        if (body.p[1] != 0u ||
            (flags & (uint8_t)~DRIVE_WRITE_FLAG_COMPRESSED) != DRIVE_WRITE_FLAG_STORE_ONLY ||
            body.n != (out->compressed ? NAMED_COMPRESSED_SIZE : NAMED_PLAIN_SIZE) ||
            body.p[3] != out->slot) {
            return OD_ERR_STORE_MALFORMED;
        }
        break;
    }
    default:
        return OD_ERR_STORE_UNSUPPORTED;
    }

    const bool named = out->start_cmd == CMD_DRIVE_WRITE_START;
    switch (out->guard) {
    case OD_STORE_GUARD_EMPTY:
        return out->old_digest == 0u && out->old_fingerprint == 0u ? 0u : OD_ERR_STORE_MALFORMED;
    case OD_STORE_GUARD_EXACT:
        return !named && out->old_fingerprint == 0u ? 0u : OD_ERR_STORE_MALFORMED;
    default:
        return named && out->old_digest == 0u ? 0u : OD_ERR_STORE_MALFORMED;
    }
}

/* Only ordinary Direct, and PIPE over BLE, are implemented. Named storage stays unadvertised. */
static uint16_t implemented_flag(const od_cmd_ctx_t *ctx, const od_store_write_request_t *request)
{
    if (request->start_cmd == CMD_DIRECT_WRITE_START) {
        return OD_STORE_FLAG_WRITE_DIRECT;
    }
    if (is_pipe(request) && OD_CAP_PIPE && ctx->rp.origin == OD_ORIGIN_BLE) {
        return OD_STORE_FLAG_WRITE_PIPE;
    }
    return 0u;
}

/* The mutation guard over the leased medium: adopted under the incarnation bound to the proof. */
static uint8_t check_lease(const od_store_binding_t *binding, const od_store_write_lease_t *lease)
{
    const od_store_evidence_t *evidence = &lease->evidence;
    const uint8_t backend = binding->kind == OD_STORE_KIND_SD ? OD_STORE_BACKEND_SD
                                                               : OD_STORE_BACKEND_RAW;
    if (!od_store_records_evidence_valid(evidence) || evidence->id != binding->id ||
        evidence->backend != backend ||
        (binding->length != 0u &&
         (evidence->start != binding->offset || evidence->length != binding->length))) {
        return OD_ERR_STORE_STALE;
    }
    if (lease->records == NULL) {
        return OD_ERR_STORE_RECOVERY;
    }
    switch (od_store_records_load(lease->records)) {
    case OD_STORE_RECORD_OK:
        break;
    case OD_STORE_RECORD_IO:
        return OD_ERR_STORE_IO;
    default:
        return OD_ERR_STORE_RECOVERY;
    }
    return od_store_mutation_guard(lease->records, evidence, lease->nonce);
}

/* Compare the guard against the slot as SLOT_DETAIL, or else the ordinary SLOT_LIST projection,
 * reports it now. Named heads, members and reserved space are never ordinary destinations. */
static uint8_t check_guard(const od_store_inventory_snapshot_t *snapshot,
                           const od_store_write_request_t *request)
{
    uint8_t state;
    uint32_t digest;
    uint32_t fingerprint = 0u;
    bool ordinary = true;
    bool compatible = true;

    if ((snapshot->flags & OD_STORE_FLAG_SLOT_DETAIL) != 0u) {
        uint8_t detail[OD_STORE_INDEX_DETAIL_SIZE];
        if (!od_store_inventory_app_detail(request->slot, detail) ||
            detail[DETAIL_INDEX] != request->slot) {
            return OD_ERR_STORE_IO;
        }
        state = detail[DETAIL_STATE];
        ordinary = (detail[DETAIL_ROLE] & 3u) == 0u;
        compatible = detail[DETAIL_AVAILABILITY] == AVAILABLE_ELIGIBLE ||
                     (detail[DETAIL_AVAILABILITY] >= AVAILABLE_RUNTIME_FIRST &&
                      detail[DETAIL_AVAILABILITY] <= AVAILABLE_RUNTIME_LAST);
        digest = read_le(&detail[DETAIL_DIGEST], 4u);
        fingerprint = read_le(&detail[DETAIL_FINGERPRINT], 4u);
    } else {
        od_store_slot_t slot;
        if (!od_store_inventory_app_slot(request->slot, &slot)) {
            return OD_ERR_STORE_IO;
        }
        state = slot.state;
        digest = slot.digest;
    }

    if (request->guard == OD_STORE_GUARD_EMPTY) {
        return ordinary && (state == OD_SLOT_FREE || state == OD_SLOT_WRITING) ? 0u
                                                                                : OD_ERR_STORE_CONFLICT;
    }
    return ordinary && compatible && state == OD_SLOT_VALID && fingerprint == 0u &&
           digest == request->old_digest ? 0u : OD_ERR_STORE_CONFLICT;
}

uint8_t od_store_write_admit(const od_cmd_ctx_t *ctx, const od_store_binding_t *binding,
                             const od_store_inventory_snapshot_t *snapshot,
                             const od_store_write_request_t *request, uint16_t reply_budget,
                             uint8_t ack_data[OD_STORE_WRITE_ACK_DATA_MAX], uint8_t *ack_len)
{
    if (snapshot->state == OD_STORE_STATE_QUARANTINED) {
        return OD_ERR_STORE_RECOVERY;
    }
    if (snapshot->state != OD_STORE_STATE_AVAILABLE && snapshot->state != OD_STORE_STATE_READ_ONLY) {
        return OD_ERR_STORE_UNAVAILABLE;
    }
    if ((snapshot->flags & OD_STORE_FLAG_ADOPTED) == 0u) {
        return OD_ERR_STORE_FORBIDDEN;
    }
    const uint16_t flag = implemented_flag(ctx, request);
    if (flag == 0u || (snapshot->flags & flag) == 0u ||
        snapshot->state != OD_STORE_STATE_AVAILABLE ||
        (snapshot->flags & (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL)) == 0u ||
        snapshot->slot_count > OD_FLASH_SLOT_COUNT_MAX) {
        return OD_ERR_STORE_UNSUPPORTED;
    }

    /* The legacy START's own checks, from the config the frame is built for. */
    od_xfer_panel_info_t panel = { 0 };
    if (!od_xfer_app_panel_info(&panel) || panel.needs_migration ||
        panel.geometry.total_bytes == 0u ||
        (panel.geometry.layout == OD_COLOR_LAYOUT_SPLIT_HALVES && !split_halves_ok(&panel))) {
        return OD_ERR_STORE_UNAVAILABLE;
    }
    if (!is_pipe(request) && request->compressed && !panel.compression_ok) {
        return OD_ERR_STORE_UNSUPPORTED;
    }

    uint8_t sid[sizeof s_bound.sid];
    uint32_t now_ms;
    uint32_t remaining_ms;
    if (!od_sec2_session_snapshot(&ctx->rp, sid, &now_ms, &remaining_ms)) {
        return OD_ERR_STORE_FORBIDDEN;
    }

    bool contended = false;
#if OD_CAP_IMGSTORE
    contended = od_cmd_flash_has_arm(&ctx->rp);
#endif
#if OD_CAP_SPI_RAW
    contended = contended || opendisplay_display_spi_raw_is_open();
#endif
    if (contended || od_xfer_active() || od_store_write_active()) {
        return OD_ERR_STORE_BUSY;
    }

    /* Backend contention (BUSY) precedes the slot guard (CONFLICT) in 13.2. */
    od_store_write_lease_t lease = { 0 };
    uint8_t error = od_store_write_app_acquire(binding, snapshot->proof, &lease);
    if (error != 0u) {
        return error;
    }
    const uint32_t frame_bytes = panel.geometry.total_bytes;
    error = check_lease(binding, &lease);
    if (error == 0u &&
        (request->slot >= snapshot->slot_count || snapshot->frame_bytes != frame_bytes ||
         ((is_pipe(request) || request->compressed) && request->size != frame_bytes))) {
        error = OD_ERR_STORE_CONFLICT;
    }
    if (error == 0u) {
        error = check_guard(snapshot, request);
    }
    *ack_len = is_pipe(request) ? OD_STORE_WRITE_ACK_DATA_MAX : 0u;
    if (error == 0u && reply_budget < ACK_HEAD_SIZE + *ack_len) {
        error = OD_ERR_STORE_MTU;
    }
    /* Lost continuity is STALE whatever else failed (13.2 step 2). */
    const bool current = od_store_write_app_current();
    if (!current) {
        error = OD_ERR_STORE_STALE;
    } else if (error == 0u) {
        error = od_store_write_app_open(request->slot, frame_bytes);
    }
    if (error != 0u) {
        od_store_write_app_release(current, error == OD_ERR_STORE_STALE || !current);
        return error;
    }

    od_xfer_adopt_store(&ctx->rp, &panel.geometry, is_pipe(request), request->compressed);
    s_bound.proof = snapshot->proof;
    s_bound.owner = ctx->rp;
    memcpy(s_bound.sid, sid, sizeof sid);
    s_bound.id = binding->id;
    s_bound.bound = true;
#if OD_CAP_PIPE
    if (is_pipe(request)) {
        od_pipe_open_store(request->start_body, ack_data);
    }
#else
    (void)ack_data;
#endif
    return 0u;
}

void od_store_write_cancel(void)
{
    if (s_bound.bound) {
        od_xfer_reset();
    }
}

void od_store_write_invalidate(uint8_t store_id, uint64_t proof)
{
    if (s_bound.bound && (store_id == OD_STORE_ID_NONE || store_id == s_bound.id) &&
        (proof == 0u || proof == s_bound.proof)) {
        od_xfer_reset();
    }
}

bool od_store_write_active(void)
{
    return s_bound.bound;
}

bool od_store_write_bound_to(uint8_t store_id)
{
    return s_bound.bound && s_bound.id == store_id;
}

uint32_t od_store_write_data(od_span_t data)
{
    return s_bound.bound && od_store_write_app_current() && od_store_write_app_write(data)
        ? (uint32_t)data.n : 0u;
}

/* Disconnect cleanup can be deferred past the END barrier, so acceptance rechecks the link and
 * the SEC2 session that admitted the upload. The link generation is read after the session read:
 * it only advances, so a disconnect before or during that read is seen. The owner outlives the
 * binding so the completion reply can be checked after release. The check is side-effect free:
 * an expired session is torn down later by the pump. */
bool od_store_write_owner_current(void)
{
    uint8_t sid[sizeof s_bound.sid];
    return od_sec2_session_peek(&s_bound.owner, sid) &&
           memcmp(sid, s_bound.sid, sizeof sid) == 0 &&
           od_hal_radio_tag_is_live(s_bound.owner.origin, s_bound.owner.tag);
}

bool od_store_write_commit(void)
{
    /* END acceptance: owner loss before this point publishes nothing; after it, nothing on the
     * link can cancel the local completion. */
    return s_bound.bound && od_store_write_owner_current() && od_store_write_app_current() &&
           od_store_write_app_commit();
}

void od_store_write_release(void)
{
    if (s_bound.bound) {
        s_bound.bound = false;
        const bool current = od_store_write_app_current();
        od_store_write_app_release(current, !current);
    }
}
#endif /* OD_CAP_STORE_WRITE */
