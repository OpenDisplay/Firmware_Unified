/* Image-slot commands over BLE. */
#include "od_cmd_app.h"
#include "od_flash_app.h"
#include "od_log.h"
#include "od_reply.h"
#include "od_slideshow.h"
#include "od_slideshow_sources.h"
#include "od_store.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#if OD_CAP_STORE_WRITE
#include "od_store_write.h"
#endif
#if OD_STORE_LEGACY_OWNER
#include "od_sec2.h"
#include "od_store_mark.h"
#endif
#if defined(OD_IMGSTORE_GROUPS) && OD_IMGSTORE_GROUPS
#include "od_named_store.h"
#include "od_named_store_diag.h"
#include "od_xfer.h"
#endif

enum {
    /* LTO can put the LIST reply on every dispatch path. BG22 mounts at most eight slots. */
    LIST_MAX_RECORDS = OD_STORE_SLOT_MAX < OD_FLASH_MAX_SLOTS ? OD_STORE_SLOT_MAX : OD_FLASH_MAX_SLOTS,
    LIST_HEADER_SIZE = 3u,
    SLOT_RECORD_SIZE = sizeof(struct FlashSlotRecord),
};

_Static_assert(SLOT_RECORD_SIZE == 6u, "LIST record wire size");

#if OD_IMGSTORE_GROUPS
int od_cmd_flash_take_arm(const od_reply_t *owner) { return od_named_take_ordinary_arm(owner); }
void od_cmd_flash_clear_arm(const od_reply_t *owner) { od_named_clear_arm(owner); }
void od_cmd_flash_invalidate_arms(void) { od_named_invalidate_arms(); }
void od_cmd_flash_drop_closed_ble_arm(uint32_t live_tag) { od_named_drop_closed_ble_arm(live_tag); }
#else
/* Store targets admit one live connection. Keep its generation and origin with the arm. */
static uint32_t s_arm_tag;
static uint8_t s_arm_origin;
static uint8_t s_arm_slot = 0xFFu;

enum { ARM_INVALID = 0xFEu, ARM_NONE = 0xFFu };

int od_cmd_flash_take_arm(const od_reply_t *owner)
{
    if (s_arm_slot == ARM_NONE || owner->tag != s_arm_tag || owner->origin != s_arm_origin) {
        return OD_FLASH_ARM_NONE;
    }
    const uint8_t slot = s_arm_slot;
    s_arm_slot = ARM_NONE;
    return slot == ARM_INVALID ? OD_FLASH_ARM_INVALID : slot;
}

void od_cmd_flash_clear_arm(const od_reply_t *owner)
{
    (void)od_cmd_flash_take_arm(owner);
}

void od_cmd_flash_invalidate_arms(void)
{
    if (s_arm_slot != ARM_NONE) {
        s_arm_slot = ARM_INVALID;
    }
}

void od_cmd_flash_drop_closed_ble_arm(uint32_t live_tag)
{
    if (s_arm_origin == OD_ORIGIN_BLE && s_arm_tag != live_tag) {
        s_arm_slot = ARM_NONE;
    }
}

#if OD_CAP_STORE_WRITE
bool od_cmd_flash_has_arm(const od_reply_t *owner)
{
    return s_arm_slot != ARM_NONE && owner->tag == s_arm_tag && owner->origin == s_arm_origin;
}
#endif
#endif

