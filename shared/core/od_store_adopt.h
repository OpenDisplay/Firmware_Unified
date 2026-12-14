#ifndef OD_STORE_ADOPT_H
#define OD_STORE_ADOPT_H

#include "od_caps.h"

#if OD_STORE_RECORDS
#include "od_store_records.h"
#if OD_CAP_STORE_ADOPT
#include "od_store_registry.h"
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

#ifdef __cplusplus
}
#endif
#endif /* OD_STORE_RECORDS */
#endif /* OD_STORE_ADOPT_H */
