#include "od_slot_hint.h"

#if OD_CAP_SLOT_HINTS
#include <string.h>

#include "od_config_store.h"

_Static_assert(OD_SLOT_HINT_ENTRIES == 1u || OD_SLOT_HINT_ENTRIES == 4u,
               "hint capacity is one or four entries");

static od_slot_hint_ctx_t s_hints;

static bool same_identity(const od_slot_hint_identity_t *a, const od_slot_hint_identity_t *b)
{
    return a->medium == b->medium && a->start == b->start && a->length == b->length &&
           a->config_crc == b->config_crc &&
#if OD_SLOT_HINT_PERSIST
           memcmp(a->owner, b->owner, sizeof a->owner) == 0 &&
#endif
           memcmp(a->board, b->board, sizeof a->board) == 0 &&
           memcmp(a->serial, b->serial, sizeof a->serial) == 0;
}

static bool id_valid(const uint8_t *id)
{
    uint8_t any = 0u;
    uint8_t all = 0xffu;
    for (unsigned i = 0u; i < OD_SLOT_HINT_ID_SIZE; ++i) {
        any |= id[i];
        all &= id[i];
    }
    return any != 0u && all != 0xffu;
}

static bool identity_valid(const od_slot_hint_identity_t *identity)
{
    return identity != NULL && identity->medium != 0u && identity->length != 0u &&
           identity->length <= UINT32_MAX - identity->start &&
#if OD_SLOT_HINT_PERSIST
           id_valid(identity->owner) &&
#endif
           id_valid(identity->board) && id_valid(identity->serial);
}

static bool in_range(uint8_t head, uint8_t first, uint8_t count)
{
    return head >= first && (unsigned)(head - first) < count;
}

static void remove_at(od_slot_hint_ctx_t *ctx, uint8_t index)
{
    for (uint8_t i = index; i + 1u < ctx->count; ++i) {
        ctx->heads[i] = ctx->heads[i + 1u];
        ctx->digests[i] = ctx->digests[i + 1u];
        ctx->keys[i] = ctx->keys[i + 1u];
    }
    --ctx->count;
}

#if OD_SLOT_HINT_PERSIST
enum { RECORD_HEADS = 64u, RECORD_DIGESTS = RECORD_HEADS + OD_SLOT_HINT_ENTRIES,
       RECORD_KEYS = RECORD_DIGESTS + 4u * OD_SLOT_HINT_ENTRIES,
       RECORD_CHECK = RECORD_KEYS + 4u * OD_SLOT_HINT_ENTRIES };

_Static_assert(RECORD_CHECK + 4u == OD_SLOT_HINT_RECORD_BYTES, "hint record size");

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void encode(const od_slot_hint_ctx_t *ctx, uint8_t *record)
{
    memset(record, 0, OD_SLOT_HINT_RECORD_BYTES);
    record[0] = 2u;
    record[1] = ctx->identity.medium;
    record[2] = ctx->count;
    record[3] = OD_SLOT_HINT_ENTRIES;
    memcpy(record + 4, ctx->identity.board, OD_SLOT_HINT_ID_SIZE);
    memcpy(record + 20, ctx->identity.serial, OD_SLOT_HINT_ID_SIZE);
    put32(record + 36, ctx->identity.start);
    put32(record + 40, ctx->identity.length);
    put32(record + 44, ctx->identity.config_crc);
    memcpy(record + 48, ctx->identity.owner, OD_SLOT_HINT_ID_SIZE);
    memset(record + RECORD_HEADS, 0xff, OD_SLOT_HINT_ENTRIES);
    for (uint8_t i = 0u; i < ctx->count; ++i) {
        record[RECORD_HEADS + i] = ctx->heads[i];
        put32(record + RECORD_DIGESTS + 4u * i, ctx->digests[i]);
        put32(record + RECORD_KEYS + 4u * i, ctx->keys[i]);
    }
    put32(record + RECORD_CHECK, od_config_store_crc32(record, RECORD_CHECK));
}

