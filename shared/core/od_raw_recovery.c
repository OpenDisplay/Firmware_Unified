#include "od_raw_recovery.h"

#include <string.h>

#include "od_config_store.h"
#include "od_flash_nor.h"
#include "od_slot_hint.h"
#include "od_store.h"

#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
#include "od_hal_crypto.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "opendisplay_protocol.h"
#endif

#if defined(OD_RAW_STORE_CONTEXTS) && OD_RAW_STORE_CONTEXTS
#define RAW_HOOK0(ctx, hook) ((ctx) != NULL ? od_raw_ctx_app_##hook((ctx)->route) : od_raw_app_##hook())
#define RAW_HOOK(ctx, hook, ...) \
    ((ctx) != NULL ? od_raw_ctx_app_##hook((ctx)->route, __VA_ARGS__) : od_raw_app_##hook(__VA_ARGS__))
#else
#define RAW_HOOK0(ctx, hook) ((void)(ctx), od_raw_app_##hook())
#define RAW_HOOK(ctx, hook, ...) ((void)(ctx), od_raw_app_##hook(__VA_ARGS__))
#endif

enum {
    KEY_VERSION = 1,
    KEY_CLEARING = 1,
    KEY_PUBLISHING = 2,
    KEY_RESET = 3,
    KEY_BOARD = 8,
    KEY_SERIAL = KEY_BOARD + OD_RAW_ID_SIZE,
    KEY_START = KEY_SERIAL + OD_RAW_ID_SIZE,
    KEY_LENGTH = KEY_START + 4,
    KEY_ORIGINAL = KEY_LENGTH + 4,
    KEY_INTENDED = KEY_ORIGINAL + OD_RAW_SUPERBLOCK_SIZE,
    KEY_CRC = KEY_INTENDED + OD_RAW_SUPERBLOCK_SIZE,
    SB_VERSION = 2,
    READ_CHUNK = 64
};

_Static_assert(KEY_CRC + 4 == OD_RAW_RECOVERY_KEY_SIZE, "recovery record size");
_Static_assert(OD_RAW_SUPERBLOCK_SIZE == 32u, "IDIS prefix size");
_Static_assert(OD_RAW_SUPERBLOCK_SIZE <= OD_NOR_PAGE_SIZE, "IDIS prefix fits one program");
_Static_assert(OD_NOR_SECTOR_SIZE % READ_CHUNK == 0u, "read chunks fill a sector");

typedef enum {
    SECTOR_BLANK,
    SECTOR_V1,
    SECTOR_V2,
    SECTOR_UNKNOWN,
    SECTOR_DAMAGED
} sector_kind_t;

typedef struct {
    uint8_t bytes[OD_RAW_SUPERBLOCK_SIZE];
    sector_kind_t kind;
#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
    uint8_t fingerprint[16];
#endif
} superblock_t;

typedef struct {
    uint8_t bytes[OD_RAW_RECOVERY_KEY_SIZE];
    od_raw_key_state_t state;
} recovery_key_t;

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

static bool filled(const uint8_t *bytes, size_t size, uint8_t value)
{
    for (size_t i = 0; i < size; ++i) {
        if (bytes[i] != value) return false;
    }
    return true;
}

static bool id_valid(const uint8_t id[OD_RAW_ID_SIZE])
{
    return !filled(id, OD_RAW_ID_SIZE, 0u) && !filled(id, OD_RAW_ID_SIZE, 0xFFu);
}

static bool aligned_range(uint32_t start, uint32_t length)
{
    return start % OD_NOR_SECTOR_SIZE == 0u && length >= OD_NOR_SECTOR_SIZE &&
           length % OD_NOR_SECTOR_SIZE == 0u && length <= UINT32_MAX - start;
}

static bool media_valid(const od_raw_media_t *media)
{
    return aligned_range(media->start, media->length) &&
           media->start + media->length <= media->capacity &&
           id_valid(media->board) && media->medium != 0u &&
           (media->proof == OD_RAW_MEDIA_ORDINARY_ONLY ||
            (media->proof == OD_RAW_MEDIA_IDENTIFIED && id_valid(media->serial)));
}

static bool same_media(const od_raw_media_t *a, const od_raw_media_t *b)
{
    return media_valid(a) && media_valid(b) &&
           a->proof == b->proof && a->medium == b->medium &&
           a->start == b->start && a->length == b->length &&
           a->capacity == b->capacity && a->continuity == b->continuity && a->fixed == b->fixed &&
           memcmp(a->board, b->board, OD_RAW_ID_SIZE) == 0 &&
           (a->proof == OD_RAW_MEDIA_ORDINARY_ONLY ||
            memcmp(a->serial, b->serial, OD_RAW_ID_SIZE) == 0);
}

static bool media_unchanged(const od_raw_recovery_ctx_t *ctx, const od_raw_media_t *media)
{
    const od_raw_media_t current = RAW_HOOK0(ctx, probe);
    return same_media(media, &current);
}

static bool fixed_continuity(const od_raw_media_t *media)
{
    return media->fixed && media->continuity != 0u;
}

static bool geometry_valid(uint8_t count, uint32_t stride, uint32_t length)
{
    return count != 0u && stride != 0u && stride % OD_NOR_SECTOR_SIZE == 0u &&
           count <= (length - OD_NOR_SECTOR_SIZE) / stride;
}

static sector_kind_t classify_superblock(const uint8_t *bytes, bool blank_tail,
                                          uint32_t length)
{
    if (memcmp(bytes, "IDIS", 4u) != 0) {
        return blank_tail && filled(bytes, OD_RAW_SUPERBLOCK_SIZE, 0xFFu) ?
               SECTOR_BLANK : SECTOR_DAMAGED;
    }
    const uint8_t version = bytes[4];
    if (version != 1u && version != SB_VERSION && version != 0xFFu) return SECTOR_UNKNOWN;
    if (version == 0xFFu || !blank_tail || bytes[5] > (version == 1u ? 32u : OD_FLASH_SLOT_COUNT_MAX) ||
        !geometry_valid(bytes[5], get32(bytes + 8), length) ||
        !filled(bytes + 6, 2u, 0u) || !filled(bytes + 16, 16u, 0u)) {
        return SECTOR_DAMAGED;
    }
    return version == 1u ? SECTOR_V1 : SECTOR_V2;
}

static bool read_superblock(const od_raw_recovery_ctx_t *ctx, const od_raw_media_t *media,
                            superblock_t *sb, const uint8_t *snapshot_key)
{
#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
    uint8_t snapshot[16 + READ_CHUNK] = {0};
#else
    (void)snapshot_key;
#endif
    uint8_t first[READ_CHUNK];
    uint8_t second[READ_CHUNK];
    bool blank_tail = true;
    /* Compare both uncached copies a chunk at a time under the exclusive hold. */
    for (uint32_t offset = 0; offset < OD_NOR_SECTOR_SIZE; offset += READ_CHUNK) {
        if (!RAW_HOOK(ctx, read, media->start + offset, od_mut_span_make(first, sizeof first)) ||
            !RAW_HOOK(ctx, read, media->start + offset, od_mut_span_make(second, sizeof second)) ||
            memcmp(first, second, sizeof first) != 0) {
            return false;
        }
#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
        if (snapshot_key != NULL) {
            memcpy(snapshot + 16u, first, sizeof first);
            if (od_hal_crypto_cmac(snapshot_key, snapshot, sizeof snapshot, sb->fingerprint) !=
                OD_HAL_CRYPTO_OK) return false;
            memcpy(snapshot, sb->fingerprint, sizeof sb->fingerprint);
        }
#endif
        if (offset == 0u) {
            memcpy(sb->bytes, first, sizeof sb->bytes);
            blank_tail = filled(first + sizeof sb->bytes, sizeof first - sizeof sb->bytes, 0xFFu);
        } else {
            blank_tail = filled(first, sizeof first, 0xFFu) && blank_tail;
        }
    }
    sb->kind = classify_superblock(sb->bytes, blank_tail, media->length);
    return true;
}

static void make_superblock(uint8_t *bytes, const od_raw_config_t *cfg)
{
    memset(bytes, 0, OD_RAW_SUPERBLOCK_SIZE);
    memcpy(bytes, "IDIS", 4u);
    bytes[4] = SB_VERSION;
    bytes[5] = cfg->count;
    put32(bytes + 8, cfg->stride);
    put32(bytes + 12, cfg->checked_crc);
}

static void read_key(const od_raw_recovery_ctx_t *ctx, recovery_key_t *key)
{
    uint8_t *bytes = key->bytes;
    key->state = RAW_HOOK(ctx, key_read, od_mut_span_make(bytes, sizeof key->bytes));
    if (key->state != OD_RAW_KEY_PRESENT) return;

    const uint32_t length = get32(bytes + KEY_LENGTH);
    if (memcmp(bytes, "ODRK", 4u) != 0 || bytes[4] != KEY_VERSION ||
        bytes[5] < KEY_CLEARING || bytes[5] > KEY_RESET ||
        bytes[6] == 0u || bytes[7] != 0u ||
        !id_valid(bytes + KEY_BOARD) || !id_valid(bytes + KEY_SERIAL) ||
        !aligned_range(get32(bytes + KEY_START), length) ||
        get32(bytes + KEY_CRC) != od_config_store_crc32(bytes, KEY_CRC) ||
        (bytes[5] == KEY_RESET ?
         !filled(bytes + KEY_ORIGINAL, 2u * OD_RAW_SUPERBLOCK_SIZE, 0u) :
         classify_superblock(bytes + KEY_INTENDED, true, length) != SECTOR_V2)) {
        key->state = OD_RAW_KEY_MALFORMED;
    }
}

static bool key_matches(const recovery_key_t *key, const od_raw_media_t *media)
{
    const uint8_t *bytes = key->bytes;
    return key->state == OD_RAW_KEY_PRESENT && media_valid(media) &&
           media->proof == OD_RAW_MEDIA_IDENTIFIED && bytes[6] == media->medium &&
           get32(bytes + KEY_START) == media->start && get32(bytes + KEY_LENGTH) == media->length &&
           memcmp(bytes + KEY_BOARD, media->board, OD_RAW_ID_SIZE) == 0 &&
           memcmp(bytes + KEY_SERIAL, media->serial, OD_RAW_ID_SIZE) == 0;
}

static void make_key(recovery_key_t *key, const od_raw_media_t *media)
{
    uint8_t *bytes = key->bytes;
    memset(bytes, 0, sizeof key->bytes);
    memcpy(bytes, "ODRK", 4u);
    bytes[4] = KEY_VERSION;
    bytes[6] = media->medium;
    memcpy(bytes + KEY_BOARD, media->board, OD_RAW_ID_SIZE);
    memcpy(bytes + KEY_SERIAL, media->serial, OD_RAW_ID_SIZE);
    put32(bytes + KEY_START, media->start);
    put32(bytes + KEY_LENGTH, media->length);
}

static bool persist_key(recovery_key_t *key, uint8_t phase)
{
    recovery_key_t verified;
    key->bytes[5] = phase;
    put32(key->bytes + KEY_CRC, od_config_store_crc32(key->bytes, KEY_CRC));
    if (!od_raw_app_key_replace(od_span_make(key->bytes, sizeof key->bytes))) return false;
    read_key(NULL, &verified);
    return verified.state == OD_RAW_KEY_PRESENT &&
           memcmp(key->bytes, verified.bytes, sizeof key->bytes) == 0;
}

static bool clear_key(const od_raw_recovery_ctx_t *ctx, recovery_key_t *key)
{
    if (!RAW_HOOK0(ctx, key_clear)) return false;
    read_key(ctx, key);
    return key->state == OD_RAW_KEY_CLEAN;
}

static bool config_valid(const od_raw_recovery_ctx_t *ctx, const od_raw_media_t *media,
                         od_raw_config_t *config)
{
    *config = (od_raw_config_t){0};
    return RAW_HOOK(ctx, config, config) && config->count <= OD_STORE_SLOT_MAX &&
           geometry_valid(config->count, config->stride, media->length);
}

static bool config_agrees(const od_raw_config_t *cfg)
{
    return cfg->legacy_crc == cfg->checked_crc && cfg->checked_crc == cfg->executor_crc;
}

static bool same_config(const od_raw_config_t *a, const od_raw_config_t *b)
{
    return a->generation == b->generation && a->legacy_crc == b->legacy_crc &&
           a->checked_crc == b->checked_crc && a->executor_crc == b->executor_crc &&
           a->stride == b->stride && a->count == b->count && a->map_variable == b->map_variable &&
           (!a->map_variable || a->map_prefix_crc == b->map_prefix_crc);
}

static bool config_unchanged(const od_raw_media_t *media, const od_raw_config_t *before)
{
    od_raw_config_t now;
    return config_valid(NULL, media, &now) && config_agrees(&now) && same_config(&now, before);
}

static od_raw_recovery_result_t result(od_raw_recovery_status_t status)
{
    return (od_raw_recovery_result_t){ .status = status };
}

static od_raw_recovery_result_t sector_issue(const superblock_t *sb)
{
    if (sb->kind == SECTOR_UNKNOWN) {
        return (od_raw_recovery_result_t){ .status = OD_RAW_UNSUPPORTED_VERSION, .arg = sb->bytes[4] };
    }
    return result(OD_RAW_DAMAGED);
}

static od_raw_recovery_result_t clean_decision(const superblock_t *sb, const od_raw_config_t *cfg)
{
    if (sb->kind == SECTOR_UNKNOWN || sb->kind == SECTOR_DAMAGED) return sector_issue(sb);

    const bool consensus = config_agrees(cfg);
    if (sb->kind != SECTOR_V2) return result(consensus ? OD_RAW_FORMAT_REQUIRED : OD_RAW_CONFIG_REPAIR);

    const uint32_t stored_crc = get32(sb->bytes + 12);
    const bool same_geometry = sb->bytes[5] == cfg->count && get32(sb->bytes + 8) == cfg->stride;
    if (!consensus) {
        if (same_geometry && stored_crc == cfg->executor_crc && cfg->legacy_crc != cfg->checked_crc &&
            (stored_crc == cfg->legacy_crc || stored_crc == cfg->checked_crc)) {
            return result(OD_RAW_MOUNT_READ_ONLY);
        }
        return result(OD_RAW_CONFIG_REPAIR);
    }
    if (same_geometry && stored_crc == cfg->checked_crc) return result(OD_RAW_MOUNT_WRITABLE);

    if (same_geometry && cfg->map_variable) {
        od_raw_recovery_result_t map = result(OD_RAW_FORMAT_REQUIRED);
        for (unsigned i = 0; i <= UINT8_MAX; ++i) {
            const uint8_t byte = (uint8_t)i;
            if (od_config_store_crc32_update(cfg->map_prefix_crc, &byte, 1u) != stored_crc) continue;
            if (map.status == OD_RAW_MAP_RESTORE) return result(OD_RAW_CONFIG_REPAIR);
            map.status = OD_RAW_MAP_RESTORE;
            map.arg = byte;
        }
        return map;
    }
    return result(OD_RAW_FORMAT_REQUIRED);
}

typedef enum {
    CHECK_ADMISSION,
    REPORT_RETIREMENT,
    RETIRE_RECORD,
} recovery_policy_t;

static od_raw_recovery_result_t inspect(const od_raw_recovery_ctx_t *ctx, od_raw_media_t *media,
                                        recovery_key_t *key, superblock_t *sb, od_raw_config_t *cfg,
                                        recovery_policy_t policy, const uint8_t *snapshot_key)
{
    read_key(ctx, key);
    *media = RAW_HOOK0(ctx, probe);
    const bool pending = key->state == OD_RAW_KEY_PRESENT;
    if (key->state == OD_RAW_KEY_MALFORMED) return result(OD_RAW_CORRUPT_KEY);
    if (pending) {
        if (!key_matches(key, media)) return result(OD_RAW_MEDIA_MISMATCH);
        if (key->bytes[5] == KEY_RESET) return result(OD_RAW_RESET_PENDING);
    } else if (key->state != OD_RAW_KEY_CLEAN) {
        return result(OD_RAW_RETRY);
    }
    if (!media_valid(media)) return result(OD_RAW_MEDIA_UNAVAILABLE);

    if (!read_superblock(ctx, media, sb, snapshot_key) ||
        !media_unchanged(ctx, media)) return result(OD_RAW_RETRY);
    const bool sector_error = sb->kind == SECTOR_UNKNOWN || (!pending && sb->kind == SECTOR_DAMAGED);
    if (sector_error && snapshot_key == NULL) return sector_issue(sb);
    if (!config_valid(ctx, media, cfg) || (snapshot_key != NULL && !config_agrees(cfg))) {
        return result(pending ? OD_RAW_PENDING_CONFIG_REPAIR : OD_RAW_CONFIG_REPAIR);
    }
    if (!media_unchanged(ctx, media)) return result(OD_RAW_RETRY);

    if (sector_error) return sector_issue(sb);
    od_raw_recovery_result_t decision = clean_decision(sb, cfg);
    if (!pending) {
        decision.ordinary_only = media->proof == OD_RAW_MEDIA_ORDINARY_ONLY;
        if (decision.status == OD_RAW_FORMAT_REQUIRED && decision.ordinary_only &&
            !fixed_continuity(media)) {
            return result(OD_RAW_MEDIA_UNAVAILABLE);
        }
        return decision;
    }

    if (sb->kind == SECTOR_BLANK && !config_agrees(cfg)) return result(OD_RAW_PENDING_CONFIG_REPAIR);
    const bool original = key->bytes[5] == KEY_CLEARING &&
                          (sb->kind == SECTOR_V1 || sb->kind == SECTOR_V2) &&
                          memcmp(sb->bytes, key->bytes + KEY_ORIGINAL, sizeof sb->bytes) == 0;
    if (sb->kind == SECTOR_BLANK || decision.status == OD_RAW_MOUNT_WRITABLE ||
        decision.status == OD_RAW_MOUNT_READ_ONLY || original) {
        if (policy == REPORT_RETIREMENT) return result(OD_RAW_RETIREMENT_REQUIRED);
        if (policy != RETIRE_RECORD || !media_unchanged(ctx, media) ||
            !clear_key(ctx, key)) {
            return result(OD_RAW_RETRY);
        }

        if (!media_unchanged(ctx, media) || !read_superblock(ctx, media, sb, NULL) ||
            !media_unchanged(ctx, media)) return result(OD_RAW_RETRY);
        if (sb->kind == SECTOR_UNKNOWN || sb->kind == SECTOR_DAMAGED) return sector_issue(sb);
        if (!config_valid(ctx, media, cfg)) return result(OD_RAW_CONFIG_REPAIR);
        if (!media_unchanged(ctx, media)) return result(OD_RAW_RETRY);
        return clean_decision(sb, cfg);
    }
    return decision.status == OD_RAW_MAP_RESTORE ? decision : result(OD_RAW_DAMAGED);
}

static od_raw_recovery_result_t recovery_probe(const od_raw_recovery_ctx_t *ctx, recovery_policy_t policy)
{
    if (!RAW_HOOK0(ctx, acquire)) return result(OD_RAW_RETRY);

    od_raw_media_t media;
    recovery_key_t key;
    superblock_t sb;
    od_raw_config_t cfg;
    const od_raw_recovery_result_t decision =
        inspect(ctx, &media, &key, &sb, &cfg, policy, NULL);

    RAW_HOOK0(ctx, release);
    return decision;
}

od_raw_recovery_result_t od_raw_recovery_inspect(void)
{
    return recovery_probe(NULL, REPORT_RETIREMENT);
}

od_raw_recovery_result_t od_raw_recovery_mount(void)
{
    return recovery_probe(NULL, RETIRE_RECORD);
}

#if defined(OD_RAW_STORE_CONTEXTS) && OD_RAW_STORE_CONTEXTS
od_raw_recovery_result_t od_raw_recovery_ctx_inspect(const od_raw_recovery_ctx_t *ctx)
{
    return ctx != NULL ? recovery_probe(ctx, REPORT_RETIREMENT) : result(OD_RAW_RETRY);
}

od_raw_recovery_result_t od_raw_recovery_ctx_mount(const od_raw_recovery_ctx_t *ctx)
{
    return ctx != NULL ? recovery_probe(ctx, RETIRE_RECORD) : result(OD_RAW_RETRY);
}
#endif

#if OD_STORE_FACTORY_RESET
static bool blank_sector_on_route(const od_raw_recovery_ctx_t *ctx, uint32_t address)
#else
static bool blank_sector(uint32_t address)
#endif
{
    uint8_t bytes[READ_CHUNK];
    for (uint32_t offset = 0; offset < OD_NOR_SECTOR_SIZE; offset += sizeof bytes) {
#if OD_STORE_FACTORY_RESET
        if (!RAW_HOOK(ctx, read, address + offset, od_mut_span_make(bytes, sizeof bytes)) ||
#else
        if (!od_raw_app_read(address + offset, od_mut_span_make(bytes, sizeof bytes)) ||
#endif
            !filled(bytes, sizeof bytes, 0xFFu)) {
            return false;
        }
    }
    return true;
}

#if OD_STORE_FACTORY_RESET
static bool blank_sector(uint32_t address)
{
    return blank_sector_on_route(NULL, address);
}
#endif

static bool erase_verified(const od_raw_media_t *media, uint32_t address)
{
    od_raw_app_service();
    return media_unchanged(NULL, media) && od_raw_app_erase_sector(address) &&
           media_unchanged(NULL, media) && blank_sector(address);
}

/* The caller holds exclusive ownership and has admitted this exact snapshot. */
static bool format_locked(const od_raw_media_t *media, recovery_key_t *key,
                          superblock_t *old_sb, const od_raw_config_t *cfg)
{
    const bool recorded = media->proof == OD_RAW_MEDIA_IDENTIFIED;
    uint8_t new_sb[OD_RAW_SUPERBLOCK_SIZE];
    make_superblock(new_sb, cfg);
    if (!config_unchanged(media, cfg) || !media_unchanged(NULL, media)) return false;
#if OD_CAP_SLOT_HINTS
    if (!od_slot_hint_clear()) return false;
#endif
    if (recorded) {
        make_key(key, media);
        memcpy(key->bytes + KEY_ORIGINAL, old_sb->bytes, sizeof old_sb->bytes);
        memcpy(key->bytes + KEY_INTENDED, new_sb, sizeof new_sb);
        if (!persist_key(key, KEY_CLEARING)) return false;
    }
    if (!erase_verified(media, media->start)) return false;
    for (unsigned i = 0; i < cfg->count; ++i) {
        const uint32_t address = media->start + OD_NOR_SECTOR_SIZE + i * cfg->stride;
        if (!erase_verified(media, address)) return false;
    }
    if (!media_unchanged(NULL, media) || !config_unchanged(media, cfg)) return false;
    if (recorded && !persist_key(key, KEY_PUBLISHING)) return false;
    if (!media_unchanged(NULL, media) ||
        !od_raw_app_program_page(media->start, od_span_make(new_sb, sizeof new_sb)) ||
        !media_unchanged(NULL, media) || !read_superblock(NULL, media, old_sb, NULL) ||
        old_sb->kind != SECTOR_V2 || memcmp(old_sb->bytes, new_sb, sizeof new_sb) != 0 ||
        !media_unchanged(NULL, media)) {
        return false;
    }
    if (recorded) {
        if (!clear_key(NULL, key)) return false;
    } else {
        read_key(NULL, key);
        if (key->state != OD_RAW_KEY_CLEAN) return false;
    }
    return media_unchanged(NULL, media);
}

od_raw_recovery_result_t od_raw_recovery_format(void)
{
    if (!od_raw_app_acquire()) return result(OD_RAW_RETRY);

    od_raw_media_t media;
    recovery_key_t key;
    superblock_t old_sb;
    od_raw_config_t cfg;
    od_raw_recovery_result_t decision =
        inspect(NULL, &media, &key, &old_sb, &cfg, CHECK_ADMISSION, NULL);
    if (decision.status == OD_RAW_FORMAT_REQUIRED) {
        decision.status = format_locked(&media, &key, &old_sb, &cfg) ? OD_RAW_FORMAT_DONE : OD_RAW_RETRY;
    }
    od_raw_app_release();
    return decision;
}

#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
enum {
    REINIT_PREPARE = 0,
    REINIT_CONFIRM = 1,
    REINIT_TOKEN_SIZE = 8,
    REINIT_PREPARE_BODY = 3,
    REINIT_CONFIRM_BODY = 1 + REINIT_TOKEN_SIZE,
    REINIT_MAP_MISMATCH = 0x02,
    REINIT_RAW_BLOCK = 0x04,
    REINIT_DAMAGED = 0x05,
    REINIT_UNKNOWN_VERSION = 0x08,
    REINIT_PREPARE_ACK = 3 + REINIT_TOKEN_SIZE,
    REINIT_CONFIRM_ACK = 3,
    REINIT_ATT_MTU = 31,
    REINIT_EXPIRY_MS = 30000,
    REINIT_BUDGET_MS = 130000,
    REINIT_MAX_ERASES = 241
};

_Static_assert(2u + REINIT_PREPARE_BODY == 5u, "reinitialize prepare request size");
_Static_assert(2u + REINIT_CONFIRM_BODY == 11u, "reinitialize confirm request size");
_Static_assert(REINIT_PREPARE_ACK + OD_SEC2_D2H_OVERHEAD + 3u == REINIT_ATT_MTU,
               "reinitialize prepare ACK fits one ATT notification");
_Static_assert(REINIT_CONFIRM_ACK == 3u, "reinitialize confirm ACK size");

typedef struct {
    uint8_t sid[16];
    uint32_t now_ms;
    uint32_t remaining_ms;
} reinit_session_t;

typedef struct {
    od_raw_media_t media;
    od_raw_config_t config;
    recovery_key_t key;
    superblock_t sb;
} reinit_evidence_t;

static struct {
    bool valid;
    od_reply_t owner;
    reinit_session_t session;
    uint8_t token[REINIT_TOKEN_SIZE];
    uint8_t reason;
    uint8_t arg;
    reinit_evidence_t evidence;
} s_reinit;
static uint32_t s_reinit_generation;
static uint64_t s_reinit_sequence;
static uint8_t s_reinit_token_key[16];
static bool s_reinit_token_key_ready;

void od_raw_reinit_invalidate(void)
{
    s_reinit.valid = false;
    ++s_reinit_generation;
}

static bool reinit_session(const od_cmd_ctx_t *ctx, reinit_session_t *session)
{
    return ctx->was_protected && ctx->rp.origin == OD_ORIGIN_BLE &&
           od_sec2_state() == OD_SEC2_CLAIMED &&
           od_sec2_session_snapshot(&ctx->rp, session->sid, &session->now_ms, &session->remaining_ms);
}

static bool reinit_ready(const od_reply_t *owner)
{
    struct od_sec2_claim_mode cm;
    uint16_t mtu = 0u;
    od_sec2_app_claim_mode(&cm);
    return !cm.active && !cm.quarantined &&
           od_raw_app_reinit_ready(owner, &mtu) && mtu >= REINIT_ATT_MTU;
}

static bool reinit_evidence(reinit_evidence_t *proof, const uint8_t sid[16],
                            uint8_t reason, uint8_t arg)
{
    const od_raw_recovery_result_t state =
        inspect(NULL, &proof->media, &proof->key, &proof->sb, &proof->config, CHECK_ADMISSION, sid);

    if (proof->media.proof == OD_RAW_MEDIA_ORDINARY_ONLY &&
        (proof->key.state != OD_RAW_KEY_CLEAN || !fixed_continuity(&proof->media))) return false;

    switch (state.status) {
    case OD_RAW_MAP_RESTORE:
        return reason == REINIT_MAP_MISMATCH && arg == state.arg;
    case OD_RAW_DAMAGED:
        return reason == REINIT_RAW_BLOCK && arg == REINIT_DAMAGED;
    case OD_RAW_UNSUPPORTED_VERSION:
        return reason == REINIT_UNKNOWN_VERSION && arg == state.arg;
    default:
        return false;
    }
}

static bool same_reinit_evidence(const reinit_evidence_t *a, const reinit_evidence_t *b)
{
    return same_media(&a->media, &b->media) && same_config(&a->config, &b->config) &&
           a->key.state == b->key.state &&
           (a->key.state != OD_RAW_KEY_PRESENT ||
            memcmp(a->key.bytes, b->key.bytes, sizeof a->key.bytes) == 0) &&
           memcmp(a->sb.fingerprint, b->sb.fingerprint, sizeof a->sb.fingerprint) == 0;
}

static bool new_reinit_token(uint8_t token[REINIT_TOKEN_SIZE])
{
    if (!s_reinit_token_key_ready) {
        if (od_hal_crypto_random(s_reinit_token_key, sizeof s_reinit_token_key) !=
            OD_HAL_CRYPTO_OK) return false;
        s_reinit_token_key_ready = true;
    }
    if (s_reinit_sequence == UINT64_MAX) return false;

    /* A keyed permutation keeps every sequence value unique and hides it.
     * Only the two halves move, so truncation cannot create token collisions. */
    const uint64_t sequence = ++s_reinit_sequence;
    uint32_t left = (uint32_t)(sequence >> 32);
    uint32_t right = (uint32_t)sequence;
    for (uint8_t round = 0u; round < 6u; ++round) {
        uint8_t block[5] = { round };
        uint8_t mac[16];
        put32(block + 1u, right);
        if (od_hal_crypto_cmac(s_reinit_token_key, block, sizeof block, mac) !=
            OD_HAL_CRYPTO_OK) return false;
        const uint32_t next = left ^ get32(mac);
        left = right;
        right = next;
    }
    put32(token, left);
    put32(token + 4u, right);
    return true;
}

static od_cmd_result_t reinit_reply(const od_cmd_ctx_t *ctx, const reinit_session_t *opened,
                                    const uint8_t *frame, uint16_t size)
{
    if (opened == NULL) {
        if (!ctx->was_protected) (void)od_reply_refusal(ctx->r, &ctx->rp, frame, size);
        return OD_CMD_NACK;
    }
    reinit_session_t current;
    if (!reinit_session(ctx, &current) || memcmp(opened->sid, current.sid, sizeof current.sid) != 0) {
        return OD_CMD_NACK;
    }

    /* Once a request was sealed, silence is the only safe fallback when
     * a reply cannot be sealed for that same session. */
    uint8_t sealed[REINIT_PREPARE_ACK + OD_SEC2_D2H_OVERHEAD];
    uint16_t sealed_size = 0u;
    if (od_sec2_seal(od_span_make(frame, size), sealed, sizeof sealed, &sealed_size) != OD_SEC2_SEAL_OK ||
        od_txq_commit(ctx->r, &ctx->rp, sealed, sealed_size) != OD_TXQ_OK) return OD_CMD_NACK;
    return frame[0] == RESP_ACK ? OD_CMD_OK : OD_CMD_NACK;
}

od_cmd_result_t od_raw_reinit_command(const od_cmd_ctx_t *ctx, od_span_t body)
{
    const uint8_t nack[] = { RESP_NACK, (uint8_t)CMD_FLASH_REINITIALIZE };
    reinit_session_t opened;
    if (!reinit_session(ctx, &opened)) return reinit_reply(ctx, NULL, nack, sizeof nack);
    if (body.n == 0u || body.p == NULL) return reinit_reply(ctx, &opened, nack, sizeof nack);

    const bool preparing = body.p[0] == REINIT_PREPARE;
    if (preparing) {
        od_raw_reinit_invalidate();
        if (body.n != REINIT_PREPARE_BODY) return reinit_reply(ctx, &opened, nack, sizeof nack);
    } else {
        if (body.p[0] != REINIT_CONFIRM || !s_reinit.valid ||
            !od_reply_same(&ctx->rp, &s_reinit.owner) ||
            memcmp(opened.sid, s_reinit.session.sid, sizeof opened.sid) != 0) {
            return reinit_reply(ctx, &opened, nack, sizeof nack);
        }
        od_raw_reinit_invalidate();
        if (body.n != REINIT_CONFIRM_BODY ||
            opened.now_ms - s_reinit.session.now_ms >= REINIT_EXPIRY_MS ||
            memcmp(body.p + 1u, s_reinit.token, REINIT_TOKEN_SIZE) != 0) {
            return reinit_reply(ctx, &opened, nack, sizeof nack);
        }
    }
    if (ctx->r == NULL || ctx->r->remaining == 0u || !od_raw_app_acquire()) {
        return reinit_reply(ctx, &opened, nack, sizeof nack);
    }

    const uint32_t generation = s_reinit_generation;
    const uint8_t reason = preparing ? body.p[1] : s_reinit.reason;
    const uint8_t arg = preparing ? body.p[2] : s_reinit.arg;
    reinit_evidence_t proof = {0};
    reinit_session_t current;
    bool success = false;
    if (!reinit_ready(&ctx->rp) || !reinit_evidence(&proof, opened.sid, reason, arg)) goto cleanup;

    if (preparing) {
        if (!new_reinit_token(s_reinit.token) || !reinit_session(ctx, &current) ||
            memcmp(opened.sid, current.sid, sizeof current.sid) != 0 ||
            s_reinit_generation != generation) goto cleanup;

        s_reinit.owner = ctx->rp;
        s_reinit.session = current;
        s_reinit.reason = reason;
        s_reinit.arg = arg;
        s_reinit.evidence = proof;
        s_reinit.valid = true;
        success = true;
    } else {
        const unsigned erase_count = 1u + proof.config.count;
        if (!same_reinit_evidence(&proof, &s_reinit.evidence) || erase_count > REINIT_MAX_ERASES ||
            !reinit_session(ctx, &current) || current.remaining_ms < REINIT_BUDGET_MS ||
            !od_raw_app_reinit_reserve(&proof.media, erase_count, REINIT_BUDGET_MS) ||
            !reinit_ready(&ctx->rp) || !reinit_session(ctx, &current) ||
            memcmp(opened.sid, current.sid, sizeof current.sid) != 0 ||
            current.now_ms - s_reinit.session.now_ms >= REINIT_EXPIRY_MS ||
            current.remaining_ms < REINIT_BUDGET_MS || s_reinit_generation != generation) goto cleanup;

        od_raw_app_reinit_invalidate_store();
        success = format_locked(&proof.media, &proof.key, &proof.sb, &proof.config) &&
                  config_unchanged(&proof.media, &proof.config) &&
                  od_raw_app_reinit_mount_empty() && media_unchanged(NULL, &proof.media);
    }

cleanup:
    od_raw_app_release();
    if (!success || (preparing && (!s_reinit.valid || s_reinit_generation != generation))) {
        return reinit_reply(ctx, &opened, nack, sizeof nack);
    }

    uint8_t ack[REINIT_PREPARE_ACK] = { RESP_ACK, (uint8_t)CMD_FLASH_REINITIALIZE, REINIT_CONFIRM };
    if (!preparing) return reinit_reply(ctx, &opened, ack, REINIT_CONFIRM_ACK);

    ack[2] = REINIT_PREPARE;
    memcpy(ack + 3u, s_reinit.token, sizeof s_reinit.token);
    const od_cmd_result_t sent = reinit_reply(ctx, &opened, ack, sizeof ack);
    if (sent != OD_CMD_OK) od_raw_reinit_invalidate();
    return sent;
}
#endif

#if OD_STORE_FACTORY_RESET
static bool scrub_region(const od_raw_recovery_ctx_t *ctx, const od_raw_media_t *media)
{
    const uint32_t end = media->start + media->length;
    for (uint32_t address = media->start; address < end; address += OD_NOR_SECTOR_SIZE) {
        RAW_HOOK0(ctx, service);
        if (!media_unchanged(ctx, media)) return false;
        (void)RAW_HOOK(ctx, erase_sector, address);
        if (!media_unchanged(ctx, media)) return false;
        (void)blank_sector_on_route(ctx, address);
    }

    /* Local I/O failures cannot prevent attempts on the remaining sectors. The
     * final uncached scan is the proof that all image bytes are gone. */
    bool blank = true;
    for (uint32_t address = media->start; address < end; address += OD_NOR_SECTOR_SIZE) {
        RAW_HOOK0(ctx, service);
        if (!media_unchanged(ctx, media)) return false;
        blank = blank_sector_on_route(ctx, address) && blank;
    }
    return blank && media_unchanged(ctx, media);
}

od_raw_scrub_result_t od_raw_recovery_scrub_proven(const od_raw_recovery_ctx_t *ctx,
                                                  const od_raw_media_t *current)
{
#if !OD_RAW_STORE_CONTEXTS
    if (ctx != NULL) {
        return OD_RAW_SCRUB_INCOMPLETE;
    }
#endif
    if (current == NULL || current->proof != OD_RAW_MEDIA_IDENTIFIED ||
        current->continuity == 0u || !media_unchanged(ctx, current) ||
        !scrub_region(ctx, current)) {
        return OD_RAW_SCRUB_INCOMPLETE;
    }

    recovery_key_t key;
    read_key(ctx, &key);
    if (!media_unchanged(ctx, current)) {
        return OD_RAW_SCRUB_INCOMPLETE;
    }
    bool failed = key.state == OD_RAW_KEY_IO || key.state == OD_RAW_KEY_MALFORMED ||
                  (key_matches(&key, current) && !clear_key(ctx, &key));
#if OD_CAP_SLOT_HINTS
    if (ctx == NULL) {
        failed = !od_slot_hint_clear() || failed;
        od_slot_hint_bind(NULL, 0u);
    }
#endif
    if (!media_unchanged(ctx, current)) {
        return OD_RAW_SCRUB_INCOMPLETE;
    }
    return failed ? OD_RAW_SCRUB_KEY_FAILURE : OD_RAW_SCRUB_DONE;
}
#endif

od_raw_scrub_result_t od_raw_recovery_scrub(bool fresh, od_raw_media_t *bound)
{
    if (bound == NULL) return OD_RAW_SCRUB_INCOMPLETE;
    if (fresh) *bound = (od_raw_media_t){0};
    if (!od_raw_app_acquire()) return OD_RAW_SCRUB_INCOMPLETE;

    od_raw_scrub_result_t outcome = OD_RAW_SCRUB_INCOMPLETE;
    recovery_key_t key;
    read_key(NULL, &key);
    const od_raw_media_t media = od_raw_app_probe();
    const bool identified = media.proof == OD_RAW_MEDIA_IDENTIFIED;
    if (!media_valid(&media) || (!identified && !fixed_continuity(&media))) {
        goto cleanup;
    }

    const bool foreign = key.state == OD_RAW_KEY_PRESENT && !key_matches(&key, &media);
    if (!fresh) {
        if (bound->proof == OD_RAW_MEDIA_UNPROVEN) {
            if (!key_matches(&key, &media) || key.bytes[5] != KEY_RESET) goto cleanup;
        } else if (!same_media(bound, &media) || (identified && foreign)) {
            goto cleanup;
        }
    }
    *bound = media;
    if (!media_unchanged(NULL, &media)) goto cleanup;

    bool key_failed = !identified || key.state == OD_RAW_KEY_IO;
#if OD_CAP_SLOT_HINTS
    if (!od_slot_hint_clear()) key_failed = true;
    od_slot_hint_bind(NULL, 0u);
#endif
    if (identified) {
        if (fresh && (foreign || key.state == OD_RAW_KEY_IO || key.state == OD_RAW_KEY_MALFORMED)) {
            od_raw_app_warn_reset_key_replace(foreign);
            if (!media_unchanged(NULL, &media)) goto cleanup;
        }
        make_key(&key, &media);
        if (!persist_key(&key, KEY_RESET)) key_failed = true;
    }

    const uint32_t end = media.start + media.length;
    for (uint32_t address = media.start; address < end; address += OD_NOR_SECTOR_SIZE) {
        od_raw_app_service();
        if (!media_unchanged(NULL, &media)) goto cleanup;
        (void)od_raw_app_erase_sector(address);
        if (!media_unchanged(NULL, &media)) goto cleanup;
        (void)blank_sector(address);
    }

    /* Local I/O failures cannot prevent attempts on the remaining sectors. The
     * final uncached scan is the proof that all image bytes are gone. */
    bool blank = true;
    for (uint32_t address = media.start; address < end; address += OD_NOR_SECTOR_SIZE) {
        od_raw_app_service();
        if (!media_unchanged(NULL, &media)) goto cleanup;
        blank = blank_sector(address) && blank;
    }
    if (!blank || !media_unchanged(NULL, &media)) goto cleanup;

    if (identified) {
        read_key(NULL, &key);
        if (!media_unchanged(NULL, &media)) goto cleanup;
        if ((key.state != OD_RAW_KEY_CLEAN && !key_matches(&key, &media)) ||
            !clear_key(NULL, &key)) {
            key_failed = true;
        }
    }
    if (!media_unchanged(NULL, &media)) goto cleanup;
    outcome = key_failed ? OD_RAW_SCRUB_KEY_FAILURE : OD_RAW_SCRUB_DONE;

cleanup:
    od_raw_app_release();
    return outcome;
}
