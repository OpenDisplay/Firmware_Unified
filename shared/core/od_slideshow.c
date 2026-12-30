#include "od_slideshow.h"
#include "od_log.h"

#if OD_CAP_SLIDESHOW
#include <string.h>

#include "od_action_app.h"
#include "od_flash_app.h"
#include "od_hal_crypto.h"
#include "od_shuffle.h"
#include "od_spi_raw_app.h"
#include "od_store_display.h"
#include "od_xfer.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#if OD_STORE_ORDERED_NAV
#include "od_action.h"
#include "od_slideshow_sources.h"
#endif

_Static_assert(OD_SLIDESHOW_HISTORY >= 2u && OD_SLIDESHOW_HISTORY <= 255u,
               "Slideshow history must remember the current and at least one earlier slot");

#ifdef OD_SLIDESHOW_STORAGE
#define OD_SLIDESHOW_RETAINED
typedef uint8_t panel_known_t; /* Retained bytes can have values other than 0 and 1. */
#else
#define OD_SLIDESHOW_STORAGE
typedef bool panel_known_t;
#endif
OD_SLIDESHOW_STORAGE static uint8_t s_shown[OD_SHUFFLE_BYTES(OD_STORE_SLOT_MAX)];
OD_SLIDESHOW_STORAGE static uint8_t s_history[OD_SLIDESHOW_HISTORY - 1u];
OD_SLIDESHOW_STORAGE static uint8_t s_depth;
OD_SLIDESHOW_STORAGE static uint8_t s_cursor = OD_SLIDESHOW_NONE;
OD_SLIDESHOW_STORAGE static panel_known_t s_panel_known;
/* Erasure and cursor-only restore preserve NEXT position without a PREV visit. */
OD_SLIDESHOW_STORAGE static uint8_t s_cursor_anchor_only;
#if OD_CAP_GROUP_SELECTION
OD_SLIDESHOW_STORAGE static od_slideshow_identity_t s_panel_identity;
#ifdef OD_SLIDESHOW_RETAINED
#define OD_SLIDESHOW_RETAINED_LAYOUT UINT32_C(0x4f445302)
OD_SLIDESHOW_STORAGE static volatile uint32_t s_retained_layout = OD_SLIDESHOW_RETAINED_LAYOUT;
#endif

static bool identity_valid(const od_slideshow_identity_t *identity)
{
    return identity != NULL && (identity->role == OD_SLIDESHOW_ROLE_HEAD ||
           (identity->role == OD_SLIDESHOW_ROLE_ORDINARY && identity->fingerprint == 0u));
}
#else
OD_SLIDESHOW_STORAGE static uint32_t s_panel_digest;
#endif

#if OD_STORE_ORDERED_NAV
/* Inventory proofs are boot-local. Keep them out of retained RAM and NVS. */
static od_store_display_identity_t s_qualified_cursor;
static od_store_display_identity_t s_qualified_history[OD_SLIDESHOW_HISTORY - 1u];
static od_store_display_identity_t s_legacy_pending;
static uint8_t s_qualified_depth;
static bool s_ordered;
static bool s_mode_known;
/* SHUFFLE round per position in the ordered preference. Zero proof means nothing shown. A
 * nonzero mark is the identity tag of the image shown in that slot this round, recorded at
 * acceptance; a slot that no longer holds that image loses its mark when checked. */
static struct {
    uint64_t proof;
    uint64_t incarnation;
    uint8_t store_id;
    uint16_t shown[OD_FLASH_SLOT_COUNT_MAX];
} s_round[OD_STORE_SLIDESHOW_CAPACITY];
#endif

static void reset_legacy(void)
{
    s_cursor = OD_SLIDESHOW_NONE;
    s_cursor_anchor_only = 0u;
    s_depth = 0u;
    s_panel_known = false;
#if OD_CAP_GROUP_SELECTION && defined(OD_SLIDESHOW_RETAINED)
    s_retained_layout = OD_SLIDESHOW_RETAINED_LAYOUT;
#endif
    memset(s_shown, 0, sizeof s_shown);
}

void od_slideshow_reset(void)
{
    reset_legacy();
#if OD_STORE_ORDERED_NAV
    s_qualified_cursor.proof = 0u;
    s_qualified_depth = 0u;
    s_legacy_pending.proof = 0u;
    memset(s_round, 0, sizeof s_round);
    od_store_display_forget_glass();
#endif
}

#ifdef OD_SLIDESHOW_RETAINED
static bool retained_valid(void)
{
#if OD_CAP_GROUP_SELECTION
    if (s_retained_layout != OD_SLIDESHOW_RETAINED_LAYOUT ||
        (s_panel_known && !identity_valid(&s_panel_identity))) {
        return false;
    }
#endif
    if (s_depth > sizeof s_history || s_panel_known > 1u || s_cursor_anchor_only > 1u ||
        (s_cursor != OD_SLIDESHOW_NONE && s_cursor >= OD_STORE_SLOT_MAX)) {
        return false;
    }
    if (s_cursor == OD_SLIDESHOW_NONE) {
        if (s_panel_known != 0u || s_cursor_anchor_only != 0u) return false;
        for (size_t i = 0u; i < sizeof s_shown; ++i) {
            if (s_shown[i] != 0u) return false;
        }
    }
    if (OD_STORE_SLOT_MAX % 8u != 0u &&
        s_shown[sizeof s_shown - 1u] >> (OD_STORE_SLOT_MAX % 8u) != 0u) {
        return false;
    }
    /* The history tracks transitions. Consecutive slots are always distinct. */
    uint8_t next = s_cursor;
    for (uint8_t i = s_depth; i != 0u; --i) {
        const uint8_t slot = s_history[i - 1u];
        if (slot >= OD_STORE_SLOT_MAX || slot == next) return false;
        next = slot;
    }
    return true;
}

bool od_slideshow_validate_retained(void)
{
    const bool valid = retained_valid();
    if (!valid) od_slideshow_reset();
    return valid;
}
#endif

uint8_t od_slideshow_cursor(void)
{
    return s_cursor;
}

uint8_t od_slideshow_panel_slot(void)
{
    return s_panel_known ? s_cursor : OD_SLIDESHOW_NONE;
}

void od_slideshow_restore(uint8_t cursor)
{
    od_slideshow_reset();
    if (cursor < OD_STORE_SLOT_MAX) {
        s_cursor = cursor;
        s_cursor_anchor_only = 1u;
    }
}

