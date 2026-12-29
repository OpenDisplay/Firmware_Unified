#include "od_store_display.h"
#include "od_log.h"
#include "od_txq.h"

#if OD_CAP_STORE_DISPLAY
#include "od_action.h"
#include "od_epd.h"
#include "od_slideshow.h"
#include "od_spi_raw_app.h"
#include "od_xfer_app.h"
#include "opendisplay_protocol.h"

#include <stdatomic.h>
#include <stddef.h>

#if OD_STORE_ORDERED_NAV
#include "od_slideshow_sources.h"
#endif

/* Indexed SLOT_DETAIL starts at the echoed index. */
enum {
    DETAIL_INDEX = 0u,
    DETAIL_STATE = 1u,
    DETAIL_ROLE = 2u,
    DETAIL_HEAD = 3u,
    DETAIL_PASSES = 5u,
    DETAIL_AVAILABILITY = 7u,
    DETAIL_DIGEST = 8u,
    DETAIL_FINGERPRINT = 12u,
    DETAIL_ELIGIBLE = 0u,
    DETAIL_OUTSIDE_WINDOW = 3u,
    DETAIL_STAGING_SHORT = 6u,
    DETAIL_READ_ONLY = 8u,
    DISPLAY_ACK_SIZE = 3u + OD_STORE_REF_SIZE + 1u,
};

static od_store_display_request_t s_pending;
static od_store_display_identity_t s_glass;
static atomic_bool s_glass_known;
static const od_store_display_identity_t *s_active;
static bool s_active_invalidated;

#if OD_STORE_ORDERED_NAV
/* Cached inventory may lag a live continuity failure. A rejected proof is unusable
 * until the adapter publishes fresh evidence for that location. */
static struct {
    uint64_t proof;
    uint8_t store_id;
} s_stale[OD_STORE_REGISTRY_MAX];

bool od_store_display_proof_invalidated(uint8_t store_id, uint64_t proof)
{
    for (uint8_t i = 0u; i < OD_STORE_REGISTRY_MAX; ++i) {
        if (proof != 0u && s_stale[i].proof == proof && s_stale[i].store_id == store_id) {
            return true;
        }
    }
    return false;
}

static void forget_proof(uint8_t store_id, uint64_t proof)
{
    const od_store_registry_t *registry = od_store_inventory_app_registry();
    if (od_store_registry_find(registry, store_id) == NULL) {
        return;
    }
    uint8_t free_entry = OD_STORE_REGISTRY_MAX;
    for (uint8_t i = 0u; i < OD_STORE_REGISTRY_MAX; ++i) {
        if (s_stale[i].proof != 0u && s_stale[i].store_id == store_id) {
            free_entry = i;
            break;
        }
        if (s_stale[i].proof == 0u || od_store_registry_find(registry, s_stale[i].store_id) == NULL) {
            free_entry = i;
        }
    }
    if (free_entry < OD_STORE_REGISTRY_MAX) {
        s_stale[free_entry].proof = proof;
        s_stale[free_entry].store_id = store_id;
    }
}
#endif

#if !OD_STORE_JOIN_DRAW
static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}
#endif

static bool busy(void)
{
#if OD_CAP_SPI_RAW
    if (opendisplay_display_spi_raw_is_open()) {
        return true;
    }
#endif
    return s_active != NULL || od_store_display_app_legacy_pending() || od_store_display_app_busy();
}

static uint8_t check_store(const od_store_inventory_snapshot_t *snapshot, uint64_t proof)
{
    if (snapshot->proof != proof || proof == 0u) {
        return OD_ERR_STORE_STALE;
    }
    if (snapshot->state != OD_STORE_STATE_AVAILABLE && snapshot->state != OD_STORE_STATE_READ_ONLY) {
        return OD_ERR_STORE_UNAVAILABLE;
    }
    if ((snapshot->flags & OD_STORE_FLAG_ADOPTED) == 0u) {
        return OD_ERR_STORE_FORBIDDEN;
    }
    if ((snapshot->flags & OD_STORE_FLAG_DISPLAY) == 0u ||
        (snapshot->flags & (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL)) == 0u) {
        return OD_ERR_STORE_UNSUPPORTED;
    }
    return snapshot->slot_count <= OD_FLASH_SLOT_COUNT_MAX ? 0u : OD_ERR_STORE_IO;
}

