#include "od_cmd.h"
#include "od_slideshow_sources.h"
#include "od_store_inventory_app.h"

#if OD_CAP_STORE_INVENTORY
#include "od_hal_crypto.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_store_adopt.h"
#include "od_store_display.h"
#include "od_store_erase.h"

#if OD_CAP_STORE_RESET_RETRY || OD_CAP_STORE_RETIRE
#include "od_store_reset.h"
#endif
#if OD_CAP_STORE_WRITE
#include "od_store_write.h"
#endif

#include <string.h>

enum {
    PREFIX_SIZE = 3u,
    LIST_HEAD_SIZE = PREFIX_SIZE + 4u,
    INFO_SIZE = PREFIX_SIZE + 31u,
    SLOT_PAGE_HEAD_SIZE = PREFIX_SIZE + OD_STORE_REF_SIZE + 2u,
    SLOT_RECORD_SIZE = sizeof(struct FlashSlotRecord),
    DETAIL_SIZE = PREFIX_SIZE + OD_STORE_REF_SIZE + OD_STORE_INDEX_DETAIL_SIZE,
    REPORT_HEAD_SIZE = PREFIX_SIZE + 12u,
    REPORT_RECORD_SIZE = 3u,
    RECOVERY_FIELDS_SIZE = 8u + 2u,
    RECOVERY_REPLY_SIZE = PREFIX_SIZE + RECOVERY_FIELDS_SIZE,
};

_Static_assert(LIST_HEAD_SIZE == 7u, "STORE LIST header");
_Static_assert(INFO_SIZE == 34u, "STORE INFO response");
_Static_assert(SLOT_PAGE_HEAD_SIZE == 14u && SLOT_RECORD_SIZE == 6u, "STORE SLOT_LIST layout");
_Static_assert(DETAIL_SIZE == 30u, "STORE SLOT_DETAIL response");
_Static_assert(REPORT_HEAD_SIZE == 15u && REPORT_RECORD_SIZE == 3u, "STORE RESET_REPORT layout");
_Static_assert(RECOVERY_REPLY_SIZE == 13u, "STORE recovery response");
_Static_assert(SLOT_PAGE_HEAD_SIZE + OD_STORE_PAGE_MAX * SLOT_RECORD_SIZE <= OD_SEC2_PLAIN_RESP_MAX,
               "STORE slot page fits a sealed record");

typedef struct {
    uint64_t proof;
    uint64_t token;
    uint8_t id;
#if OD_CAP_STORE_ADOPT
    bool adopt_offered;
#endif
#if OD_CAP_STORE_INITIALIZE
    bool initialize_offered;
#endif
} issued_binding_t;

/* The dispatcher admits one owner. SEC2 can replace its session on the same BLE link. */
static struct {
    od_reply_t owner;
    bool protected;
    uint8_t sid[16];
    issued_binding_t bindings[OD_STORE_REGISTRY_MAX];
} s_scope;
static uint64_t s_token;

#if OD_CAP_STORE_INITIALIZE
enum { INITIALIZE_EXPIRY_MS = 30000u };

/* The owner scope's single pending preparation. A zero token means none. */
typedef struct {
    od_store_initialize_pin_t pin;
    uint8_t sid[16];
    uint64_t binding;
    uint64_t token;
    uint32_t issued_ms;
    uint8_t id;
} prepared_t;
static prepared_t s_prepared;

void od_store_initialize_cancel(void)
{
    memset(&s_prepared, 0, sizeof s_prepared);
}
#endif

static void clear_bindings(void)
{
    memset(s_scope.bindings, 0, sizeof s_scope.bindings);
#if OD_CAP_STORE_INITIALIZE
    od_store_initialize_cancel();
#endif
}

void od_store_inventory_invalidate_bindings(void)
{
    clear_bindings();
#if OD_CAP_STORE_WRITE
    od_store_write_invalidate(OD_STORE_ID_NONE, 0u);
#endif
}

static uint64_t read_le(const uint8_t *p, unsigned size)
{
    uint64_t value = 0u;
    for (unsigned i = 0u; i < size; ++i) {
        value |= (uint64_t)p[i] << (8u * i);
    }
    return value;
}

static void write_le(uint8_t *p, uint64_t value, unsigned size)
{
    for (unsigned i = 0u; i < size; ++i) {
        p[i] = (uint8_t)(value >> (8u * i));
    }
}

static bool scope_live(const od_cmd_ctx_t *ctx)
{
    uint8_t sid[sizeof s_scope.sid] = { 0 };
    uint32_t now, remaining;
    if (ctx->was_protected && !od_sec2_session_snapshot(&ctx->rp, sid, &now, &remaining)) {
        return false;
    }
    if (!od_reply_same(&s_scope.owner, &ctx->rp) || s_scope.protected != ctx->was_protected ||
        memcmp(s_scope.sid, sid, sizeof sid) != 0) {
        /* Discovery from another route or session does not end a bound upload, which keeps
         * its own link, session and medium continuity. */
        clear_bindings();
        s_scope.owner = ctx->rp;
        s_scope.protected = ctx->was_protected;
        memcpy(s_scope.sid, sid, sizeof sid);
    }
    return true;
}

static issued_binding_t *find_binding(uint8_t id)
{
    for (unsigned i = 0u; i < OD_STORE_REGISTRY_MAX; ++i) {
        if (s_scope.bindings[i].token != 0u && s_scope.bindings[i].id == id) {
            return &s_scope.bindings[i];
        }
    }
    return NULL;
}

static void expire_binding(issued_binding_t *binding)
{
#if OD_CAP_STORE_DISPLAY
    od_store_display_invalidate(binding->id, binding->proof);
#endif
#if OD_CAP_STORE_WRITE
    od_store_write_invalidate(binding->id, binding->proof);
#endif
#if OD_CAP_STORE_INITIALIZE
    if (s_prepared.token != 0u && s_prepared.id == binding->id) {
        od_store_initialize_cancel();
    }
#endif
    binding->token = 0u;
}

static uint64_t issue_binding(const od_store_registry_t *registry, uint8_t id, uint64_t proof)
{
    issued_binding_t *binding = find_binding(id);
    if (binding != NULL && binding->proof == proof) {
        return binding->token;
    }
    if (binding == NULL) {
        for (unsigned i = 0u; i < OD_STORE_REGISTRY_MAX; ++i) {
            issued_binding_t *entry = &s_scope.bindings[i];
            if (entry->token == 0u || od_store_registry_find(registry, entry->id) == NULL) {
                binding = entry;
                break;
            }
        }
    }
    if (binding == NULL || s_token == UINT64_MAX) {
        return 0u;
    }
    if (s_token == 0u) {
        uint8_t seed[sizeof s_token];
        if (od_hal_crypto_random(seed, sizeof seed) != OD_HAL_CRYPTO_OK) {
            return 0u;
        }
        const uint64_t initial = read_le(seed, sizeof seed);
        if (initial == 0u || initial == UINT64_MAX) {
            return 0u;
        }
        s_token = initial - 1u;
    }
    *binding = (issued_binding_t){ .proof = proof, .token = ++s_token, .id = id };
    return binding->token;
}

static uint16_t reply_budget(const od_cmd_ctx_t *ctx)
{
    if (ctx->rp.origin != OD_ORIGIN_BLE) {
        return OD_TX_FRAME_MAX;
    }

    uint16_t mtu = od_store_inventory_app_att_mtu(&ctx->rp);
    if (mtu > OD_BLE_MAX_FRAME) {
        mtu = OD_BLE_MAX_FRAME;
    }
    const unsigned overhead = 3u + (ctx->was_protected ? OD_SEC2_D2H_OVERHEAD : 0u);
    return mtu < overhead ? 0u : (uint16_t)(mtu - overhead);
}