static void note_legacy_slot(uint8_t slot)
{
    if (s_cursor == slot) {
        s_cursor_anchor_only = 0u;
        return;
    }
    if (s_cursor_anchor_only || s_cursor == OD_SLIDESHOW_NONE) {
        /* Stepping back onto the last surviving visit collapses the transition. */
        if (s_depth != 0u && s_history[s_depth - 1u] == slot) {
            --s_depth;
#if OD_STORE_ORDERED_NAV
            if (s_qualified_depth != 0u) --s_qualified_depth;
#endif
        }
        s_cursor_anchor_only = 0u;
    } else {
        if (s_depth == sizeof s_history) {
            memmove(s_history, s_history + 1u, sizeof s_history - 1u);
            --s_depth;
        }
        s_history[s_depth++] = s_cursor;
    }
    s_cursor = slot;
    s_panel_known = false;
}

#if OD_STORE_ORDERED_NAV
static const od_store_binding_t *legacy_binding(void)
{
    return od_store_registry_legacy(od_store_inventory_app_registry());
}

static bool qualifies(const od_store_display_identity_t *image)
{
    if (image->proof == 0u) {
        return false;
    }
    const od_store_binding_t *binding =
        od_store_registry_find(od_store_inventory_app_registry(), image->ref.store_id);
    od_store_inventory_snapshot_t snapshot = { 0 };
    return binding != NULL && od_store_inventory_app_cached_snapshot(binding, &snapshot) == 0u &&
           image->proof == snapshot.proof && image->ref.slot < snapshot.slot_count &&
           snapshot.slot_count <= OD_FLASH_SLOT_COUNT_MAX &&
           (snapshot.state == OD_STORE_STATE_AVAILABLE || snapshot.state == OD_STORE_STATE_READ_ONLY) &&
           (snapshot.flags & OD_STORE_FLAG_ADOPTED) != 0u &&
           (snapshot.flags & (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL)) != 0u;
}

static void set_mode(const od_slideshow_preference_t *preference)
{
    if (!s_mode_known && preference->mode == OD_SLIDESHOW_MODE_ORDERED) {
        /* A legacy cursor restored across boots has no qualified identity. */
        reset_legacy();
    }
    s_ordered = preference->mode == OD_SLIDESHOW_MODE_ORDERED;
    s_mode_known = true;
}

bool od_slideshow_legacy_mode(void)
{
    return !s_ordered;
}

bool od_slideshow_know_mode(void)
{
    if (!s_mode_known) {
        od_slideshow_preference_t preference;
        if (od_slideshow_sources_get(&preference) != 0u) {
            return false;
        }
        set_mode(&preference);
    }
    return true;
}

static void remember_cursor(void)
{
    if (s_qualified_depth == sizeof s_qualified_history / sizeof s_qualified_history[0]) {
        memmove(s_qualified_history, s_qualified_history + 1u,
                sizeof s_qualified_history - sizeof s_qualified_history[0]);
        --s_qualified_depth;
    }
    s_qualified_history[s_qualified_depth++] = s_qualified_cursor;
}

static void accept_image(const od_store_display_identity_t *image, uint8_t slot)
{
    if (s_ordered) {
        if (s_qualified_cursor.proof != 0u &&
            !od_store_display_identity_equal(&s_qualified_cursor, image)) {
            remember_cursor();
        }
    } else {
        if (!s_cursor_anchor_only && s_cursor != OD_SLIDESHOW_NONE && s_cursor != slot) {
            remember_cursor();
        }
        note_legacy_slot(slot);
    }
    s_qualified_cursor = *image;
}

void od_slideshow_note_qualified(const od_store_display_identity_t *image)
{
    s_legacy_pending.proof = 0u;
    const od_store_binding_t *legacy = legacy_binding();
    if (od_slideshow_know_mode() && (s_ordered || (legacy != NULL && legacy->id == image->ref.store_id))) {
        accept_image(image, image->ref.slot);
    }
}

static void legacy_glass(bool from_slot, uint8_t slot, uint8_t role,
                         uint32_t digest, uint32_t fingerprint)
{
    if (from_slot && s_legacy_pending.proof != 0u && s_legacy_pending.ref.slot == slot &&
        s_legacy_pending.role == role && s_legacy_pending.digest == digest &&
        s_legacy_pending.fingerprint == fingerprint && qualifies(&s_legacy_pending)) {
        od_store_display_note_glass(&s_legacy_pending);
        s_legacy_pending.proof = 0u;
    }
}
#endif

void od_slideshow_note_slot(uint8_t slot)
{
#if OD_STORE_ORDERED_NAV
    if (od_slideshow_know_mode()) {
        od_store_display_identify_legacy(slot, &s_legacy_pending);
        if (s_ordered && s_legacy_pending.proof == 0u) {
            s_qualified_cursor.proof = 0u;
            od_store_display_forget_glass();
        } else {
            accept_image(&s_legacy_pending, slot);
        }
        return;
    }
#endif
    note_legacy_slot(slot);
}

#if OD_CAP_GROUP_SELECTION
void od_slideshow_note_identity(uint8_t slot, const od_slideshow_identity_t *identity)
{
#if OD_CAP_STORE_DISPLAY
    od_store_display_forget_glass();
#endif
#if OD_STORE_ORDERED_NAV
    if (identity_valid(identity)) {
        legacy_glass(true, slot, identity->role, identity->digest, identity->fingerprint);
    }
#endif
    s_panel_known = slot < OD_STORE_SLOT_MAX && slot == s_cursor && identity_valid(identity);
    if (s_panel_known) {
        s_panel_identity = *identity;
    }
}

void od_slideshow_observe_identity(uint8_t slot, const od_slideshow_identity_t *identity)
{
    if (s_panel_known && slot == s_cursor &&
        (!identity_valid(identity) || identity->role != s_panel_identity.role ||
         identity->digest != s_panel_identity.digest ||
         identity->fingerprint != s_panel_identity.fingerprint)) {
        s_panel_known = false;
    }
}

void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest)
{
    const od_slideshow_identity_t identity = {.role = OD_SLIDESHOW_ROLE_ORDINARY, .digest = digest};
    od_slideshow_note_identity(slot, from_slot ? &identity : NULL);
}

void od_slideshow_observe_slot(uint8_t slot, const od_store_slot_t *metadata)
{
    if (metadata == NULL || metadata->state != OD_SLOT_VALID) {
        od_slideshow_observe_identity(slot, NULL);
    } else {
        const od_slideshow_identity_t identity = {
            .role = OD_SLIDESHOW_ROLE_ORDINARY, .digest = metadata->digest,
        };
        od_slideshow_observe_identity(slot, &identity);
    }
}
#else
void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest)
{
#if OD_CAP_STORE_DISPLAY
    od_store_display_forget_glass();
#endif
#if OD_STORE_ORDERED_NAV
    legacy_glass(from_slot, slot, OD_STORE_DISPLAY_ORDINARY, digest, 0u);
#endif
    s_panel_known = from_slot && slot < OD_STORE_SLOT_MAX && slot == s_cursor;
    if (s_panel_known) {
        s_panel_digest = digest;
    }
}