static bool valid_record(const uint8_t *record)
{
    const uint8_t count = record[2];
    if (record[0] != 2u || record[1] == 0u || count == 0u || count > OD_SLOT_HINT_ENTRIES ||
        record[3] != OD_SLOT_HINT_ENTRIES ||
        get32(record + RECORD_CHECK) != od_config_store_crc32(record, RECORD_CHECK)) {
        return false;
    }
    for (uint8_t i = 0u; i < OD_SLOT_HINT_ENTRIES; ++i) {
        const uint8_t head = record[RECORD_HEADS + i];
        if ((head == UINT8_MAX) != (i >= count)) {
            return false;
        }
        for (uint8_t j = 0u; j < i && i < count; ++j) {
            if (record[RECORD_HEADS + j] == head) {
                return false;
            }
        }
    }
    return true;
}

static bool record_matches(const od_slot_hint_ctx_t *ctx, const uint8_t *record)
{
    return ctx->bound && record[1] == ctx->identity.medium &&
           memcmp(record + 4, ctx->identity.board, OD_SLOT_HINT_ID_SIZE) == 0 &&
           memcmp(record + 20, ctx->identity.serial, OD_SLOT_HINT_ID_SIZE) == 0 &&
           get32(record + 36) == ctx->identity.start &&
           get32(record + 40) == ctx->identity.length &&
           get32(record + 44) == ctx->identity.config_crc &&
           memcmp(record + 48, ctx->identity.owner, OD_SLOT_HINT_ID_SIZE) == 0;
}

static bool replace_record(const od_slot_hint_ctx_t *ctx, od_span_t bytes, bool required)
{
#if OD_RAW_STORE_CONTEXTS
    if (ctx != &s_hints) {
        return od_slot_hint_ctx_app_replace(ctx->route, bytes, required);
    }
#else
    (void)ctx;
#endif
    return od_slot_hint_app_replace(bytes, required);
}

static od_slot_hint_read_t read_record(const od_slot_hint_ctx_t *ctx, uint8_t *record)
{
    const od_mut_span_t out = od_mut_span_make(record, OD_SLOT_HINT_RECORD_BYTES);
#if OD_RAW_STORE_CONTEXTS
    const od_slot_hint_read_t result = ctx == &s_hints ? od_slot_hint_app_read(out) :
                                      od_slot_hint_ctx_app_read(ctx->route, out);
#else
    (void)ctx;
    const od_slot_hint_read_t result = od_slot_hint_app_read(out);
#endif
    return result == OD_SLOT_HINT_RECORD && !valid_record(record) ? OD_SLOT_HINT_IO : result;
}

static void import_record(od_slot_hint_ctx_t *ctx)
{
    uint8_t record[OD_SLOT_HINT_RECORD_BYTES];
    if (read_record(ctx, record) != OD_SLOT_HINT_RECORD || !record_matches(ctx, record)) {
        return;
    }
    for (uint8_t i = 0u; i < record[2]; ++i) {
        ctx->heads[i] = record[RECORD_HEADS + i];
        ctx->digests[i] = get32(record + RECORD_DIGESTS + 4u * i);
        ctx->keys[i] = get32(record + RECORD_KEYS + 4u * i);
    }
    ctx->count = record[2];
}

static bool clear_record(const od_slot_hint_ctx_t *ctx)
{
    uint8_t record[OD_SLOT_HINT_RECORD_BYTES];
    return replace_record(ctx, od_span_none(), true) &&
           read_record(ctx, record) == OD_SLOT_HINT_EMPTY;
}

static bool invalidate_record(const od_slot_hint_ctx_t *ctx, uint8_t first, uint8_t count, bool all)
{
    uint8_t record[OD_SLOT_HINT_RECORD_BYTES];
    const od_slot_hint_read_t result = read_record(ctx, record);
    if (result == OD_SLOT_HINT_EMPTY) {
        return true;
    }
    if (all || result != OD_SLOT_HINT_RECORD || !record_matches(ctx, record)) {
        return clear_record(ctx);
    }
    for (uint8_t i = 0u; i < record[2]; ++i) {
        if (in_range(record[RECORD_HEADS + i], first, count)) {
            return clear_record(ctx);
        }
    }
    return true;
}