static od_cmd_result_t nack(const od_cmd_ctx_t *ctx, uint8_t sub, uint8_t error)
{
    const uint8_t reply[] = { RESP_NACK, (uint8_t)CMD_STORE, error, sub };
    if (reply_budget(ctx) >= sizeof reply &&
        (!ctx->was_protected || od_sec2_session_live(&ctx->rp))) {
        (void)od_reply(ctx->r, &ctx->rp, reply, sizeof reply);
    }
    return OD_CMD_NACK;
}

static od_cmd_result_t ack(const od_cmd_ctx_t *ctx, const uint8_t *buf, uint16_t len)
{
    if (ctx->was_protected && !od_sec2_session_live(&ctx->rp)) {
        return OD_CMD_NACK;
    }
    return od_reply(ctx->r, &ctx->rp, buf, len) == OD_TXQ_OK ? OD_CMD_OK : OD_CMD_NACK;
}

static uint8_t page_count(uint16_t budget, unsigned header, unsigned width, unsigned limit)
{
    const unsigned fits = budget < header ? 0u : (budget - header) / width;
    return (uint8_t)(limit < fits ? limit : fits);
}

static bool page_limit_valid(uint8_t limit)
{
    return limit != 0u && limit <= OD_STORE_PAGE_MAX;
}

static od_cmd_result_t store_list(const od_cmd_ctx_t *ctx, od_span_t fields)
{
    if (fields.n != 2u || !page_limit_valid(fields.p[1])) {
        return nack(ctx, OD_STORE_LIST, OD_ERR_STORE_MALFORMED);
    }
    const uint16_t budget = reply_budget(ctx);
    if (budget < LIST_HEAD_SIZE) {
        return nack(ctx, OD_STORE_LIST, OD_ERR_STORE_MTU);
    }
    const od_store_registry_t *registry = od_store_inventory_app_registry();
    const uint8_t capacity = page_count(budget, LIST_HEAD_SIZE, 1u, fields.p[1]);
    const uint16_t capabilities =
        (OD_CAP_STORE_RESET_REPORT ? OD_STORE_CAP_RESET_REPORT : 0u) |
        (OD_CAP_STORE_RESET_RETRY ? OD_STORE_CAP_RESET_RETRY : 0u) |
        (OD_CAP_STORE_RETIRE ? OD_STORE_CAP_RETIRE : 0u) |
        (OD_STORE_ORDERED_NAV ? OD_STORE_CAP_SLIDESHOW : 0u);
    uint8_t reply[LIST_HEAD_SIZE + OD_STORE_REGISTRY_MAX] = {
        RESP_ACK, (uint8_t)CMD_STORE, OD_STORE_LIST,
    };
    uint8_t start = fields.p[0];
    uint8_t count = 0u;

    for (;;) {
        uint8_t next = OD_STORE_LIST_END;
        for (size_t i = 0u; registry != NULL && i < registry->count; ++i) {
            const uint8_t id = registry->bindings[i].id;
            if (id >= start && id < next) {
                next = id;
            }
        }
        if (next == OD_STORE_LIST_END) {
            start = OD_STORE_LIST_END;
            break;
        }
        if (count == capacity) {
            if (count == 0u) {
                return nack(ctx, OD_STORE_LIST, OD_ERR_STORE_MTU);
            }
            break;
        }
        reply[LIST_HEAD_SIZE + count++] = next;
        start = (uint8_t)(next + 1u);
    }

    write_le(&reply[3], capabilities, 2u);
    reply[5] = start;
    reply[6] = count;
    return ack(ctx, reply, (uint16_t)(LIST_HEAD_SIZE + count));
}

static bool readable(const od_store_inventory_snapshot_t *snapshot)
{
    return snapshot->state == OD_STORE_STATE_AVAILABLE ||
           snapshot->state == OD_STORE_STATE_READ_ONLY;
}

#if OD_CAP_STORE_ADOPT
static bool is_owner(const od_cmd_ctx_t *ctx);
#endif

#if OD_CAP_STORE_INITIALIZE
/* Only an unusable layout in a board-approved raw region can be initialized. */
static bool initializable(const od_store_binding_t *binding,
                          const od_store_inventory_snapshot_t *snapshot)
{
    return binding->kind != OD_STORE_KIND_SD && snapshot->proof != 0u &&
           (snapshot->flags & OD_STORE_FLAG_INITIALIZE) != 0u &&
           (snapshot->state == OD_STORE_STATE_BLANK || snapshot->state == OD_STORE_STATE_FOREIGN ||
            snapshot->state == OD_STORE_STATE_INCOMPATIBLE);
}
#endif

static od_cmd_result_t store_info(const od_cmd_ctx_t *ctx, od_span_t fields)
{
    if (fields.n != 1u || fields.p[0] == OD_STORE_ID_NONE) {
        return nack(ctx, OD_STORE_INFO, OD_ERR_STORE_MALFORMED);
    }
    const od_store_registry_t *registry = od_store_inventory_app_registry();
    const od_store_binding_t *binding = od_store_registry_find(registry, fields.p[0]);
    if (binding == NULL) {
        return nack(ctx, OD_STORE_INFO, OD_ERR_STORE_UNKNOWN_STORE);
    }
    if (reply_budget(ctx) < INFO_SIZE) {
        return nack(ctx, OD_STORE_INFO, OD_ERR_STORE_MTU);
    }

    od_store_inventory_snapshot_t snapshot = { 0 };
    const uint8_t err = od_store_inventory_app_snapshot(binding, &snapshot);
    if (err != 0u) {
        return nack(ctx, OD_STORE_INFO, err);
    }
    if (snapshot.state > OD_STORE_STATE_UNKNOWN || snapshot.slot_count > OD_STORE_SLOT_MAX ||
        snapshot.slot_count > OD_FLASH_SLOT_COUNT_MAX) {
        return nack(ctx, OD_STORE_INFO, OD_ERR_STORE_IO);
    }
    if (snapshot.state == OD_STORE_STATE_AVAILABLE &&
        (snapshot.flags & OD_STORE_FLAG_ADOPTED) == 0u) {
        snapshot.state = OD_STORE_STATE_READ_ONLY;
    }

    issued_binding_t *prior = find_binding(binding->id);
    if (prior != NULL && snapshot.proof != prior->proof) {
        expire_binding(prior);
    }
    uint64_t token = 0u;
    uint16_t flags = binding->id == registry->legacy_id ? OD_STORE_FLAG_LEGACY : 0u;
    if (readable(&snapshot) && snapshot.proof != 0u) {
        token = issue_binding(registry, binding->id, snapshot.proof);
        if (token != 0u) {
            flags |= snapshot.flags & (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL |
                                       OD_STORE_FLAG_ADOPTED);
#if OD_CAP_STORE_ADOPT
            if ((flags & OD_STORE_FLAG_ADOPTED) == 0u &&
                (snapshot.flags & OD_STORE_FLAG_ADOPT) != 0u && is_owner(ctx)) {
                flags |= OD_STORE_FLAG_ADOPT;
            }
#endif
#if OD_CAP_STORE_DISPLAY
            if ((flags & OD_STORE_FLAG_ADOPTED) != 0u &&
                (flags & (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL)) != 0u) {
                flags |= snapshot.flags & OD_STORE_FLAG_DISPLAY;
            }
#endif
#if OD_CAP_STORE_ERASE
            if ((flags & OD_STORE_FLAG_ADOPTED) != 0u &&
                snapshot.state == OD_STORE_STATE_AVAILABLE) {
                flags |= snapshot.flags & OD_STORE_FLAG_ERASE_ALL;
                if ((flags & (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL)) != 0u) {
                    flags |= snapshot.flags & OD_STORE_FLAG_ERASE;
                }
            }
#endif
#if OD_CAP_STORE_WRITE
            /* Only a sealed BLE owner can start one, so a reference issued elsewhere never can. */
            if (ctx->rp.origin == OD_ORIGIN_BLE && (flags & OD_STORE_FLAG_ADOPTED) != 0u &&
                snapshot.state == OD_STORE_STATE_AVAILABLE &&
                (flags & (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL)) != 0u) {
                flags |= snapshot.flags & (OD_STORE_FLAG_WRITE_DIRECT |
                                           (OD_CAP_PIPE ? OD_STORE_FLAG_WRITE_PIPE : 0u));
            }
#endif
        }
    }
#if OD_CAP_STORE_INITIALIZE
    else if (initializable(binding, &snapshot)) {
        /* A read-only evidence binding, usable for inspection and initialization only. */
        token = issue_binding(registry, binding->id, snapshot.proof);
        if (token != 0u && is_owner(ctx)) {
            flags |= OD_STORE_FLAG_INITIALIZE;
        }
    }
#endif
    if (snapshot.state == OD_STORE_STATE_AVAILABLE && token == 0u) {
        snapshot.state = OD_STORE_STATE_READ_ONLY;
    }

    const bool raw = binding->kind != OD_STORE_KIND_SD;
    /* An UNKNOWN layout can still sit on a part whose capacity was verified; the app reports
     * zero when it was not. */
    const bool geometry_known = snapshot.state != OD_STORE_STATE_ABSENT;
    uint8_t reply[INFO_SIZE] = {
        RESP_ACK, (uint8_t)CMD_STORE, OD_STORE_INFO,
        binding->id, raw ? OD_STORE_BACKEND_RAW : OD_STORE_BACKEND_SD,
        snapshot.location, snapshot.state,
    };
    write_le(&reply[7], flags, 2u);
    if (readable(&snapshot)) {
        reply[9] = snapshot.slot_count;
        write_le(&reply[10], snapshot.frame_bytes, 4u);
        if (raw) {
            write_le(&reply[14], snapshot.stride_bytes, 4u);
        }
    }
    if (raw && geometry_known) {
        write_le(&reply[18], snapshot.region_bytes, 4u);
        write_le(&reply[22], snapshot.erase_bytes, 4u);
    }
    write_le(&reply[26], token, OD_STORE_BINDING_SIZE);
    const od_cmd_result_t result = ack(ctx, reply, sizeof reply);
#if OD_CAP_STORE_ADOPT
    if (result == OD_CMD_OK && token != 0u) {
        find_binding(binding->id)->adopt_offered = (flags & OD_STORE_FLAG_ADOPT) != 0u;
#if OD_CAP_STORE_INITIALIZE
        find_binding(binding->id)->initialize_offered = (flags & OD_STORE_FLAG_INITIALIZE) != 0u;
#endif
    }
#endif
    return result;
}