void od_slideshow_observe_slot(uint8_t slot, const od_store_slot_t *metadata)
{
    if (s_panel_known && slot == s_cursor &&
        (metadata == NULL || metadata->state != OD_SLOT_VALID ||
         metadata->digest != s_panel_digest)) {
        s_panel_known = false;
    }
}
#endif

void od_slideshow_slot_changed(uint8_t slot)
{
#if OD_STORE_ORDERED_NAV
    const od_store_binding_t *legacy = legacy_binding();
    if (legacy != NULL) {
        od_store_display_invalidate_slot(legacy->id, 0u, slot);
    }
#endif
    if (slot == s_cursor) {
        s_panel_known = false;
    }
}

void od_slideshow_slot_erased(uint8_t slot)
{
    od_slideshow_slot_changed(slot);
    if (slot == s_cursor && slot != OD_SLIDESHOW_NONE) s_cursor_anchor_only = 1u;
    uint8_t kept = 0u;
    for (uint8_t i = 0u; i < s_depth; ++i) {
        /* Consecutive entries stay distinct, as retained validation requires. */
        if (s_history[i] == slot || (kept != 0u && s_history[kept - 1u] == s_history[i])) {
            continue;
        }
        s_history[kept++] = s_history[i];
    }
    while (kept != 0u && s_history[kept - 1u] == s_cursor) {
        --kept;
    }
#if OD_STORE_ORDERED_NAV
    if (kept != s_depth) {
        /* Legacy history exists only in legacy mode, where the qualified history is its suffix.
         * Compacting that by slot could keep a stale identity of a repeated slot, so it is
         * dropped: a later qualified PREV refuses rather than visit the wrong image. */
        s_qualified_depth = 0u;
    }
#endif
    s_depth = kept;
    if (slot < OD_STORE_SLOT_MAX) {
        s_shown[slot >> 3] &= (uint8_t)~(1u << (slot & 7u));
    }
}

void od_slideshow_media_changed(void)
{
    s_panel_known = false;
#if OD_STORE_ORDERED_NAV
    const od_store_binding_t *legacy = legacy_binding();
    if (legacy != NULL) {
        od_store_display_invalidate_slot(legacy->id, 0u, OD_SLIDESHOW_NONE);
    }
#endif
}

#if !OD_CAP_GROUP_SELECTION
static bool playable(uint8_t slot)
{
    od_store_slot_t metadata;
    return od_store_slot(slot, &metadata) && metadata.state == OD_SLOT_VALID;
}
#endif

static bool step_prev(void)
{
    for (uint8_t depth = s_depth; depth != 0u;) {
        const uint8_t slot = s_history[--depth];
#if OD_CAP_GROUP_SELECTION
        if (slot == s_cursor) {
            continue;
        }
        const od_slideshow_result_t result = od_slideshow_app_queue(slot);
        if (result == OD_SLIDESHOW_SKIP) {
            continue;
        }
        if (result != OD_SLIDESHOW_QUEUED) {
            return false;
        }
#else
        if (slot == s_cursor || !playable(slot)) {
            continue;
        }
        if (!od_display_from_slot_arm(slot)) {
            return false;
        }
#endif
#if OD_STORE_ORDERED_NAV
        const uint8_t skipped = s_depth - depth;
        s_qualified_depth = s_qualified_depth > skipped ? (uint8_t)(s_qualified_depth - skipped) : 0u;
#endif
        s_depth = depth;
        s_cursor_anchor_only = 0u;
        s_cursor = slot;
        s_panel_known = false;
        return true;
    }
    return false;
}

static uint16_t pick_next(const uint8_t *mask, uint8_t count, uint16_t panel)
{
    unsigned first = s_cursor < count ? s_cursor + 1u : 0u;
    if (first == count) {
        first = 0u;
    }
    for (unsigned n = 0u; n < count; ++n) {
        const unsigned slot = first + n < count ? first + n : first + n - count;
        if (slot != panel && (mask[slot >> 3] & (1u << (slot & 7u))) != 0u) {
            return (uint16_t)slot;
        }
    }
    return OD_SHUFFLE_NONE;
}

#if OD_STORE_ORDERED_NAV
static bool affected(const od_store_display_identity_t *image, uint8_t store_id,
                     uint64_t proof, uint8_t slot)
{
    return image->proof != 0u && image->ref.store_id == store_id &&
           (proof == 0u || image->proof == proof) &&
           (slot == OD_SLIDESHOW_NONE || image->ref.slot == slot);
}

void od_slideshow_invalidate_qualified(uint8_t store_id, uint64_t proof, uint8_t slot,
                                       bool glass_invalidated)
{
    const od_store_binding_t *legacy = legacy_binding();
    if (legacy != NULL && legacy->id == store_id &&
        (glass_invalidated || slot == OD_SLIDESHOW_NONE || slot == s_cursor)) {
        s_panel_known = false;
    }
    if (affected(&s_qualified_cursor, store_id, proof, slot)) {
        s_qualified_cursor.proof = 0u;
        s_panel_known = false;
    }
    if (affected(&s_legacy_pending, store_id, proof, slot)) {
        s_legacy_pending.proof = 0u;
    }
    for (uint8_t i = 0u; i < s_qualified_depth; ++i) {
        if (affected(&s_qualified_history[i], store_id, proof, slot)) {
            s_qualified_history[i].proof = 0u;
        }
    }
    /* A rewritten slot holds a new image, which the round has not shown. */
    for (uint8_t i = 0u; i < OD_STORE_SLIDESHOW_CAPACITY; ++i) {
        const od_store_display_identity_t round = {
            .ref = { s_round[i].store_id, 0u }, .proof = s_round[i].proof,
        };
        if (!affected(&round, store_id, proof, OD_SLIDESHOW_NONE)) {
            continue;
        }
        if (slot == OD_SLIDESHOW_NONE) {
            memset(&s_round[i], 0, sizeof s_round[i]);
        } else if (slot < OD_FLASH_SLOT_COUNT_MAX) {
            s_round[i].shown[slot] = 0u;
        }
    }
}

void od_slideshow_sources_app_erase_legacy(uint8_t store_id)
{
    reset_legacy();
    if (!s_ordered) {
        s_qualified_depth = 0u;
    }
    od_store_display_invalidate_slot(store_id, 0u, OD_SLIDESHOW_NONE);
}

bool od_slideshow_sources_app_busy(void)
{
    return od_xfer_active() || od_store_storing() || od_action_busy() || od_store_display_busy();
}

static uint8_t source_index(const od_slideshow_preference_t *preference, uint8_t id)
{
    for (uint8_t i = 0u; i < preference->count; ++i) {
        if (preference->ids[i] == id) {
            return i;
        }
    }
    return preference->count;
}