static bool retire_record(const od_slot_hint_ctx_t *ctx, uint8_t head, uint32_t digest,
                          uint32_t key, bool ram_match)
{
    uint8_t record[OD_SLOT_HINT_RECORD_BYTES];
    const od_slot_hint_read_t result = read_record(ctx, record);
    if (result == OD_SLOT_HINT_EMPTY) {
        return true;
    }
    if (result != OD_SLOT_HINT_RECORD || !record_matches(ctx, record)) {
        /* Persistence is a cache miss unless RAM already identified this hint. */
        return !ram_match || clear_record(ctx);
    }
    for (uint8_t i = 0u; i < record[2]; ++i) {
        if (record[RECORD_HEADS + i] == head &&
            get32(record + RECORD_DIGESTS + 4u * i) == digest &&
            get32(record + RECORD_KEYS + 4u * i) == key) {
            return clear_record(ctx);
        }
    }
    return true;
}
#endif

#if OD_RAW_STORE_CONTEXTS
#define HINT_SCOPE
#else
#define HINT_SCOPE static inline

HINT_SCOPE bool od_slot_hint_ctx_clear(od_slot_hint_ctx_t *ctx);
#endif

HINT_SCOPE void od_slot_hint_ctx_bind(od_slot_hint_ctx_t *ctx, const od_slot_hint_identity_t *identity,
                                     uint32_t generation)
{
    if (!identity_valid(identity)) {
        ctx->bound = false;
        ctx->count = 0u;
        return;
    }
    if (ctx->bound && same_identity(&ctx->identity, identity) &&
        ctx->generation == generation) {
        return;
    }
#if OD_SLOT_HINT_PERSIST
    const bool initial = !ctx->imported;
    if (ctx->bound) {
        /* A different confirmed store or config must retire its old record.
         * A failed retirement cannot import it under the new binding. */
        (void)od_slot_hint_ctx_clear(ctx);
    }
    ctx->imported = true;
#endif
    ctx->bound = true;
    ctx->count = 0u;
    ctx->generation = generation;
    ctx->identity = *identity;
#if OD_SLOT_HINT_PERSIST
    if (initial) {
        import_record(ctx);
    }
#endif
}

HINT_SCOPE bool od_slot_hint_ctx_contains(const od_slot_hint_ctx_t *ctx, uint8_t head, uint32_t digest,
                                         uint32_t key)
{
    for (uint8_t i = 0u; i < ctx->count; ++i) {
        if (ctx->heads[i] == head && ctx->digests[i] == digest &&
            ctx->keys[i] == key) {
            return true;
        }
    }
    return false;
}

HINT_SCOPE void od_slot_hint_ctx_record(od_slot_hint_ctx_t *ctx, uint8_t head, uint32_t digest, uint32_t key)
{
    if (!ctx->bound || head == UINT8_MAX || od_slot_hint_ctx_contains(ctx, head, digest, key)) {
        return;
    }
    for (uint8_t i = 0u; i < ctx->count; ++i) {
        if (ctx->heads[i] == head) {
            remove_at(ctx, i);
            break;
        }
    }
    if (ctx->count == OD_SLOT_HINT_ENTRIES) {
        remove_at(ctx, 0u);
    }
    const uint8_t i = ctx->count++;
    ctx->heads[i] = head;
    ctx->digests[i] = digest;
    ctx->keys[i] = key;
}

HINT_SCOPE bool od_slot_hint_ctx_retire(od_slot_hint_ctx_t *ctx, uint8_t head, uint32_t digest, uint32_t key)
{
#if OD_SLOT_HINT_PERSIST
    if (!retire_record(ctx, head, digest, key, od_slot_hint_ctx_contains(ctx, head, digest, key))) {
        return false;
    }
#endif
    for (uint8_t i = 0u; i < ctx->count; ++i) {
        if (ctx->heads[i] == head && ctx->digests[i] == digest &&
            ctx->keys[i] == key) {
            remove_at(ctx, i);
            break;
        }
    }
    return true;
}

