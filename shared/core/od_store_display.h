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

/* A pending legacy draw owns the queue until consumed or replaced by another legacy draw. */
bool od_store_display_app_legacy_pending(void);

/* Busy includes competing transfers, display work and unsafe ownership. Exclude the qualified
 * item awaiting service. Check applies replay policy and conflicts outside SLOT_DETAIL under
 * inventory read ownership, without touching the panel. Return zero or a wire error. */
bool od_store_display_app_busy(void);
uint8_t od_store_display_app_check(const od_store_display_identity_t *image);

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
