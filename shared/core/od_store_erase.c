#include "od_store_erase.h"

#if OD_CAP_STORE_ERASE
#include "od_store_adopt.h"
#if OD_CAP_STORE_WRITE
#include "od_store_write.h"
#endif
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#if OD_CAP_STORE_DISPLAY
#include "od_store_display.h"
#endif
#if OD_CAP_SLIDESHOW
#include "od_slideshow.h"
#endif
#if OD_STORE_SLIDESHOW
#include "od_slideshow_sources.h"
#endif

/* Indexed SLOT_DETAIL starts at the echoed index (byte 2 of 0x004E). */
enum {
    DETAIL_INDEX = 0u,
    DETAIL_STATE = 1u,
    DETAIL_ROLE = 2u,
    DETAIL_DIGEST = 8u,
    DETAIL_FINGERPRINT = 12u,
    ROLE_MASK = 3u,
    ROLE_MEMBER = 2u,
    ROLE_INVALID = 3u,
};

static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* The current metadata under the 13.3 projection: SLOT_DETAIL when the store exposes it,
 * otherwise the SLOT_LIST state with the ordinary VALID digest and K = 0. */
static uint8_t check_guard(const od_store_inventory_snapshot_t *snapshot, uint8_t slot,
                           const od_store_erase_guard_t *guard)
{
    uint8_t state, role = 0u;
    uint32_t digest, fingerprint = 0u;
    if ((snapshot->flags & OD_STORE_FLAG_SLOT_DETAIL) != 0u) {
        uint8_t detail[OD_STORE_INDEX_DETAIL_SIZE];
        if (!od_store_inventory_app_detail(slot, detail) || detail[DETAIL_INDEX] != slot) {
            return OD_ERR_STORE_IO;
        }
        state = detail[DETAIL_STATE];
        role = detail[DETAIL_ROLE] & ROLE_MASK;
        digest = read32(detail + DETAIL_DIGEST);
        fingerprint = read32(detail + DETAIL_FINGERPRINT);
    } else {
        od_store_slot_t current;
        if (!od_store_inventory_app_slot(slot, &current)) {
            return OD_ERR_STORE_IO;
        }
        state = current.state;
        digest = state == OD_SLOT_VALID ? current.digest :
                 state == OD_SLOT_WRITING ? UINT32_MAX : 0u;
    }
    if (role == ROLE_INVALID) {
        return OD_ERR_STORE_IO;
    }
    /* A FREE destination and a reserved continuation, by DETAIL role or LIST MEMBER state, are
     * never erased by index; a head erase releases its continuations. */
    if (state == OD_SLOT_FREE || state == OD_FLASH_SLOT_MEMBER || role == ROLE_MEMBER ||
        state != guard->state ||
        digest != guard->digest || fingerprint != guard->fingerprint) {
        return OD_ERR_STORE_CONFLICT;
    }
    return 0u;
}

/* Before the medium is touched, expire cursor, history, pending draws and glass evidence that
 * can name an affected slot of this store, and nothing else. */
static void invalidate(uint8_t store_id, uint64_t proof, uint8_t slot)
{
    const od_store_binding_t *legacy = od_store_registry_legacy(od_store_inventory_app_registry());
    const bool is_legacy = legacy != NULL && legacy->id == store_id;
#if OD_STORE_ORDERED_NAV
    (void)proof;
    if (!is_legacy) {
        od_store_display_invalidate_slot(store_id, 0u,
                                         slot == OD_STORE_ERASE_EVERY ? OD_SLIDESHOW_NONE : slot);
    } else if (slot == OD_STORE_ERASE_EVERY) {
        od_slideshow_sources_app_erase_legacy(store_id);
    } else {
        od_slideshow_slot_erased(slot);
    }
#else
#if OD_CAP_STORE_DISPLAY
    if (slot == OD_STORE_ERASE_EVERY) {
        od_store_display_invalidate(store_id, proof);
    } else {
        od_store_display_invalidate_slot(store_id, proof, slot);
    }
#else
    (void)proof;
#endif
    /* The legacy store's own navigation follows 0x0049 on that store. */
    if (is_legacy && slot == OD_STORE_ERASE_EVERY) {
#if OD_CAP_SLIDESHOW
        od_slideshow_reset();
#endif
#if OD_STORE_SLIDESHOW
        od_slideshow_sources_app_erase_legacy(store_id);
#endif
    } else if (is_legacy) {
#if OD_CAP_SLIDESHOW
        od_slideshow_slot_erased(slot);
#endif
    }
#endif
}

static uint8_t lease_error(const od_store_binding_t *binding, const od_store_erase_lease_t *lease)
{
    const od_store_evidence_t *evidence = &lease->evidence;
    const uint8_t backend = binding->kind == OD_STORE_KIND_SD ?
                            OD_STORE_BACKEND_SD : OD_STORE_BACKEND_RAW;
    if (evidence->id != binding->id || evidence->backend != backend ||
        (binding->length != 0u &&
         (evidence->start != binding->offset || evidence->length != binding->length))) {
        return OD_ERR_STORE_STALE;
    }
    if (lease->records == NULL) {
        return OD_ERR_STORE_IO;
    }
    const od_store_record_result_t load = od_store_records_load(lease->records);
    if (load != OD_STORE_RECORD_OK) {
        return load == OD_STORE_RECORD_RECOVERY ? OD_ERR_STORE_RECOVERY : OD_ERR_STORE_IO;
    }
    /* Durable adoption of this exact incarnation; an unadopted medium is FORBIDDEN. */
    return od_store_mutation_guard(lease->records, evidence, lease->nonce);
}

uint8_t od_store_erase_qualified(const od_store_binding_t *binding,
                                 const od_store_inventory_snapshot_t *snapshot, uint8_t slot,
                                 const od_store_erase_guard_t *guard, bool reply_fits)
{
#if OD_CAP_STORE_WRITE
    /* A store an upload is bound to is busy whatever the target's open would say. */
    if (od_store_write_bound_to(binding->id)) {
        return OD_ERR_STORE_BUSY;
    }
#endif
    od_store_erase_lease_t lease = { 0 };
    uint8_t error = od_store_erase_app_open(binding, snapshot->proof, &lease);
    if (error != 0u) {
        return error;
    }
    error = lease_error(binding, &lease);
    if (error == 0u && slot != OD_STORE_ERASE_EVERY) {
        error = slot >= snapshot->slot_count ? OD_ERR_STORE_CONFLICT :
                check_guard(snapshot, slot, guard);
    }
    if (error == 0u) {
        /* Protections are decided while every draw, glass and navigation entry is intact. */
        error = od_store_erase_app_check(binding, slot);
    }
    if (error == 0u && !reply_fits) {
        error = OD_ERR_STORE_MTU;
    }
    if (error == 0u) {
        invalidate(binding->id, snapshot->proof, slot);
        error = slot == OD_STORE_ERASE_EVERY ? od_store_erase_app_all(binding) :
                od_store_erase_app_slot(binding, slot);
    }

    const uint8_t finish_error = od_store_erase_app_finish(binding);
    if (finish_error == OD_ERR_STORE_STALE || error == 0u) {
        error = finish_error;
    }
    return error;
}
#endif /* OD_CAP_STORE_ERASE */