static uint8_t read_slot_page(uint8_t *reply, uint8_t start, uint8_t count)
{
    for (uint8_t i = 0u; i < count; ++i) {
        const uint8_t index = (uint8_t)(start + i);
        od_store_slot_t slot;
        if (!od_store_inventory_app_slot(index, &slot)) {
            return OD_ERR_STORE_IO;
        }
        uint8_t *record = &reply[SLOT_PAGE_HEAD_SIZE + i * SLOT_RECORD_SIZE];
        record[0] = index;
        record[1] = slot.state;
        write_le(&record[2], slot.digest, 4u);
    }
    return 0u;
}

static od_cmd_result_t store_slots(const od_cmd_ctx_t *ctx, uint8_t sub, od_span_t fields)
{
    const bool detail = sub == OD_STORE_SLOT_DETAIL;
    if (fields.n != OD_STORE_REF_SIZE + (detail ? 1u : 2u) ||
        fields.p[0] == OD_STORE_ID_NONE ||
        (detail ? fields.p[OD_STORE_REF_SIZE] >= OD_FLASH_SLOT_COUNT_MAX
                : !page_limit_valid(fields.p[OD_STORE_REF_SIZE + 1u]))) {
        return nack(ctx, sub, OD_ERR_STORE_MALFORMED);
    }
    const uint64_t token = read_le(&fields.p[1], OD_STORE_BINDING_SIZE);
    if (token == 0u) {
        return nack(ctx, sub, OD_ERR_STORE_MALFORMED);
    }
    issued_binding_t *current = find_binding(fields.p[0]);
    if (current == NULL || current->token != token) {
        return nack(ctx, sub, OD_ERR_STORE_STALE);
    }
    const od_store_binding_t *binding =
        od_store_registry_find(od_store_inventory_app_registry(), fields.p[0]);
    if (binding == NULL) {
        expire_binding(current);
        return nack(ctx, sub, OD_ERR_STORE_STALE);
    }
    od_store_inventory_snapshot_t snapshot = { 0 };
    uint8_t err = od_store_inventory_app_snapshot(binding, &snapshot);
    if (err != 0u) {
        if (err == OD_ERR_STORE_STALE) {
            expire_binding(current);
        }
        return nack(ctx, sub, err);
    }
    if (snapshot.proof != current->proof) {
        expire_binding(current);
        return nack(ctx, sub, OD_ERR_STORE_STALE);
    }
    if (snapshot.state == OD_STORE_STATE_QUARANTINED) {
        return nack(ctx, sub, OD_ERR_STORE_RECOVERY);
    }
    if (!readable(&snapshot)) {
        return nack(ctx, sub, OD_ERR_STORE_UNAVAILABLE);
    }
    if ((snapshot.flags & (detail ? OD_STORE_FLAG_SLOT_DETAIL : OD_STORE_FLAG_SLOT_LIST)) == 0u) {
        return nack(ctx, sub, OD_ERR_STORE_UNSUPPORTED);
    }
    if (snapshot.slot_count > OD_STORE_SLOT_MAX || snapshot.slot_count > OD_FLASH_SLOT_COUNT_MAX) {
        return nack(ctx, sub, OD_ERR_STORE_IO);
    }
    err = od_store_inventory_app_open(binding, current->proof);
    if (err != 0u) {
        if (err == OD_ERR_STORE_STALE) {
            expire_binding(current);
        }
        return nack(ctx, sub, err);
    }

    const uint8_t index = fields.p[OD_STORE_REF_SIZE];
    const uint16_t budget = reply_budget(ctx);
    uint8_t reply[SLOT_PAGE_HEAD_SIZE + OD_STORE_PAGE_MAX * SLOT_RECORD_SIZE] = {
        RESP_ACK, (uint8_t)CMD_STORE, sub,
    };
    uint16_t length = DETAIL_SIZE;
    memcpy(&reply[PREFIX_SIZE], fields.p, OD_STORE_REF_SIZE);
    if (detail) {
        if (index >= snapshot.slot_count) {
            err = OD_ERR_STORE_CONFLICT;
        } else if (budget < DETAIL_SIZE) {
            err = OD_ERR_STORE_MTU;
        } else if (!od_store_inventory_app_detail(index, &reply[PREFIX_SIZE + OD_STORE_REF_SIZE])) {
            err = OD_ERR_STORE_IO;
        }
    } else {
        const unsigned remaining = index >= snapshot.slot_count ? 0u : (unsigned)snapshot.slot_count - index;
        const uint8_t limit = fields.p[OD_STORE_REF_SIZE + 1u];
        const uint8_t count = page_count(budget, SLOT_PAGE_HEAD_SIZE, SLOT_RECORD_SIZE,
                                         remaining < limit ? remaining : limit);
        reply[PREFIX_SIZE + OD_STORE_REF_SIZE] = index;
        reply[PREFIX_SIZE + OD_STORE_REF_SIZE + 1u] = count;
        length = (uint16_t)(SLOT_PAGE_HEAD_SIZE + count * SLOT_RECORD_SIZE);
        if (budget < SLOT_PAGE_HEAD_SIZE || (remaining != 0u && count == 0u)) {
            err = OD_ERR_STORE_MTU;
        } else {
            err = read_slot_page(reply, index, count);
        }
    }

    const uint8_t close_err = od_store_inventory_app_close();
    if (close_err == OD_ERR_STORE_STALE) {
        expire_binding(current);
        err = close_err;
    } else if (err == 0u) {
        err = close_err;
    }
    return err == 0u ? ack(ctx, reply, length) : nack(ctx, sub, err);
}