static bool belongs(const od_slideshow_preference_t *preference,
                    const od_store_display_identity_t *image)
{
    if (image->proof == 0u) {
        return false;
    }
    if (preference->mode == OD_SLIDESHOW_MODE_ORDERED) {
        return source_index(preference, image->ref.store_id) < preference->count;
    }
    const od_store_binding_t *legacy = legacy_binding();
    return legacy != NULL && legacy->id == image->ref.store_id;
}

void od_slideshow_sources_app_changed(const od_slideshow_preference_t *previous,
                                      const od_slideshow_preference_t *next)
{
    if (previous != NULL && previous->mode == next->mode && previous->count == next->count &&
        memcmp(previous->ids, next->ids, next->count) == 0) {
        return;
    }
    const bool mode_changed = previous == NULL || previous->mode != next->mode;
    set_mode(next);
    memset(s_round, 0, sizeof s_round);
    if (mode_changed) {
        reset_legacy();
    }
    if (!belongs(next, &s_qualified_cursor) || !qualifies(&s_qualified_cursor)) {
        s_qualified_cursor.proof = 0u;
    }
    uint8_t count = 0u;
    for (uint8_t i = 0u; i < s_qualified_depth; ++i) {
        const od_store_display_identity_t *image = &s_qualified_history[i];
        if (belongs(next, image) && qualifies(image)) {
            s_qualified_history[count++] = *image;
        }
    }
    s_qualified_depth = count;
    if (!mode_changed) {
        return;
    }

    od_store_display_identity_t glass;
    const bool known = od_store_display_glass(&glass) && qualifies(&glass) &&
                       (s_ordered || belongs(next, &glass));
    if (!known) {
        od_store_display_forget_glass();
    }
    if (!s_ordered) {
        for (uint8_t i = 0u; i < s_qualified_depth; ++i) {
            const od_store_display_identity_t image = s_qualified_history[i];
            if (s_depth == 0u || image.ref.slot != s_history[s_depth - 1u]) {
                s_history[s_depth++] = image.ref.slot;
            }
            s_qualified_history[s_depth - 1u] = image;
        }
        if (s_qualified_cursor.proof != 0u) {
            s_cursor = s_qualified_cursor.ref.slot;
            if (s_depth != 0u && s_cursor == s_history[s_depth - 1u]) {
                --s_depth;
            }
        }
        s_qualified_depth = s_depth;
        if (known && glass.ref.slot == s_cursor) {
#if OD_CAP_GROUP_SELECTION
            s_panel_identity = (od_slideshow_identity_t){
                .role = glass.role, .digest = glass.digest, .fingerprint = glass.fingerprint,
            };
#else
            s_panel_digest = glass.digest;
#endif
            s_panel_known = true;
        }
    }
}

static od_slideshow_ref_t status_ref(const od_store_display_identity_t *image)
{
    if (!qualifies(image)) {
        return (od_slideshow_ref_t){ 0 };
    }
    return (od_slideshow_ref_t){
        .ref = image->ref, .proof = image->proof, .role = image->role,
        .digest = image->digest, .fingerprint = image->fingerprint,
    };
}

uint8_t od_slideshow_sources_app_snapshot(od_slideshow_status_t *out)
{
    od_store_display_identity_t glass = { 0 };
    (void)od_store_display_glass(&glass);
    *out = (od_slideshow_status_t){
        .cursor = status_ref(&s_qualified_cursor), .glass = status_ref(&glass),
    };
    return 0u;
}

enum { QUALIFIED_RETAINED_VERSION = 2u };

static od_slideshow_retained_ref_t retain_image(const od_store_display_identity_t *image)
{
    if (image->incarnation == 0u || !qualifies(image)) {
        return (od_slideshow_retained_ref_t){ 0 };
    }
    return (od_slideshow_retained_ref_t){
        .incarnation = image->incarnation, .ref = image->ref, .role = image->role,
        .digest = image->digest, .fingerprint = image->fingerprint,
    };
}

bool od_slideshow_save_qualified(od_slideshow_retained_t *out)
{
    if (!od_slideshow_know_mode() || od_slideshow_sources_app_busy()) {
        return false;
    }
    *out = (od_slideshow_retained_t){ .version = QUALIFIED_RETAINED_VERSION,
        .mode = s_ordered ? OD_SLIDESHOW_MODE_ORDERED : OD_SLIDESHOW_MODE_LEGACY };
    out->cursor = retain_image(&s_qualified_cursor);
    od_store_display_identity_t glass;
    if (od_store_display_glass(&glass)) {
        out->glass = retain_image(&glass);
    }
    for (uint8_t i = 0u; i < s_qualified_depth; ++i) {
        const od_slideshow_retained_ref_t entry = retain_image(&s_qualified_history[i]);
        if (!s_ordered || entry.incarnation != 0u) {
            out->history[out->depth++] = entry;
        }
    }
    const od_store_registry_t *registry = od_store_inventory_app_registry();
    for (uint8_t i = 0u; i < OD_STORE_SLIDESHOW_CAPACITY; ++i) {
        od_store_inventory_snapshot_t snapshot = { 0 };
        if (s_round[i].proof != 0u &&
            od_store_display_cached(od_store_registry_find(registry, s_round[i].store_id),
                                    &snapshot) == 0u &&
            snapshot.proof == s_round[i].proof) {
            out->round[i].incarnation = s_round[i].incarnation;
            out->round[i].store_id = s_round[i].store_id;
            memcpy(out->round[i].shown, s_round[i].shown, sizeof out->round[i].shown);
        }
    }
    return true;
}

static od_store_display_identity_t restore_image(const od_slideshow_retained_ref_t *entry)
{
    if (entry->incarnation == 0u || entry->ref.slot >= OD_FLASH_SLOT_COUNT_MAX ||
        entry->role > OD_STORE_DISPLAY_HEAD ||
        (entry->role == OD_STORE_DISPLAY_ORDINARY && entry->fingerprint != 0u)) {
        return (od_store_display_identity_t){ 0 };
    }
    const od_store_binding_t *binding =
        od_store_registry_find(od_store_inventory_app_registry(), entry->ref.store_id);
    od_store_inventory_snapshot_t snapshot = { 0 };
    if (binding == NULL || od_store_inventory_app_snapshot(binding, &snapshot) != 0u) {
        return (od_store_display_identity_t){ 0 };
    }
    const od_store_display_identity_t image = {
        .ref = entry->ref, .proof = snapshot.proof, .role = entry->role,
        .digest = entry->digest, .fingerprint = entry->fingerprint, .incarnation = entry->incarnation,
    };
    if (!od_store_display_reprove(binding, &snapshot, &image)) {
        return (od_store_display_identity_t){ 0 };
    }
    return image;
}