typedef struct {
    uint8_t eligibility;
#if OD_STORE_JOIN_DRAW
    od_store_slot_t ordinary;
#endif
} slot_check_t;

static uint8_t check_policy(const od_store_display_identity_t *image, const slot_check_t *check)
{
#if OD_STORE_JOIN_DRAW
    return od_store_display_app_check_slot(image, &check->ordinary);
#else
    (void)check;
    return od_store_display_app_check(image);
#endif
}

/* One metadata read of a slot: its structural validity and identity (role, digest, fingerprint,
 * passes) and, from the same read, its eligibility for selection now: zero, UNAVAILABLE for a
 * temporary window, or CONFLICT. */
static uint8_t read_slot(const od_store_inventory_snapshot_t *snapshot, uint8_t index,
                         od_store_display_identity_t *found, uint8_t *passes, slot_check_t *check)
{
    check->eligibility = 0u;
    if (index >= snapshot->slot_count) {
        return OD_ERR_STORE_CONFLICT;
    }
    if ((snapshot->flags & OD_STORE_FLAG_SLOT_DETAIL) == 0u) {
#if OD_STORE_JOIN_DRAW
        od_store_slot_t *slot = &check->ordinary;
        if (!od_store_display_app_slot(index, slot)) return OD_ERR_STORE_IO;
#else
        od_store_slot_t ordinary;
        od_store_slot_t *slot = &ordinary;
        if (!od_store_inventory_app_slot(index, slot)) return OD_ERR_STORE_IO;
#endif
        if (slot->state != OD_SLOT_VALID) {
            return OD_ERR_STORE_CONFLICT;
        }
        found->role = OD_STORE_DISPLAY_ORDINARY;
        found->digest = slot->digest;
        found->fingerprint = 0u;
        *passes = 1u;
        return 0u;
    }

#if OD_STORE_JOIN_DRAW
    /* The joined adapter supports ordinary slots only. */
    return OD_ERR_STORE_UNSUPPORTED;
#else
    uint8_t detail[OD_STORE_INDEX_DETAIL_SIZE];
    if (!od_store_inventory_app_detail(index, detail) || detail[DETAIL_INDEX] != index) {
        return OD_ERR_STORE_IO;
    }
    const uint8_t role = detail[DETAIL_ROLE] & 3u;
    const uint8_t availability = detail[DETAIL_AVAILABILITY];
    const uint8_t count = detail[DETAIL_PASSES];
    const uint32_t fingerprint = read32(detail + DETAIL_FINGERPRINT);
    if (detail[DETAIL_STATE] != OD_SLOT_VALID || detail[DETAIL_HEAD] != index ||
        role > OD_STORE_DISPLAY_HEAD || count == 0u || count > OD_EPD_MAX_PASSES ||
        (role == OD_STORE_DISPLAY_ORDINARY && (fingerprint != 0u || count != 1u))) {
        return OD_ERR_STORE_CONFLICT;
    }
    if (availability >= DETAIL_OUTSIDE_WINDOW && availability <= DETAIL_STAGING_SHORT) {
        check->eligibility = OD_ERR_STORE_UNAVAILABLE;
    } else if (availability != DETAIL_ELIGIBLE &&
               (availability != DETAIL_READ_ONLY || role != OD_STORE_DISPLAY_ORDINARY)) {
        check->eligibility = OD_ERR_STORE_CONFLICT;
    }
    found->role = role;
    found->digest = read32(detail + DETAIL_DIGEST);
    found->fingerprint = fingerprint;
    *passes = count;
    return 0u;
#endif
}

