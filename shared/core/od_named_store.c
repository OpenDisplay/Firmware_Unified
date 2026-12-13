#include "od_named_store.h"

#if OD_IMGSTORE_GROUPS
#include "od_config_store.h"
#include "od_flash_app.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_xfer.h"

#include <string.h>

enum {
    PRELOAD_BINDING_PENDING = 0x01u,
    PRELOAD_BINDING_FAILED = 0x02u,
    PRELOAD_MODE = 0x03u,
    PRELOAD_DESTINATION = 0x04u,
    PRELOAD_BUSY = 0x05u,
    PRELOAD_RESOURCES = 0x06u,
    PRELOAD_BACKEND = 0x07u,
    PRELOAD_RESTART = 0x01u,
};

enum {
    MARKED_HEADER = 5u,
    MARKED_PLAIN = MARKED_HEADER + sizeof(uint32_t),
    MARKED_COMPRESSED = MARKED_PLAIN + sizeof(uint32_t),
};

typedef struct {
    uint32_t tag;
    uint32_t generation;
    uint32_t key;
    uint8_t sid[16];
    uint8_t head;
    uint8_t mode;
    uint8_t passes;
    bool present;
    bool invalid;
    bool protected;
} store_arm_t;

/* Each origin has one live generation. A stale generation never matches its successor. */
static store_arm_t s_arms[OD_ORIGIN_LAN_TLS + 1u];

static store_arm_t *arm_for_origin(od_origin_t origin)
{
    return (unsigned)origin < sizeof s_arms / sizeof s_arms[0] ? &s_arms[origin] : NULL;
}

static store_arm_t *owner_arm(const od_reply_t *owner)
{
    store_arm_t *arm = arm_for_origin(owner->origin);
    return arm != NULL && arm->present && arm->tag == owner->tag ? arm : NULL;
}

bool od_named_has_arm(const od_reply_t *owner)
{
    const store_arm_t *arm = owner_arm(owner);
    return arm != NULL && arm->mode != 0u;
}

int od_named_take_ordinary_arm(const od_reply_t *owner)
{
    store_arm_t *arm = owner_arm(owner);

    if (arm == NULL || arm->mode != 0u) {
        return OD_FLASH_ARM_NONE;
    }
    const int result = arm->invalid ? OD_FLASH_ARM_INVALID : arm->head;
    arm->present = false;
    return result;
}

void od_named_clear_arm(const od_reply_t *owner)
{
    store_arm_t *arm = owner_arm(owner);

    if (arm != NULL) {
        arm->present = false;
    }
}

void od_named_invalidate_arms(void)
{
    for (size_t i = 0; i < sizeof s_arms / sizeof s_arms[0]; ++i) {
        s_arms[i].invalid = true;
    }
}

void od_named_drop_closed_ble_arm(uint32_t live_tag)
{
    if (s_arms[OD_ORIGIN_BLE].tag != live_tag) {
        s_arms[OD_ORIGIN_BLE].present = false;
    }
}

bool od_named_allows_ordinary(uint8_t slot)
{
    bool ok = false;

    if (od_store_storing() || od_xfer_named_busy()) {
        return false;
    }
    od_flash_store_wake();
    const od_store_info_t *info = od_store_status();

    if (info->mounted && slot < info->slot_count && od_named_app_writable(false)) {
        if (info->backend == OD_FLASH_BACKEND_SD_CARD) {
            /* The card backend owns its ordinary protection and mount policy. */
            od_store_slot_t observed;
            ok = od_store_slot(slot, &observed) && observed.state != OD_FLASH_SLOT_MEMBER;
        } else {
            ok = od_imgstore_group_allows_ordinary(slot);
        }
    }
    od_flash_store_sleep();
    return ok;
}

static od_cmd_result_t reply(const od_cmd_ctx_t *ctx, od_span_t bytes)
{
    return od_reply(ctx->r, &ctx->rp, bytes.p, (uint16_t)bytes.n) == OD_TXQ_OK
         ? OD_CMD_OK : OD_CMD_NACK;
}

