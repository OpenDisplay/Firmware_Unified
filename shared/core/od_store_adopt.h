#ifndef OD_STORE_ADOPT_H
#define OD_STORE_ADOPT_H

#include "od_caps.h"

#if OD_STORE_RECORDS
#include "od_store_records.h"
#if OD_CAP_STORE_ADOPT
#include "od_store_registry.h"
#endif
#if OD_CAP_STORE_INITIALIZE
#include "od_cmd.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* For a qualified mutation, hold exclusive ownership of the medium and F6 workspace.
 * expected_nonce comes from the incarnation bound to the request, as captured when its
 * proof was published. A lookup performed for this guard supplies only the current nonce.
 * Keep live continuity through the operation. This check writes neither metadata nor media. */
uint8_t od_store_mutation_guard(const od_store_records_t *records,
                                const od_store_evidence_t *evidence, uint64_t expected_nonce);

#if OD_CAP_STORE_ADOPT
typedef struct {
    od_store_records_t *records;
    od_store_evidence_t evidence;
    uint64_t next_proof;
} od_store_adopt_lease_t;

/* Re-prove the specified medium, bounds, layout and uninterrupted incarnation using only
 * reads. Compare all evidence to the issued proof under exclusive storage and config
 * ownership. On uncertain continuity return STALE and retire the affected proof from
 * ordinary and cached inventory, clearing target-owned pending work and navigation hints.
 * Return BUSY on contention. A failed open holds no resource. On success pin continuity
 * and serialize all record writers including factory reset until finish. Supply a fixed
 * records workspace and reserve a proof for the new incarnation. Never reuse a proof at
 * this location within the same boot. */
uint8_t od_store_adopt_app_open(const od_store_binding_t *binding, uint64_t proof,
                               od_store_adopt_lease_t *out);

/* Recheck the pinned evidence immediately before publication. Ownership excludes changes
 * through publication. An adapter unable to hold continuity must refuse adoption. */
uint8_t od_store_adopt_app_recheck(const od_store_binding_t *binding, uint64_t proof);

/* Always release ownership without writing media. When invalidate is true or nonce is
 * nonzero, retire the old proof from ordinary and cached inventory before publishing a
 * replacement proof. Drop target-owned pending work and media-local hints for the retired
 * proof, including cached navigation masks. The dispatcher expires shared display work,
 * cursor and history for the same proof on the serialized pump.
 * A nonzero nonce commits the reserved proof to the new incarnation. Keep that nonce with
 * that proof for later mutation checks. An invalidated lease with zero nonce requires
 * fresh inspection and record load before subsequent I/O. */
void od_store_adopt_app_finish(const od_store_binding_t *binding, uint64_t nonce, bool invalidate);

/* Called after sealed-owner and INFO-reference checks. Return a wire error or the fresh
 * proof. Set uncertain only when publication may have completed without verification. */
uint8_t od_store_adopt(const od_store_binding_t *binding, uint64_t proof, bool token_available,
                       bool reply_fits, uint64_t *new_proof, bool *uncertain);
#endif

#if OD_CAP_STORE_INITIALIZE
enum { OD_STORE_INITIALIZE_SNAPSHOT_SIZE = 16u };

typedef struct {
    od_store_records_t *records;
    /* The current medium and board-approved bounds, with the layout initialization publishes. */
    od_store_evidence_t evidence;
    /* Digest of two independent stable reads of the whole format sector, the route's raw
     * recovery record and the selected config. Equal digests mean unchanged evidence. */
    uint8_t snapshot[OD_STORE_INITIALIZE_SNAPSHOT_SIZE];
    uint64_t next_proof;
} od_store_initialize_lease_t;

/* Evidence pinned by PREPARE and compared by CONFIRM. */
typedef struct {
    od_store_evidence_t evidence;
    uint8_t snapshot[OD_STORE_INITIALIZE_SNAPSHOT_SIZE];
} od_store_initialize_pin_t;

/* Open with only reads, under the same exclusive storage and config ownership as adoption.
 * Prove medium identity, current physical bounds, non-overlap with every other approved region,
 * and no pending reset or ambiguous raw recovery. Refuse serial-less media unless replacement
 * provably ends this session. A failed open holds no resource; STALE retires the proof as for
 * adoption. On success pin continuity, serialize all record writers and image work until
 * finish, and reserve a proof for the new incarnation and the format's time budget. */
uint8_t od_store_initialize_app_open(const od_store_binding_t *binding, uint64_t proof,
                                     od_store_initialize_lease_t *out);

/* Prove, without writing, durable space for every write the sequence makes: the route's raw
 * recovery record, a store record replacement of retire_bytes when nonzero, then one of
 * commit_bytes. Hold it until finish. False refuses with CAPACITY. */
bool od_store_initialize_app_reserve(const od_store_binding_t *binding, uint32_t retire_bytes,
                                     uint32_t commit_bytes);

/* Recheck the pinned evidence immediately before the first durable write. */
uint8_t od_store_initialize_app_recheck(const od_store_binding_t *binding, uint64_t proof);

/* Called once after admission and after shared metadata has retired any earlier incarnation
 * at this location. Invalidate target cursor, arms and hints for the region, then run
 * SECTION 12's raw format: persist and verify CLEARING in the route's recovery record before
 * any erase, erase and verify the format and header sectors, persist PUBLISHING, program the
 * prefix once and verify it, clear the record. Recheck continuity around each step and stop on
 * loss. Return zero only after a read-only remount verifies the empty layout. Never resume
 * after reboot; a recovery record never authorizes an erase. */
uint8_t od_store_initialize_app_format(const od_store_binding_t *binding,
                                       const od_store_initialize_lease_t *lease);

/* Same contract as od_store_adopt_app_finish. */
void od_store_initialize_app_finish(const od_store_binding_t *binding, uint64_t nonce,
                                    bool invalidate);

/* Called after sealed-owner and INFO-reference checks. PREPARE writes nothing. */
uint8_t od_store_initialize_prepare(const od_store_binding_t *binding, uint64_t proof,
                                    bool token_available, bool reply_fits,
                                    od_store_initialize_pin_t *out);

/* Implemented by the STORE dispatcher. True while the consumed preparation still authorizes
 * this request: same live owner session, current reference and unexpired deadline. */
bool od_store_initialize_authorized(const od_cmd_ctx_t *ctx);

/* Prepared is the consumed preparation for this reference, or NULL. Token_valid says the
 * request carried its token. Set uncertain once a durable write may have started without
 * verified publication. */
uint8_t od_store_initialize_confirm(const od_cmd_ctx_t *ctx, const od_store_binding_t *binding,
                                    uint64_t proof, const od_store_initialize_pin_t *prepared,
                                    bool token_valid, bool token_available, bool reply_fits,
                                    uint64_t *new_proof, bool *uncertain);
#endif

#ifdef __cplusplus
}
#endif
#endif /* OD_STORE_RECORDS */
#endif /* OD_STORE_ADOPT_H */