static uint8_t read_image(const od_store_inventory_snapshot_t *snapshot,
                          od_store_display_request_t *request, bool match_identity,
                          slot_check_t *check)
{
    od_store_display_identity_t *image = &request->image;
    od_store_display_identity_t found = *image;
    uint8_t passes;
    slot_check_t ignored;
    const uint8_t error = read_slot(snapshot, image->ref.slot, &found, &passes, check ? check : &ignored);
    if (error != 0u) {
        return error;
    }
    if (match_identity && (found.digest != image->digest || found.fingerprint != image->fingerprint)) {
        return OD_ERR_STORE_CONFLICT;
    }
    if (check != NULL && check->eligibility != 0u) {
        return check->eligibility;
    }
    image->role = found.role;
#if OD_STORE_ORDERED_NAV
    image->digest = found.digest;
    image->fingerprint = found.fingerprint;
#endif
    request->passes = passes;
    return 0u;
}

static uint8_t close_store(uint8_t error, const od_store_display_identity_t *image)
{
    const uint8_t close_error = od_store_inventory_app_close();
    if (close_error == OD_ERR_STORE_STALE) {
        od_store_display_invalidate(image->ref.store_id, image->proof);
        return close_error;
    }
    return error == 0u ? close_error : error;
}

uint8_t od_store_display_admit(const od_store_binding_t *binding,
                               const od_store_inventory_snapshot_t *snapshot,
                               uint8_t slot, uint32_t digest, uint32_t fingerprint,
                               uint16_t reply_budget, od_store_display_request_t *out)
{
#if OD_STORE_ORDERED_NAV
    if (od_store_display_proof_invalidated(binding->id, snapshot->proof)) {
        return OD_ERR_STORE_STALE;
    }
#endif
    uint8_t error = check_store(snapshot, snapshot->proof);
    if (error != 0u) {
        return error;
    }
    if (busy()) {
        return OD_ERR_STORE_BUSY;
    }
    if (slot >= snapshot->slot_count) {
        return OD_ERR_STORE_CONFLICT;
    }
#if OD_STORE_ORDERED_NAV
    if (!od_slideshow_know_mode()) {
        return OD_ERR_STORE_IO;
    }
#endif
    error = od_store_inventory_app_open(binding, snapshot->proof);
    if (error != 0u) {
        return error;
    }

    od_store_display_request_t request = {
        .image = { .ref = { binding->id, slot }, .proof = snapshot->proof,
                   .digest = digest, .fingerprint = fingerprint },
    };
    slot_check_t check;
    error = read_image(snapshot, &request, true, &check);
    if (error == 0u) {
        error = check_policy(&request.image, &check);
    }
    if (error == 0u && reply_budget < DISPLAY_ACK_SIZE) {
        error = OD_ERR_STORE_MTU;
    }
#if OD_STORE_ORDERED_NAV
    if (error == 0u) {
        request.image.incarnation = od_slideshow_app_incarnation(binding, snapshot->proof);
    }
#endif
    error = close_store(error, &request.image);
    if (error == 0u) {
        *out = request;
    }
    return error;
}

#if OD_STORE_ORDERED_NAV
bool od_store_display_busy(void)
{
    return od_store_display_pending() || busy();
}

bool od_store_display_identity_equal(const od_store_display_identity_t *a,
                                     const od_store_display_identity_t *b)
{
    return a->proof != 0u && a->proof == b->proof && a->ref.store_id == b->ref.store_id &&
           a->ref.slot == b->ref.slot && a->role == b->role && a->digest == b->digest &&
           a->fingerprint == b->fingerprint;
}

uint8_t od_store_display_cached(const od_store_binding_t *binding,
                                od_store_inventory_snapshot_t *out)
{
    if (binding == NULL) {
        return OD_ERR_STORE_UNKNOWN_STORE;
    }
    const uint8_t error = od_store_inventory_app_cached_snapshot(binding, out);
    if (error != 0u) {
        return error;
    }
    if (out->proof == 0u || od_store_display_proof_invalidated(binding->id, out->proof)) {
        return OD_ERR_STORE_UNAVAILABLE;
    }
    return check_store(out, out->proof);
}

/* A slot that cannot be read is passed over like one without a playable image. After this many
 * in a row the store counts as failed: each such read can last as long as a card's timeout. */
