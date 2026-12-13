#ifndef OD_SLIDESHOW_H
#define OD_SLIDESHOW_H

#include "od_caps.h"
#include "od_store.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OD_SLIDESHOW_NONE 0xFFu

#if OD_CAP_SLIDESHOW
#ifdef OD_SLIDESHOW_STORAGE
/* Clear invalid retained state and report whether it was valid. */
bool od_slideshow_validate_retained(void);
#endif
/* True when the display arm accepted the selected slot. */
bool od_slideshow_step(uint8_t effect);
#if OD_CAP_GROUP_SELECTION
typedef enum {
    OD_SLIDESHOW_STOP = 0,
    OD_SLIDESHOW_SKIP,
    OD_SLIDESHOW_QUEUED,
} od_slideshow_result_t;

enum {
    OD_SLIDESHOW_ROLE_ORDINARY = 0,
    OD_SLIDESHOW_ROLE_HEAD,
};

typedef struct {
    uint32_t digest;
    uint32_t fingerprint; /* Zero for an ordinary image. */
    uint8_t role;
} od_slideshow_identity_t;

/* Backend hooks run while the store is awake. Scan reports its slot count and
 * sets the eligible or potentially eligible bits, LSB first, without probing.
 * It returns false on failure of the walk. Queue rechecks one candidate and may
 * resolve binding. SKIP excludes just that candidate. STOP ends the selection.
 * Refusals preserve pending work and navigation. */
bool od_slideshow_app_scan(od_mut_span_t mask, uint8_t *count);
od_slideshow_result_t od_slideshow_app_queue(uint8_t slot);

/* Note only a completed draw. Observations report structural identity or NULL if
 * the matching slot is unreadable or gone. A temporary eligibility miss is not
 * a structural observation. */
void od_slideshow_note_identity(uint8_t slot, const od_slideshow_identity_t *identity);
void od_slideshow_observe_identity(uint8_t slot, const od_slideshow_identity_t *identity);
#endif

void od_slideshow_note_slot(uint8_t slot);
/* Call with false at the start of any refresh. Call with true only after all
 * passes of a stored frame have succeeded, with the digest of that frame. */
void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest);
/* Legacy ordinary-slot observation. Group-aware backends report a head via observe_identity. */
void od_slideshow_observe_slot(uint8_t slot, const od_store_slot_t *metadata);
void od_slideshow_slot_changed(uint8_t slot);
void od_slideshow_media_changed(void);
void od_slideshow_reset(void);
uint8_t od_slideshow_cursor(void);
uint8_t od_slideshow_panel_slot(void);
void od_slideshow_restore(uint8_t cursor);
#endif

#ifdef __cplusplus
}
#endif
#endif
