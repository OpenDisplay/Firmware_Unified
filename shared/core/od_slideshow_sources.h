#ifndef OD_SLIDESHOW_SOURCES_H
#define OD_SLIDESHOW_SOURCES_H

#include "od_caps.h"
#include "opendisplay_protocol.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint8_t mode;
    uint8_t count;
    uint8_t ids[OD_SLIDESHOW_SOURCE_MAX];
} od_slideshow_preference_t;

static inline bool od_slideshow_sources_valid(const od_slideshow_preference_t *preference)
{
    if (preference->mode == OD_SLIDESHOW_MODE_LEGACY) {
        return preference->count == 0u;
    }
    if (preference->mode != OD_SLIDESHOW_MODE_ORDERED || preference->count == 0u ||
        preference->count > OD_SLIDESHOW_SOURCE_MAX) {
        return false;
    }
    for (uint8_t i = 0u; i < preference->count; ++i) {
        if (preference->ids[i] == 0xffu) {
            return false;
        }
        for (uint8_t j = 0u; j < i; ++j) {
            if (preference->ids[j] == preference->ids[i]) {
                return false;
            }
        }
    }
    return true;
}

#if OD_STORE_SLIDESHOW
#include "od_store_inventory_app.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef OD_STORE_SLIDESHOW_CAPACITY
/* An ordered list holds distinct registered IDs, so the registry bounds it. */
#define OD_STORE_SLIDESHOW_CAPACITY OD_STORE_REGISTRY_MAX
#endif

enum {
    OD_SLIDESHOW_REF_ORDINARY = 0u,
    OD_SLIDESHOW_REF_HEAD = 1u,
};

typedef struct {
    od_store_ref_t ref;
    uint64_t proof;
    uint32_t digest;
    uint32_t fingerprint;
    uint8_t role;
} od_slideshow_ref_t;

typedef struct {
    od_slideshow_ref_t cursor;
    od_slideshow_ref_t glass;
} od_slideshow_status_t;

/* Main-loop calls, serialized with configuration reload, reset and navigation. Get/set
 * return zero or a STORE error. Set expects configured IDs and exclusive navigation
 * ownership. It publishes the complete preference before changing navigation. */
uint8_t od_slideshow_sources_get(od_slideshow_preference_t *out);
uint8_t od_slideshow_sources_set(const od_slideshow_preference_t *next);
bool od_slideshow_sources_clear(void);

/* SEC2 calls these before publishing a rotated key and after durably erasing the old
 * claim key. A record prepared for rotation authenticates either side of the key write. */
bool od_slideshow_sources_prepare_rotation(const uint8_t next_key[16], uint16_t next_gen);
void od_slideshow_sources_unclaim(void);
/* SEC2 calls this once an unclaimed display is claimed, with the key generation it had while
 * unclaimed. The owner starts from LEGACY. */
void od_slideshow_sources_claimed(uint16_t unowned_gen);
bool od_slideshow_sources_tag(const uint8_t key[16], uint8_t origin, uint16_t gen,
                              od_span_t payload, uint8_t out[16]);
/* The integrity tag of a preference set while unclaimed. It proves no author. */
bool od_slideshow_sources_unowned_tag(uint16_t gen, od_span_t payload, uint8_t out[16]);

/* The shared runner provides these callbacks with OD_STORE_ORDERED_NAV. A preference-only
 * build supplies its own; the registry and medium access remain adapter hooks in either build.
 * Status observes cached navigation and medium evidence. Zero proof marks an unknown
 * identity. Use store adapter mutation notifications to expire affected evidence after
 * a definite or uncertain slot change, including a single-slot erase. The snapshot and
 * registry reads run in the same serialized context.
 * Changed applies the source transition rules of section 14.1, including starting a
 * fresh shuffle round. A null previous preference means a claim or unclaim could not read it. */
uint8_t od_slideshow_sources_app_snapshot(od_slideshow_status_t *out);
/* True while transfer, navigation, config reload or reset holds incompatible ownership. */
bool od_slideshow_sources_app_busy(void);
void od_slideshow_sources_app_changed(const od_slideshow_preference_t *previous,
                                      const od_slideshow_preference_t *next);
/* After erase-all passes admission, invalidate entries for the affected legacy store
 * before accessing its media. A partial or uncertain erase invalidates the same entries. */
void od_slideshow_sources_app_erase_legacy(uint8_t store_id);

#ifdef __cplusplus
}
#endif
#endif
#endif