enum { UNREADABLE_RUN_MAX = 4u };

static bool passed_over(uint8_t error, uint8_t *unreadable)
{
    if (error != OD_ERR_STORE_IO) {
        *unreadable = 0u;
        return error == OD_ERR_STORE_CONFLICT || error == OD_ERR_STORE_UNAVAILABLE;
    }
    return ++*unreadable < UNREADABLE_RUN_MAX;
}

static uint8_t check_slot(const od_store_inventory_snapshot_t *snapshot,
                          const od_store_display_identity_t *expected,
                          const od_store_display_identity_t *excluded,
                          od_store_display_request_t *request)
{
    const uint8_t slot = request->image.ref.slot;
    slot_check_t check;
    uint8_t error = read_slot(snapshot, slot, &request->image, &request->passes, &check);
    /* Glass follows the observed identity even if the image is temporarily ineligible
     * or the selected draw is canceled before refresh. */
    if (excluded != NULL && excluded->proof == snapshot->proof &&
        excluded->ref.store_id == request->image.ref.store_id && excluded->ref.slot == slot) {
        if (error == 0u && od_store_display_identity_equal(&request->image, excluded)) {
            error = OD_ERR_STORE_CONFLICT;
        } else {
            od_store_display_forget_glass();
        }
    }
    if (error == 0u && expected != NULL &&
        !od_store_display_identity_equal(&request->image, expected)) {
        error = OD_ERR_STORE_CONFLICT;
    }
    if (error == 0u) {
        error = check.eligibility;
    }
    if (error == 0u) {
        error = check_policy(&request->image, &check);
    }
    return error;
}

#if OD_STORE_SHUFFLE_LIST
uint8_t od_store_display_pick_held(const od_store_binding_t *binding,
                                   const od_store_inventory_snapshot_t *snapshot, uint8_t slot,
                                   const od_store_display_identity_t *excluded,
                                   od_store_display_request_t *out)
{
    *out = (od_store_display_request_t){
        .image = { .ref = { binding->id, slot }, .proof = snapshot->proof },
    };
    const uint8_t error = check_slot(snapshot, NULL, excluded, out);
    if (error == 0u) {
        out->image.incarnation = od_slideshow_app_incarnation(binding, snapshot->proof);
    }
    return error;
}
#endif

uint8_t od_store_display_find(const od_store_binding_t *binding,
                              const od_store_inventory_snapshot_t *snapshot,
                              uint8_t first, uint8_t end,
                              const od_store_display_identity_t *expected,
                              const od_store_display_identity_t *excluded,
                              uint8_t *unreadable, od_store_display_request_t *out)
{
    od_store_display_request_t request = {
        .image = { .ref = { binding->id, first }, .proof = snapshot->proof },
    };
    if (od_store_display_busy()) {
        return OD_ERR_STORE_BUSY;
    }
    uint8_t error = od_store_inventory_app_open(binding, snapshot->proof);
    if (error != 0u) {
        if (error == OD_ERR_STORE_STALE) {
            od_store_display_invalidate(binding->id, snapshot->proof);
        }
        return error == OD_ERR_STORE_CONFLICT ? OD_ERR_STORE_IO : error;
    }

    error = OD_ERR_STORE_CONFLICT;
    for (uint8_t slot = first; slot < end; ++slot) {
        request.image.ref.slot = slot;
        error = check_slot(snapshot, expected, excluded, &request);
        if (!passed_over(error, unreadable)) {
            break;
        }
        error = OD_ERR_STORE_CONFLICT;
    }
    if (error == 0u) {
        request.image.incarnation = od_slideshow_app_incarnation(binding, snapshot->proof);
    }
    /* A failed close takes precedence even if no candidate passed. */
    const uint8_t close_error = close_store(0u, &request.image);
    if (close_error != 0u) {
        error = close_error == OD_ERR_STORE_CONFLICT ? OD_ERR_STORE_IO : close_error;
    }
    if (error == 0u) {
        *out = request;
    } else if (error == OD_ERR_STORE_STALE) {
        od_store_display_invalidate(binding->id, snapshot->proof);
    }
    return error;
}