static od_cmd_result_t nack(const od_cmd_ctx_t *ctx, uint16_t op)
{
    const uint8_t r[2] = { RESP_NACK, (uint8_t)op };

    (void)od_reply(ctx->r, &ctx->rp, r, sizeof r);
    return OD_CMD_NACK;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

#if OD_IMGSTORE_GROUPS
enum {
    DETAIL_ELIGIBLE = 0u,
    DETAIL_ABSENT = 1u,
    DETAIL_INCOMPATIBLE = 2u,
    DETAIL_OUTSIDE_WINDOW = 3u,
    DETAIL_TEMPERATURE_UNKNOWN = 4u,
    DETAIL_BINDING_PENDING = 5u,
    DETAIL_STAGING_SHORT = 6u,
    DETAIL_READ_ONLY = 8u,
    DIAGNOSTIC_READ_ONLY = 1u,
    TEMPERATURE_SENTINEL = 0x7Fu,
};

static bool slot_access_busy(void)
{
    return od_store_storing() || od_named_app_busy();
}

static bool read_index(const od_named_store_snapshot_t *snapshot, uint8_t index,
                       od_store_slot_t *slot, uint8_t *detail)
{
    od_imgstore_group_kind_t kind;
    od_imgstore_group_t group;
    od_named_group_evidence_t evidence = { 0 };
    uint8_t role = 0u;
    uint8_t availability = DETAIL_ABSENT;
    int32_t low = TEMPERATURE_SENTINEL, high = TEMPERATURE_SENTINEL;
    const bool read_only = snapshot->reason == DIAGNOSTIC_READ_ONLY;

    if (snapshot->info.backend != 0u) {
        return detail == NULL && od_store_slot(index, slot);
    }
    if (!od_imgstore_slot_inspect(index, slot, &kind, &group)) {
        return false;
    }
    if (kind == OD_IMGSTORE_GROUP_ORDINARY) {
        if (slot->state == OD_SLOT_VALID) {
            availability = DETAIL_ELIGIBLE;
        }
    } else if (read_only || !snapshot->indexed) {
        slot->state = OD_SLOT_BAD;
        slot->digest = 0u;
    } else if (kind == OD_IMGSTORE_GROUP_HEAD || kind == OD_IMGSTORE_GROUP_MEMBER) {
        if (kind == OD_IMGSTORE_GROUP_MEMBER && detail == NULL) {
            return true;
        }
        if (!od_named_app_group_evidence(&group, &evidence) ||
            (unsigned)evidence.match > OD_NAMED_GROUP_MATCH) {
            return false;
        }
        role = kind == OD_IMGSTORE_GROUP_HEAD ? 1u : 2u;
        if (evidence.match == OD_NAMED_GROUP_NO_POSSIBLE_MATCH) {
            availability = DETAIL_INCOMPATIBLE;
        } else if (evidence.payload_failed) {
            availability = DETAIL_ABSENT;
        } else if (evidence.match == OD_NAMED_GROUP_BOUND_MISMATCH) {
            availability = DETAIL_INCOMPATIBLE;
        } else if (evidence.match == OD_NAMED_GROUP_PENDING) {
            availability = DETAIL_BINDING_PENDING;
        } else {
            availability = DETAIL_ELIGIBLE;
            if (evidence.restricted) {
                low = (int32_t)evidence.glass_min + evidence.error_high;
                high = (int32_t)evidence.glass_max - evidence.error_low;
                if (low < INT8_MIN) low = INT8_MIN;
                if (high > INT8_MAX - 1) high = INT8_MAX - 1;
                if (low > high) {
                    availability = DETAIL_INCOMPATIBLE;
                    low = high = TEMPERATURE_SENTINEL;
                }
            }
        }
        if (kind == OD_IMGSTORE_GROUP_HEAD) {
            const bool valid = availability != DETAIL_ABSENT && availability != DETAIL_INCOMPATIBLE;
            slot->state = valid ? OD_SLOT_VALID : OD_SLOT_BAD;
            slot->digest = valid ? group.digest : 0u;
        }
    }
    if (detail == NULL) {
        return true;
    }
    od_named_temperature_t temperature = od_named_app_sample_temperature();
    if (temperature.source > 2u) {
        return false;
    }
    if (temperature.source == 0u && temperature.celsius == TEMPERATURE_SENTINEL) {
        temperature.source = 1u;
    }
    if (read_only) {
        availability = DETAIL_READ_ONLY;
    } else if (role != 0u && availability == DETAIL_ELIGIBLE) {
        if (evidence.restricted && temperature.source != 0u) {
            availability = DETAIL_TEMPERATURE_UNKNOWN;
        } else if (evidence.restricted && (temperature.celsius < low || temperature.celsius > high)) {
            availability = DETAIL_OUTSIDE_WINDOW;
        } else if (!od_named_app_group_staging(&group)) {
            availability = DETAIL_STAGING_SHORT;
        }
    }
    detail[3] = slot->state;
    detail[4] = (uint8_t)(role | (temperature.source << 6));
    detail[5] = index;
    detail[9] = availability;
    if (role != 0u) {
        detail[5] = group.head;
        detail[6] = group.mode;
        detail[7] = group.passes;
        detail[8] = group.scheme;
        put32(&detail[10], group.digest);
        put32(&detail[14], group.key);
    } else if (slot->state == OD_SLOT_VALID) {
        detail[7] = 1u;
        detail[8] = slot->colour_scheme;
        put32(&detail[10], slot->digest);
    }
    detail[18] = (uint8_t)low;
    detail[19] = (uint8_t)high;
    return true;
}
#endif

/* The removable store samples geometry on the same mount as the command's I/O. */
#if OD_STORE_REPORT_BACKEND
#define status_wake() od_flash_store_wake()
#define status_sleep() od_flash_store_sleep()
#else
#define status_wake() ((void)0)
#define status_sleep() ((void)0)
#endif

od_cmd_result_t od_cmd_app_flash_info(const od_cmd_ctx_t *ctx, od_span_t body)
{
#if OD_IMGSTORE_GROUPS
    od_named_store_snapshot_t snapshot = { 0 };
    /* INFO always ACKs. Until the next snapshot is published, the store is inaccessible. */
    const bool ready = od_named_app_store_snapshot(&snapshot);
    const od_store_info_t *st = ready ? &snapshot.info : &(const od_store_info_t){ 0 };
#else
    const od_store_info_t *st = od_store_status();
#endif
    uint16_t len = 2u + sizeof(struct FlashInfoResponse);
#if OD_STORE_REPORT_BACKEND
    uint8_t r[2u + sizeof(struct FlashInfoResponse) + 1u] = { RESP_ACK, (uint8_t)CMD_FLASH_INFO };
#else
    uint8_t r[2u + sizeof(struct FlashInfoResponse)] = { RESP_ACK, (uint8_t)CMD_FLASH_INFO };
#endif

    (void)body;
    if (st->mounted) {
        r[2] = 1u;
        r[3] = st->slot_count;
        put32(&r[4], st->slot_stride);
        put32(&r[8], st->capacity);
    }
#if OD_STORE_REPORT_BACKEND
    if (st->backend != 0u) {
        r[len++] = st->backend;
    }
#endif
    return od_reply(ctx->r, &ctx->rp, r, len) == OD_TXQ_OK ? OD_CMD_OK : OD_CMD_NACK;
}

od_cmd_result_t od_cmd_app_flash_list(const od_cmd_ctx_t *ctx, od_span_t body)
{
#if OD_IMGSTORE_GROUPS
    od_named_store_snapshot_t snapshot;
    if (slot_access_busy() || !od_named_app_store_snapshot(&snapshot)) {
        return nack(ctx, CMD_FLASH_LIST);
    }
    const od_store_info_t *st = &snapshot.info;
    if (!st->mounted) {
        return nack(ctx, CMD_FLASH_LIST);
    }
#else
    status_wake();
    const od_store_info_t *st = od_store_status();
    if (!st->mounted || od_store_storing()) {
        status_sleep();
        return nack(ctx, CMD_FLASH_LIST);
    }
#endif
    uint8_t r[LIST_HEADER_SIZE + (LIST_MAX_RECORDS * SLOT_RECORD_SIZE)];
    uint8_t n = 0u;
    const unsigned start = body.n != 0u ? body.p[0] : 0u;

    r[0] = RESP_ACK;
    r[1] = (uint8_t)CMD_FLASH_LIST;
#if OD_IMGSTORE_GROUPS || !OD_STORE_REPORT_BACKEND
    od_flash_store_wake();
#endif
    for (unsigned i = start; i < st->slot_count && n < LIST_MAX_RECORDS; i++) {
        od_store_slot_t s;
        uint8_t *e = &r[LIST_HEADER_SIZE + n * SLOT_RECORD_SIZE];

#if OD_IMGSTORE_GROUPS
        if (!read_index(&snapshot, (uint8_t)i, &s, NULL)) {
#else
        if (!od_store_slot((uint8_t)i, &s)) {
#endif
            break;
        }
        e[0] = (uint8_t)i;
        e[1] = s.state;
        put32(&e[2], s.digest);
        n++;
    }
    od_flash_store_sleep();
    r[2] = n;
    return od_reply(ctx->r, &ctx->rp, r, (uint16_t)(LIST_HEADER_SIZE + n * SLOT_RECORD_SIZE)) == OD_TXQ_OK
               ? OD_CMD_OK : OD_CMD_NACK;
}

#if OD_CAP_STORE_WRITE
/* A qualified upload holds its store whether or not the adapter reports it as storing. */
static bool legacy_store_uploading(void)
{
    const od_store_binding_t *legacy = od_store_registry_legacy(od_store_inventory_app_registry());
    return legacy != NULL && od_store_write_bound_to(legacy->id);
}
#endif

static od_cmd_result_t ack_slot(const od_cmd_ctx_t *ctx, uint16_t op, uint8_t slot)
{
    const uint8_t r[] = { RESP_ACK, (uint8_t)op, slot };

    return od_reply(ctx->r, &ctx->rp, r, sizeof r) == OD_TXQ_OK ? OD_CMD_OK : OD_CMD_NACK;
}

#if OD_STORE_LEGACY_OWNER
bool od_cmd_flash_owner_allows(od_legacy_mark_t mark, bool from_owner)
{
    return mark == OD_LEGACY_MARK_UNADOPTED ||
           ((mark == OD_LEGACY_MARK_ADOPTED || mark == OD_LEGACY_MARK_UNREADABLE) &&
            (od_sec2_state() == OD_SEC2_UNCLAIMED ||
             (od_sec2_state() == OD_SEC2_CLAIMED && from_owner)));
}

/* RESP_AUTH_REQUIRED in the slot-ACK shape: [00][cmd_lo][FE]. */
static od_cmd_result_t owner_refuse(const od_cmd_ctx_t *ctx, uint16_t op)
{
    return ack_slot(ctx, op, RESP_AUTH_REQUIRED);
}
#endif

od_cmd_result_t od_cmd_app_flash_erase(const od_cmd_ctx_t *ctx, od_span_t body)
{
#if OD_IMGSTORE_GROUPS
    od_named_store_snapshot_t snapshot;
    if (slot_access_busy() || !od_named_app_store_snapshot(&snapshot) ||
        snapshot.reason == DIAGNOSTIC_READ_ONLY) {
        return nack(ctx, CMD_FLASH_ERASE);
    }
    const od_store_info_t *st = &snapshot.info;
#else
    status_wake();
    const od_store_info_t *st = od_store_status();
#endif
    bool ok;

    const bool eligible = od_span_valid(body) && body.n >= 1u && st->mounted &&
#if !OD_IMGSTORE_GROUPS
                          !od_store_storing() &&
#endif
#if OD_CAP_STORE_WRITE
                          !legacy_store_uploading() &&
#endif
                          (body.p[0] == FLASH_ERASE_ALL || body.p[0] < st->slot_count);
#if OD_STORE_LEGACY_OWNER
    if (st->mounted) {
        const od_legacy_mark_t mark = od_store_adopt_app_legacy_mark(eligible);

        if (mark == OD_LEGACY_MARK_UNPROVEN) {
            status_sleep();
            return nack(ctx, CMD_FLASH_ERASE);
        }
        if (!od_cmd_flash_owner_allows(mark, od_cmd_from_owner(ctx))) {
            status_sleep();
            return owner_refuse(ctx, CMD_FLASH_ERASE);
        }
    }
#endif
    if (!eligible) {
#if !OD_IMGSTORE_GROUPS
        status_sleep();
#endif
        return nack(ctx, CMD_FLASH_ERASE);
    }
#if OD_IMGSTORE_GROUPS || !OD_STORE_REPORT_BACKEND
    od_flash_store_wake();
#endif
    if (body.p[0] == FLASH_ERASE_ALL) {
#if OD_CAP_SLIDESHOW && !OD_STORE_ORDERED_NAV
        od_slideshow_reset();
#endif
#if OD_STORE_SLIDESHOW
        /* A submitted erase can change slots even if the backend reports failure. */
        const od_store_binding_t *legacy = od_store_registry_legacy(od_store_inventory_app_registry());
        if (legacy != NULL) {
            od_slideshow_sources_app_erase_legacy(legacy->id);
        }
#if OD_STORE_ORDERED_NAV
        else {
            od_slideshow_sources_app_erase_legacy(OD_STORE_ID_NONE);
        }
#endif
#endif
        ok = od_store_erase_all();
    } else {
#if OD_CAP_SLIDESHOW
        od_slideshow_slot_erased(body.p[0]);
#endif
        ok = od_store_erase(body.p[0]);
    }
    od_flash_store_sleep();
    return ok ? ack_slot(ctx, CMD_FLASH_ERASE, body.p[0]) : nack(ctx, CMD_FLASH_ERASE);
}

od_cmd_result_t od_cmd_app_flash_preload(const od_cmd_ctx_t *ctx, od_span_t body)
{
    if (!od_span_valid(body) || body.n != 1u) {
        return nack(ctx, CMD_FLASH_PRELOAD);
    }
    if (body.p[0] == 0xFFu) {
        const uint8_t r[] = { RESP_ACK, RESP_FLASH_PRELOAD };

        od_cmd_flash_clear_arm(&ctx->rp);
        return od_reply(ctx->r, &ctx->rp, r, sizeof r) == OD_TXQ_OK ? OD_CMD_OK : OD_CMD_NACK;
    }
#if OD_STORE_LEGACY_OWNER
    status_wake();
#endif
#if !OD_IMGSTORE_GROUPS || OD_STORE_LEGACY_OWNER
    const od_store_info_t *st = od_store_status();
#endif
#if OD_STORE_LEGACY_OWNER
    const od_legacy_mark_t mark = st->mounted ? od_store_adopt_app_legacy_mark(false)
                                              : OD_LEGACY_MARK_UNPROVEN;
    status_sleep();
    if (mark == OD_LEGACY_MARK_UNPROVEN) {
        return nack(ctx, CMD_FLASH_PRELOAD);
    }
    if (!od_cmd_flash_owner_allows(mark, od_cmd_from_owner(ctx))) {
        return owner_refuse(ctx, CMD_FLASH_PRELOAD);
    }
#endif
#if OD_IMGSTORE_GROUPS
    if (!od_named_arm_ordinary(&ctx->rp, body.p[0])) {
        return nack(ctx, CMD_FLASH_PRELOAD);
    }
#else
    if (!st->mounted || body.p[0] >= st->slot_count) {
        return nack(ctx, CMD_FLASH_PRELOAD);
    }
    s_arm_tag = ctx->rp.tag;
    s_arm_origin = (uint8_t)ctx->rp.origin;
    s_arm_slot = body.p[0];
    od_log_info("flash: next upload -> slot %u (not displayed)", (unsigned)s_arm_slot);
#endif
    return ack_slot(ctx, CMD_FLASH_PRELOAD, body.p[0]);
}

od_cmd_result_t od_cmd_app_flash_display(const od_cmd_ctx_t *ctx, od_span_t body)
{
    OD_SLIDE(host());
#if OD_IMGSTORE_GROUPS
    od_named_store_snapshot_t snapshot;
    if (!od_named_app_store_snapshot(&snapshot)) {
        OD_SLIDE(queue(false));
        return nack(ctx, CMD_FLASH_DISPLAY);
    }
    const od_store_info_t *st = &snapshot.info;
#endif
    status_wake();
#if !OD_IMGSTORE_GROUPS
    const od_store_info_t *st = od_store_status();
#endif

    if (!od_span_valid(body) || body.n < 1u || !st->mounted || body.p[0] >= st->slot_count ||
        !od_display_from_slot_arm(body.p[0])) {
        status_sleep();
        OD_SLIDE(queue(false));
        return nack(ctx, CMD_FLASH_DISPLAY);
    }
    status_sleep();
#if OD_CAP_SLIDESHOW
    od_slideshow_note_slot(body.p[0]);
#endif
    OD_SLIDE(queue(true));
    /* Acknowledged before the refresh, which outlasts the host's command timeout. */
    return ack_slot(ctx, CMD_FLASH_DISPLAY, body.p[0]);
}
