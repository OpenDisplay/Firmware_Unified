/* Image-slot commands over BLE. */
#include "od_cmd_app.h"
#include "od_flash_app.h"
#include "od_log.h"
#include "od_reply.h"
#include "od_store.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

enum {
    LIST_HEADER_SIZE = 3u,
    SLOT_RECORD_SIZE = sizeof(struct FlashSlotRecord),
};

static bool s_armed;
static uint8_t s_armed_slot;

bool od_cmd_flash_take_arm(uint8_t *slot_out)
{
    if (!s_armed) {
        return false;
    }
    /* Consumed, so a surviving arm cannot divert the next image away from the panel. */
    s_armed = false;
    if (slot_out != NULL) {
        *slot_out = s_armed_slot;
    }
    return true;
}

void od_cmd_flash_clear_arm(void)
{
    s_armed = false;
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

od_cmd_result_t od_cmd_app_flash_info(const od_cmd_ctx_t *ctx, od_span_t body)
{
    const od_store_info_t *st = od_store_status();
    uint8_t r[2u + sizeof(struct FlashInfoResponse)] = { RESP_ACK, (uint8_t)CMD_FLASH_INFO };

    (void)body;
    if (st->mounted) {
        r[2] = 1u;
        r[3] = st->slot_count;
        put32(&r[4], st->slot_stride);
        put32(&r[8], st->capacity);
    }
    return od_reply(ctx->r, &ctx->rp, r, sizeof r) == OD_TXQ_OK ? OD_CMD_OK : OD_CMD_NACK;
}

od_cmd_result_t od_cmd_app_flash_list(const od_cmd_ctx_t *ctx, od_span_t body)
{
    const od_store_info_t *st = od_store_status();
    uint8_t r[LIST_HEADER_SIZE + (OD_FLASH_MAX_SLOTS * SLOT_RECORD_SIZE)];
    uint8_t n = 0u;

    (void)body;
    if (!st->mounted || od_store_storing()) {
        return nack(ctx, CMD_FLASH_LIST);
    }
    r[0] = RESP_ACK;
    r[1] = (uint8_t)CMD_FLASH_LIST;
    od_flash_store_wake();
    for (uint8_t i = 0u; i < st->slot_count && i < OD_FLASH_MAX_SLOTS; i++) {
        od_store_slot_t s;
        uint8_t *e = &r[LIST_HEADER_SIZE + n * SLOT_RECORD_SIZE];

        if (!od_store_slot(i, &s)) {
            break;
        }
        e[0] = i;
        e[1] = s.state;
        put32(&e[2], s.digest);
        n++;
    }
    od_flash_store_sleep();
    r[2] = n;
    return od_reply(ctx->r, &ctx->rp, r, (uint16_t)(LIST_HEADER_SIZE + n * SLOT_RECORD_SIZE)) == OD_TXQ_OK
               ? OD_CMD_OK : OD_CMD_NACK;
}

od_cmd_result_t od_cmd_app_flash_erase(const od_cmd_ctx_t *ctx, od_span_t body)
{
    uint8_t r[3];
    bool ok = false;

    if (!od_span_valid(body) || body.n < 1u) {
        return nack(ctx, CMD_FLASH_ERASE);
    }
    if (!od_store_storing()) {
        od_flash_store_wake();
        ok = body.p[0] == FLASH_ERASE_ALL ? od_store_erase_all() : od_store_erase(body.p[0]);
        od_flash_store_sleep();
    }
    r[0] = ok ? RESP_ACK : RESP_NACK;
    r[1] = (uint8_t)CMD_FLASH_ERASE;
    r[2] = body.p[0];
    (void)od_reply(ctx->r, &ctx->rp, r, sizeof r);
    return ok ? OD_CMD_OK : OD_CMD_NACK;
}

od_cmd_result_t od_cmd_app_flash_preload(const od_cmd_ctx_t *ctx, od_span_t body)
{
    const od_store_info_t *st = od_store_status();
    uint8_t r[3];

    if (!od_span_valid(body) || body.n < 1u || !st->mounted || body.p[0] >= st->slot_count) {
        return nack(ctx, CMD_FLASH_PRELOAD);
    }
    /* PRELOAD reuses the full-frame upload path to write the selected slot. */
    s_armed = true;
    s_armed_slot = body.p[0];
    od_log_info("flash: next upload -> slot %u (not displayed)", (unsigned)s_armed_slot);
    r[0] = RESP_ACK;
    r[1] = (uint8_t)CMD_FLASH_PRELOAD;
    r[2] = body.p[0];
    return od_reply(ctx->r, &ctx->rp, r, sizeof r) == OD_TXQ_OK ? OD_CMD_OK : OD_CMD_NACK;
}

od_cmd_result_t od_cmd_app_flash_display(const od_cmd_ctx_t *ctx, od_span_t body)
{
    uint8_t r[3];
    bool ok;

    if (!od_span_valid(body) || body.n < 1u) {
        return nack(ctx, CMD_FLASH_DISPLAY);
    }
    /* Acknowledged before the refresh, which outlasts the host's command timeout. */
    ok = od_display_from_slot_arm(body.p[0]);
    r[0] = ok ? RESP_ACK : RESP_NACK;
    r[1] = (uint8_t)CMD_FLASH_DISPLAY;
    r[2] = body.p[0];
    (void)od_reply(ctx->r, &ctx->rp, r, sizeof r);
    return ok ? OD_CMD_OK : OD_CMD_NACK;
}
