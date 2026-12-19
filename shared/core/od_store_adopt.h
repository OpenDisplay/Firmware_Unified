#ifndef OD_STORE_ADOPT_H
#define OD_STORE_ADOPT_H

#include "od_caps.h"

#if OD_CAP_STORE_ADOPT
#include <stdbool.h>
#include <stdint.h>

#include "od_store_mark.h"
#include "od_store_registry.h"
#if OD_CAP_STORE_INITIALIZE
#include "od_cmd.h"
#include "od_store_inventory_app.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* For a qualified mutation under exclusive ownership of the medium. mark_nonce is the adopted
 * incarnation the target holds for the medium under the lease: read from the medium for
 * removable media, or the mark read when a fixed part was adopted at mount. expected_nonce is
 * the incarnation captured when the request's proof was published. Zero, FORBIDDEN for an
 * unadopted medium, or STALE for another incarnation. Writes nothing. */
uint8_t od_store_mutation_guard(uint64_t mark_nonce, uint64_t expected_nonce);

typedef struct {
    od_store_mark_live_t live;
    uint64_t next_proof;
} od_store_adopt_lease_t;

/* Re-prove the specified medium, bounds, layout and uninterrupted incarnation using only
 * reads. Compare all evidence to the issued proof under exclusive storage and config
 * ownership. On uncertain continuity return STALE and retire the affected proof from
 * ordinary and cached inventory, clearing target-owned pending work and navigation hints.
 * Return BUSY on contention. A failed open holds no resource. On success pin continuity and
 * serialize with factory reset until finish, report the live identity and the current mark
 * read under ownership, and reserve a proof for the new incarnation. Never reuse a proof at
 * this location within the same boot. */
uint8_t od_store_adopt_app_open(const od_store_binding_t *binding, uint64_t proof,
                               od_store_adopt_lease_t *out);

/* Recheck the pinned evidence immediately before publication. Ownership excludes changes
 * through publication. An adapter unable to hold continuity must refuse adoption. */
uint8_t od_store_adopt_app_recheck(const od_store_binding_t *binding, uint64_t proof);

/* Write the encoded mark under 13.5 and verify it uncached before returning zero: a raw store
 * programs the lowest page ADOPT may use and reads it back; a card replaces OD_STORE_MARK_FILE,
 * syncs, remounts the same guarded card and rereads it. No image byte changes. CAPACITY when a
 * raw store has no usable page, STALE on lost continuity, IO otherwise. */
uint8_t od_store_adopt_app_mark(const od_store_binding_t *binding,
                                const uint8_t mark[OD_STORE_MARK_SIZE]);

/* Always release ownership. When invalidate is true or nonce is nonzero, retire the old proof
 * from ordinary and cached inventory before publishing a replacement proof. Drop target-owned
 * pending work and media-local hints for the retired proof, including cached navigation masks.
 * The dispatcher expires shared display work, cursor and history for the same proof on the
 * serialized pump. A nonzero nonce commits the reserved proof to the new incarnation. Return
 * false when release loses the proof. */
bool od_store_adopt_app_finish(const od_store_binding_t *binding, uint64_t nonce, bool invalidate);

/* Called after authorization and INFO-reference checks. Return a wire error or the fresh
 * proof. Set uncertain when the medium may have changed without a current binding. */
uint8_t od_store_adopt(const od_store_binding_t *binding, uint64_t proof, bool token_available,
                       bool reply_fits, uint64_t *new_proof, bool *uncertain);

#if OD_CAP_STORE_INITIALIZE
/* The medium and the bind of the layout initialization publishes. */
typedef struct {
    uint8_t medium[OD_STORE_MARK_ID_SIZE];
    uint32_t bind;
    uint64_t next_proof;
#if OD_STORE_INITIALIZE_GUARD
    const od_cmd_ctx_t *ctx;
#endif
} od_store_initialize_lease_t;

/* Open with only reads, under the same exclusive storage and config ownership as adoption.
 * Return BUSY before touching the medium when incompatible work holds it. Otherwise repeat
 * independent stable reads of the format sector and re-prove medium identity, current physical
 * bounds, non-overlap with every other approved region and the config against everything the
 * INFO evidence binding for proof stands for. A failed read gives IO only while continuity
 * stays independently proven; otherwise, and on any difference, retire the proof as for
 * adoption and return STALE. A failed open holds no resource. On success pin continuity,
 * serialize with image work and factory reset until finish, and reserve a proof for the new
 * incarnation. */
uint8_t od_store_initialize_app_open(const od_store_binding_t *binding, uint64_t proof,
                                     od_store_initialize_lease_t *out);

/* Recheck the pinned evidence immediately before the first write. */
uint8_t od_store_initialize_app_recheck(const od_store_binding_t *binding, uint64_t proof);

/* Called once after admission. Invalidate target cursor, arms and hints for the region, then:
 * erase and verify the whole format sector; erase and verify each slot header sector, or with
 * scrub every sector of the image region; publish the prefix once and verify it; program mark in
 * page OD_STORE_MARK_PAGE_FIRST and verify it. Recheck continuity around each step and stop on
 * loss. Return zero only after a read-only remount verifies the empty layout and the mark.
 * With OD_STORE_INITIALIZE_GUARD recheck authorization after the last probe and return
 * FORBIDDEN only before changing anything. */
uint8_t od_store_initialize_app_format(const od_store_binding_t *binding,
                                       const od_store_initialize_lease_t *lease, bool scrub,
                                       const uint8_t mark[OD_STORE_MARK_SIZE]);

/* Same contract as od_store_adopt_app_finish. */
bool od_store_initialize_app_finish(const od_store_binding_t *binding, uint64_t nonce,
                                    bool invalidate);

#if OD_STORE_INITIALIZE_GUARD
/* Check known proof and ownership conflicts before a live snapshot, then the transport
 * instance at first write when disconnect processing can lag behind the callback. */
uint8_t od_store_initialize_app_snapshot(const od_store_binding_t *binding, uint64_t proof,
                                         od_store_inventory_snapshot_t *out);
bool od_store_initialize_app_live(const od_reply_t *rp);
#endif

/* Implemented by the STORE dispatcher: the requester that was admitted is still authorized. */
bool od_store_initialize_authorized(const od_cmd_ctx_t *ctx);

/* Steps 4 to 8 of 13.2's INITIALIZE refusal order, after the dispatcher has consumed the offer
 * and applied steps 1 to 3 from coherent known state. State_matches says the reference's state
 * is the expected_state; offered says the consumed offer was for this reference. Set uncertain
 * once a write may have started without verified publication. */
uint8_t od_store_initialize(const od_cmd_ctx_t *ctx, const od_store_binding_t *binding,
                            uint64_t proof, bool state_matches, bool offered, bool scrub,
                            bool token_available, bool reply_fits, uint64_t *new_proof,
                            bool *uncertain);
#endif

#ifdef __cplusplus
}
#endif
#endif /* OD_CAP_STORE_ADOPT */
#endif /* OD_STORE_ADOPT_H */