bool od_slideshow_restore_qualified(const od_slideshow_retained_t *record)
{
    /* A waiting event does not refuse the restore: the button press that ended deep sleep is
     * posted before it and runs after it, from the restored position. */
    if (!od_slideshow_know_mode() || od_xfer_active() || od_store_storing() ||
        od_action_app_display_busy() || od_store_display_busy()) {
        return false;
    }
    const uint8_t mode = s_ordered ? OD_SLIDESHOW_MODE_ORDERED : OD_SLIDESHOW_MODE_LEGACY;
    if (record->version != QUALIFIED_RETAINED_VERSION || record->mode != mode ||
        record->depth >= OD_SLIDESHOW_HISTORY) {
        return false;
    }
    s_qualified_depth = 0u;
    s_legacy_pending.proof = 0u;
    memset(s_round, 0, sizeof s_round);
    od_store_display_forget_glass();
    const od_store_binding_t *legacy = legacy_binding();
    const uint8_t legacy_id = legacy != NULL ? legacy->id : OD_STORE_ID_NONE;
    s_qualified_cursor = s_ordered || (record->cursor.ref.store_id == legacy_id &&
                                     record->cursor.ref.slot == s_cursor) ?
                         restore_image(&record->cursor) : (od_store_display_identity_t){ 0 };
    const od_store_display_identity_t glass = restore_image(&record->glass);
    if (glass.proof != 0u) {
        od_store_display_note_glass(&glass);
    }
    for (uint8_t i = 0u; i < record->depth; ++i) {
        const od_slideshow_retained_ref_t *entry = &record->history[i];
        od_store_display_identity_t image = { 0 };
        if (!s_ordered) {
            const int position = (int)s_depth - record->depth + i;
            if (position < 0) {
                continue;
            }
            if (entry->ref.store_id == legacy_id && entry->ref.slot == s_history[position]) {
                image = restore_image(entry);
            }
        } else {
            image = restore_image(entry);
        }
        if (!s_ordered || image.proof != 0u) {
            s_qualified_history[s_qualified_depth++] = image;
        }
    }
    od_slideshow_preference_t preference;
    if (s_ordered && od_slideshow_sources_get(&preference) == 0u) {
        for (uint8_t i = 0u; i < preference.count && i < OD_STORE_SLIDESHOW_CAPACITY; ++i) {
            const od_slideshow_retained_round_t *round = &record->round[i];
            const od_store_binding_t *binding =
                od_store_registry_find(od_store_inventory_app_registry(), round->store_id);
            od_store_inventory_snapshot_t snapshot = { 0 };
            if (round->incarnation == 0u || round->store_id != preference.ids[i] || binding == NULL ||
                od_store_inventory_app_snapshot(binding, &snapshot) != 0u) {
                continue;
            }
            memcpy(s_round[i].shown, round->shown, sizeof s_round[i].shown);
            if (!od_store_display_reprove_medium(binding, &snapshot, round->incarnation,
                                                 s_round[i].shown)) {
                memset(&s_round[i], 0, sizeof s_round[i]);
                continue;
            }
            s_round[i].proof = snapshot.proof;
            s_round[i].incarnation = round->incarnation;
            s_round[i].store_id = round->store_id;
        }
    }
    return true;
}

static bool store_unavailable(uint8_t error)
{
    return error == OD_ERR_STORE_UNKNOWN_STORE || error == OD_ERR_STORE_UNAVAILABLE ||
           error == OD_ERR_STORE_FORBIDDEN ||
           error == OD_ERR_STORE_UNSUPPORTED;
}

/* A store that failed on access: the step goes on with the other sources. */
static bool store_failed(uint8_t error)
{
    return error == OD_ERR_STORE_STALE || error == OD_ERR_STORE_IO;
}

static bool ordered_next_candidate(const od_slideshow_preference_t *preference,
                                    const od_store_display_identity_t *glass,
                                    od_store_display_request_t *out);

/* Works on the caller's copy of the preference: a source that fails is taken out of it. */
static bool ordered_prev(od_slideshow_preference_t *preference,
                         const od_store_display_identity_t *glass)
{
    const od_store_registry_t *registry = od_store_inventory_app_registry();
    uint8_t unreadable[OD_SLIDESHOW_SOURCE_MAX] = { 0 };
    for (uint8_t depth = s_qualified_depth; depth != 0u;) {
        const od_store_display_identity_t entry = s_qualified_history[--depth];
        if (!belongs(preference, &entry) || od_store_display_identity_equal(&entry, &s_qualified_cursor)) {
            continue;
        }
        const od_store_binding_t *binding = od_store_registry_find(registry, entry.ref.store_id);
        od_store_inventory_snapshot_t snapshot = { 0 };
        const uint8_t error = od_store_display_cached(binding, &snapshot);
        if (store_unavailable(error) || store_failed(error)) {
            continue;
        }
        if (error != 0u) {
            return false;
        }
        if (entry.proof != snapshot.proof || entry.ref.slot >= snapshot.slot_count) {
            continue;
        }
        const uint8_t source = source_index(preference, entry.ref.store_id);
        od_store_display_request_t request;
        OD_SLIDE(stage(SLIDE_FIND));
        const uint8_t result = od_store_display_find(binding, &snapshot, entry.ref.slot,
                                                      entry.ref.slot + 1u, &entry, NULL,
                                                      &unreadable[source], &request);
        OD_SLIDE(stage(SLIDE_IDLE));
        if (result == OD_ERR_STORE_CONFLICT) {
            continue;
        }
        if (store_failed(result)) {
            preference->ids[source] = OD_STORE_ID_NONE;
            continue;
        }
        if (result != 0u) {
            return false;
        }
        if (od_store_display_identity_equal(&request.image, glass)) {
            /* PREV follows accepted history even when the panel still shows the entry.
             * Suppress the refresh if it is the only eligible image. */
            od_store_display_request_t other;
            if (!ordered_next_candidate(preference, glass, &other)) {
                return false;
            }
        }
        s_qualified_depth = depth;
        s_qualified_cursor = request.image;
        od_store_display_queue(&request);
        return true;
    }
    return false;
}

typedef struct {
    const od_store_binding_t *binding;
    od_store_inventory_snapshot_t snapshot;
} ordered_source_t;