uint16_t od_store_display_identity_tag(const od_store_display_identity_t *image)
{
    uint32_t h = (uint32_t)image->ref.slot << 24 ^ (uint32_t)image->role << 16;
    const uint32_t words[] = { image->digest, image->fingerprint };
    for (size_t i = 0u; i < sizeof words / sizeof words[0]; ++i) {
        h = (h ^ words[i]) * UINT32_C(0x9E3779B1);
        h ^= h >> 15;
    }
    const uint16_t tag = (uint16_t)(h ^ h >> 16);
    return tag != 0u ? tag : 1u;
}

/* Report whether a slot still holds the image its mark recorded. A different identity or no
 * valid image is a definite no; any other read error is returned and decides nothing. */
static uint8_t mark_holds(const od_store_inventory_snapshot_t *snapshot,
                          od_store_display_request_t *request, uint16_t mark, bool *holds)
{
    const uint8_t error = read_image(snapshot, request, false, NULL);
    *holds = error == 0u && od_store_display_identity_tag(&request->image) == mark;
    return error == OD_ERR_STORE_CONFLICT ? 0u : error;
}

uint8_t od_store_display_scan(const od_store_binding_t *binding,
                              const od_store_inventory_snapshot_t *snapshot,
                              const od_store_display_identity_t *excluded,
                              const uint16_t *marks, uint8_t *mask, uint8_t *shown)
{
    od_store_display_request_t request = {
        .image = { .ref = { binding->id, 0u }, .proof = snapshot->proof },
    };
    if (od_store_display_busy()) {
        return OD_ERR_STORE_BUSY;
    }
    uint8_t error = od_store_inventory_app_open(binding, snapshot->proof);
    if (error != 0u) {
        if (error == OD_ERR_STORE_STALE) {
            od_store_display_invalidate(binding->id, snapshot->proof);
        }
        return error == OD_ERR_STORE_CONFLICT ? OD_ERR_STORE_IO : error;
    }

    /* Each slot is read once. Glass evidence survives only a read showing its slot still holds
     * that image, eligible or temporarily not; an invalid slot, a different identity or a
     * failed read clears it. */
    bool glass_changed = false;
    uint8_t unreadable = 0u;
    for (uint8_t slot = 0u; slot < snapshot->slot_count && error == 0u; ++slot) {
        const uint8_t bit = (uint8_t)(1u << (slot & 7u));
        const bool glass_slot = excluded != NULL && excluded->proof == snapshot->proof &&
                                excluded->ref.store_id == binding->id && excluded->ref.slot == slot;
        request.image.ref.slot = slot;
        od_store_display_identity_t found = request.image;
        uint8_t passes;
        slot_check_t check;
        error = read_slot(snapshot, slot, &found, &passes, &check);
        const bool on_glass = error == 0u && excluded != NULL &&
                              od_store_display_identity_equal(&found, excluded);
        glass_changed = glass_changed || (glass_slot && !on_glass);
        if (error == 0u) {
            unreadable = 0u;
            if (marks != NULL && marks[slot] != 0u &&
                od_store_display_identity_tag(&found) == marks[slot]) {
                shown[slot >> 3] |= bit;
            }
            if (check.eligibility == 0u && !on_glass) {
                mask[slot >> 3] |= bit;
            }
        } else if (passed_over(error, &unreadable)) {
            if (error == OD_ERR_STORE_IO && marks != NULL && marks[slot] != 0u) {
                shown[slot >> 3] |= bit;
            }
            error = 0u;
        }
    }
    const uint8_t close_error = close_store(error, &request.image);
    error = close_error == OD_ERR_STORE_CONFLICT ? OD_ERR_STORE_IO : close_error;
    if (error == OD_ERR_STORE_STALE) {
        od_store_display_invalidate(binding->id, snapshot->proof);
    }
    if (glass_changed) {
        od_store_display_forget_glass();
    }
    return error;
}