HINT_SCOPE bool od_slot_hint_ctx_invalidate(od_slot_hint_ctx_t *ctx, uint8_t first, uint8_t count)
{
    if (count == 0u) {
        return true;
    }
#if OD_SLOT_HINT_PERSIST
    if (!invalidate_record(ctx, first, count, false)) {
        return false;
    }
#endif
    for (uint8_t i = 0u; i < ctx->count;) {
        if (in_range(ctx->heads[i], first, count)) {
            remove_at(ctx, i);
        } else {
            ++i;
        }
    }
    return true;
}

HINT_SCOPE bool od_slot_hint_ctx_clear(od_slot_hint_ctx_t *ctx)
{
#if OD_SLOT_HINT_PERSIST
    if (!invalidate_record(ctx, 0u, 0u, true)) {
        return false;
    }
#endif
    ctx->count = 0u;
#if OD_SLOT_HINT_PERSIST
    ctx->imported = true;
#endif
    return true;
}

HINT_SCOPE bool od_slot_hint_ctx_flush(const od_slot_hint_ctx_t *ctx)
{
#if OD_SLOT_HINT_PERSIST
    uint8_t saved[OD_SLOT_HINT_RECORD_BYTES];
    uint8_t current[OD_SLOT_HINT_RECORD_BYTES];
    if (!ctx->bound || ctx->count == 0u) {
        return true;
    }
    const od_slot_hint_read_t result = read_record(ctx, saved);
    if (result == OD_SLOT_HINT_IO) {
        return false;
    }
    encode(ctx, current);
    if (result == OD_SLOT_HINT_RECORD && memcmp(saved, current, sizeof saved) == 0) {
        return true;
    }
    /* Optional eviction never rewrites a durable record. After the first save
     * only a required invalidation removes it, bounding writes per repair. */
    return result == OD_SLOT_HINT_EMPTY &&
           replace_record(ctx, od_span_make(current, sizeof current), false) &&
           read_record(ctx, saved) == OD_SLOT_HINT_RECORD &&
           memcmp(saved, current, sizeof saved) == 0;
#else
    (void)ctx;
    return true;
#endif
}

#undef HINT_SCOPE

#if OD_RAW_STORE_CONTEXTS
void od_slot_hint_ctx_init(od_slot_hint_ctx_t *ctx, uint8_t route)
{
    memset(ctx, 0, sizeof *ctx);
#if OD_SLOT_HINT_PERSIST
    ctx->route = route;
#else
    (void)route;
#endif
}
#endif

void od_slot_hint_bind(const od_slot_hint_identity_t *identity, uint32_t generation)
{
    od_slot_hint_ctx_bind(&s_hints, identity, generation);
}

bool od_slot_hint_contains(uint8_t head, uint32_t digest, uint32_t key)
{
    return od_slot_hint_ctx_contains(&s_hints, head, digest, key);
}

void od_slot_hint_record(uint8_t head, uint32_t digest, uint32_t key)
{
    od_slot_hint_ctx_record(&s_hints, head, digest, key);
}

bool od_slot_hint_retire(uint8_t head, uint32_t digest, uint32_t key)
{
    return od_slot_hint_ctx_retire(&s_hints, head, digest, key);
}

bool od_slot_hint_invalidate(uint8_t first, uint8_t count)
{
    return od_slot_hint_ctx_invalidate(&s_hints, first, count);
}

bool od_slot_hint_clear(void)
{
    return od_slot_hint_ctx_clear(&s_hints);
}

bool od_slot_hint_flush(void)
{
    return od_slot_hint_ctx_flush(&s_hints);
}
#endif /* OD_CAP_SLOT_HINTS */
