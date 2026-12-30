#ifndef OD_STORE_DISPLAY_H
#define OD_STORE_DISPLAY_H

#include "od_caps.h"

#if OD_CAP_STORE_DISPLAY
#include "od_store_inventory_app.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    OD_STORE_DISPLAY_ORDINARY = 0u,
    OD_STORE_DISPLAY_HEAD = 1u,
};

typedef struct {
    od_store_ref_t ref;
    uint64_t proof;
    uint32_t digest;
    uint32_t fingerprint;
    uint8_t role;
#if OD_STORE_ORDERED_NAV
    uint64_t incarnation;
#endif
} od_store_display_identity_t;

typedef struct {
    od_store_display_identity_t image;
    uint8_t passes;
} od_store_display_request_t;

/* The main loop owns admission, publication, service and media invalidation.
 * Publish after the ACK is queued. */
uint8_t od_store_display_admit(const od_store_binding_t *binding,
                               const od_store_inventory_snapshot_t *snapshot,
                               uint8_t slot, uint32_t digest, uint32_t fingerprint,
                               uint16_t reply_budget, od_store_display_request_t *out);
void od_store_display_queue(const od_store_display_request_t *request);

bool od_store_display_pending(void);
/* Returns true after consuming a request, including when it failed or was stale. */
bool od_store_display_service(void);
void od_store_display_drop(void);

/* Evidence is boot-local. Invalidate an affected proof before publishing a media or config
 * change. A panel worker may call forget_glass while it owns the panel. */
void od_store_display_invalidate(uint8_t store_id, uint64_t proof);
void od_store_display_forget_glass(void);
bool od_store_display_glass(od_store_display_identity_t *out);

#if OD_STORE_ORDERED_NAV
bool od_store_display_busy(void);
bool od_store_display_proof_invalidated(uint8_t store_id, uint64_t proof);
bool od_store_display_identity_equal(const od_store_display_identity_t *a,
                                     const od_store_display_identity_t *b);
uint8_t od_store_display_cached(const od_store_binding_t *binding,
                                od_store_inventory_snapshot_t *out);
#if OD_STORE_SHUFFLE_LIST
/* Check one pick under the caller's read hold, reporting unreadable slots as IO. */
uint8_t od_store_display_pick_held(const od_store_binding_t *binding,
                                   const od_store_inventory_snapshot_t *snapshot, uint8_t slot,
                                   const od_store_display_identity_t *excluded,
                                   od_store_display_request_t *out);
#endif
/* Search an already qualified range under one read lease, passing over slots that cannot be
 * read. A conflict means there were no matching playable candidates. STALE and IO mean that the
 * store failed as a whole. All other errors stop selection. *unreadable counts the slots in a row
 * that could not be read; a caller that searches a store slot by slot keeps it between calls. */
uint8_t od_store_display_find(const od_store_binding_t *binding,
                              const od_store_inventory_snapshot_t *snapshot,
                              uint8_t first, uint8_t end,
                              const od_store_display_identity_t *expected,
                              const od_store_display_identity_t *excluded,
                              uint8_t *unreadable, od_store_display_request_t *out);
/* Under one read lease, set bit i of mask for each playable slot i of an already qualified
 * store other than excluded. Slot metadata alone decides; the caller checks its pick with
 * od_store_display_find. A candidate-specific conflict leaves its bit clear. A slot that cannot
 * be read does too, and keeps its mark. Any other error
 * stops the scan. Marks (may be NULL) hold one entry per slot: zero, or the
 * od_store_display_identity_tag of the image shown there. Bit i of shown is set when slot i
 * still holds its marked image; marks themselves are left for the caller to commit. Glass
 * evidence for excluded is forgotten when its slot no longer holds that image or a read of
 * that slot fails. */
uint8_t od_store_display_scan(const od_store_binding_t *binding,
                              const od_store_inventory_snapshot_t *snapshot,
                              const od_store_display_identity_t *excluded,
                              const uint16_t *marks, uint8_t *mask, uint8_t *shown);
/* Nonzero 16-bit tag of an image identity, slot included. */
uint16_t od_store_display_identity_tag(const od_store_display_identity_t *image);
/* Re-prove a medium's durable incarnation and clear each of the OD_FLASH_SLOT_COUNT_MAX marks
 * whose slot definitely no longer holds the image it recorded. A slot whose metadata cannot be
 * read keeps its mark. */
bool od_store_display_reprove_medium(const od_store_binding_t *binding,
                                     const od_store_inventory_snapshot_t *snapshot,
                                     uint64_t incarnation, uint16_t *marks);
bool od_store_display_identify_legacy(uint8_t slot, od_store_display_identity_t *out);
bool od_store_display_reprove(const od_store_binding_t *binding,
                              const od_store_inventory_snapshot_t *snapshot,
                              const od_store_display_identity_t *image);
void od_store_display_note_glass(const od_store_display_identity_t *image);
#endif
/* Use slot == OD_SLIDESHOW_NONE to invalidate a whole store and proof == 0 to
 * match any proof at that location. */
void od_store_display_invalidate_slot(uint8_t store_id, uint64_t proof, uint8_t slot);

/* A pending legacy draw owns the queue until consumed or replaced by another legacy draw. */
bool od_store_display_app_legacy_pending(void);

/* Busy includes competing transfers, display work and unsafe ownership. Exclude the qualified
 * item awaiting service. Check applies replay policy and conflicts outside SLOT_DETAIL under
 * inventory read ownership, without touching the panel. Return zero or a wire error. */
bool od_store_display_app_busy(void);
#if OD_STORE_JOIN_DRAW
/* A fresh snapshot and a read hold on the very same removable medium.
 * Success transfers the hold to the caller. Failure leaves nothing open. */
uint8_t od_store_display_app_open(const od_store_binding_t *binding, uint64_t proof,
                                  od_store_inventory_snapshot_t *out);
#endif
#if OD_STORE_JOIN_DRAW
bool od_store_display_app_slot(uint8_t index, od_store_slot_t *out);
uint8_t od_store_display_app_check_slot(const od_store_display_identity_t *image,
                                        const od_store_slot_t *slot);
#else
uint8_t od_store_display_app_check(const od_store_display_identity_t *image);
#endif

/* With ownership held, prepare verifies the complete payload against its stored checksums and
 * stages or pins the image for replay. Draw uses only that image and blocks for actual completion
 * of the zero-based pass. Finish releases staging even after failed preparation or drawing.
 * Prepare and finish must not modify the glass. The adapter may hand off the physical bus
 * to the panel while continuing to hold medium continuity. */
bool od_store_display_app_prepare(const od_store_display_identity_t *image);
bool od_store_display_app_draw_pass(const od_store_display_identity_t *image, uint8_t pass);
void od_store_display_app_finish(void);

#ifdef __cplusplus
}
#endif
#endif /* OD_CAP_STORE_DISPLAY */
#endif /* OD_STORE_DISPLAY_H */
