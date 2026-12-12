/* Image-slot commands over BLE. */
#include "od_cmd_app.h"
#include "od_flash_app.h"
#include "od_log.h"
#include "od_reply.h"
#include "od_slideshow.h"
#include "od_store.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

enum {
    LIST_HEADER_SIZE = 3u,
    SLOT_RECORD_SIZE = sizeof(struct FlashSlotRecord),
};

_Static_assert(SLOT_RECORD_SIZE == 6u, "LIST record wire size");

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
    const od_store_info_t *st = od_store_status();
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
    status_wake();
    const od_store_info_t *st = od_store_status();
    uint8_t r[LIST_HEADER_SIZE + (OD_FLASH_MAX_SLOTS * SLOT_RECORD_SIZE)];
    uint8_t n = 0u;

    const unsigned start = body.n != 0u ? body.p[0] : 0u;
    if (!st->mounted || od_store_storing()) {
        status_sleep();
        return nack(ctx, CMD_FLASH_LIST);
    }
    r[0] = RESP_ACK;
    r[1] = (uint8_t)CMD_FLASH_LIST;
#if !OD_STORE_REPORT_BACKEND
    od_flash_store_wake();
#endif
    for (unsigned i = start; i < st->slot_count && n < OD_FLASH_MAX_SLOTS; i++) {
        od_store_slot_t s;
        uint8_t *e = &r[LIST_HEADER_SIZE + n * SLOT_RECORD_SIZE];

        if (!od_store_slot((uint8_t)i, &s)) {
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

static od_cmd_result_t ack_slot(const od_cmd_ctx_t *ctx, uint16_t op, uint8_t slot)
{
    const uint8_t r[] = { RESP_ACK, (uint8_t)op, slot };

    return od_reply(ctx->r, &ctx->rp, r, sizeof r) == OD_TXQ_OK ? OD_CMD_OK : OD_CMD_NACK;
}

od_cmd_result_t od_cmd_app_flash_erase(const od_cmd_ctx_t *ctx, od_span_t body)
{
    status_wake();
    const od_store_info_t *st = od_store_status();
    bool ok;

    if (!od_span_valid(body) || body.n < 1u || !st->mounted || od_store_storing() ||
        (body.p[0] != FLASH_ERASE_ALL && body.p[0] >= st->slot_count)) {
        status_sleep();
        return nack(ctx, CMD_FLASH_ERASE);
    }
#if !OD_STORE_REPORT_BACKEND
    od_flash_store_wake();
#endif
    if (body.p[0] == FLASH_ERASE_ALL) {
#if OD_CAP_SLIDESHOW
        od_slideshow_reset();
#endif
        ok = od_store_erase_all();
    } else {
        ok = od_store_erase(body.p[0]);
    }
    od_flash_store_sleep();
    return ok ? ack_slot(ctx, CMD_FLASH_ERASE, body.p[0]) : nack(ctx, CMD_FLASH_ERASE);
}

od_cmd_result_t od_cmd_app_flash_preload(const od_cmd_ctx_t *ctx, od_span_t body)
{
#if !OD_STORE_REPORT_BACKEND
    const od_store_info_t *st = od_store_status();
#endif

    if (!od_span_valid(body) || body.n < 1u) {
        return nack(ctx, CMD_FLASH_PRELOAD);
    }
    if (body.p[0] == 0xFFu) {
        const uint8_t r[] = { RESP_ACK, RESP_FLASH_PRELOAD };

        od_cmd_flash_clear_arm(&ctx->rp);
        return od_reply(ctx->r, &ctx->rp, r, sizeof r) == OD_TXQ_OK ? OD_CMD_OK : OD_CMD_NACK;
    }
#if OD_STORE_REPORT_BACKEND
    const od_store_info_t *st = od_store_status();
#endif
    if (!st->mounted || body.p[0] >= st->slot_count) {
        return nack(ctx, CMD_FLASH_PRELOAD);
    }
    s_arm_tag = ctx->rp.tag;
    s_arm_origin = (uint8_t)ctx->rp.origin;
    s_arm_slot = body.p[0];
    od_log_info("flash: next upload -> slot %u (not displayed)", (unsigned)s_arm_slot);
    return ack_slot(ctx, CMD_FLASH_PRELOAD, body.p[0]);
}

od_cmd_result_t od_cmd_app_flash_display(const od_cmd_ctx_t *ctx, od_span_t body)
{
    status_wake();
    const od_store_info_t *st = od_store_status();

    if (!od_span_valid(body) || body.n < 1u || !st->mounted || body.p[0] >= st->slot_count ||
        !od_display_from_slot_arm(body.p[0])) {
        status_sleep();
        return nack(ctx, CMD_FLASH_DISPLAY);
    }
    status_sleep();
#if OD_CAP_SLIDESHOW
    od_slideshow_note_slot(body.p[0]);
#endif
    /* Acknowledged before the refresh, which outlasts the host's command timeout. */
    return ack_slot(ctx, CMD_FLASH_DISPLAY, body.p[0]);
}