#if OD_CAP_STORE_DISPLAY
static od_cmd_result_t store_display(const od_cmd_ctx_t *ctx, od_span_t fields)
{
    enum { ADDRESS_SIZE = OD_STORE_REF_SIZE + 1u, GUARD_SIZE = 8u };
    _Static_assert(OD_FLASH_SLOT_COUNT_MAX == 0xF0u, "STORE DISPLAY index range");
    _Static_assert(PREFIX_SIZE + ADDRESS_SIZE == 13u, "STORE DISPLAY ACK layout");
    _Static_assert(PREFIX_SIZE + ADDRESS_SIZE + GUARD_SIZE == 21u, "STORE DISPLAY request layout");

    if (fields.n != ADDRESS_SIZE + GUARD_SIZE || fields.p[0] == OD_STORE_ID_NONE ||
        fields.p[OD_STORE_REF_SIZE] >= OD_FLASH_SLOT_COUNT_MAX) {
        return nack(ctx, OD_STORE_DISPLAY, OD_ERR_STORE_MALFORMED);
    }
    const uint64_t token = read_le(&fields.p[1], OD_STORE_BINDING_SIZE);
    if (token == 0u) {
        return nack(ctx, OD_STORE_DISPLAY, OD_ERR_STORE_MALFORMED);
    }
    issued_binding_t *current = find_binding(fields.p[0]);
    if (current == NULL || current->token != token) {
        return nack(ctx, OD_STORE_DISPLAY, OD_ERR_STORE_STALE);
    }
#if OD_STORE_ORDERED_NAV
    if (od_store_display_proof_invalidated(current->id, current->proof)) {
        expire_binding(current);
        return nack(ctx, OD_STORE_DISPLAY, OD_ERR_STORE_STALE);
    }
#endif

    const od_store_binding_t *binding =
        od_store_registry_find(od_store_inventory_app_registry(), current->id);
    od_store_inventory_snapshot_t snapshot = { 0 };
    uint8_t error = binding == NULL ? OD_ERR_STORE_STALE :
                    od_store_inventory_app_snapshot(binding, &snapshot);
    od_store_display_request_t request;
    if (error == 0u) {
        error = snapshot.proof != current->proof ? OD_ERR_STORE_STALE :
                od_store_display_admit(binding, &snapshot, fields.p[OD_STORE_REF_SIZE],
                                       (uint32_t)read_le(&fields.p[ADDRESS_SIZE], 4u),
                                       (uint32_t)read_le(&fields.p[ADDRESS_SIZE + 4u], 4u),
                                       reply_budget(ctx), &request);
    }
    if (error == OD_ERR_STORE_STALE) {
        expire_binding(current);
    }
    if (error != 0u) {
        return nack(ctx, OD_STORE_DISPLAY, error);
    }

    uint8_t reply[PREFIX_SIZE + ADDRESS_SIZE] = { RESP_ACK, (uint8_t)CMD_STORE, OD_STORE_DISPLAY };
    memcpy(&reply[PREFIX_SIZE], fields.p, ADDRESS_SIZE);
    const od_cmd_result_t result = ack(ctx, reply, sizeof reply);
    if (result == OD_CMD_OK) {
        od_store_display_queue(&request);
    }
    return result;
}
#endif

#if OD_CAP_STORE_WRITE
static od_cmd_result_t store_write_start(const od_cmd_ctx_t *ctx, od_span_t fields)
{
    const uint8_t sub = OD_STORE_WRITE_START;
    od_store_write_request_t request;
    uint8_t error = od_store_write_parse(ctx, fields, &request);
    if (error != 0u) {
        return nack(ctx, sub, error);
    }
    issued_binding_t *current = find_binding(request.id);
    if (current == NULL || current->token != read_le(&fields.p[1], OD_STORE_BINDING_SIZE)) {
        return nack(ctx, sub, OD_ERR_STORE_STALE);
    }

    const od_store_binding_t *binding =
        od_store_registry_find(od_store_inventory_app_registry(), current->id);
    od_store_inventory_snapshot_t snapshot = { 0 };
    uint8_t reply[PREFIX_SIZE + OD_STORE_REF_SIZE + 3u + OD_STORE_WRITE_ACK_DATA_MAX] = {
        RESP_ACK, (uint8_t)CMD_STORE, sub,
    };
    uint8_t ack_len = 0u;
    error = binding == NULL ? OD_ERR_STORE_STALE : od_store_inventory_app_snapshot(binding, &snapshot);
    if (error == 0u) {
        error = snapshot.proof != current->proof ? OD_ERR_STORE_STALE :
                od_store_write_admit(ctx, binding, &snapshot, &request, reply_budget(ctx),
                                     &reply[PREFIX_SIZE + OD_STORE_REF_SIZE + 3u], &ack_len);
    }
    if (error == OD_ERR_STORE_STALE) {
        expire_binding(current);
    }
    if (error != 0u) {
        return nack(ctx, sub, error);
    }

    /* [R][slot][start_cmd:2 BE] echo the request; the START ACK data follows. */
    memcpy(&reply[PREFIX_SIZE], fields.p, OD_STORE_REF_SIZE + 1u);
    memcpy(&reply[PREFIX_SIZE + OD_STORE_REF_SIZE + 1u], &fields.p[OD_STORE_WRITE_FIXED_SIZE - 2u], 2u);
    const od_cmd_result_t result =
        ack(ctx, reply, (uint16_t)(PREFIX_SIZE + OD_STORE_REF_SIZE + 3u + ack_len));
    if (result != OD_CMD_OK) {
        od_store_write_cancel();
    }
    return result;
}
#endif

static bool is_owner(const od_cmd_ctx_t *ctx)
{
    if (ctx->rp.origin != OD_ORIGIN_BLE || !ctx->was_protected ||
        od_sec2_state() != OD_SEC2_CLAIMED || !od_sec2_session_live(&ctx->rp)) {
        return false;
    }
    struct od_sec2_claim_mode claim;
    od_sec2_app_claim_mode(&claim);
    return !claim.active;
}

#if OD_STORE_SLIDESHOW
static uint64_t slideshow_binding(const od_store_registry_t *registry,
                                  const od_slideshow_ref_t *image)
{
    if (image->proof == 0u) {
        return 0u;
    }
    const od_store_binding_t *binding = od_store_registry_find(registry, image->ref.store_id);
    if (binding == NULL) {
        return 0u;
    }
    od_store_inventory_snapshot_t snapshot = { 0 };
    if (od_store_inventory_app_cached_snapshot(binding, &snapshot) != 0u ||
        snapshot.proof != image->proof || !readable(&snapshot) ||
        (snapshot.flags & OD_STORE_FLAG_ADOPTED) == 0u ||
        snapshot.slot_count > OD_STORE_SLOT_MAX || snapshot.slot_count > OD_FLASH_SLOT_COUNT_MAX ||
        image->ref.slot >= snapshot.slot_count) {
        return 0u;
    }
    return issue_binding(registry, binding->id, snapshot.proof);
}