bool od_store_display_reprove_medium(const od_store_binding_t *binding,
                                     const od_store_inventory_snapshot_t *snapshot,
                                     uint64_t incarnation, uint16_t *marks)
{
    if (incarnation == 0u || od_store_display_proof_invalidated(binding->id, snapshot->proof) ||
        check_store(snapshot, snapshot->proof) != 0u) {
        return false;
    }
    const uint8_t error = od_store_inventory_app_open(binding, snapshot->proof);
    if (error != 0u) {
        if (error == OD_ERR_STORE_STALE) {
            od_store_display_invalidate(binding->id, snapshot->proof);
        }
        return false;
    }
    od_store_display_request_t request = {
        .image = { .ref = { binding->id, 0u }, .proof = snapshot->proof },
    };
    const bool proven = od_slideshow_app_incarnation(binding, snapshot->proof) == incarnation;
    for (uint16_t slot = 0u; proven && slot < OD_FLASH_SLOT_COUNT_MAX; ++slot) {
        if (slot >= snapshot->slot_count) {
            marks[slot] = 0u;
            continue;
        }
        if (marks[slot] == 0u) {
            continue;
        }
        /* An unreadable slot keeps its mark; every step checks it again before use. */
        request.image.ref.slot = (uint8_t)slot;
        bool holds;
        if (mark_holds(snapshot, &request, marks[slot], &holds) == 0u && !holds) {
            marks[slot] = 0u;
        }
    }
    return close_store(0u, &request.image) == 0u && proven;
}

bool od_store_display_identify_legacy(uint8_t slot, od_store_display_identity_t *out)
{
    const od_store_binding_t *binding = od_store_registry_legacy(od_store_inventory_app_registry());
    od_store_inventory_snapshot_t snapshot = { 0 };
    *out = (od_store_display_identity_t){ 0 };
    if (binding == NULL || od_store_inventory_app_cached_snapshot(binding, &snapshot) != 0u ||
        snapshot.proof == 0u || od_store_display_proof_invalidated(binding->id, snapshot.proof) ||
        (snapshot.flags & OD_STORE_FLAG_ADOPTED) == 0u ||
        (snapshot.flags & (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL)) == 0u ||
        (snapshot.state != OD_STORE_STATE_AVAILABLE && snapshot.state != OD_STORE_STATE_READ_ONLY) ||
        slot >= snapshot.slot_count || snapshot.slot_count > OD_FLASH_SLOT_COUNT_MAX) {
        return false;
    }
    const uint8_t open_error = od_store_inventory_app_open(binding, snapshot.proof);
    if (open_error != 0u) {
        if (open_error == OD_ERR_STORE_STALE) {
            od_store_display_invalidate(binding->id, snapshot.proof);
        }
        return false;
    }
    od_store_display_request_t request = {
        .image = { .ref = { binding->id, slot }, .proof = snapshot.proof },
    };
    const uint8_t error = read_image(&snapshot, &request, false, NULL);
    if (error == 0u) {
        request.image.incarnation = od_slideshow_app_incarnation(binding, snapshot.proof);
    }
    if (close_store(error, &request.image) != 0u) {
        return false;
    }
    *out = request.image;
    return true;
}

bool od_store_display_reprove(const od_store_binding_t *binding,
                              const od_store_inventory_snapshot_t *snapshot,
                              const od_store_display_identity_t *image)
{
    if (image->proof == 0u || image->proof != snapshot->proof || image->incarnation == 0u ||
        od_store_display_proof_invalidated(binding->id, image->proof) ||
        snapshot->slot_count > OD_FLASH_SLOT_COUNT_MAX ||
        (snapshot->state != OD_STORE_STATE_AVAILABLE && snapshot->state != OD_STORE_STATE_READ_ONLY) ||
        (snapshot->flags & OD_STORE_FLAG_ADOPTED) == 0u ||
        (snapshot->flags & (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL)) == 0u) {
        return false;
    }
    const uint8_t error = od_store_inventory_app_open(binding, image->proof);
    if (error != 0u) {
        if (error == OD_ERR_STORE_STALE) {
            od_store_display_invalidate(binding->id, image->proof);
        }
        return false;
    }
    od_store_display_request_t current = { .image = *image };
    const bool matches = od_slideshow_app_incarnation(binding, image->proof) == image->incarnation &&
                         read_image(snapshot, &current, true, NULL) == 0u &&
                         current.image.role == image->role;
    return close_store(0u, image) == 0u && matches;
}

