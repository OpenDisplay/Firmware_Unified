#include "od_store_display.h"
#include "od_txq.h"

#if OD_CAP_STORE_DISPLAY
#include "od_action.h"
#include "od_epd.h"
#include "od_hal_time.h"
#include "od_slideshow.h"
#include "od_spi_raw_app.h"
#include "od_xfer_app.h"
#include "opendisplay_protocol.h"

#include <stdatomic.h>
#include <stddef.h>

/* Indexed SLOT_DETAIL starts at the echoed index (byte 2 of 0x004E). */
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

static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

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
    if (snapshot->state == OD_STORE_STATE_QUARANTINED) {
        return OD_ERR_STORE_RECOVERY;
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

static uint8_t read_image(const od_store_inventory_snapshot_t *snapshot,
                          od_store_display_request_t *request)
{
    od_store_display_identity_t *image = &request->image;
    const uint8_t index = image->ref.slot;
    if (index >= snapshot->slot_count) {
        return OD_ERR_STORE_CONFLICT;
    }
    if ((snapshot->flags & OD_STORE_FLAG_SLOT_DETAIL) == 0u) {
        od_store_slot_t slot;
        if (!od_store_inventory_app_slot(index, &slot)) {
            return OD_ERR_STORE_IO;
        }
        if (slot.state != OD_SLOT_VALID || slot.digest != image->digest || image->fingerprint != 0u) {
            return OD_ERR_STORE_CONFLICT;
        }
        image->role = OD_STORE_DISPLAY_ORDINARY;
        request->passes = 1u;
        return 0u;
    }

    uint8_t detail[OD_STORE_INDEX_DETAIL_SIZE];
    if (!od_store_inventory_app_detail(index, detail) || detail[DETAIL_INDEX] != index) {
        return OD_ERR_STORE_IO;
    }
    const uint8_t role = detail[DETAIL_ROLE] & 3u;
    const uint8_t availability = detail[DETAIL_AVAILABILITY];
    const uint8_t passes = detail[DETAIL_PASSES];
    if (detail[DETAIL_STATE] != OD_SLOT_VALID || detail[DETAIL_HEAD] != index ||
        role > OD_STORE_DISPLAY_HEAD || passes == 0u || passes > OD_EPD_MAX_PASSES ||
        read32(detail + DETAIL_DIGEST) != image->digest ||
        read32(detail + DETAIL_FINGERPRINT) != image->fingerprint ||
        (role == OD_STORE_DISPLAY_ORDINARY && (image->fingerprint != 0u || passes != 1u))) {
        return OD_ERR_STORE_CONFLICT;
    }
    if (availability >= DETAIL_OUTSIDE_WINDOW && availability <= DETAIL_STAGING_SHORT) {
        return OD_ERR_STORE_UNAVAILABLE;
    }
    if (availability != DETAIL_ELIGIBLE &&
        (availability != DETAIL_READ_ONLY || role != OD_STORE_DISPLAY_ORDINARY)) {
        return OD_ERR_STORE_CONFLICT;
    }
    image->role = role;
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
    error = od_store_inventory_app_open(binding, snapshot->proof);
    if (error != 0u) {
        return error;
    }

    od_store_display_request_t request = {
        .image = { .ref = { binding->id, slot }, .proof = snapshot->proof,
                   .digest = digest, .fingerprint = fingerprint },
    };
    error = read_image(snapshot, &request);
    if (error == 0u) {
        error = od_store_display_app_check(&request.image);
    }
    if (error == 0u && reply_budget < DISPLAY_ACK_SIZE) {
        error = OD_ERR_STORE_MTU;
    }
    error = close_store(error, &request.image);
    if (error == 0u) {
        *out = request;
    }
    return error;
}

static void complete(void)
{
#if OD_CAP_ACTION
    od_action_slot_done(od_hal_uptime_ms());
#endif
}

void od_store_display_queue(const od_store_display_request_t *request)
{
    if (od_store_display_pending()) {
        complete();
    }
    s_pending = *request;
#if OD_CAP_SLIDESHOW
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

void od_store_display_invalidate(uint8_t store_id, uint64_t proof)
{
    if (proof == 0u) {
        return;
    }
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
}

static bool unchanged(const od_store_inventory_snapshot_t *snapshot,
                      const od_store_display_request_t *request)
{
    od_store_display_request_t current = *request;
    return read_image(snapshot, &current) == 0u && current.image.role == request->image.role &&
           current.passes == request->passes;
}

static void draw(const od_store_display_request_t *request)
{
    const od_store_display_identity_t *image = &request->image;
    const od_store_registry_t *registry = od_store_inventory_app_registry();
    const od_store_binding_t *binding = od_store_registry_find(registry, image->ref.store_id);
    od_store_inventory_snapshot_t snapshot = { 0 };
    bool prepared = false;
    bool drawn = false;
    uint8_t error = binding == NULL ? OD_ERR_STORE_STALE :
                    od_store_inventory_app_snapshot(binding, &snapshot);
    if (error == 0u) {
        error = check_store(&snapshot, image->proof);
    }
    if (error == 0u) {
        error = od_store_inventory_app_open(binding, image->proof);
    }
    if (error != 0u) {
        if (error == OD_ERR_STORE_STALE) {
            od_store_display_invalidate(image->ref.store_id, image->proof);
        }
        return;
    }

    if (s_active_invalidated || !unchanged(&snapshot, request) ||
        od_store_display_app_check(image) != 0u || s_active_invalidated) {
        goto cleanup;
    }
    prepared = true;
    if (!od_store_display_app_prepare(image) || s_active_invalidated ||
        !unchanged(&snapshot, request) || od_store_display_app_check(image) != 0u ||
        s_active_invalidated) {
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
    draw(&request);
    s_active = NULL;
    complete();
    return true;
}
#endif /* OD_CAP_STORE_DISPLAY */