static bool ordered_next_candidate(const od_slideshow_preference_t *preference,
                                    const od_store_display_identity_t *glass,
                                    od_store_display_request_t *out)
{
    const od_store_registry_t *registry = od_store_inventory_app_registry();
    ordered_source_t sources[OD_STORE_SLIDESHOW_CAPACITY];
    if (preference->count > OD_STORE_SLIDESHOW_CAPACITY) {
        return false;
    }
    uint16_t remaining = 0u;
    uint8_t count = 0u;
    uint8_t start = 0u;
    uint8_t first = 0u;
    for (uint8_t i = 0u; i < preference->count; ++i) {
        const od_store_binding_t *binding = od_store_registry_find(registry, preference->ids[i]);
        od_store_inventory_snapshot_t snapshot = { 0 };
        const uint8_t error = od_store_display_cached(binding, &snapshot);
        if (store_unavailable(error)) {
            continue;
        }
        if (error != 0u) {
            return false;
        }
        if (snapshot.slot_count == 0u) {
            continue;
        }
        if (s_qualified_cursor.proof == snapshot.proof && s_qualified_cursor.ref.store_id == binding->id &&
            s_qualified_cursor.ref.slot < snapshot.slot_count) {
            start = count;
            first = s_qualified_cursor.ref.slot + 1u;
        }
        sources[count++] = (ordered_source_t){ binding, snapshot };
        remaining += snapshot.slot_count;
    }

    /* The search ends with the slots up to the cursor, in the source it began with. If that one has
     * used up its limit, they get one read more: the slideshow starts over, and does not stand
     * still in front of slots that cannot be read. */
    uint8_t unreadable[OD_STORE_SLIDESHOW_CAPACITY] = { 0 };
    uint8_t i = start;
    while (remaining != 0u) {
        const ordered_source_t *source = &sources[i];
        const uint8_t span = source->snapshot.slot_count - first;
        const uint8_t length = remaining < span ? (uint8_t)remaining : span;
        if (length != 0u) {
            OD_SLIDE(stage(SLIDE_FIND));
            const uint8_t result = od_store_display_find(source->binding, &source->snapshot,
                                                         first, first + length, NULL, glass,
                                                         &unreadable[i], out);
            OD_SLIDE(stage(SLIDE_IDLE));
            if (result == 0u) {
                return true;
            }
            if (result != OD_ERR_STORE_CONFLICT && !store_failed(result)) {
                return false;
            }
            remaining -= length;
            if (store_failed(result) && unreadable[i] == 0u) {
                remaining -= first;   /* A store that failed as a whole is not opened again. */
            }
        }
        first = 0u;
        if (++i == count) {
            i = 0u;
        }
    }
    return false;
}

/* Bits set in a and clear in b (b may be NULL). */
static uint16_t count_bits(const uint8_t *a, const uint8_t *b, uint16_t bytes)
{
    uint16_t n = 0u;
    for (uint16_t i = 0u; i < bytes; ++i) {
        for (uint8_t c = (uint8_t)(a[i] & ~(b != NULL ? b[i] : 0u)); c != 0u; c &= (uint8_t)(c - 1u)) {
            ++n;
        }
    }
    return n;
}

/* Index of the rank-th bit set in a and clear in b (b may be NULL), in ascending order. */
static uint16_t select_bit(const uint8_t *a, const uint8_t *b, uint16_t bytes, uint16_t rank)
{
    for (uint16_t bit = 0u; bit < bytes * 8u; ++bit) {
        const uint8_t c = (uint8_t)(a[bit >> 3] & ~(b != NULL ? b[bit >> 3] : 0u));
        if ((c & (1u << (bit & 7u))) != 0u && rank-- == 0u) {
            return bit;
        }
    }
    return OD_SHUFFLE_NONE;
}

/* A draw is rejected with probability below n / 2^32 (under 2^-21 at 1920 candidates), so a
 * few fresh draws practically always suffice. Running out refuses the step. */
static bool draw_rank(uint16_t n, uint16_t *rank)
{
    enum { RANK_ATTEMPTS = 4u };
    for (uint8_t attempt = 0u; attempt < RANK_ATTEMPTS; ++attempt) {
        uint32_t random;
        if (od_hal_crypto_random((uint8_t *)&random, sizeof random) != OD_HAL_CRYPTO_OK) {
            return false;
        }
        if (od_shuffle_rank(random, n, rank)) {
            return true;
        }
    }
    return false;
}

static bool round_matches(uint8_t position, const ordered_source_t *source)
{
    return s_round[position].proof == source->snapshot.proof &&
           s_round[position].store_id == source->binding->id;
}

#if OD_STORE_SHUFFLE_LIST
/* The socket is listed last so the first pick can reuse its hold in either source order. */
typedef struct {
    const ordered_source_t *source;
    uint8_t *mask;
    uint8_t *shown;
    const uint16_t *marks;
    uint8_t tried[OD_SHUFFLE_BYTES(OD_FLASH_SLOT_COUNT_MAX)];
    uint8_t failures;
    bool held;
} shuffle_card_t;

static uint8_t card_open(shuffle_card_t *card)
{
    if (card->held) return 0u;
    if (od_store_display_busy()) return OD_ERR_STORE_BUSY;
    const ordered_source_t *source = card->source;
    const uint8_t error = od_store_inventory_app_open(source->binding, source->snapshot.proof);
    card->held = error == 0u;
    if (error == OD_ERR_STORE_STALE) {
        od_store_display_invalidate(source->binding->id, source->snapshot.proof);
    }
    return error == OD_ERR_STORE_CONFLICT ? OD_ERR_STORE_IO : error;
}

static uint8_t card_close(shuffle_card_t *card)
{
    if (!card->held) return 0u;
    card->held = false;
    const uint8_t error = od_store_inventory_app_close();
    if (error == OD_ERR_STORE_STALE) {
        od_store_display_invalidate(card->source->binding->id, card->source->snapshot.proof);
    }
    return error == OD_ERR_STORE_CONFLICT ? OD_ERR_STORE_IO : error;
}

static uint8_t card_list(shuffle_card_t *card, const od_store_display_identity_t *glass)
{
    const ordered_source_t *source = card->source;
    const uint8_t slots = source->snapshot.slot_count;
    const size_t bytes = OD_SHUFFLE_BYTES(slots);
    OD_SLIDE(stage(SLIDE_SCAN));
    uint8_t error = card_open(card);
    memset(card->mask, 0, bytes);
    if (error == 0u && !od_slideshow_app_list(od_mut_span_make(card->mask, bytes))) {
        error = OD_ERR_STORE_IO;
    }
    if (error != 0u) {
        const uint8_t closed = card_close(card);
        memset(card->mask, 0, bytes);
        return closed != 0u ? closed : error;
    }
    if (glass->proof == source->snapshot.proof && glass->ref.store_id == source->binding->id &&
        glass->ref.slot < slots &&
        !(card->mask[glass->ref.slot >> 3] & (1u << (glass->ref.slot & 7u)))) {
        od_store_display_forget_glass();
    }
    /* Marks follow file names, including files already tried on this step. */
    memset(card->shown, 0, bytes);
    for (uint8_t i = 0u; card->marks != NULL && i < slots; ++i) {
        if (card->marks[i] != 0u) {
            card->shown[i >> 3] |= card->mask[i >> 3] & (1u << (i & 7u));
        }
    }
    for (size_t i = 0u; i < bytes; ++i) {
        card->mask[i] &= (uint8_t)~card->tried[i];
    }
    return 0u;
}