void od_store_display_note_glass(const od_store_display_identity_t *image)
{
    s_glass = *image;
    atomic_store_explicit(&s_glass_known, true, memory_order_relaxed);
}
#endif

static void complete(void)
{
#if OD_CAP_ACTION
    od_action_slot_done(od_xfer_app_now_ms());
#endif
}

void od_store_display_queue(const od_store_display_request_t *request)
{
    if (od_store_display_pending()) {
        complete();
    }
    s_pending = *request;
    OD_SLIDE(source(request->image.ref.store_id));
#if OD_STORE_ORDERED_NAV
    od_slideshow_note_qualified(&request->image);
#elif OD_CAP_SLIDESHOW
    const od_store_binding_t *legacy = od_store_registry_legacy(od_store_inventory_app_registry());
    if (legacy != NULL && legacy->id == request->image.ref.store_id) {
        od_slideshow_note_slot(request->image.ref.slot);
    }
#endif
}

bool od_store_display_pending(void)
{
    return s_pending.image.proof != 0u;
}

void od_store_display_drop(void)
{
    if (od_store_display_pending()) {
        OD_SLIDE(drop());
        s_pending.image.proof = 0u;
        complete();
    }
}

void od_store_display_forget_glass(void)
{
    atomic_store_explicit(&s_glass_known, false, memory_order_relaxed);
}

bool od_store_display_glass(od_store_display_identity_t *out)
{
    if (out == NULL || !atomic_load_explicit(&s_glass_known, memory_order_relaxed)) {
        return false;
    }
    *out = s_glass;
    return true;
}

static bool affected(const od_store_display_identity_t *image, uint8_t store_id,
                     uint64_t proof, uint8_t slot)
{
    return image->proof != 0u && image->ref.store_id == store_id &&
           (proof == 0u || image->proof == proof) &&
           (slot == OD_SLIDESHOW_NONE || image->ref.slot == slot);
}

void od_store_display_invalidate_slot(uint8_t store_id, uint64_t proof, uint8_t slot)
{
    if (s_active != NULL && affected(s_active, store_id, proof, slot)) {
        s_active_invalidated = true;
    }
    if (affected(&s_pending.image, store_id, proof, slot)) {
        od_store_display_drop();
    }
    const bool glass_invalidated = atomic_load_explicit(&s_glass_known, memory_order_relaxed) &&
                                   affected(&s_glass, store_id, proof, slot);
    if (glass_invalidated) {
        od_store_display_forget_glass();
    }
#if OD_STORE_ORDERED_NAV
    od_slideshow_invalidate_qualified(store_id, proof, slot, glass_invalidated);
#endif
}

void od_store_display_invalidate(uint8_t store_id, uint64_t proof)
{
    if (proof == 0u) {
        return;
    }
#if OD_STORE_ORDERED_NAV
    forget_proof(store_id, proof);
    od_store_display_invalidate_slot(store_id, proof, OD_SLIDESHOW_NONE);
#else
    if (s_active != NULL && s_active->ref.store_id == store_id && s_active->proof == proof) {
        s_active_invalidated = true;
    }
    if (s_pending.image.ref.store_id == store_id && s_pending.image.proof == proof) {
        od_store_display_drop();
    }
    if (atomic_load_explicit(&s_glass_known, memory_order_relaxed) &&
        s_glass.ref.store_id == store_id && s_glass.proof == proof) {
        od_store_display_forget_glass();
#if OD_CAP_SLIDESHOW
        const od_store_binding_t *legacy = od_store_registry_legacy(od_store_inventory_app_registry());
        if (legacy != NULL && legacy->id == store_id) {
            od_slideshow_media_changed();
        }
#endif
    }
#endif
}

