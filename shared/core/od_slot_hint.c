#include "od_slot_hint.h"

#if OD_CAP_SLOT_HINTS
#include <string.h>

#include "od_config_store.h"

_Static_assert(OD_SLOT_HINT_ENTRIES == 1u || OD_SLOT_HINT_ENTRIES == 4u,
               "hint capacity is one or four entries");

static struct {
    uint32_t digests[OD_SLOT_HINT_ENTRIES];
    uint32_t keys[OD_SLOT_HINT_ENTRIES];
    uint8_t heads[OD_SLOT_HINT_ENTRIES];
    uint8_t count;
    od_slot_hint_identity_t identity;
    uint32_t generation;
    bool bound;
#if OD_SLOT_HINT_PERSIST
    bool imported;
#endif
} s_hints;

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

static void remove_at(uint8_t index)
{
    for (uint8_t i = index; i + 1u < s_hints.count; ++i) {
        s_hints.heads[i] = s_hints.heads[i + 1u];
        s_hints.digests[i] = s_hints.digests[i + 1u];
        s_hints.keys[i] = s_hints.keys[i + 1u];
    }
    --s_hints.count;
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

static void encode(uint8_t *record)
{
    memset(record, 0, OD_SLOT_HINT_RECORD_BYTES);
    record[0] = 2u;
    record[1] = s_hints.identity.medium;
    record[2] = s_hints.count;
    record[3] = OD_SLOT_HINT_ENTRIES;
    memcpy(record + 4, s_hints.identity.board, OD_SLOT_HINT_ID_SIZE);
    memcpy(record + 20, s_hints.identity.serial, OD_SLOT_HINT_ID_SIZE);
    put32(record + 36, s_hints.identity.start);
    put32(record + 40, s_hints.identity.length);
    put32(record + 44, s_hints.identity.config_crc);
    memcpy(record + 48, s_hints.identity.owner, OD_SLOT_HINT_ID_SIZE);
    memset(record + RECORD_HEADS, 0xff, OD_SLOT_HINT_ENTRIES);
    for (uint8_t i = 0u; i < s_hints.count; ++i) {
        record[RECORD_HEADS + i] = s_hints.heads[i];
        put32(record + RECORD_DIGESTS + 4u * i, s_hints.digests[i]);
        put32(record + RECORD_KEYS + 4u * i, s_hints.keys[i]);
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

static bool record_matches(const uint8_t *record)
{
    return s_hints.bound && record[1] == s_hints.identity.medium &&
           memcmp(record + 4, s_hints.identity.board, OD_SLOT_HINT_ID_SIZE) == 0 &&
           memcmp(record + 20, s_hints.identity.serial, OD_SLOT_HINT_ID_SIZE) == 0 &&
           get32(record + 36) == s_hints.identity.start &&
           get32(record + 40) == s_hints.identity.length &&
           get32(record + 44) == s_hints.identity.config_crc &&
           memcmp(record + 48, s_hints.identity.owner, OD_SLOT_HINT_ID_SIZE) == 0;
}

static od_slot_hint_read_t read_record(uint8_t *record)
{
    const od_slot_hint_read_t result =
        od_slot_hint_app_read(od_mut_span_make(record, OD_SLOT_HINT_RECORD_BYTES));
    return result == OD_SLOT_HINT_RECORD && !valid_record(record) ? OD_SLOT_HINT_IO : result;
}

static void import_record(void)
{
    uint8_t record[OD_SLOT_HINT_RECORD_BYTES];
    if (read_record(record) != OD_SLOT_HINT_RECORD || !record_matches(record)) {
        return;
    }
    for (uint8_t i = 0u; i < record[2]; ++i) {
        s_hints.heads[i] = record[RECORD_HEADS + i];
        s_hints.digests[i] = get32(record + RECORD_DIGESTS + 4u * i);
        s_hints.keys[i] = get32(record + RECORD_KEYS + 4u * i);
    }
    s_hints.count = record[2];
}

static bool clear_record(void)
{
    uint8_t record[OD_SLOT_HINT_RECORD_BYTES];
    return od_slot_hint_app_replace(od_span_none(), true) &&
           read_record(record) == OD_SLOT_HINT_EMPTY;
}

static bool invalidate_record(uint8_t first, uint8_t count, bool all)
{
    uint8_t record[OD_SLOT_HINT_RECORD_BYTES];
    const od_slot_hint_read_t result = read_record(record);
    if (result == OD_SLOT_HINT_EMPTY) {
        return true;
    }
    if (all || result != OD_SLOT_HINT_RECORD || !record_matches(record)) {
        return clear_record();
    }
    for (uint8_t i = 0u; i < record[2]; ++i) {
        if (in_range(record[RECORD_HEADS + i], first, count)) {
            return clear_record();
        }
    }
    return true;
}

static bool retire_record(uint8_t head, uint32_t digest, uint32_t key, bool ram_match)
{
    uint8_t record[OD_SLOT_HINT_RECORD_BYTES];
    const od_slot_hint_read_t result = read_record(record);
    if (result == OD_SLOT_HINT_EMPTY) {
        return true;
    }
    if (result != OD_SLOT_HINT_RECORD || !record_matches(record)) {
        /* Persistence is a cache miss unless RAM already identified this hint. */
        return !ram_match || clear_record();
    }
    for (uint8_t i = 0u; i < record[2]; ++i) {
        if (record[RECORD_HEADS + i] == head &&
            get32(record + RECORD_DIGESTS + 4u * i) == digest &&
            get32(record + RECORD_KEYS + 4u * i) == key) {
            return clear_record();
        }
    }
    return true;
}
#endif

void od_slot_hint_bind(const od_slot_hint_identity_t *identity, uint32_t generation)
{
    if (!identity_valid(identity)) {
        s_hints.bound = false;
        s_hints.count = 0u;
        return;
    }
    if (s_hints.bound && same_identity(&s_hints.identity, identity) &&
        s_hints.generation == generation) {
        return;
    }
#if OD_SLOT_HINT_PERSIST
    const bool initial = !s_hints.imported;
    if (s_hints.bound) {
        /* A different confirmed store or config must retire its old record.
         * A failed retirement cannot import it under the new binding. */
        (void)od_slot_hint_clear();
    }
    s_hints.imported = true;
#endif
    s_hints.bound = true;
    s_hints.count = 0u;
    s_hints.generation = generation;
    s_hints.identity = *identity;
#if OD_SLOT_HINT_PERSIST
    if (initial) {
        import_record();
    }
#endif
}

bool od_slot_hint_contains(uint8_t head, uint32_t digest, uint32_t key)
{
    for (uint8_t i = 0u; i < s_hints.count; ++i) {
        if (s_hints.heads[i] == head && s_hints.digests[i] == digest && s_hints.keys[i] == key) {
            return true;
        }
    }
    return false;
}

void od_slot_hint_record(uint8_t head, uint32_t digest, uint32_t key)
{
    if (!s_hints.bound || head == UINT8_MAX || od_slot_hint_contains(head, digest, key)) {
        return;
    }
    for (uint8_t i = 0u; i < s_hints.count; ++i) {
        if (s_hints.heads[i] == head) {
            remove_at(i);
            break;
        }
    }
    if (s_hints.count == OD_SLOT_HINT_ENTRIES) {
        remove_at(0u);
    }
    const uint8_t i = s_hints.count++;
    s_hints.heads[i] = head;
    s_hints.digests[i] = digest;
    s_hints.keys[i] = key;
}

bool od_slot_hint_retire(uint8_t head, uint32_t digest, uint32_t key)
{
#if OD_SLOT_HINT_PERSIST
    if (!retire_record(head, digest, key, od_slot_hint_contains(head, digest, key))) {
        return false;
    }
#endif
    for (uint8_t i = 0u; i < s_hints.count; ++i) {
        if (s_hints.heads[i] == head && s_hints.digests[i] == digest && s_hints.keys[i] == key) {
            remove_at(i);
            break;
        }
    }
    return true;
}

bool od_slot_hint_invalidate(uint8_t first, uint8_t count)
{
    if (count == 0u) {
        return true;
    }
#if OD_SLOT_HINT_PERSIST
    if (!invalidate_record(first, count, false)) {
        return false;
    }
#endif
    for (uint8_t i = 0u; i < s_hints.count;) {
        if (in_range(s_hints.heads[i], first, count)) {
            remove_at(i);
        } else {
            ++i;
        }
    }
    return true;
}

bool od_slot_hint_clear(void)
{
#if OD_SLOT_HINT_PERSIST
    if (!invalidate_record(0u, 0u, true)) {
        return false;
    }
#endif
    s_hints.count = 0u;
#if OD_SLOT_HINT_PERSIST
    s_hints.imported = true;
#endif
    return true;
}

bool od_slot_hint_flush(void)
{
#if OD_SLOT_HINT_PERSIST
    uint8_t saved[OD_SLOT_HINT_RECORD_BYTES];
    uint8_t current[OD_SLOT_HINT_RECORD_BYTES];
    if (!s_hints.bound || s_hints.count == 0u) {
        return true;
    }
    const od_slot_hint_read_t result = read_record(saved);
    if (result == OD_SLOT_HINT_IO) {
        return false;
    }
    encode(current);
    if (result == OD_SLOT_HINT_RECORD && memcmp(saved, current, sizeof saved) == 0) {
        return true;
    }
    /* Optional eviction never rewrites a durable record. After the first save
     * only a required invalidation removes it, bounding writes per repair. */
    return result == OD_SLOT_HINT_EMPTY &&
           od_slot_hint_app_replace(od_span_make(current, sizeof current), false) &&
           read_record(saved) == OD_SLOT_HINT_RECORD && memcmp(saved, current, sizeof saved) == 0;
#else
    return true;
#endif
}
#endif /* OD_CAP_SLOT_HINTS */