static uint8_t card_pick(shuffle_card_t *card, uint8_t slot,
                         const od_store_display_identity_t *glass, od_store_display_request_t *out)
{
    const ordered_source_t *source = card->source;
    uint8_t error = card_open(card);
    if (error != 0u) return error;
    card->tried[slot >> 3] |= 1u << (slot & 7u);
    error = od_store_display_pick_held(source->binding, &source->snapshot, slot, glass, out);
    enum { RECHECK_AFTER = 4u };
    if (error != OD_ERR_STORE_IO) {
        /* Reset the run but retain the first four once the directory was rechecked. */
        card->failures = card->failures >= RECHECK_AFTER ? RECHECK_AFTER : 0u;
        if (error == OD_ERR_STORE_CONFLICT || error == OD_ERR_STORE_UNAVAILABLE) {
            return OD_ERR_STORE_CONFLICT;
        }
    } else {
        /* A failed file close can leave the handle unusable. A clean hold close
         * still proves the card and the next pick reopens under the same proof. */
        if (!od_slideshow_app_list(od_mut_span_none())) {
            error = card_close(card);
            if (error != 0u) return error;
        }
        /* A random run of bad files cannot disqualify the card in favour of flash. */
        if (++card->failures == RECHECK_AFTER) {
            error = card_list(card, glass);
            return error == 0u ? OD_ERR_STORE_CONFLICT : error;
        }
        if (card->failures < 2u * RECHECK_AFTER) return OD_ERR_STORE_CONFLICT;
        (void)card_close(card);
        return OD_ERR_STORE_BUSY;
    }
    const uint8_t closed = card_close(card);
    return closed != 0u ? closed : error;
}
#endif

/* Pick a uniform rank across sources in preference order. A skipped pick leaves the set
 * and the next draw starts again from the committed round. Only acceptance commits a
 * rollover, the new mark and the removal of stale marks. */
static bool ordered_shuffle(const od_slideshow_preference_t *preference,
                            const od_store_display_identity_t *glass)
{
    enum { SEGMENT = OD_SHUFFLE_BYTES(OD_FLASH_SLOT_COUNT_MAX) };
    const od_store_registry_t *registry = od_store_inventory_app_registry();
    ordered_source_t sources[OD_STORE_SLIDESHOW_CAPACITY];
    uint8_t position[OD_STORE_SLIDESHOW_CAPACITY];
    uint16_t offset[OD_STORE_SLIDESHOW_CAPACITY];
    uint8_t unreadable[OD_STORE_SLIDESHOW_CAPACITY] = { 0 };
    uint8_t playable[OD_STORE_SLIDESHOW_CAPACITY * SEGMENT] = { 0 };
    uint8_t shown[sizeof playable] = { 0 };
#if OD_STORE_SHUFFLE_LIST
    shuffle_card_t card = { 0 };
#endif
    if (preference->count > OD_STORE_SLIDESHOW_CAPACITY) {
        return false;
    }
    uint16_t bytes = 0u;
    uint8_t count = 0u;
    for (uint8_t i = 0u; i < preference->count; ++i) {
        ordered_source_t *source = &sources[count];
        source->binding = od_store_registry_find(registry, preference->ids[i]);
        uint8_t error = od_store_display_cached(source->binding, &source->snapshot);
        if (error == 0u && source->snapshot.slot_count != 0u) {
            const uint16_t *marks = round_matches(i, source) ? s_round[i].shown : NULL;
#if OD_STORE_SHUFFLE_LIST
            if (source->binding->kind == OD_STORE_KIND_SD) {
                card.source = source;
                card.mask = playable + bytes;
                card.shown = shown + bytes;
                card.marks = marks;
            } else
#endif
            {
                OD_SLIDE(stage(SLIDE_SCAN));
                error = od_store_display_scan(source->binding, &source->snapshot, glass, marks,
                                              playable + bytes, shown + bytes);
                OD_SLIDE(stage(SLIDE_IDLE));
            }
        }
        if (store_unavailable(error) || store_failed(error)) {
            /* The next source takes over this segment. */
            memset(playable + bytes, 0, SEGMENT);
            memset(shown + bytes, 0, SEGMENT);
            continue;
        }
        if (error != 0u) {
            return false;
        }
        position[count] = i;
        offset[count++] = bytes;
        bytes += OD_SHUFFLE_BYTES(source->snapshot.slot_count);
    }

#if OD_STORE_SHUFFLE_LIST
    if (card.source != NULL) {
        const uint8_t error = card_list(&card, glass);
        OD_SLIDE(stage(SLIDE_IDLE));
        if (error != 0u) {
            if (!store_unavailable(error) && !store_failed(error)) return false;
            /* No listing means no evidence against any existing mark. */
            memset(card.shown, 0xff, OD_SHUFFLE_BYTES(card.source->snapshot.slot_count));
        }
    }
#endif

    /* Each draw either queues, stops or removes at least one candidate, so the loop examines at
     * most the sum of the participating slot counts (up to 1920, hence 16 bits). */
    uint16_t candidates;
    while ((candidates = count_bits(playable, NULL, bytes)) != 0u) {
        const uint16_t remaining = count_bits(playable, shown, bytes);
        const bool rollover = remaining == 0u;
        uint16_t rank;
        if (!draw_rank(rollover ? candidates : remaining, &rank)) {
            break;
        }
        const uint16_t pick = select_bit(playable, rollover ? NULL : shown, bytes, rank);
        uint8_t j = count - 1u;
        while (offset[j] * 8u > pick) {
            --j;
        }
        const uint8_t slot = (uint8_t)(pick - offset[j] * 8u);
        od_store_display_request_t request;
        OD_SLIDE(stage(SLIDE_FIND));
        uint8_t result;
#if OD_STORE_SHUFFLE_LIST
        if (card.source == &sources[j]) {
            result = card_pick(&card, slot, glass, &request);
            if (store_unavailable(result)) result = OD_ERR_STORE_IO;
        } else
#endif
        {
#if OD_STORE_SHUFFLE_LIST
            result = card_close(&card);
            if (result != 0u) {
                OD_SLIDE(stage(SLIDE_IDLE));
                if (!store_failed(result) && !store_unavailable(result)) return false;
                memset(card.mask, 0, OD_SHUFFLE_BYTES(card.source->snapshot.slot_count));
                continue;
            }
#endif
            result = od_store_display_find(sources[j].binding, &sources[j].snapshot,
                                           slot, slot + 1u, NULL, glass, &unreadable[j], &request);
        }
        OD_SLIDE(stage(SLIDE_IDLE));
        if (result == OD_ERR_STORE_CONFLICT) {
            playable[pick >> 3] &= (uint8_t)~(1u << (pick & 7u));
            continue;
        }
        if (store_failed(result)) {
            memset(playable + offset[j], 0, OD_SHUFFLE_BYTES(sources[j].snapshot.slot_count));
            continue;
        }
        if (result != 0u) {
            return false;
        }
        if (rollover) {
            memset(s_round, 0, sizeof s_round);
        }
        /* Accepted: drop the marks this step found stale. */
        for (uint8_t k = 0u; k < count; ++k) {
            if (!round_matches(position[k], &sources[k])) {
                continue;
            }
            for (uint8_t i = 0u; i < sources[k].snapshot.slot_count; ++i) {
                if ((shown[offset[k] + (i >> 3)] & (1u << (i & 7u))) == 0u) {
                    s_round[position[k]].shown[i] = 0u;
                }
            }
        }
        if (!round_matches(position[j], &sources[j])) {
            memset(&s_round[position[j]], 0, sizeof s_round[position[j]]);
            s_round[position[j]].proof = request.image.proof;
            s_round[position[j]].incarnation = request.image.incarnation;
            s_round[position[j]].store_id = request.image.ref.store_id;
        }
        s_round[position[j]].shown[slot] = od_store_display_identity_tag(&request.image);
        od_store_display_queue(&request);
        return true;
    }
#if OD_STORE_SHUFFLE_LIST
    (void)card_close(&card);
#endif
    return false;
}
#endif

