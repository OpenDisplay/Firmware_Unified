#ifndef OD_STORE_WRITE_H
#define OD_STORE_WRITE_H

#include "od_caps.h"

#if OD_CAP_STORE_WRITE
#include "od_cmd.h"
#include "od_span.h"
#include "od_store_inventory_app.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    /* [R][slot][guard][old_D:4][old_K:4][start_cmd:2 BE] */
    OD_STORE_WRITE_FIXED_SIZE = OD_STORE_REF_SIZE + 1u + 1u + 4u + 4u + 2u,
    /* The largest legacy START ACK data carried in the WRITE_START ACK (PIPE). */
    OD_STORE_WRITE_ACK_DATA_MAX = 6u,
};

typedef struct {
    od_span_t start_body;
    uint32_t old_digest;
    uint32_t old_fingerprint;
    uint32_t size;          /* Direct compressed size or PIPE total_size */
    uint16_t start_cmd;
    uint8_t id;
    uint8_t slot;
    uint8_t guard;
    bool compressed;
} od_store_write_request_t;

typedef struct {
    uint64_t nonce; /* the adopted incarnation published with this proof */
    uint64_t mark;  /* the mark's nonce under this lease, as od_store_mutation_guard() takes it */
} od_store_write_lease_t;

/* Target hooks for one qualified upload at a time.
 *
 * Acquire takes exclusive ownership of the medium for this binding and
 * re-proves the exact proof with reads only. Return zero or a wire error; STALE retires the proof
 * as for adoption, BUSY reports contention. A failed acquire holds nothing. While held,
 * od_store_inventory_app_slot and od_store_inventory_app_detail read the leased store, and legacy
 * access to the same medium sees it as storing. Report the nonce that was published with this
 * proof and the current mark.
 *
 * Current reports, with reads only, whether the leased store is still the proven medium of this
 * lease. Shared code asks it before open, every write, commit and the release cleanup, and skips
 * the step when it is false. Where the medium can be removed or swapped under a lease, each of
 * those hooks must also recheck continuity immediately before it touches the medium, since it can
 * change between the two calls. A target whose medium cannot be removed or swapped may trust the
 * medium proven at acquire for the whole lease; a failed media operation then fails that step as
 * an I/O error.
 *
 * Open is called once, after every guard passed, and prepares the slot for an ordinary
 * single-pass frame of frame_bytes. It may erase the slot's old content. Return zero or a wire
 * error. Write appends inflated frame bytes in order. Once the proven medium has gone, open,
 * write and commit return failure and never erase, write or publish on whatever replaced it.
 * Commit publishes and verifies the slot and returns true only for a verified VALID slot on the
 * same medium. Shared code calls it only after END acceptance, so it finishes whatever happens
 * to the link or the SEC2 session meanwhile. Release always ends the lease. With cleanup set,
 * abort an opened destination that was not committed, on the same medium only; with cleanup
 * clear, the medium is gone and nothing may be written. With invalidate set, the evidence,
 * incarnation or medium changed: retire the proof as for adoption. */
uint8_t od_store_write_app_acquire(const od_store_binding_t *binding, uint64_t proof,
                                   od_store_write_lease_t *out);
bool od_store_write_app_current(void);
uint8_t od_store_write_app_open(uint8_t slot, uint32_t frame_bytes);
bool od_store_write_app_write(od_span_t data);
bool od_store_write_app_commit(void);
void od_store_write_app_release(bool cleanup, bool invalidate);

/* Step 1 of the 13.2 refusal order: shape and intrinsic fields only. */
uint8_t od_store_write_parse(const od_cmd_ctx_t *ctx, od_span_t fields,
                             od_store_write_request_t *out);

/* The remaining admission for a reference already proven current, ending with the destination
 * opened and the transfer registered for the requester. On success ack_data holds the legacy
 * START ACK bytes after [00][cmd_lo]. Send the WRITE_START ACK, then call
 * od_store_write_cancel if it could not be queued. */
uint8_t od_store_write_admit(const od_cmd_ctx_t *ctx, const od_store_binding_t *binding,
                             const od_store_inventory_snapshot_t *snapshot,
                             const od_store_write_request_t *request, uint16_t reply_budget,
                             uint8_t ack_data[OD_STORE_WRITE_ACK_DATA_MAX], uint8_t *ack_len);
void od_store_write_cancel(void);

/* Abort the qualified upload bound to this location and proof; OD_STORE_ID_NONE matches any
 * location and zero proof any proof. */
void od_store_write_invalidate(uint8_t store_id, uint64_t proof);

/* Transfer plane: true while a qualified upload is bound, and its sink. Commit is END
 * acceptance, on the pump after the END ACK is queued and the transport barrier released: it
 * publishes nothing unless od_store_write_owner_current() holds then, and once accepted it
 * completes on the current medium whatever happens to the link or session. */
bool od_store_write_active(void);
/* True while a qualified upload is bound to this store. */
bool od_store_write_bound_to(uint8_t store_id);
uint32_t od_store_write_data(od_span_t data);
bool od_store_write_commit(void);
/* True while the link and SEC2 session that admitted the most recent qualified upload are still
 * live, or, for a plaintext upload, the link is live and the display still unclaimed. It gates END
 * acceptance and, after the binding is released, the completion reply. */
bool od_store_write_owner_current(void);
void od_store_write_release(void);

#ifdef __cplusplus
}
#endif
#endif /* OD_CAP_STORE_WRITE */
#endif /* OD_STORE_WRITE_H */