static void write_slideshow_ref(uint8_t *out, const od_slideshow_ref_t *image, uint64_t binding)
{
    out[0] = image->ref.store_id;
    write_le(out + 1u, binding, OD_STORE_BINDING_SIZE);
    out[OD_STORE_REF_SIZE] = image->ref.slot;
}

enum {
    SLIDESHOW_CONFIG_MAX = PREFIX_SIZE + 2u + OD_SLIDESHOW_SOURCE_MAX,
    SLIDESHOW_CURSOR_SIZE = OD_STORE_REF_SIZE + 1u,
    SLIDESHOW_GLASS_SIZE = SLIDESHOW_CURSOR_SIZE + 8u,
    SLIDESHOW_INFO_MAX = SLIDESHOW_CONFIG_MAX + 1u + SLIDESHOW_CURSOR_SIZE + SLIDESHOW_GLASS_SIZE,
};

_Static_assert(SLIDESHOW_CONFIG_MAX == 13u, "STORE SLIDESHOW_CONFIG frame");
_Static_assert(SLIDESHOW_CURSOR_SIZE == 10u && SLIDESHOW_GLASS_SIZE == 18u &&
               SLIDESHOW_INFO_MAX == 42u, "STORE SLIDESHOW_INFO response");
#endif

static od_cmd_result_t store_slideshow_info(const od_cmd_ctx_t *ctx, od_span_t fields)
{
    const uint8_t sub = OD_STORE_SLIDESHOW_INFO;
    if (fields.n != 0u) {
        return nack(ctx, sub, OD_ERR_STORE_MALFORMED);
    }
#if OD_STORE_SLIDESHOW
    od_slideshow_preference_t preference;
    uint8_t err = od_slideshow_sources_get(&preference);
    if (err != 0u) {
        return nack(ctx, sub, err);
    }
    od_slideshow_status_t status = { 0 };
    err = od_slideshow_sources_app_snapshot(&status);
    if (err != 0u) {
        return nack(ctx, sub, err);
    }

    uint8_t reply[SLIDESHOW_INFO_MAX] = { RESP_ACK, (uint8_t)CMD_STORE, sub,
                                         preference.mode, preference.count };
    memcpy(reply + PREFIX_SIZE + 2u, preference.ids, preference.count);
    const uint16_t flags_at = PREFIX_SIZE + 2u + preference.count;
    uint16_t len = flags_at + 1u;

    const od_store_registry_t *registry = od_store_inventory_app_registry();
    const uint64_t cursor = slideshow_binding(registry, &status.cursor);
    if (cursor != 0u) {
        reply[flags_at] |= OD_SLIDESHOW_STATUS_CURSOR;
        write_slideshow_ref(reply + len, &status.cursor, cursor);
        len += SLIDESHOW_CURSOR_SIZE;
    }
    const bool glass_identity_valid = status.glass.role == OD_SLIDESHOW_REF_HEAD ||
        (status.glass.role == OD_SLIDESHOW_REF_ORDINARY && status.glass.fingerprint == 0u);
    const uint64_t glass = glass_identity_valid ? slideshow_binding(registry, &status.glass) : 0u;
    if (glass != 0u) {
        reply[flags_at] |= OD_SLIDESHOW_STATUS_GLASS;
        write_slideshow_ref(reply + len, &status.glass, glass);
        write_le(reply + len + SLIDESHOW_CURSOR_SIZE, status.glass.digest, 4u);
        write_le(reply + len + SLIDESHOW_CURSOR_SIZE + 4u, status.glass.fingerprint, 4u);
        len += SLIDESHOW_GLASS_SIZE;
    }
    return reply_budget(ctx) < len ? nack(ctx, sub, OD_ERR_STORE_MTU) : ack(ctx, reply, len);
#else
    return nack(ctx, sub, OD_ERR_STORE_UNSUPPORTED);
#endif
}

static od_cmd_result_t store_slideshow_config(const od_cmd_ctx_t *ctx, od_span_t fields)
{
    const uint8_t sub = OD_STORE_SLIDESHOW_CONFIG;
    if (fields.n < 2u || fields.n > 2u + OD_SLIDESHOW_SOURCE_MAX ||
        fields.n != 2u + fields.p[1]) {
        return nack(ctx, sub, OD_ERR_STORE_MALFORMED);
    }
    od_slideshow_preference_t next = { .mode = fields.p[0], .count = fields.p[1] };
    memcpy(next.ids, fields.p + 2u, next.count);
    if (!od_slideshow_sources_valid(&next)) {
        return nack(ctx, sub, OD_ERR_STORE_MALFORMED);
    }
#if OD_STORE_SLIDESHOW
    const od_store_registry_t *registry = od_store_inventory_app_registry();
    for (uint8_t i = 0u; i < next.count; ++i) {
        if (od_store_registry_find(registry, next.ids[i]) == NULL) {
            return nack(ctx, sub, OD_ERR_STORE_UNKNOWN_STORE);
        }
    }
    if (next.count > OD_STORE_SLIDESHOW_CAPACITY) {
        return nack(ctx, sub, OD_ERR_STORE_CAPACITY);
    }
    if (od_slideshow_sources_app_busy()) {
        return nack(ctx, sub, OD_ERR_STORE_BUSY);
    }
    const uint16_t len = (uint16_t)(PREFIX_SIZE + fields.n);
    if (reply_budget(ctx) < len) {
        return nack(ctx, sub, OD_ERR_STORE_MTU);
    }

    const uint8_t err = od_slideshow_sources_set(&next);
    if (err != 0u) {
        return nack(ctx, sub, err);
    }
    uint8_t reply[SLIDESHOW_CONFIG_MAX] = { RESP_ACK, (uint8_t)CMD_STORE, sub };
    memcpy(reply + PREFIX_SIZE, fields.p, fields.n);
    return ack(ctx, reply, len);
#else
    return nack(ctx, sub, OD_ERR_STORE_UNSUPPORTED);
#endif
}

