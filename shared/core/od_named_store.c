#include "od_named_store.h"

#if OD_IMGSTORE_GROUPS
#include "od_flash_app.h"
#include "od_reply.h"


typedef struct {
    uint32_t tag;
    uint8_t head;
    bool present;
    bool invalid;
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

int od_named_take_ordinary_arm(const od_reply_t *owner)
{
    store_arm_t *arm = owner_arm(owner);

    if (arm == NULL) {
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

    if (od_store_storing()) {
        return false;
    }
    od_flash_store_wake();
    const od_store_info_t *info = od_store_status();

    if (info->mounted && slot < info->slot_count && od_named_app_writable()) {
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

od_cmd_result_t od_named_preload(const od_cmd_ctx_t *ctx, od_span_t body)
{
    store_arm_t *arm = arm_for_origin(ctx->rp.origin);
    store_arm_t next = { .tag = ctx->rp.tag, .present = true };
    uint8_t response[] = { RESP_ACK, RESP_FLASH_PRELOAD, 0 };

    /* Only the ordinary [slot] form: multi-pass images are written through STORE WRITE_START. */
    if (body.p == NULL || body.n != 1u || arm == NULL) {
        return preload_refuse(ctx, 0, 0, 0);
    }
    const uint8_t head = body.p[0];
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
    return reply(ctx, od_span_make(response, sizeof response));
}

#endif
