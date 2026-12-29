#ifndef OD_SLIDESHOW_H
#define OD_SLIDESHOW_H

#include "od_caps.h"
#include "od_store.h"
#if OD_STORE_ORDERED_NAV
#include "od_slideshow_sources.h"
#include "od_store_display.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define OD_SLIDESHOW_NONE 0xFFu

#ifndef OD_SLIDESHOW_HISTORY
#define OD_SLIDESHOW_HISTORY 8u
#endif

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
#if OD_STORE_ORDERED_NAV
/* Action-table reload can discard unqualified legacy navigation. Ordered entries
 * expire through store and slot invalidation when their layout or media changes. */
bool od_slideshow_legacy_mode(void);
bool od_slideshow_know_mode(void);
void od_slideshow_note_qualified(const od_store_display_identity_t *image);
void od_slideshow_invalidate_qualified(uint8_t store_id, uint64_t proof, uint8_t slot,
                                       bool glass_invalidated);

typedef struct {
    uint64_t incarnation;
    uint32_t digest;
    uint32_t fingerprint;
    od_store_ref_t ref;
    uint8_t role;
} od_slideshow_retained_ref_t;

/* Shuffle round of the source at the same position in the ordered preference. Each nonzero
 * mark is the od_store_display_identity_tag of the image shown in that slot. */
typedef struct {
    uint64_t incarnation;
    uint8_t store_id;
    uint16_t shown[OD_FLASH_SLOT_COUNT_MAX];
} od_slideshow_retained_round_t;

typedef struct {
    od_slideshow_retained_ref_t cursor;
    od_slideshow_retained_ref_t glass;
    od_slideshow_retained_ref_t history[OD_SLIDESHOW_HISTORY - 1u];
    od_slideshow_retained_round_t round[OD_STORE_SLIDESHOW_CAPACITY];
    uint8_t version;
    uint8_t mode;
    uint8_t depth;
} od_slideshow_retained_t;

/* Serialize with navigation and storage at sleep and wake. Restore re-proves each
 * adopted incarnation independently before using its current boot-local proof. */
bool od_slideshow_save_qualified(od_slideshow_retained_t *out);
bool od_slideshow_restore_qualified(const od_slideshow_retained_t *record);

/* Called under read ownership of a freshly proven medium and layout. Return the
 * durable nonce from the matching adoption record, or zero for unproven evidence. */
uint64_t od_slideshow_app_incarnation(const od_store_binding_t *binding, uint64_t proof);
#if OD_STORE_SHUFFLE_LIST
/* Under a read hold, set bits for named slots in a zeroed mask. An empty span
 * only rechecks the hold after a failed read. */
bool od_slideshow_app_list(od_mut_span_t mask);
#endif
#endif
/* Call with false at the start of any refresh. Call with true only after all
 * passes of a stored frame have succeeded, with the digest of that frame. */
void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest);
/* Legacy ordinary-slot observation. Group-aware backends report a head via observe_identity. */
void od_slideshow_observe_slot(uint8_t slot, const od_store_slot_t *metadata);
/* With ordered navigation, report mutations from the serialized main loop before
 * publishing changes to the medium or touching a slot that may be overwritten. */
void od_slideshow_slot_changed(uint8_t slot);
/* As slot_changed, for an explicit erase of the legacy store: a later image in the slot is new,
 * so its PREV history entries and shuffle mark go too. */
void od_slideshow_slot_erased(uint8_t slot);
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