static bool unchanged(const od_store_inventory_snapshot_t *snapshot,
                      const od_store_display_request_t *request)
{
    od_store_display_request_t current = *request;
    slot_check_t check;
    return read_image(snapshot, &current, true, &check) == 0u && current.image.role == request->image.role &&
           current.passes == request->passes && check_policy(&request->image, &check) == 0u;
}

static void draw(const od_store_display_request_t *request)
{
    const od_store_display_identity_t *image = &request->image;
    const od_store_registry_t *registry = od_store_inventory_app_registry();
    const od_store_binding_t *binding = od_store_registry_find(registry, image->ref.store_id);
    od_store_inventory_snapshot_t snapshot = { 0 };
    bool prepared = false;
    bool drawn = false;
    uint8_t error = OD_ERR_STORE_STALE;
#if OD_STORE_JOIN_DRAW
    if (binding != NULL && binding->kind == OD_STORE_KIND_SD) {
        error = od_store_display_app_open(binding, image->proof, &snapshot);
        if (error == 0u) {
            error = check_store(&snapshot, image->proof);
            if (error != 0u) error = close_store(error, image);
        }
    } else
#endif
    if (binding != NULL) {
        error = od_store_inventory_app_snapshot(binding, &snapshot);
        if (error == 0u) error = check_store(&snapshot, image->proof);
        if (error == 0u) error = od_store_inventory_app_open(binding, image->proof);
    }
    if (error != 0u) {
        if (error == OD_ERR_STORE_STALE) {
            od_store_display_invalidate(image->ref.store_id, image->proof);
        }
        return;
    }

    if (s_active_invalidated || !unchanged(&snapshot, request) || s_active_invalidated) {
        goto cleanup;
    }
    prepared = true;
    if (!od_store_display_app_prepare(image) || s_active_invalidated) {
        goto cleanup;
    }
#if OD_STORE_JOIN_DRAW
    /* Prepare rechecks ordinary card metadata and replay policy under the same hold. */
    if (binding->kind == OD_STORE_KIND_SD) {
        if (image->role != OD_STORE_DISPLAY_ORDINARY || image->fingerprint != 0u ||
            request->passes != 1u || (snapshot.flags & OD_STORE_FLAG_SLOT_DETAIL) != 0u) goto cleanup;
    } else
#endif
    if (!unchanged(&snapshot, request) || s_active_invalidated) {
        goto cleanup;
    }
    od_store_display_forget_glass();
#if OD_CAP_DISPLAYED_ETAG
    od_xfer_app_set_displayed_etag(0u);
#endif
#if OD_CAP_SLIDESHOW
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
#endif
    for (uint8_t pass = 0u; pass < request->passes; ++pass) {
        if (s_active_invalidated || !od_store_display_app_draw_pass(image, pass)) {
            goto cleanup;
        }
    }
    drawn = true;

cleanup:
    if (prepared) {
        od_store_display_app_finish();
    }
    if (close_store(0u, image) == 0u && drawn && !s_active_invalidated) {
#if OD_CAP_SLIDESHOW
        if (registry->legacy_id == image->ref.store_id) {
#if OD_CAP_GROUP_SELECTION
            const od_slideshow_identity_t legacy = {
                .role = image->role, .digest = image->digest, .fingerprint = image->fingerprint,
            };
            od_slideshow_note_identity(image->ref.slot, &legacy);
#else
            if (image->role == OD_STORE_DISPLAY_ORDINARY) {
                od_slideshow_note_refresh(true, image->ref.slot, image->digest);
            }
#endif
        }
#endif
        s_glass = *image;
        atomic_store_explicit(&s_glass_known, true, memory_order_relaxed);
    }
}

bool od_store_display_service(void)
{
    if (!od_store_display_pending() || od_txq_depth() != 0u || busy()) {
        return false;
    }
    const od_store_display_request_t request = s_pending;
    s_pending.image.proof = 0u;
    s_active = &request.image;
    s_active_invalidated = false;
    OD_SLIDE(service());
    draw(&request);
    OD_SLIDE(finish());
    s_active = NULL;
    complete();
    return true;
}
#endif /* OD_CAP_STORE_DISPLAY */