bool od_slideshow_step(uint8_t effect)
{
#if OD_CAP_GROUP_SELECTION
    uint8_t mask[sizeof s_shown] = {0};
#else
    uint8_t mask[sizeof s_shown];
#endif
    uint8_t scratch[sizeof s_shown];
    const bool shuffle = effect == OD_ACTION_EFF_DISPLAY_SHUFFLE;
    uint32_t random = 0u;
    bool queued = false;

    if (od_xfer_active() || od_store_storing() || od_action_app_display_busy()) {
        return false;
    }
#if OD_CAP_SPI_RAW
    if (opendisplay_display_spi_raw_is_open()) {
        return false;
    }
#endif
#if OD_STORE_ORDERED_NAV
    od_slideshow_preference_t preference;
    uint8_t picked_slot = OD_SLIDESHOW_NONE;
    if (od_slideshow_sources_get(&preference) == 0u) {
        set_mode(&preference);
    } else if (!s_mode_known || s_ordered) {
        return false;
    }
    if (s_ordered) {
        if (od_store_display_busy()) {
            return false;
        }
        od_store_display_identity_t glass = { 0 };
        (void)od_store_display_glass(&glass);
        if (effect == OD_ACTION_EFF_DISPLAY_NEXT) {
            od_store_display_request_t request;
            if (!ordered_next_candidate(&preference, &glass, &request)) {
                return false;
            }
            od_store_display_queue(&request);
            return true;
        }
        if (shuffle) {
            return ordered_shuffle(&preference, &glass);
        }
        return effect == OD_ACTION_EFF_DISPLAY_PREV && ordered_prev(&preference, &glass);
    }
#endif
#if OD_STORE_REPORT_BACKEND
    od_flash_store_wake();
#endif
    if (!od_store_status()->mounted) {
        od_slideshow_media_changed();
#if OD_STORE_REPORT_BACKEND
        od_flash_store_sleep();
#endif
        return false;
    }
#if !OD_STORE_REPORT_BACKEND
    od_flash_store_wake();
#endif
    if (effect == OD_ACTION_EFF_DISPLAY_PREV) {
        queued = step_prev();
        goto cleanup;
    }
#if OD_CAP_GROUP_SELECTION
    uint8_t count = 0u;
    if (!od_slideshow_app_scan(od_mut_span_make(mask, sizeof mask), &count) ||
        count > OD_STORE_SLOT_MAX) {
        goto cleanup;
    }
    if (s_cursor >= count) {
        s_panel_known = false;
    }
    for (uint8_t attempted = 0u; attempted < count; ++attempted) {
#else
    const uint8_t count = od_store_playable(od_mut_span_make(mask, sizeof mask));
    if (shuffle && count != 0u &&
        od_hal_crypto_random((uint8_t *)&random, sizeof random) != OD_HAL_CRYPTO_OK) {
        goto cleanup;
    }
    for (;;) {
#endif
        uint16_t panel = s_panel_known ? s_cursor : OD_SHUFFLE_NONE;
#if OD_STORE_ORDERED_NAV
        const od_store_binding_t *legacy = legacy_binding();
        od_store_display_identity_t glass;
        if (legacy != NULL && od_store_display_glass(&glass) && glass.ref.store_id == legacy->id &&
            qualifies(&glass)) {
            panel = glass.ref.slot;
        }
#endif
        uint16_t pick;
        if (shuffle) {
#if OD_CAP_GROUP_SELECTION
            if (pick_next(mask, count, panel) == OD_SHUFFLE_NONE ||
                od_hal_crypto_random((uint8_t *)&random, sizeof random) != OD_HAL_CRYPTO_OK) {
                break;
            }
#endif
            memcpy(scratch, s_shown, sizeof scratch);
            od_shuffle_t round = { scratch, count };
            bool rollover;
            pick = od_shuffle_next(&round, mask, panel, random, &rollover);
            if (rollover) {
                /* A new round also forgets slots outside the mounted store. */
                memset(scratch + OD_SHUFFLE_BYTES(count), 0,
                       sizeof scratch - OD_SHUFFLE_BYTES(count));
            }
        } else {
            pick = pick_next(mask, count, panel);
        }
        if (pick == OD_SHUFFLE_NONE || pick == panel) {
            break;
        }
#if OD_CAP_GROUP_SELECTION
        const od_slideshow_result_t result = od_slideshow_app_queue((uint8_t)pick);
        if (result == OD_SLIDESHOW_SKIP) {
            mask[pick >> 3] &= (uint8_t)~(1u << (pick & 7u));
            continue;
        }
        queued = result == OD_SLIDESHOW_QUEUED;
#else
        if (!playable((uint8_t)pick)) {
            mask[pick >> 3] &= (uint8_t)~(1u << (pick & 7u));
            continue;
        }
        queued = od_display_from_slot_arm((uint8_t)pick);
#endif
        if (queued) {
#if OD_STORE_ORDERED_NAV
            picked_slot = (uint8_t)pick;
#else
            od_slideshow_note_slot((uint8_t)pick);
#endif
            if (shuffle) {
                memcpy(s_shown, scratch, sizeof s_shown);
            }
        }
        break;
    }

cleanup:
    od_flash_store_sleep();
#if OD_STORE_ORDERED_NAV
    if (queued) {
        if (effect == OD_ACTION_EFF_DISPLAY_PREV) {
            od_store_display_identify_legacy(s_cursor, &s_legacy_pending);
            s_qualified_cursor = s_legacy_pending;
        } else {
            od_slideshow_note_slot(picked_slot);
        }
    }
#endif
    return queued;
}
#endif