static od_cmd_result_t store_reset_report(const od_cmd_ctx_t *ctx, od_span_t fields)
{
    if (fields.n != 3u || !page_limit_valid(fields.p[2]) ||
        read_le(fields.p, 2u) == OD_STORE_REPORT_END) {
        return nack(ctx, OD_STORE_RESET_REPORT, OD_ERR_STORE_MALFORMED);
    }
#if OD_CAP_STORE_RESET_REPORT
    const uint16_t budget = reply_budget(ctx);
    if (budget < REPORT_HEAD_SIZE) {
        return nack(ctx, OD_STORE_RESET_REPORT, OD_ERR_STORE_MTU);
    }
    const uint16_t start = (uint16_t)read_le(fields.p, 2u);
    const uint8_t capacity = page_count(budget, REPORT_HEAD_SIZE, REPORT_RECORD_SIZE, fields.p[2]);
    od_store_reset_page_t page = { 0 };
    const uint8_t error = od_store_inventory_app_reset_report(start, capacity, &page);
    if (error != 0u) {
        return nack(ctx, OD_STORE_RESET_REPORT, error);
    }
    const uint8_t report_flags = OD_STORE_REPORT_IN_PROGRESS | OD_STORE_REPORT_INCOMPLETE;
    if ((page.flags & ~report_flags) != 0u ||
        (page.epoch == 0u && (page.count != 0u || page.flags != 0u)) ||
        (page.epoch != 0u && page.count == 0u)) {
        return nack(ctx, OD_STORE_RESET_REPORT, OD_ERR_STORE_IO);
    }
    const unsigned remaining = start >= page.count ? 0u : (unsigned)page.count - start;
    const uint8_t count = (uint8_t)(remaining < capacity ? remaining : capacity);
    if (remaining != 0u && count == 0u) {
        return nack(ctx, OD_STORE_RESET_REPORT, OD_ERR_STORE_MTU);
    }
    uint8_t reply[REPORT_HEAD_SIZE + OD_STORE_PAGE_MAX * REPORT_RECORD_SIZE] = {
        RESP_ACK, (uint8_t)CMD_STORE, OD_STORE_RESET_REPORT,
    };
    write_le(&reply[PREFIX_SIZE], page.epoch, 8u);
    reply[11] = page.flags;
    write_le(&reply[12], count < remaining ? start + count : OD_STORE_REPORT_END, 2u);
    reply[14] = count;
    for (uint8_t i = 0u; i < count; ++i) {
        const od_store_reset_entry_t *entry = &page.records[i];
        if (entry->id == OD_STORE_ID_NONE ||
            (entry->backend != OD_STORE_BACKEND_RAW && entry->backend != OD_STORE_BACKEND_SD) ||
            entry->outcome > OD_STORE_RESET_VERIFIED_AFTER_INCOMPLETE) {
            return nack(ctx, OD_STORE_RESET_REPORT, OD_ERR_STORE_IO);
        }
        uint8_t *record = &reply[REPORT_HEAD_SIZE + i * REPORT_RECORD_SIZE];
        record[0] = entry->id;
        record[1] = entry->backend;
        record[2] = entry->outcome;
    }
    return ack(ctx, reply, (uint16_t)(REPORT_HEAD_SIZE + count * REPORT_RECORD_SIZE));
#else
    return nack(ctx, OD_STORE_RESET_REPORT, OD_ERR_STORE_UNSUPPORTED);
#endif
}

static od_cmd_result_t store_adopt(const od_cmd_ctx_t *ctx, od_span_t fields)
{
    const uint8_t sub = OD_STORE_ADOPT;
    enum { ADOPT_REPLY_SIZE = PREFIX_SIZE + OD_STORE_REF_SIZE };
    _Static_assert(OD_STORE_REF_SIZE == 9u && ADOPT_REPLY_SIZE == 12u, "STORE ADOPT wire layout");
    if (fields.n != OD_STORE_REF_SIZE || fields.p[0] == OD_STORE_ID_NONE ||
        read_le(&fields.p[1], OD_STORE_BINDING_SIZE) == 0u) {
        return nack(ctx, sub, OD_ERR_STORE_MALFORMED);
    }
#if OD_CAP_STORE_ADOPT
    const uint8_t id = fields.p[0];
    issued_binding_t *current = find_binding(id);
    if (current == NULL || current->token != read_le(&fields.p[1], OD_STORE_BINDING_SIZE)) {
        return nack(ctx, sub, OD_ERR_STORE_STALE);
    }
    const od_store_binding_t *binding = od_store_registry_find(od_store_inventory_app_registry(), id);
    od_store_inventory_snapshot_t snapshot = { 0 };
    uint8_t error = binding == NULL ? OD_ERR_STORE_STALE :
                    od_store_inventory_app_snapshot(binding, &snapshot);
    if (error == 0u && snapshot.proof != current->proof) {
        error = OD_ERR_STORE_STALE;
    }
    if (error == OD_ERR_STORE_STALE) {
        expire_binding(current);
    }
    if (error != 0u) {
        return nack(ctx, sub, error);
    }
    if (snapshot.state == OD_STORE_STATE_QUARANTINED) {
        return nack(ctx, sub, OD_ERR_STORE_RECOVERY);
    }
    if (!readable(&snapshot)) {
        return nack(ctx, sub, OD_ERR_STORE_UNAVAILABLE);
    }
    if ((snapshot.flags & OD_STORE_FLAG_ADOPTED) != 0u) {
        return nack(ctx, sub, OD_ERR_STORE_CONFLICT);
    }
    if (!current->adopt_offered || (snapshot.flags & OD_STORE_FLAG_ADOPT) == 0u) {
        return nack(ctx, sub, OD_ERR_STORE_UNSUPPORTED);
    }

    uint8_t request_sid[sizeof s_scope.sid];
    memcpy(request_sid, s_scope.sid, sizeof request_sid);
    uint64_t proof;
    bool uncertain;
    error = od_store_adopt(binding, current->proof, s_token < UINT64_MAX,
                           reply_budget(ctx) >= ADOPT_REPLY_SIZE, &proof, &uncertain);
    if (error == 0u || error == OD_ERR_STORE_STALE || uncertain) {
        expire_binding(current);
    }

    uint8_t sid[sizeof s_scope.sid];
    uint32_t now, remaining;
    if (!od_sec2_session_snapshot(&ctx->rp, sid, &now, &remaining) ||
        memcmp(sid, request_sid, sizeof sid) != 0) {
        return OD_CMD_NACK;
    }
    if (error != 0u) {
        return nack(ctx, sub, error);
    }
    *current = (issued_binding_t){ .proof = proof, .token = ++s_token, .id = id };
    uint8_t reply[ADOPT_REPLY_SIZE] = { RESP_ACK, (uint8_t)CMD_STORE, sub, id };
    write_le(&reply[4], current->token, OD_STORE_BINDING_SIZE);
    return ack(ctx, reply, sizeof reply);
#else
    return nack(ctx, sub, OD_ERR_STORE_UNSUPPORTED);
#endif
}

#if OD_CAP_STORE_INITIALIZE
enum {
    INITIALIZE_PREPARE_FIELDS = OD_STORE_REF_SIZE,
    INITIALIZE_CONFIRM_FIELDS = OD_STORE_REF_SIZE + OD_STORE_BINDING_SIZE,
    INITIALIZE_PREPARE_REPLY = PREFIX_SIZE + OD_STORE_REF_SIZE + OD_STORE_BINDING_SIZE,
    INITIALIZE_CONFIRM_REPLY = PREFIX_SIZE + OD_STORE_REF_SIZE,
};
_Static_assert(INITIALIZE_PREPARE_FIELDS == 9u && INITIALIZE_CONFIRM_FIELDS == 17u &&
               INITIALIZE_PREPARE_REPLY == 20u && INITIALIZE_CONFIRM_REPLY == 12u,
               "STORE INITIALIZE wire layout");

static bool initialize_shape(od_span_t fields, size_t size)
{
    return fields.n == size && fields.p[0] != OD_STORE_ID_NONE &&
           read_le(&fields.p[1], OD_STORE_BINDING_SIZE) != 0u;
}

/* Steps 2 to 4 of the 13.2 refusal order, from coherent evidence without opening the medium. */
static uint8_t initialize_reference(od_span_t fields, issued_binding_t **current,
                                    const od_store_binding_t **binding)
{
    *current = find_binding(fields.p[0]);
    if (*current == NULL || (*current)->token != read_le(&fields.p[1], OD_STORE_BINDING_SIZE)) {
        return OD_ERR_STORE_STALE;
    }
    *binding = od_store_registry_find(od_store_inventory_app_registry(), fields.p[0]);
    od_store_inventory_snapshot_t snapshot = { 0 };
    uint8_t error = *binding == NULL ? OD_ERR_STORE_STALE :
                    od_store_inventory_app_snapshot(*binding, &snapshot);
    if (error == 0u && snapshot.proof != (*current)->proof) {
        error = OD_ERR_STORE_STALE;
    }
    if (error == OD_ERR_STORE_STALE) {
        expire_binding(*current);
    }
    if (error != 0u) {
        return error;
    }
    if (snapshot.state == OD_STORE_STATE_QUARANTINED) {
        return OD_ERR_STORE_RECOVERY;
    }
    if (snapshot.state == OD_STORE_STATE_ABSENT || snapshot.state == OD_STORE_STATE_UNKNOWN) {
        return OD_ERR_STORE_UNAVAILABLE;
    }
    if (readable(&snapshot)) {
        return OD_ERR_STORE_CONFLICT;
    }
    if (!initializable(*binding, &snapshot)) {
        return OD_ERR_STORE_UNSUPPORTED;
    }
    /* Not specified by 13.2: the binding must come from an INFO that showed this owner the
     * INITIALIZE flag. Without this check a binding issued while the flag was hidden (claim
     * mode) would be accepted once the store is otherwise initializable. */
    if (!(*current)->initialize_offered) {
        return OD_ERR_STORE_UNSUPPORTED;
    }
    return 0u;
}