static od_cmd_result_t preload_refuse(const od_cmd_ctx_t *ctx, uint8_t head, uint8_t mode,
                                       uint8_t reason)
{
    const uint8_t response[] = { RESP_NACK, RESP_FLASH_PRELOAD, head, mode, reason };

    (void)reply(ctx, od_span_make(response, reason == 0u ? 2u : sizeof response));
    return OD_CMD_NACK;
}

static od_cmd_result_t start_refuse(const od_cmd_ctx_t *ctx, uint8_t mode, uint8_t error)
{
    const uint8_t response[] = { RESP_NACK, RESP_DRIVE_WRITE_START, error, mode };

    (void)reply(ctx, od_span_make(response, sizeof response));
    return OD_CMD_NACK;
}

static bool busy(void)
{
    return od_xfer_active() || od_xfer_named_busy() || od_store_storing() || od_named_app_busy();
}

static bool raw_writable(void)
{
    const od_store_info_t *info = od_store_status();

    return info->mounted && info->backend != OD_FLASH_BACKEND_SD_CARD && od_named_app_writable(true);
}

static bool snapshot(const od_cmd_ctx_t *ctx, uint8_t sid[16])
{
    uint32_t now_ms;
    uint32_t remaining_ms;

    return !ctx->was_protected || (ctx->rp.origin == OD_ORIGIN_BLE &&
           od_sec2_session_snapshot(&ctx->rp, sid, &now_ms, &remaining_ms));
}

static bool session_matches(const od_cmd_ctx_t *ctx, const store_arm_t *arm)
{
    uint8_t sid[16] = {0};

    return ctx->was_protected == arm->protected && snapshot(ctx, sid) &&
           memcmp(arm->sid, sid, sizeof sid) == 0;
}

static od_named_mode_status_t inspect_mode(uint8_t head, uint8_t mode, od_epd_cfg_view_t view,
                                           uint32_t generation, od_named_mode_t *out)
{
    *out = (od_named_mode_t){0};
    const od_named_mode_status_t status = od_named_app_mode(mode, view, generation, out);

    if (od_config_store_generation() != generation) {
        return OD_NAMED_MODE_IO;
    }
    if (status != OD_NAMED_MODE_OK) {
        return status;
    }
    od_imgstore_group_t *group = &out->group;

    if (group->passes < 2u || group->passes > OD_IMGSTORE_GROUP_MAX_PASSES ||
        group->width == 0u || group->height == 0u || group->frame_bytes == 0u ||
        group->frame_bytes > UINT32_MAX / group->passes) {
        return OD_NAMED_MODE_UNSUPPORTED;
    }
    group->head = head;
    group->mode = mode;
    group->digest = 0u;
    return OD_NAMED_MODE_OK;
}

static uint8_t preload_check(uint8_t head, uint8_t mode, bool restart, uint32_t generation,
                             od_named_mode_t *out, bool *needs_binding)
{
    const od_epd_cfg_view_t views[] = { OD_EPD_CFG_VIEW_DEFAULT, OD_EPD_CFG_VIEW_ALTERNATE };
    od_named_mode_t candidates[2];
    bool possible[2] = {false, false};
    bool any_mode = false;
    bool any_destination = false;
    bool any_fit = false;

    if (!raw_writable() || (generation & 1u) != 0u) {
        return PRELOAD_BACKEND;
    }
    const od_epd_cfg_view_t view = od_named_app_view();
    for (size_t i = 0; i < sizeof views / sizeof views[0]; ++i) {
        if (view != OD_EPD_CFG_VIEW_UNRESOLVED && view != views[i]) {
            continue;
        }
        const od_named_mode_status_t status = inspect_mode(head, mode, views[i], generation,
                                                           &candidates[i]);
        if (status == OD_NAMED_MODE_IO) {
            return PRELOAD_BACKEND;
        }
        possible[i] = status == OD_NAMED_MODE_OK;
        any_mode = any_mode || possible[i];
    }
    if (!any_mode) {
        return PRELOAD_MODE;
    }
    if (restart) {
        return PRELOAD_DESTINATION;
    }
    for (size_t i = 0; i < sizeof views / sizeof views[0]; ++i) {
        if (!possible[i]) {
            continue;
        }
        const od_imgstore_group_dest_t dest =
            od_imgstore_group_destination(head, candidates[i].group.passes);
        if (dest == OD_IMGSTORE_GROUP_DEST_IO) {
            return PRELOAD_BACKEND;
        }
        possible[i] = dest == OD_IMGSTORE_GROUP_DEST_AVAILABLE;
        any_destination = any_destination || possible[i];
    }
    if (!any_destination) {
        return PRELOAD_DESTINATION;
    }
    const uint32_t capacity = od_imgstore_group_frame_capacity();
    for (size_t i = 0; i < sizeof views / sizeof views[0]; ++i) {
        if (possible[i] && candidates[i].group.frame_bytes <= capacity &&
            od_named_app_fits(&candidates[i].group, false)) {
            *out = candidates[i];
            any_fit = true;
        }
    }
    if (!any_fit) {
        return PRELOAD_RESOURCES;
    }
    if (od_config_store_generation() != generation) {
        return PRELOAD_BACKEND;
    }
    *needs_binding = view == OD_EPD_CFG_VIEW_UNRESOLVED;
    return 0u;
}

