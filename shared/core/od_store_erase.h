#ifndef OD_STORE_ERASE_H
#define OD_STORE_ERASE_H

#include "od_caps.h"

#if OD_CAP_STORE_ERASE
#include "od_store_inventory_app.h"
#include "od_store_records.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Slot argument selecting every slot of the store (STORE ERASE_ALL). */
enum { OD_STORE_ERASE_EVERY = 0xFFu };

/* The slot metadata an ERASE request expects, in the SECTION 13.3 projection. */
typedef struct {
    uint32_t digest;
    uint32_t fingerprint;
    uint8_t state;
} od_store_erase_guard_t;

typedef struct {
    od_store_records_t *records;
    /* The current medium and bounds, and the adopted nonce captured when proof was published. */
    od_store_evidence_t evidence;
    uint64_t nonce;
} od_store_erase_lease_t;

/* Re-prove the exact proof with only reads and take exclusive ownership of this store,
 * excluding transfers, arms, display, actions, reset and every record writer. Return BUSY
 * on contention and STALE, with the proof retired as for adoption, on uncertain
 * continuity. A failed open holds no resource. On success, od_store_inventory_app_slot and
 * od_store_inventory_app_detail read this store until finish, and continuity is held
 * throughout. Supply the records workspace and the evidence and nonce of this incarnation. */
uint8_t od_store_erase_app_open(const od_store_binding_t *binding, uint64_t proof,
                                od_store_erase_lease_t *out);

/* Called once under the open ownership, after the shared guard passed and before any state
 * changes. Decide the 0x0049/SECTION 12 protections for this store only, including named and
 * card-file ones, for one slot or OD_STORE_ERASE_EVERY. Only reads. Return zero to allow the
 * erase, CONFLICT for a protected index, STALE on lost continuity, IO otherwise. A zero check
 * may be followed directly by finish, without an erase, when the reply would exceed the MTU. */
uint8_t od_store_erase_app_check(const od_store_binding_t *binding, uint8_t slot);

/* Called once after a zero check, under the same ownership, after shared slideshow and display
 * evidence for the affected slots has been invalidated. Expire target-owned arms and hints
 * for them, then erase what check allowed, still applying the SECTION 12 execution and
 * verification rules, including the SD continuity check immediately before each physical
 * write: a passing check does not prove continuity after a card swap. Return zero only when
 * every erase completed and verified; STALE on lost continuity; IO otherwise. A failure may
 * leave a partial erase, which later reads must report as it is. Never resume after reboot. */
uint8_t od_store_erase_app_slot(const od_store_binding_t *binding, uint8_t slot);
uint8_t od_store_erase_app_all(const od_store_binding_t *binding);

/* Always release ownership. Return STALE for invalidated continuity, IO for failed cleanup. */
uint8_t od_store_erase_app_finish(const od_store_binding_t *binding);

/* Called after sealed-owner and reference checks, with the coherent snapshot that admitted an
 * adopted store offering the operation. Slot is an index below OD_FLASH_SLOT_COUNT_MAX or
 * OD_STORE_ERASE_EVERY, in which case guard is ignored. Returns zero or a wire error. Every
 * refusal before the erase hook runs leaves medium and metadata unwritten. */
uint8_t od_store_erase_qualified(const od_store_binding_t *binding,
                                 const od_store_inventory_snapshot_t *snapshot, uint8_t slot,
                                 const od_store_erase_guard_t *guard, bool reply_fits);

#ifdef __cplusplus
}
#endif
#endif /* OD_CAP_STORE_ERASE */
#endif /* OD_STORE_ERASE_H */