/* Reply only to the session that sent the request, as for adoption. */
static bool same_session(const od_cmd_ctx_t *ctx, const uint8_t request_sid[16], uint32_t *now)
{
    uint8_t sid[sizeof s_scope.sid];
    uint32_t remaining;
    return od_sec2_session_snapshot(&ctx->rp, sid, now, &remaining) &&
           memcmp(sid, request_sid, sizeof sid) == 0;
}

/* The preparation consumed by the CONFIRM in progress, for authorization rechecks. */
static const prepared_t *s_confirming;

bool od_store_initialize_authorized(const od_cmd_ctx_t *ctx)
{
    const prepared_t *prepared = s_confirming;
    const issued_binding_t *current = prepared == NULL ? NULL : find_binding(prepared->id);
    uint32_t now;
    return current != NULL && current->token == prepared->binding && is_owner(ctx) &&
           same_session(ctx, prepared->sid, &now) &&
           (uint32_t)(now - prepared->issued_ms) < INITIALIZE_EXPIRY_MS;
}

static od_cmd_result_t store_initialize_prepare(const od_cmd_ctx_t *ctx, od_span_t fields)
{
    const uint8_t sub = OD_STORE_INITIALIZE_PREPARE;
    /* Not specified by 13.2: any PREPARE, even a refused one, cancels the pending
     * preparation. The alternative keeps it until a new preparation is issued. */
    od_store_initialize_cancel();
    if (!initialize_shape(fields, INITIALIZE_PREPARE_FIELDS)) {
        return nack(ctx, sub, OD_ERR_STORE_MALFORMED);
    }
    issued_binding_t *current;
    const od_store_binding_t *binding;
    uint8_t error = initialize_reference(fields, &current, &binding);
    if (error != 0u) {
        return nack(ctx, sub, error);
    }

    uint8_t request_sid[sizeof s_scope.sid];
    memcpy(request_sid, s_scope.sid, sizeof request_sid);
    od_store_initialize_pin_t pin;
    error = od_store_initialize_prepare(binding, current->proof, s_token < UINT64_MAX,
                                        reply_budget(ctx) >= INITIALIZE_PREPARE_REPLY, &pin);
    if (error == OD_ERR_STORE_STALE) {
        expire_binding(current);
    }
    uint32_t now;
    if (!same_session(ctx, request_sid, &now)) {
        return OD_CMD_NACK;
    }
    if (error != 0u) {
        return nack(ctx, sub, error);
    }

    s_prepared.pin = pin;
    memcpy(s_prepared.sid, request_sid, sizeof s_prepared.sid);
    s_prepared.binding = current->token;
    s_prepared.token = ++s_token;
    s_prepared.issued_ms = now;
    s_prepared.id = current->id;
    uint8_t reply[INITIALIZE_PREPARE_REPLY] = { RESP_ACK, (uint8_t)CMD_STORE, sub };
    memcpy(&reply[PREFIX_SIZE], fields.p, OD_STORE_REF_SIZE);
    write_le(&reply[PREFIX_SIZE + OD_STORE_REF_SIZE], s_prepared.token, OD_STORE_BINDING_SIZE);
    const od_cmd_result_t result = ack(ctx, reply, sizeof reply);
    if (result != OD_CMD_OK) {
        od_store_initialize_cancel();
    }
    return result;
}

static od_cmd_result_t store_initialize_confirm(const od_cmd_ctx_t *ctx, od_span_t fields)
{
    const uint8_t sub = OD_STORE_INITIALIZE_CONFIRM;
    /* Every confirmation attempt consumes the preparation, before its body is examined. */
    const prepared_t prepared = s_prepared;
    od_store_initialize_cancel();
    if (!initialize_shape(fields, INITIALIZE_CONFIRM_FIELDS)) {
        return nack(ctx, sub, OD_ERR_STORE_MALFORMED);
    }
    issued_binding_t *current;
    const od_store_binding_t *binding;
    uint8_t error = initialize_reference(fields, &current, &binding);
    if (error != 0u) {
        return nack(ctx, sub, error);
    }

    uint8_t request_sid[sizeof s_scope.sid];
    memcpy(request_sid, s_scope.sid, sizeof request_sid);
    const bool for_reference = prepared.token != 0u && prepared.id == current->id &&
                               prepared.binding == current->token;
    s_confirming = for_reference ? &prepared : NULL;
    const bool token_valid = for_reference &&
        read_le(&fields.p[OD_STORE_REF_SIZE], OD_STORE_BINDING_SIZE) == prepared.token &&
        od_store_initialize_authorized(ctx);
    uint64_t proof;
    bool uncertain;
    error = od_store_initialize_confirm(ctx, binding, current->proof,
                                        for_reference ? &prepared.pin : NULL, token_valid,
                                        s_token < UINT64_MAX,
                                        reply_budget(ctx) >= INITIALIZE_CONFIRM_REPLY,
                                        &proof, &uncertain);
    s_confirming = NULL;
    if (error == 0u || error == OD_ERR_STORE_STALE || uncertain) {
        expire_binding(current);
    }
    uint32_t now;
    if (!same_session(ctx, request_sid, &now)) {
        return OD_CMD_NACK;
    }
    if (error != 0u) {
        return nack(ctx, sub, error);
    }
    *current = (issued_binding_t){ .proof = proof, .token = ++s_token, .id = fields.p[0] };
    uint8_t reply[INITIALIZE_CONFIRM_REPLY] = { RESP_ACK, (uint8_t)CMD_STORE, sub, fields.p[0] };
    write_le(&reply[PREFIX_SIZE + 1u], current->token, OD_STORE_BINDING_SIZE);
    return ack(ctx, reply, sizeof reply);
}
#endif

