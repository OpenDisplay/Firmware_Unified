#ifndef OD_SLOT_HINT_H
#define OD_SLOT_HINT_H

#include "od_caps.h"
#include "od_span.h"

#ifndef OD_CAP_SLOT_HINTS
#define OD_CAP_SLOT_HINTS 0
#endif
#ifndef OD_SLOT_HINT_ENTRIES
#define OD_SLOT_HINT_ENTRIES 4
#endif
#ifndef OD_SLOT_HINT_PERSIST
#define OD_SLOT_HINT_PERSIST 0
#endif

#if OD_SLOT_HINT_PERSIST && !OD_CAP_SLOT_HINTS
#error "Persistent hints require OD_CAP_SLOT_HINTS"
#endif

#if OD_CAP_SLOT_HINTS
#ifdef __cplusplus
extern "C" {
#endif

#define OD_SLOT_HINT_ID_SIZE 16u
#define OD_SLOT_HINT_RECORD_BYTES (68u + 9u * OD_SLOT_HINT_ENTRIES)

typedef struct {
    uint8_t board[OD_SLOT_HINT_ID_SIZE];
    uint8_t serial[OD_SLOT_HINT_ID_SIZE];
    uint32_t start;
    uint32_t length;
    uint32_t config_crc;
    uint8_t medium;
#if OD_SLOT_HINT_PERSIST
    uint8_t owner[OD_SLOT_HINT_ID_SIZE];
#endif
} od_slot_hint_identity_t;

typedef struct {
    uint32_t digests[OD_SLOT_HINT_ENTRIES];
    uint32_t keys[OD_SLOT_HINT_ENTRIES];
    uint8_t heads[OD_SLOT_HINT_ENTRIES];
    uint8_t count;
    od_slot_hint_identity_t identity;
    uint32_t generation;
    bool bound;
#if OD_SLOT_HINT_PERSIST
    bool imported;
#if OD_RAW_STORE_CONTEXTS
    uint8_t route;
#endif
#endif
} od_slot_hint_ctx_t;

/* The store/config owner serializes all calls, including flush, with storage
 * mutation. Bind only after independently proving the physical selection and
 * the checked config. Lookup additionally requires a fresh structural match.
 * A generation change within a boot drops the RAM entries. */
void od_slot_hint_bind(const od_slot_hint_identity_t *identity, uint32_t generation);
bool od_slot_hint_contains(uint8_t head, uint32_t digest, uint32_t key);
void od_slot_hint_record(uint8_t head, uint32_t digest, uint32_t key);
/* After successful verification, retire a matching hint even if evicted from
 * RAM. Unreadable or stale persistence matters only if RAM has a match. */
bool od_slot_hint_retire(uint8_t head, uint32_t digest, uint32_t key);

/* Before a media mutation, require success. A failed or malformed persistent
 * read requires a full clear. Factory reset still scrubs on clear failure. */
bool od_slot_hint_invalidate(uint8_t first, uint8_t count);
bool od_slot_hint_clear(void);

/* Optional cursor-save companion. Call only within the storage owner and a
 * budgeted idle slot. It serializes current state, with no pending write. */
bool od_slot_hint_flush(void);

#if OD_RAW_STORE_CONTEXTS
/* Initialize before use. Each live context needs its own stable persistence
 * route. The same serialization and binding rules apply to these operations. */
void od_slot_hint_ctx_init(od_slot_hint_ctx_t *ctx, uint8_t route);
void od_slot_hint_ctx_bind(od_slot_hint_ctx_t *ctx, const od_slot_hint_identity_t *identity,
                          uint32_t generation);
bool od_slot_hint_ctx_contains(const od_slot_hint_ctx_t *ctx, uint8_t head, uint32_t digest,
                              uint32_t key);
void od_slot_hint_ctx_record(od_slot_hint_ctx_t *ctx, uint8_t head, uint32_t digest, uint32_t key);
bool od_slot_hint_ctx_retire(od_slot_hint_ctx_t *ctx, uint8_t head, uint32_t digest, uint32_t key);
bool od_slot_hint_ctx_invalidate(od_slot_hint_ctx_t *ctx, uint8_t first, uint8_t count);
bool od_slot_hint_ctx_clear(od_slot_hint_ctx_t *ctx);
bool od_slot_hint_ctx_flush(const od_slot_hint_ctx_t *ctx);
#endif

#if OD_SLOT_HINT_PERSIST
typedef enum {
    OD_SLOT_HINT_IO,
    OD_SLOT_HINT_EMPTY,
    OD_SLOT_HINT_RECORD
} od_slot_hint_read_t;

/* Read EMPTY only for a proven absent record. Replace atomically and complete
 * before returning. A zero-length write means durable removal. The backend
 * budgets writes and may refuse optional saves. Before allowing one, reserve
 * budget for the invalidation it can subsequently require. Fail closed on
 * readback or write failure. The record lives outside ownership-reset wipes,
 * and the persistence binding must prevent import by a new owner after a failed
 * invalidation. */
od_slot_hint_read_t od_slot_hint_app_read(od_mut_span_t out);
bool od_slot_hint_app_replace(od_span_t bytes, bool required);
#if OD_RAW_STORE_CONTEXTS
od_slot_hint_read_t od_slot_hint_ctx_app_read(uint8_t route, od_mut_span_t out);
bool od_slot_hint_ctx_app_replace(uint8_t route, od_span_t bytes, bool required);
#endif

/* Full config identity stable across boot, checked under the config hold. */
bool od_slot_hint_app_config_fingerprint(uint32_t generation, uint32_t *out);
/* Unique durable ID for the current ownership lifetime. Rotate at turnover,
 * before publishing an owner. Return false if no ownership ID is proven. */
bool od_slot_hint_app_owner_id(uint8_t owner[OD_SLOT_HINT_ID_SIZE]);
#endif

#ifdef __cplusplus
}
#endif
#endif /* OD_CAP_SLOT_HINTS */
#endif /* OD_SLOT_HINT_H */