od_cmd_result_t od_named_preload(const od_cmd_ctx_t *ctx, od_span_t body)
{
    store_arm_t *arm = arm_for_origin(ctx->rp.origin);
    store_arm_t next = { .tag = ctx->rp.tag, .present = true };
    uint8_t response[] = { RESP_ACK, RESP_FLASH_PRELOAD, 0, 0, 0 };

    if (!od_span_has(body, 1u) || body.n > 3u || arm == NULL) {
        return preload_refuse(ctx, 0, 0, 0);
    }
    const uint8_t head = body.p[0];
    if (body.n == 1u) {
        if (head == 0xFFu) {
            od_named_clear_arm(&ctx->rp);
            return reply(ctx, od_span_make(response, 2u));
        }
        if (!od_named_allows_ordinary(head)) {
            return preload_refuse(ctx, 0, 0, 0);
        }
        next.head = head;
        *arm = next;
        response[2] = head;
        return reply(ctx, od_span_make(response, 3u));
    }
    const uint8_t mode = body.p[1];
    const bool restart = body.n == 3u;
    if (head == 0xFFu || mode == 0u || (restart && body.p[2] != PRELOAD_RESTART)) {
        return preload_refuse(ctx, 0, 0, 0);
    }
    if (busy()) {
        return preload_refuse(ctx, head, mode, PRELOAD_BUSY);
    }
    if (ctx->was_protected && ctx->rp.origin != OD_ORIGIN_BLE) {
        return preload_refuse(ctx, head, mode, PRELOAD_BACKEND);
    }

    od_named_mode_t selected;
    bool needs_binding = false;
    const uint32_t generation = od_config_store_generation();

    od_flash_store_wake();
    uint8_t reason = preload_check(head, mode, restart, generation, &selected, &needs_binding);
    od_flash_store_sleep();

    if (reason == 0u && needs_binding) {
        reason = od_named_app_request_binding(&ctx->rp, generation);
        if (reason != PRELOAD_BINDING_PENDING && reason != PRELOAD_BINDING_FAILED) {
            reason = PRELOAD_BUSY;
        }
    }
    if (reason != 0u) {
        return preload_refuse(ctx, head, mode, reason);
    }
    if (!snapshot(ctx, next.sid)) {
        return preload_refuse(ctx, head, mode, PRELOAD_BACKEND);
    }
    next.protected = ctx->was_protected;
    next.head = head;
    next.mode = mode;
    next.passes = selected.group.passes;
    next.key = selected.group.key;
    next.generation = generation;
    *arm = next;
    response[2] = head;
    response[3] = mode;
    response[4] = next.passes;
    return reply(ctx, od_span_make(response, sizeof response));
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint8_t start_check(const store_arm_t *arm, bool compressed, uint32_t declared,
                           uint32_t expected_digest, od_imgstore_group_t *out)
{
    if (!raw_writable()) {
        return OD_ERR_DRIVE_STORE_REFUSED;
    }
    const od_epd_cfg_view_t view = od_named_app_view();
    od_named_mode_t current;

    if (view == OD_EPD_CFG_VIEW_UNRESOLVED || od_config_store_generation() != arm->generation) {
        return OD_ERR_DRIVE_STORE_REFUSED;
    }
    switch (inspect_mode(arm->head, arm->mode, view, arm->generation, &current)) {
        case OD_NAMED_MODE_OK: break;
        case OD_NAMED_MODE_IO: return OD_ERR_DRIVE_NO_CONFIG;
        case OD_NAMED_MODE_ABSENT: return OD_ERR_DRIVE_BAD_MODE;
        case OD_NAMED_MODE_SEQUENCE: return OD_ERR_DRIVE_SEQ_UNSUPPORTED;
        default: return OD_ERR_DRIVE_UNSUPPORTED;
    }
    const od_imgstore_group_t *g = &current.group;
    if (g->passes != arm->passes || (compressed && declared != g->frame_bytes * g->passes)) {
        return OD_ERR_DRIVE_BAD_SIZE;
    }
    if (compressed && !current.compression) {
        return OD_ERR_DRIVE_UNSUPPORTED;
    }
    if (g->key != arm->key ||
        od_imgstore_group_destination(arm->head, g->passes) != OD_IMGSTORE_GROUP_DEST_AVAILABLE ||
        g->frame_bytes > od_imgstore_group_frame_capacity() ||
        !od_named_app_fits(g, compressed) ||
        od_config_store_generation() != arm->generation) {
        return OD_ERR_DRIVE_STORE_REFUSED;
    }
    *out = *g;
    out->digest = expected_digest;
    return 0u;
}

od_cmd_result_t od_named_start(const od_cmd_ctx_t *ctx, od_span_t body)
{
    if (!od_span_has(body, 4u)) {
        return start_refuse(ctx, od_span_has(body, 1u) ? body.p[0] : 0u, OD_ERR_DRIVE_BAD_ARGS);
    }
    const uint8_t mode = body.p[0];
    const uint8_t head = body.p[3];
    store_arm_t *arm = owner_arm(&ctx->rp);

    if (arm == NULL || arm->mode == 0u || arm->mode != mode || arm->head != head) {
        return start_refuse(ctx, mode, OD_ERR_DRIVE_STORE_REFUSED);
    }
    const store_arm_t matched = *arm;
    arm->present = false;
    if (matched.invalid || !session_matches(ctx, &matched)) {
        return start_refuse(ctx, mode, OD_ERR_DRIVE_STORE_REFUSED);
    }
    const uint8_t flags = body.p[2];
    const bool compressed = (flags & DRIVE_WRITE_FLAG_COMPRESSED) != 0u;

    if (flags != (DRIVE_WRITE_FLAG_STORE_ONLY |
                  (compressed ? DRIVE_WRITE_FLAG_COMPRESSED : 0u)) ||
        body.p[1] != 0u || body.n != (compressed ? MARKED_COMPRESSED : MARKED_PLAIN)) {
        return start_refuse(ctx, mode, OD_ERR_DRIVE_BAD_ARGS);
    }
    if (body.p[4] != matched.passes) {
        return start_refuse(ctx, mode, OD_ERR_DRIVE_BAD_SIZE);
    }
    if (busy()) {
        return start_refuse(ctx, mode, OD_ERR_DRIVE_PANEL_BUSY);
    }

    od_imgstore_group_t group;
    const uint32_t declared = compressed ? get32(body.p + MARKED_HEADER) : 0u;
    const uint32_t digest = get32(body.p + (compressed ? MARKED_PLAIN : MARKED_HEADER));

    od_flash_store_wake();
    const uint8_t error = start_check(&matched, compressed, declared, digest, &group);
    od_flash_store_sleep();
    if (error != 0u) {
        return start_refuse(ctx, mode, error);
    }
    if (!od_xfer_adopt_named(ctx, &group, compressed, matched.generation)) {
        return start_refuse(ctx, mode, OD_ERR_DRIVE_STORE_REFUSED);
    }
    const uint8_t response[] = { RESP_ACK, RESP_DRIVE_WRITE_START, mode, matched.passes, 0x7Fu };
    if (reply(ctx, od_span_make(response, sizeof response)) != OD_CMD_OK) {
        od_xfer_reset();
        return OD_CMD_NACK;
    }
    return OD_CMD_OK;
}
#endif