#if OD_CAP_STORE_ERASE
static od_cmd_result_t store_erase(const od_cmd_ctx_t *ctx, uint8_t sub, od_span_t fields)
{
    enum {
        ERASE_FIELDS = OD_STORE_REF_SIZE + 1u + 1u + 8u,
        ERASE_REPLY = PREFIX_SIZE + OD_STORE_REF_SIZE + 1u,
        ERASE_ALL_REPLY = PREFIX_SIZE + OD_STORE_REF_SIZE,
    };
    _Static_assert(PREFIX_SIZE + ERASE_FIELDS == 22u && ERASE_REPLY == 13u &&
                   ERASE_ALL_REPLY == 12u, "STORE ERASE wire layout");
    _Static_assert(OD_FLASH_SLOT_COUNT_MAX == 0xF0u, "STORE ERASE index range");

    const bool all = sub == OD_STORE_ERASE_ALL;
    if (fields.n != (all ? OD_STORE_REF_SIZE : ERASE_FIELDS) || fields.p[0] == OD_STORE_ID_NONE ||
        read_le(&fields.p[1], OD_STORE_BINDING_SIZE) == 0u ||
        (!all && fields.p[OD_STORE_REF_SIZE] >= OD_FLASH_SLOT_COUNT_MAX)) {
        return nack(ctx, sub, OD_ERR_STORE_MALFORMED);
    }
    issued_binding_t *current = find_binding(fields.p[0]);
    if (current == NULL || current->token != read_le(&fields.p[1], OD_STORE_BINDING_SIZE)) {
        return nack(ctx, sub, OD_ERR_STORE_STALE);
    }
    const od_store_binding_t *binding =
        od_store_registry_find(od_store_inventory_app_registry(), current->id);
    od_store_inventory_snapshot_t snapshot = { 0 };
    uint8_t error = binding == NULL ? OD_ERR_STORE_STALE :
                    od_store_inventory_app_snapshot(binding, &snapshot);
    if (error == 0u && snapshot.proof != current->proof) {
        error = OD_ERR_STORE_STALE;
    }
#if OD_STORE_ORDERED_NAV
    if (error == 0u && od_store_display_proof_invalidated(current->id, current->proof)) {
        error = OD_ERR_STORE_STALE;
    }
#endif
    if (error == 0u && snapshot.state == OD_STORE_STATE_QUARANTINED) {
        error = OD_ERR_STORE_RECOVERY;
    } else if (error == 0u && (snapshot.state == OD_STORE_STATE_ABSENT ||
                               snapshot.state == OD_STORE_STATE_UNKNOWN)) {
        error = OD_ERR_STORE_UNAVAILABLE;
    } else if (error == 0u && (snapshot.flags & OD_STORE_FLAG_ADOPTED) == 0u) {
        error = OD_ERR_STORE_FORBIDDEN;
    } else if (error == 0u &&
               (snapshot.state != OD_STORE_STATE_AVAILABLE ||
                (snapshot.flags & (all ? OD_STORE_FLAG_ERASE_ALL : OD_STORE_FLAG_ERASE)) == 0u ||
                (!all && (snapshot.flags &
                          (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL)) == 0u))) {
        error = OD_ERR_STORE_UNSUPPORTED;
    } else if (error == 0u && (snapshot.slot_count > OD_STORE_SLOT_MAX ||
                               snapshot.slot_count > OD_FLASH_SLOT_COUNT_MAX)) {
        error = OD_ERR_STORE_IO;
    }
    if (error == 0u) {
        const od_store_erase_guard_t guard = all ? (od_store_erase_guard_t){ 0 } :
            (od_store_erase_guard_t){
                .state = fields.p[OD_STORE_REF_SIZE + 1u],
                .digest = (uint32_t)read_le(&fields.p[OD_STORE_REF_SIZE + 2u], 4u),
                .fingerprint = (uint32_t)read_le(&fields.p[OD_STORE_REF_SIZE + 6u], 4u),
            };
        error = od_store_erase_qualified(
            binding, &snapshot, all ? (uint8_t)OD_STORE_ERASE_EVERY : fields.p[OD_STORE_REF_SIZE],
            &guard, reply_budget(ctx) >= (all ? ERASE_ALL_REPLY : ERASE_REPLY));
    }
    if (error == OD_ERR_STORE_STALE) {
        expire_binding(current);
    }
    if (error != 0u) {
        return nack(ctx, sub, error);
    }
    uint8_t reply[ERASE_REPLY] = { RESP_ACK, (uint8_t)CMD_STORE, sub };
    memcpy(&reply[PREFIX_SIZE], fields.p, all ? OD_STORE_REF_SIZE : OD_STORE_REF_SIZE + 1u);
    return ack(ctx, reply, all ? ERASE_ALL_REPLY : ERASE_REPLY);
}
#endif

static od_cmd_result_t store_recover(const od_cmd_ctx_t *ctx, uint8_t sub, od_span_t fields)
{
    if (fields.n != RECOVERY_FIELDS_SIZE) {
        return nack(ctx, sub, OD_ERR_STORE_MALFORMED);
    }
    const uint64_t epoch = read_le(fields.p, 8u);
    const uint16_t index = (uint16_t)read_le(&fields.p[8], 2u);
    if (epoch == 0u || index == OD_STORE_REPORT_END) {
        return nack(ctx, sub, OD_ERR_STORE_MALFORMED);
    }
#if OD_CAP_STORE_RESET_RETRY || OD_CAP_STORE_RETIRE
    if (sub == OD_STORE_RESET_RETRY ? !OD_CAP_STORE_RESET_RETRY : !OD_CAP_STORE_RETIRE) {
        return nack(ctx, sub, OD_ERR_STORE_UNSUPPORTED);
    }
    const bool reply_fits = reply_budget(ctx) >= RECOVERY_REPLY_SIZE;
    const uint8_t error = od_store_reset_recover_entry(sub, ctx, epoch, index, reply_fits);
    if (error != 0u) {
        return nack(ctx, sub, error);
    }
    uint8_t reply[RECOVERY_REPLY_SIZE] = { RESP_ACK, (uint8_t)CMD_STORE, sub };
    memcpy(&reply[PREFIX_SIZE], fields.p, RECOVERY_FIELDS_SIZE);
    return ack(ctx, reply, sizeof reply);
#else
    return nack(ctx, sub, OD_ERR_STORE_UNSUPPORTED);
#endif
}

od_cmd_result_t od_cmd_store(const od_cmd_ctx_t *ctx, od_span_t body)
{
    od_span_t prefix;
    od_span_t fields;
    if (!od_span_split(body, 1u, &prefix, &fields)) {
        return nack(ctx, 0u, OD_ERR_STORE_MALFORMED);
    }
    const uint8_t sub = prefix.p[0];
    if ((sub >= OD_STORE_ADOPT && sub <= OD_STORE_RETIRE) || sub == OD_STORE_SLIDESHOW_CONFIG) {
        if (!is_owner(ctx)) {
            return nack(ctx, sub, OD_ERR_STORE_FORBIDDEN);
        }
    }
    if (!scope_live(ctx)) {
        return OD_CMD_NACK;
    }
    switch (sub) {
    case OD_STORE_LIST:
        return store_list(ctx, fields);
    case OD_STORE_INFO:
        return store_info(ctx, fields);
    case OD_STORE_SLIDESHOW_INFO:
        return store_slideshow_info(ctx, fields);
    case OD_STORE_SLIDESHOW_CONFIG:
        return store_slideshow_config(ctx, fields);
    case OD_STORE_SLOT_LIST:
    case OD_STORE_SLOT_DETAIL:
        return store_slots(ctx, sub, fields);
#if OD_CAP_STORE_DISPLAY
    case OD_STORE_DISPLAY:
        return store_display(ctx, fields);
#endif
#if OD_CAP_STORE_WRITE
    case OD_STORE_WRITE_START:
        return store_write_start(ctx, fields);
#endif
    case OD_STORE_ADOPT:
        return store_adopt(ctx, fields);
#if OD_CAP_STORE_INITIALIZE
    case OD_STORE_INITIALIZE_PREPARE:
        return store_initialize_prepare(ctx, fields);
    case OD_STORE_INITIALIZE_CONFIRM:
        return store_initialize_confirm(ctx, fields);
#endif
#if OD_CAP_STORE_ERASE
    case OD_STORE_ERASE:
    case OD_STORE_ERASE_ALL:
        return store_erase(ctx, sub, fields);
#endif
    case OD_STORE_RESET_REPORT:
        return store_reset_report(ctx, fields);
    case OD_STORE_RESET_RETRY:
    case OD_STORE_RETIRE:
        return store_recover(ctx, sub, fields);
    default:
        return nack(ctx, sub, OD_ERR_STORE_UNSUPPORTED);
    }
}
#endif /* OD_CAP_STORE_INVENTORY */
