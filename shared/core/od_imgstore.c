/* od_imgstore.c -- see od_imgstore.h. */
#include "od_imgstore.h"

#include <string.h>

#include "od_config_store.h"
#include "od_flash_nor.h"
#include "od_imgstore_state.h"
#include "od_log.h"
#if OD_IMGSTORE_GROUPS
#include "od_raw_recovery.h"
#endif
#include "od_shuffle.h"
#include "od_slideshow.h"
#include "opendisplay_protocol.h"

#define SB_MAGIC   0x53494449u      /* "IDIS" little-endian */
#define SB_VERSION 2u
#define SB_SECTORS 1u               /* the superblock owns the first sector */
#define SB_PREFIX_SIZE 32u

_Static_assert(OD_STORE_SLOT_MAX >= 1u && OD_STORE_SLOT_MAX <= OD_FLASH_SLOT_COUNT_MAX,
               "Image store slot cap must fit the protocol slot range");

#define HDR_MAGIC  0x4C53444Fu      /* "ODSL" */
/* OD_IMGSTORE_WRITE_ONCE_HEADER: for parts that corrupt a byte range programmed twice, measured
 * on the XIAO module's Puya P25Q16H. The header owns its page and is programmed once, complete, at
 * finish, so an unfinished slot has no magic and reads as free. */
#define HDR_REWRITE_SIZE 32u
#define HDR_WRITE_ONCE_SIZE 256u
#if OD_RAW_STORE_CONTEXTS || OD_IMGSTORE_WRITE_ONCE_HEADER
#define HDR_MAX_SIZE HDR_WRITE_ONCE_SIZE
/* CRC-32 of header bytes [0, 20), written in the same single program as everything else. The
 * header lands all at once or not at all only if the part says so; this is how a torn program
 * that left magic and VALID down but not the length or digest reads as BAD instead. */
#define HDR_CHECK_OFF 20u
#else
#define HDR_MAX_SIZE HDR_REWRITE_SIZE
#endif

#define ERASE_TIMEOUT_MS  400u
#define PROGRAM_TIMEOUT_MS 20u

#if OD_RAW_STORE_CONTEXTS
#define OD_IMGSTORE_CTX_API
#else
#define OD_IMGSTORE_CTX_API static
#endif

static od_imgstore_ctx_t s_store;

#if OD_RAW_STORE_CONTEXTS
/* Storage calls are serialized by the owner. This flag excludes overlapping
 * transfers, and never selects a device. */
static bool s_transfer_active;
#endif

#if !OD_RAW_STORE_CONTEXTS && OD_CAP_SLIDESHOW && OD_CAP_STORE_INVENTORY
/* With a store registry the partition is the slideshow's source only when mounted as one. */
static bool s_observed = true;
#endif

#if OD_RAW_STORE_CONTEXTS || OD_CAP_SLIDESHOW
static bool legacy_store(const od_imgstore_ctx_t *ctx)
{
#if OD_RAW_STORE_CONTEXTS
    return ctx == &s_store;
#elif OD_CAP_STORE_INVENTORY
    (void)ctx;
    return s_observed;
#else
    (void)ctx;
    return true;
#endif
}
#endif

static bool transfer_idle(void)
{
#if OD_RAW_STORE_CONTEXTS
    return !s_transfer_active;
#else
    return true;
#endif
}

static bool transfer_claim(void)
{
#if OD_RAW_STORE_CONTEXTS
    if (s_transfer_active) {
        return false;
    }
    s_transfer_active = true;
#endif
    return true;
}

static void transfer_release(void)
{
#if OD_RAW_STORE_CONTEXTS
    s_transfer_active = false;
#endif
}

static bool write_once_header(const od_imgstore_ctx_t *ctx)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        return ctx->write_once;
    }
#else
    (void)ctx;
#endif
    return OD_IMGSTORE_WRITE_ONCE_HEADER != 0;
}

static uint32_t header_size(const od_imgstore_ctx_t *ctx)
{
    return write_once_header(ctx) ? HDR_WRITE_ONCE_SIZE : HDR_REWRITE_SIZE;
}

#if OD_RAW_STORE_CONTEXTS
static const od_flash_nor_device_t *store_device(const od_imgstore_ctx_t *ctx)
{
    const od_flash_nor_device_t *dev = od_imgstore_ctx_app_device(ctx->route);
    return dev != NULL && dev == ctx->device && dev->info.present &&
           dev->info.size_bytes == ctx->info.capacity ? dev : NULL;
}
#endif

static bool store_read(const od_imgstore_ctx_t *ctx, uint32_t addr, uint8_t *dst, uint32_t len)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        const od_flash_nor_device_t *dev = store_device(ctx);
        return dev != NULL && od_flash_nor_device_read(dev, addr, od_mut_span_make(dst, len));
    }
#else
    (void)ctx;
#endif
    return od_flash_nor_read(addr, dst, len);
}

static bool store_erase_sector(const od_imgstore_ctx_t *ctx, uint32_t addr)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        const od_flash_nor_device_t *dev = store_device(ctx);
        return dev != NULL && od_flash_nor_device_erase_sector_sync(dev, addr, ERASE_TIMEOUT_MS);
    }
#else
    (void)ctx;
#endif
    return od_flash_nor_erase_sector_sync(addr, ERASE_TIMEOUT_MS);
}

static bool store_program(const od_imgstore_ctx_t *ctx, uint32_t addr, const uint8_t *src,
                          uint32_t len)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        const od_flash_nor_device_t *dev = store_device(ctx);
        return dev != NULL && od_flash_nor_device_program_page_sync(dev, addr,
                                                                  od_span_make(src, len),
                                                                  PROGRAM_TIMEOUT_MS);
    }
#else
    (void)ctx;
#endif
    return od_flash_nor_program_page_sync(addr, src, len, PROGRAM_TIMEOUT_MS);
}

uint32_t od_imgstore_crc32(uint32_t crc, const uint8_t *data, uint32_t len)
{
    return od_config_store_crc32_update(crc, data, len);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t slot_addr(od_imgstore_ctx_t *ctx, uint8_t i)
{
    return (SB_SECTORS * OD_NOR_SECTOR_SIZE) + ((uint32_t)i * ctx->info.slot_stride);
}

static bool erase_range(od_imgstore_ctx_t *ctx, uint32_t addr, uint32_t bytes)
{
    for (uint32_t o = 0; o < bytes; o += OD_NOR_SECTOR_SIZE) {
        if (!store_erase_sector(ctx, addr + o)) {
            return false;
        }
    }
    return true;
}

#if OD_IMGSTORE_GROUPS
#define GROUP_MAGIC 0x314D444Fu  /* "ODM1" */
#define GROUP_HEADER_SIZE 32u

_Static_assert(GROUP_HEADER_SIZE <= HDR_REWRITE_SIZE && HDR_WRITE_ONCE_SIZE <= OD_NOR_PAGE_SIZE,
               "Group header must fit the slot header reservation");

/* A lease token never authorizes access through a different store. */
static uint32_t s_group_lease;

static bool group_adapter_acquire(const od_imgstore_ctx_t *ctx)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        return store_device(ctx) != NULL && od_raw_ctx_app_acquire(ctx->route);
    }
#else
    (void)ctx;
#endif
    return od_raw_app_acquire();
}

static void group_adapter_release(const od_imgstore_ctx_t *ctx)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        od_raw_ctx_app_release(ctx->route);
        return;
    }
#else
    (void)ctx;
#endif
    od_raw_app_release();
}

static od_raw_media_t group_adapter_probe(const od_imgstore_ctx_t *ctx)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        return od_raw_ctx_app_probe(ctx->route);
    }
#else
    (void)ctx;
#endif
    return od_raw_app_probe();
}

static void group_adapter_service(const od_imgstore_ctx_t *ctx)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        od_raw_ctx_app_service(ctx->route);
        return;
    }
#else
    (void)ctx;
#endif
    od_raw_app_service();
}

static bool group_adapter_read(const od_imgstore_ctx_t *ctx, uint32_t addr, od_mut_span_t out)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        return od_raw_ctx_app_read(ctx->route, addr, out);
    }
#else
    (void)ctx;
#endif
    return od_raw_app_read(addr, out);
}

static bool group_adapter_erase_sector(const od_imgstore_ctx_t *ctx, uint32_t addr)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        return od_raw_ctx_app_erase_sector(ctx->route, addr);
    }
#else
    (void)ctx;
#endif
    return od_raw_app_erase_sector(addr);
}

static bool group_adapter_program_page(const od_imgstore_ctx_t *ctx, uint32_t addr, od_span_t bytes)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        return od_raw_ctx_app_program_page(ctx->route, addr, bytes);
    }
#else
    (void)ctx;
#endif
    return od_raw_app_program_page(addr, bytes);
}

#if OD_CAP_SLOT_HINTS
static void hint_bind(od_imgstore_ctx_t *ctx, const od_slot_hint_identity_t *identity, uint32_t generation)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        od_slot_hint_ctx_bind(&ctx->hints, identity, generation);
        return;
    }
#else
    (void)ctx;
#endif
    od_slot_hint_bind(identity, generation);
}

static bool hint_contains(const od_imgstore_ctx_t *ctx, uint8_t head, uint32_t digest, uint32_t key)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        return od_slot_hint_ctx_contains(&ctx->hints, head, digest, key);
    }
#else
    (void)ctx;
#endif
    return od_slot_hint_contains(head, digest, key);
}

static void hint_record(od_imgstore_ctx_t *ctx, uint8_t head, uint32_t digest, uint32_t key)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        od_slot_hint_ctx_record(&ctx->hints, head, digest, key);
        return;
    }
#else
    (void)ctx;
#endif
    od_slot_hint_record(head, digest, key);
}

static bool hint_retire(od_imgstore_ctx_t *ctx, uint8_t head, uint32_t digest, uint32_t key)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        return od_slot_hint_ctx_retire(&ctx->hints, head, digest, key);
    }
#else
    (void)ctx;
#endif
    return od_slot_hint_retire(head, digest, key);
}

static bool hint_invalidate(od_imgstore_ctx_t *ctx, uint8_t first, uint8_t count)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        return od_slot_hint_ctx_invalidate(&ctx->hints, first, count);
    }
#else
    (void)ctx;
#endif
    return od_slot_hint_invalidate(first, count);
}

static bool hint_clear(od_imgstore_ctx_t *ctx)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        return od_slot_hint_ctx_clear(&ctx->hints);
    }
#else
    (void)ctx;
#endif
    return od_slot_hint_clear();
}

static void group_bind_hints(od_imgstore_ctx_t *ctx, const od_raw_media_t *media)
{
    od_slot_hint_identity_t identity = {
        .start = media->start, .length = media->length,
        .medium = media->medium, .config_crc = ctx->hint_layout,
    };

    if (media->proof != OD_RAW_MEDIA_IDENTIFIED) {
        return;
    }
#if OD_SLOT_HINT_PERSIST
    if (!od_slot_hint_app_config_fingerprint(ctx->group.config_generation, &identity.config_crc) ||
        !od_slot_hint_app_owner_id(identity.owner)) {
        hint_bind(ctx, NULL, ctx->group.config_generation);
        return;
    }
#endif
    _Static_assert(OD_SLOT_HINT_ID_SIZE == OD_RAW_ID_SIZE, "hint identity size");
    memcpy(identity.board, media->board, sizeof identity.board);
    memcpy(identity.serial, media->serial, sizeof identity.serial);
    hint_bind(ctx, &identity, ctx->group.config_generation);
}

/* A mutation may damage a continuation whose head is outside the range. */
static bool group_invalidate_slots(od_imgstore_ctx_t *ctx, uint8_t first, uint8_t count)
{
    const uint8_t preceding = first < OD_IMGSTORE_GROUP_MAX_PASSES - 1u ?
                              first : OD_IMGSTORE_GROUP_MAX_PASSES - 1u;
    return hint_invalidate(ctx, (uint8_t)(first - preceding), (uint8_t)(count + preceding));
}
#endif

static void group_release(od_imgstore_ctx_t *ctx)
{
#if OD_RAW_STORE_CONTEXTS
    const bool owns_transfer = ctx->group.owns_transfer;
#endif
    memset(&ctx->group, 0, sizeof ctx->group);
    group_adapter_release(ctx);
#if OD_RAW_STORE_CONTEXTS
    if (owns_transfer) {
        transfer_release();
    }
#endif
}

static bool group_owned(od_imgstore_ctx_t *ctx, uint32_t lease)
{
    return lease != 0u && lease == ctx->group.lease && ctx->group.phase != OD_IMGSTORE_GROUP_IDLE;
}

/* Read-only queries hold the adapter during I/O and can inspect a different
 * device while an ordinary writer owns the transfer. */
static bool group_acquire(od_imgstore_ctx_t *ctx, bool explicit_erase, bool exclusive)
{
    if (!ctx->info.mounted || ctx->writer.active || ctx->group.phase != OD_IMGSTORE_GROUP_IDLE ||
        (exclusive && !transfer_claim())) {
        return false;
    }
    if (!group_adapter_acquire(ctx)) {
        if (exclusive) {
            transfer_release();
        }
        return false;
    }
#if OD_RAW_STORE_CONTEXTS
    ctx->group.owns_transfer = exclusive;
#endif
    ctx->group.phase = OD_IMGSTORE_GROUP_LOCKED;
    ctx->group.media = group_adapter_probe(ctx);
    const od_raw_media_t *m = &ctx->group.media;

    if (m->continuity == 0u || m->medium == 0u || m->length != ctx->info.capacity ||
        m->start > m->capacity || m->length > m->capacity - m->start ||
        m->start % OD_NOR_SECTOR_SIZE != 0u ||
#if OD_RAW_STORE_CONTEXTS
        (!legacy_store(ctx) && (store_device(ctx) == NULL || m->start != 0u ||
                               m->capacity != ctx->info.capacity)) ||
#endif
        (m->proof != OD_RAW_MEDIA_IDENTIFIED &&
         !(explicit_erase && m->fixed && m->proof == OD_RAW_MEDIA_ORDINARY_ONLY))) {
        group_release(ctx);
        return false;
    }
    if (++s_group_lease == 0u) {
        ++s_group_lease;
    }
    ctx->group.lease = s_group_lease;
#if OD_CAP_SLOT_HINTS
    ctx->group.config_generation = od_config_store_generation();
    if ((ctx->group.config_generation & 1u) != 0u) {
        group_release(ctx);
        return false;
    }
    group_bind_hints(ctx, m);
#endif
    return true;
}

#if OD_CAP_SLOT_HINTS
static bool group_invalidate_ordinary(od_imgstore_ctx_t *ctx, uint8_t index)
{
    if (!group_acquire(ctx, false, true)) {
        return hint_clear(ctx);
    }
    const bool ok = group_invalidate_slots(ctx, index, 1u);
    group_release(ctx);
    return ok;
}
#endif

static bool group_media_current(od_imgstore_ctx_t *ctx)
{
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx) && store_device(ctx) == NULL) {
        return false;
    }
#endif
    group_adapter_service(ctx);
    const od_raw_media_t current = group_adapter_probe(ctx);
    const od_raw_media_t *bound = &ctx->group.media;

    return ctx->info.mounted &&
#if OD_RAW_STORE_CONTEXTS
           (legacy_store(ctx) || store_device(ctx) != NULL) &&
#endif
#if OD_CAP_SLOT_HINTS
           ctx->group.config_generation == od_config_store_generation() &&
#endif
           current.proof == bound->proof && current.medium == bound->medium &&
           current.continuity == bound->continuity && current.fixed == bound->fixed &&
           current.start == bound->start && current.length == bound->length &&
           current.capacity == bound->capacity &&
           memcmp(current.board, bound->board, sizeof current.board) == 0 &&
           memcmp(current.serial, bound->serial, sizeof current.serial) == 0;
}

static bool group_slot_range(od_imgstore_ctx_t *ctx, uint8_t index)
{
    const uint32_t first = SB_SECTORS * OD_NOR_SECTOR_SIZE;

    return ctx->info.mounted && index < ctx->info.slot_count && ctx->info.capacity > first &&
           ctx->info.slot_stride >= OD_NOR_SECTOR_SIZE &&
           ctx->info.slot_stride % OD_NOR_SECTOR_SIZE == 0u &&
           index < (ctx->info.capacity - first) / ctx->info.slot_stride;
}

static bool group_valid(od_imgstore_ctx_t *ctx, const od_imgstore_group_t *g)
{
    return g != NULL && g->passes >= 2u && g->passes <= OD_IMGSTORE_GROUP_MAX_PASSES &&
           group_slot_range(ctx, g->head) && g->passes <= ctx->info.slot_count - g->head &&
           group_slot_range(ctx, (uint8_t)(g->head + g->passes - 1u)) &&
           g->width != 0u && g->height != 0u && g->frame_bytes != 0u &&
           g->frame_bytes <= ctx->info.slot_stride - header_size(ctx) &&
           g->frame_bytes <= UINT32_MAX / g->passes;
}

static bool group_same(const od_imgstore_group_t *a, const od_imgstore_group_t *b)
{
    return a->head == b->head && a->passes == b->passes && a->mode == b->mode &&
           a->scheme == b->scheme && a->width == b->width && a->height == b->height &&
           a->frame_bytes == b->frame_bytes && a->digest == b->digest && a->key == b->key;
}

static bool group_read_at(od_imgstore_ctx_t *ctx, uint32_t address, od_mut_span_t out)
{
    if (!od_mut_span_valid(out) || out.n == 0u || address > ctx->info.capacity ||
        out.n > ctx->info.capacity - address) {
        return false;
    }
    if (ctx->group.phase == OD_IMGSTORE_GROUP_IDLE) {
        return store_read(ctx, address, out.p, (uint32_t)out.n);
    }
    return group_media_current(ctx) && group_adapter_read(ctx, ctx->group.media.start + address, out);
}

static bool group_header(od_imgstore_ctx_t *ctx, uint8_t index, uint8_t out[HDR_MAX_SIZE])
{
    return group_slot_range(ctx, index) &&
           group_read_at(ctx, slot_addr(ctx, index), od_mut_span_make(out, header_size(ctx)));
}

static bool group_all_erased(od_span_t bytes)
{
    for (size_t i = 0; i < bytes.n; ++i) {
        if (bytes.p[i] != 0xFFu) {
            return false;
        }
    }
    return true;
}

static bool group_magic(uint32_t magic)
{
    /* Torn ODM1 can retain erased bits. A prefix also consistent with torn ODSL
     * keeps the ordinary store's recovery rules. */
    return (magic & GROUP_MAGIC) == GROUP_MAGIC && (magic & HDR_MAGIC) != HDR_MAGIC;
}

static bool group_decode(od_imgstore_ctx_t *ctx, uint8_t index, const uint8_t h[HDR_MAX_SIZE], od_imgstore_group_t *out)
{
    const od_imgstore_group_t g = {
        .head = h[24], .passes = h[6], .mode = h[25], .scheme = h[5],
        .width = (uint16_t)(h[8] | (h[9] << 8)),
        .height = (uint16_t)(h[10] | (h[11] << 8)),
        .frame_bytes = get32(h + 12), .digest = get32(h + 16), .key = get32(h + 20),
    };

    if (get32(h) != GROUP_MAGIC || h[4] != OD_SLOT_VALID || h[26] != 0u || h[27] != 0u ||
        get32(h + 28) != od_imgstore_crc32(0u, h, 28u) ||
        !group_all_erased(od_span_make(h + GROUP_HEADER_SIZE, header_size(ctx) - GROUP_HEADER_SIZE)) ||
        !group_valid(ctx, &g) || h[7] >= g.passes || index != g.head + h[7]) {
        return false;
    }
    *out = g;
    return true;
}

static od_imgstore_group_kind_t group_classify(od_imgstore_ctx_t *ctx, uint8_t index, const uint8_t h[HDR_MAX_SIZE],
                                               od_imgstore_group_t *out)
{
    od_imgstore_group_t g;

    if (!group_magic(get32(h))) {
        return OD_IMGSTORE_GROUP_ORDINARY;
    }
    if (!group_decode(ctx, index, h, &g)) {
        return OD_IMGSTORE_GROUP_BAD;
    }
    for (uint8_t j = 0; j < g.passes; ++j) {
        const uint8_t member = (uint8_t)(g.head + j);
        uint8_t other_header[HDR_MAX_SIZE];
        od_imgstore_group_t other;

        if (member == index) {
            continue;
        }
        if (!group_header(ctx, member, other_header)) {
            return OD_IMGSTORE_GROUP_IO;
        }
        if (!group_decode(ctx, member, other_header, &other) || !group_same(&g, &other)) {
            return index == g.head ? OD_IMGSTORE_GROUP_BAD : OD_IMGSTORE_GROUP_ORPHAN;
        }
    }
    if (out != NULL) {
        *out = g;
    }
    return index == g.head ? OD_IMGSTORE_GROUP_HEAD : OD_IMGSTORE_GROUP_MEMBER;
}

static od_imgstore_group_kind_t group_inspect(od_imgstore_ctx_t *ctx, uint8_t index, od_imgstore_group_t *out)
{
    uint8_t h[HDR_MAX_SIZE];

    return group_header(ctx, index, h) ? group_classify(ctx, index, h, out) : OD_IMGSTORE_GROUP_IO;
}

OD_IMGSTORE_CTX_API od_imgstore_group_kind_t od_imgstore_ctx_group_inspect(
    od_imgstore_ctx_t *ctx, uint8_t index, od_imgstore_group_t *out)
{
    if (ctx->group.phase != OD_IMGSTORE_GROUP_IDLE || ctx->writer.active) {
        return OD_IMGSTORE_GROUP_IO;
    }
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        if (!group_acquire(ctx, true, false)) {
            return OD_IMGSTORE_GROUP_IO;
        }
        const od_imgstore_group_kind_t kind = group_inspect(ctx, index, out);
        group_release(ctx);
        return kind;
    }
#endif
    return group_inspect(ctx, index, out);
}

#if OD_CAP_SLOT_HINTS
OD_IMGSTORE_CTX_API od_imgstore_group_kind_t od_imgstore_ctx_group_inspect_playable(
    od_imgstore_ctx_t *ctx, uint8_t index, bool host_recheck, od_imgstore_group_t *out)
{
    od_imgstore_group_t desc;
    if (!group_acquire(ctx, true, false)) {
        return OD_IMGSTORE_GROUP_IO;
    }
    od_imgstore_group_kind_t kind = group_inspect(ctx, index, &desc);
    if (!group_media_current(ctx)) {
        kind = OD_IMGSTORE_GROUP_IO;
    } else if (kind == OD_IMGSTORE_GROUP_HEAD || kind == OD_IMGSTORE_GROUP_MEMBER) {
        if (out != NULL) {
            *out = desc;
        }
        if (kind == OD_IMGSTORE_GROUP_HEAD &&
            (ctx->group.media.proof != OD_RAW_MEDIA_IDENTIFIED ||
             (!host_recheck && hint_contains(ctx, desc.head, desc.digest, desc.key)))) {
            kind = OD_IMGSTORE_GROUP_BAD;
        }
    }
    group_release(ctx);
    return kind;
}
#endif

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_group_allows_ordinary(od_imgstore_ctx_t *ctx, uint8_t index)
{
    const od_imgstore_group_kind_t kind = od_imgstore_ctx_group_inspect(ctx, index, NULL);
    return kind == OD_IMGSTORE_GROUP_ORDINARY || kind == OD_IMGSTORE_GROUP_ORPHAN;
}

static bool group_erase_verified(od_imgstore_ctx_t *ctx, uint32_t address, uint32_t bytes)
{
    uint8_t block[64];

    for (uint32_t off = 0; off < bytes; off += OD_NOR_SECTOR_SIZE) {
        const uint32_t sector = address + off;
        const bool erased = ctx->group.phase == OD_IMGSTORE_GROUP_IDLE
                          ? store_erase_sector(ctx, sector)
                          : group_media_current(ctx) && group_adapter_erase_sector(ctx, ctx->group.media.start + sector);
        if (!erased) {
            return false;
        }
        for (uint32_t part = 0; part < OD_NOR_SECTOR_SIZE; part += sizeof block) {
            if (!group_read_at(ctx, address + off + part, od_mut_span_make(block, sizeof block)) ||
                !group_all_erased(od_span_make(block, sizeof block))) {
                return false;
            }
        }
    }
    return true;
}

static od_imgstore_group_dest_t group_destination(od_imgstore_ctx_t *ctx, uint8_t head, uint8_t passes)
{
    uint8_t h[HDR_MAX_SIZE];
    od_imgstore_group_t found;

    if (!group_header(ctx, head, h)) {
        return OD_IMGSTORE_GROUP_DEST_IO;
    }
    const od_imgstore_group_kind_t head_kind = group_classify(ctx, head, h, &found);
    if (head_kind == OD_IMGSTORE_GROUP_HEAD) {
        return found.passes == passes ? OD_IMGSTORE_GROUP_DEST_AVAILABLE
                                      : OD_IMGSTORE_GROUP_DEST_CONFLICT;
    }

    for (uint8_t j = 0; j < passes; ++j) {
        const uint8_t index = (uint8_t)(head + j);

        if (j != 0u && !group_header(ctx, index, h)) {
            return OD_IMGSTORE_GROUP_DEST_IO;
        }
        const od_imgstore_group_kind_t kind = j == 0u ? head_kind
                                                      : group_classify(ctx, index, h, NULL);
        if (kind == OD_IMGSTORE_GROUP_IO) {
            return OD_IMGSTORE_GROUP_DEST_IO;
        }
        if (kind == OD_IMGSTORE_GROUP_ORPHAN) {
            continue;
        }
        if (kind != OD_IMGSTORE_GROUP_ORDINARY ||
            (get32(h) == HDR_MAGIC && h[4] != OD_SLOT_FREE && h[4] != OD_SLOT_WRITING)) {
            return OD_IMGSTORE_GROUP_DEST_CONFLICT;
        }
    }
    return OD_IMGSTORE_GROUP_DEST_AVAILABLE;
}

OD_IMGSTORE_CTX_API od_imgstore_group_dest_t od_imgstore_ctx_group_destination(
    od_imgstore_ctx_t *ctx, uint8_t head, uint8_t passes)
{
    if (!ctx->info.mounted || ctx->writer.active || ctx->group.phase != OD_IMGSTORE_GROUP_IDLE) {
        return OD_IMGSTORE_GROUP_DEST_IO;
    }
    if (passes < 2u || passes > OD_IMGSTORE_GROUP_MAX_PASSES ||
        !group_slot_range(ctx, head) || passes > ctx->info.slot_count - head ||
        !group_slot_range(ctx, (uint8_t)(head + passes - 1u))) {
        return OD_IMGSTORE_GROUP_DEST_CONFLICT;
    }
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        if (!group_acquire(ctx, false, false)) {
            return OD_IMGSTORE_GROUP_DEST_IO;
        }
        const od_imgstore_group_dest_t result = group_destination(ctx, head, passes);
        group_release(ctx);
        return result;
    }
#endif
    return group_destination(ctx, head, passes);
}

OD_IMGSTORE_CTX_API uint32_t od_imgstore_ctx_group_frame_capacity(od_imgstore_ctx_t *ctx)
{
    return ctx->info.mounted && ctx->info.slot_stride > header_size(ctx) ? ctx->info.slot_stride - header_size(ctx) : 0u;
}

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_group_can_begin(od_imgstore_ctx_t *ctx,
                                                         const od_imgstore_group_t *desc)
{
    return group_valid(ctx, desc) &&
           od_imgstore_ctx_group_destination(ctx, desc->head, desc->passes) == OD_IMGSTORE_GROUP_DEST_AVAILABLE;
}

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_group_begin(od_imgstore_ctx_t *ctx,
                                                     const od_imgstore_group_t *desc, uint32_t *lease)
{
    bool ok = false;

    if (lease == NULL || !group_valid(ctx, desc) || !group_acquire(ctx, false, true)) {
        return false;
    }
    /* Recheck under the acquired medium and configuration hold before the first erase. */
    if (group_destination(ctx, desc->head, desc->passes) != OD_IMGSTORE_GROUP_DEST_AVAILABLE
#if OD_CAP_SLOT_HINTS
        || !group_invalidate_slots(ctx, desc->head, desc->passes)
#endif
    ) {
        goto cleanup;
    }
#if OD_CAP_SLIDESHOW
    if (legacy_store(ctx)) {
        for (uint8_t j = 0; j < desc->passes; ++j) {
            od_slideshow_slot_changed((uint8_t)(desc->head + j));
        }
    }
#endif
    if (!group_erase_verified(ctx, slot_addr(ctx, desc->head), ctx->info.slot_stride)) {
        goto cleanup;
    }
    ctx->group.desc = *desc;
    ctx->group.phase = OD_IMGSTORE_GROUP_WRITE;
    *lease = ctx->group.lease;
    ok = true;

cleanup:
    if (!ok) {
        group_release(ctx);
    }
    return ok;
}

static uint32_t group_total(od_imgstore_ctx_t *ctx)
{
    return ctx->group.desc.frame_bytes * ctx->group.desc.passes;
}

static uint32_t group_payload_addr(od_imgstore_ctx_t *ctx, uint32_t offset)
{
    const od_imgstore_group_t *g = &ctx->group.desc;
    const uint8_t index = (uint8_t)(g->head + offset / g->frame_bytes);

    return slot_addr(ctx, index) + header_size(ctx) + offset % g->frame_bytes;
}

static uint32_t group_read_size(od_imgstore_ctx_t *ctx, uint32_t offset, size_t available)
{
    const uint32_t frame = ctx->group.desc.frame_bytes;
    const uint32_t left = frame - offset % frame;
    const uint32_t limit = left < OD_NOR_PAGE_SIZE ? left : OD_NOR_PAGE_SIZE;

    return available < limit ? (uint32_t)available : limit;
}

static bool group_program(od_imgstore_ctx_t *ctx, uint32_t address, od_span_t bytes)
{
    return group_media_current(ctx) && group_adapter_program_page(ctx, ctx->group.media.start + address, bytes);
}

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_group_write(od_imgstore_ctx_t *ctx, uint32_t lease,
                                                     od_span_t bytes)
{
    if (!group_owned(ctx, lease) || ctx->group.phase != OD_IMGSTORE_GROUP_WRITE) {
        return false;
    }
    if (!od_span_valid(bytes) || bytes.n == 0u || bytes.n > group_total(ctx) - ctx->group.offset) {
        group_release(ctx);
        return false;
    }
    const uint32_t frame = ctx->group.desc.frame_bytes;
    while (bytes.n != 0u) {
        const uint32_t in_pass = ctx->group.offset % frame;
        const uint32_t addr = group_payload_addr(ctx, ctx->group.offset);
        const uint32_t page_room = OD_NOR_PAGE_SIZE - addr % OD_NOR_PAGE_SIZE;
        uint32_t take = frame - in_pass;
        od_span_t chunk;

        if (in_pass == 0u && ctx->group.offset != 0u &&
            !group_erase_verified(ctx, addr - header_size(ctx), ctx->info.slot_stride)) {
            group_release(ctx);
            return false;
        }
        if (take > page_room) {
            take = page_room;
        }
        if (take > bytes.n) {
            take = (uint32_t)bytes.n;
        }
        if (!od_span_split(bytes, take, &chunk, &bytes) || !group_program(ctx, addr, chunk)) {
            group_release(ctx);
            return false;
        }
        ctx->group.crc = od_imgstore_crc32(ctx->group.crc, chunk.p, take);
        ctx->group.offset += take;
    }
    return true;
}

static void group_scan_reset(od_imgstore_ctx_t *ctx, od_imgstore_group_phase_t phase)
{
    ctx->group.phase = phase;
    ctx->group.offset = 0u;
    ctx->group.crc = 0u;
    ctx->group.pending = od_span_none();
    ctx->group.pixels_ok = true;
#if OD_CAP_SLOT_HINTS
    ctx->group.invalid_offset = UINT32_MAX;
    ctx->group.invalid_code = 0u;
#endif
}

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_group_verify_begin(od_imgstore_ctx_t *ctx, uint32_t lease)
{
    if (!group_owned(ctx, lease) || ctx->group.phase != OD_IMGSTORE_GROUP_WRITE) {
        return false;
    }
    if (ctx->group.offset != group_total(ctx) || ctx->group.crc != ctx->group.desc.digest) {
        group_release(ctx);
        return false;
    }
    group_scan_reset(ctx, OD_IMGSTORE_GROUP_VERIFY_WRITE);
    return true;
}

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_group_replay_begin(od_imgstore_ctx_t *ctx,
                                                            const od_imgstore_group_t *expected,
                                                            uint32_t *lease)
{
    od_imgstore_group_t observed;

    if (lease == NULL || !group_valid(ctx, expected) || !group_acquire(ctx, false, true)) {
        return false;
    }
    if (group_inspect(ctx, expected->head, &observed) != OD_IMGSTORE_GROUP_HEAD ||
        !group_same(expected, &observed)) {
        group_release(ctx);
        return false;
    }
    ctx->group.desc = observed;
    group_scan_reset(ctx, OD_IMGSTORE_GROUP_VERIFY_REPLAY);
    *lease = ctx->group.lease;
    return true;
}

static bool group_scanning(od_imgstore_ctx_t *ctx)
{
    return ctx->group.phase == OD_IMGSTORE_GROUP_VERIFY_WRITE || ctx->group.phase == OD_IMGSTORE_GROUP_VERIFY_REPLAY ||
#if OD_CAP_SLOT_HINTS
           ctx->group.phase == OD_IMGSTORE_GROUP_CONFIRM_REPLAY ||
#endif
           ctx->group.phase == OD_IMGSTORE_GROUP_REPLAY;
}

static void group_scan_failed(od_imgstore_ctx_t *ctx)
{
#if OD_CAP_SLOT_HINTS && OD_CAP_SLIDESHOW && OD_CAP_GROUP_SELECTION
    if (legacy_store(ctx) && (ctx->group.phase == OD_IMGSTORE_GROUP_VERIFY_REPLAY ||
                              ctx->group.phase == OD_IMGSTORE_GROUP_CONFIRM_REPLAY)) {
        od_slideshow_observe_identity(ctx->group.desc.head, NULL);
    }
#endif
    if (ctx->group.phase == OD_IMGSTORE_GROUP_REPLAY) {
        /* Keep the source pinned until the caller has stopped the panel and unwound. */
        ctx->group.phase = OD_IMGSTORE_GROUP_LOCKED;
    } else {
        group_release(ctx);
    }
}

#if OD_CAP_SLOT_HINTS
static bool group_recheck_headers(od_imgstore_ctx_t *ctx)
{
    od_imgstore_group_t observed;
    return group_inspect(ctx, ctx->group.desc.head, &observed) == OD_IMGSTORE_GROUP_HEAD &&
           group_same(&ctx->group.desc, &observed) && group_media_current(ctx);
}

static od_imgstore_group_step_t group_confirmation(od_imgstore_ctx_t *ctx)
{
    if (!group_recheck_headers(ctx)) {
        group_scan_failed(ctx);
        return OD_IMGSTORE_GROUP_ERROR;
    }
    if (ctx->group.phase == OD_IMGSTORE_GROUP_VERIFY_REPLAY) {
#if OD_CAP_SLIDESHOW && OD_CAP_GROUP_SELECTION
        if (legacy_store(ctx)) {
            od_slideshow_observe_identity(ctx->group.desc.head, NULL);
        }
#endif
        ctx->group.failed_crc = ctx->group.crc;
        ctx->group.failed_pixels_ok = ctx->group.pixels_ok;
        ctx->group.failed_offset = ctx->group.invalid_offset;
        ctx->group.failed_code = ctx->group.invalid_code;
        group_scan_reset(ctx, OD_IMGSTORE_GROUP_CONFIRM_REPLAY);
        return OD_IMGSTORE_GROUP_CONFIRM;
    }
    if (ctx->group.crc == ctx->group.failed_crc && ctx->group.pixels_ok == ctx->group.failed_pixels_ok &&
        (ctx->group.pixels_ok ? ctx->group.crc != ctx->group.desc.digest :
         ctx->group.invalid_offset != UINT32_MAX && ctx->group.invalid_offset == ctx->group.failed_offset &&
         ctx->group.invalid_code == ctx->group.failed_code)) {
        hint_record(ctx, ctx->group.desc.head, ctx->group.desc.digest, ctx->group.desc.key);
    }
    group_release(ctx);
    return OD_IMGSTORE_GROUP_ERROR;
}
#endif

OD_IMGSTORE_CTX_API od_imgstore_group_step_t od_imgstore_ctx_group_next(
    od_imgstore_ctx_t *ctx, uint32_t lease, od_mut_span_t scratch, od_imgstore_group_chunk_t *out)
{
    if (out == NULL) {
        return OD_IMGSTORE_GROUP_ERROR;
    }
    *out = (od_imgstore_group_chunk_t){ 0 };
    if (!group_owned(ctx, lease) || !group_scanning(ctx) || ctx->group.pending.n != 0u ||
        !od_mut_span_valid(scratch) || scratch.n == 0u) {
        return OD_IMGSTORE_GROUP_ERROR;
    }
    if (ctx->group.offset == group_total(ctx)) {
#if OD_CAP_SLOT_HINTS
        if (ctx->group.phase == OD_IMGSTORE_GROUP_CONFIRM_REPLAY ||
            (ctx->group.phase == OD_IMGSTORE_GROUP_VERIFY_REPLAY &&
             (!ctx->group.pixels_ok || ctx->group.crc != ctx->group.desc.digest))) {
            return group_confirmation(ctx);
        }
#endif
        if (!ctx->group.pixels_ok || ctx->group.crc != ctx->group.desc.digest || !group_media_current(ctx)) {
            group_scan_failed(ctx);
            return OD_IMGSTORE_GROUP_ERROR;
        }
        if (ctx->group.phase == OD_IMGSTORE_GROUP_VERIFY_WRITE) {
            ctx->group.phase = OD_IMGSTORE_GROUP_WRITE_READY;
        } else if (ctx->group.phase == OD_IMGSTORE_GROUP_VERIFY_REPLAY) {
#if OD_CAP_SLOT_HINTS
            /* Eviction can remove the RAM entry while a durable hint still exists. */
            if ((OD_SLOT_HINT_PERSIST ||
                 hint_contains(ctx, ctx->group.desc.head, ctx->group.desc.digest, ctx->group.desc.key)) &&
                (!group_recheck_headers(ctx) ||
                 !hint_retire(ctx, ctx->group.desc.head, ctx->group.desc.digest, ctx->group.desc.key))) {
                group_scan_failed(ctx);
                return OD_IMGSTORE_GROUP_ERROR;
            }
#endif
            ctx->group.phase = OD_IMGSTORE_GROUP_REPLAY_READY;
        }
        return OD_IMGSTORE_GROUP_DONE;
    }

    const uint32_t frame = ctx->group.desc.frame_bytes;
    const uint8_t pass = (uint8_t)(ctx->group.offset / frame);
    const uint32_t take = group_read_size(ctx, ctx->group.offset, scratch.n);
    const bool pass_end = (ctx->group.offset + take) % frame == 0u;

    if (!group_read_at(ctx, group_payload_addr(ctx, ctx->group.offset), od_mut_span_make(scratch.p, take)) ||
        (ctx->group.phase == OD_IMGSTORE_GROUP_REPLAY && pass_end &&
         od_imgstore_crc32(ctx->group.crc, scratch.p, take) != ctx->group.checkpoints[pass])) {
        group_scan_failed(ctx);
        return OD_IMGSTORE_GROUP_ERROR;
    }
    ctx->group.pending = od_span_make(scratch.p, take);
    *out = (od_imgstore_group_chunk_t){
        .bytes = ctx->group.pending, .offset = ctx->group.offset,
        .pass = pass, .pass_end = pass_end,
    };
    return OD_IMGSTORE_GROUP_CHUNK;
}

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_group_accept(od_imgstore_ctx_t *ctx, uint32_t lease,
                                                      bool pixels_ok)
{
    if (!group_owned(ctx, lease) || !group_scanning(ctx) || ctx->group.pending.n == 0u) {
        return false;
    }
    if ((!pixels_ok && ctx->group.phase == OD_IMGSTORE_GROUP_REPLAY) || !group_media_current(ctx)) {
        group_scan_failed(ctx);
        return false;
    }
    const uint32_t take = (uint32_t)ctx->group.pending.n;
    const uint32_t end = ctx->group.offset + take;
    const uint32_t crc = od_imgstore_crc32(ctx->group.crc, ctx->group.pending.p, take);
    const uint32_t frame = ctx->group.desc.frame_bytes;

    if (end % frame == 0u) {
        const uint32_t pass = end / frame - 1u;
        if (ctx->group.phase == OD_IMGSTORE_GROUP_REPLAY && crc != ctx->group.checkpoints[pass]) {
            group_scan_failed(ctx);
            return false;
        }
        if (ctx->group.phase == OD_IMGSTORE_GROUP_VERIFY_REPLAY) {
            ctx->group.checkpoints[pass] = crc;
        }
    }
    ctx->group.pixels_ok = ctx->group.pixels_ok && pixels_ok;
    ctx->group.offset = end;
    ctx->group.crc = crc;
    ctx->group.pending = od_span_none();
    return true;
}

#if OD_CAP_SLOT_HINTS
OD_IMGSTORE_CTX_API bool od_imgstore_ctx_group_accept_checked(od_imgstore_ctx_t *ctx, uint32_t lease,
                                                              uint32_t invalid_offset, uint8_t code)
{
    if (invalid_offset == UINT32_MAX) {
        return od_imgstore_ctx_group_accept(ctx, lease, true);
    }
    if (!group_owned(ctx, lease) || !group_scanning(ctx) || invalid_offset < ctx->group.offset ||
        invalid_offset - ctx->group.offset >= ctx->group.pending.n) {
        return false;
    }
    if (ctx->group.pixels_ok) {
        ctx->group.invalid_offset = invalid_offset;
        ctx->group.invalid_code = code;
    }
    return od_imgstore_ctx_group_accept(ctx, lease, false);
}
#endif

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_group_replay_start(od_imgstore_ctx_t *ctx, uint32_t lease)
{
    od_imgstore_group_t observed;

    if (!group_owned(ctx, lease) || ctx->group.phase != OD_IMGSTORE_GROUP_REPLAY_READY) {
        return false;
    }
    if (group_inspect(ctx, ctx->group.desc.head, &observed) != OD_IMGSTORE_GROUP_HEAD ||
        !group_same(&ctx->group.desc, &observed)) {
        group_release(ctx);
        return false;
    }
    group_scan_reset(ctx, OD_IMGSTORE_GROUP_REPLAY);
    return true;
}

OD_IMGSTORE_CTX_API void od_imgstore_ctx_group_abort(od_imgstore_ctx_t *ctx, uint32_t lease)
{
    if (group_owned(ctx, lease)) {
        group_release(ctx);
    }
}

typedef enum {
    GROUP_CHECK_IO = 0,
    GROUP_CHECK_MATCH,
    GROUP_CHECK_MISMATCH,
} group_check_t;

static void group_encode_header(od_imgstore_ctx_t *ctx, uint8_t j, uint8_t h[HDR_MAX_SIZE])
{
    const od_imgstore_group_t *g = &ctx->group.desc;

    memset(h, 0xFF, header_size(ctx));
    put32(h, GROUP_MAGIC);
    h[4] = OD_SLOT_VALID;
    h[5] = g->scheme;
    h[6] = g->passes;
    h[7] = j;
    h[8] = (uint8_t)g->width;
    h[9] = (uint8_t)(g->width >> 8);
    h[10] = (uint8_t)g->height;
    h[11] = (uint8_t)(g->height >> 8);
    put32(h + 12, g->frame_bytes);
    put32(h + 16, g->digest);
    put32(h + 20, g->key);
    h[24] = g->head;
    h[25] = g->mode;
    h[26] = 0u;
    h[27] = 0u;
    put32(h + 28, od_imgstore_crc32(0u, h, 28u));
}

static group_check_t group_check_header(od_imgstore_ctx_t *ctx, uint8_t j, const uint8_t expected[HDR_MAX_SIZE])
{
    uint8_t h[HDR_MAX_SIZE];

    if (!group_header(ctx, (uint8_t)(ctx->group.desc.head + j), h)) {
        return GROUP_CHECK_IO;
    }
    return memcmp(h, expected, header_size(ctx)) == 0 ? GROUP_CHECK_MATCH : GROUP_CHECK_MISMATCH;
}

static group_check_t group_check_publication(od_imgstore_ctx_t *ctx, od_mut_span_t scratch)
{
    uint32_t offset = 0u;
    uint32_t crc = 0u;
    uint8_t h[HDR_MAX_SIZE];

    for (uint8_t j = 0; j < ctx->group.desc.passes; ++j) {
        group_encode_header(ctx, j, h);
        const group_check_t check = group_check_header(ctx, j, h);
        if (check != GROUP_CHECK_MATCH) {
            return check;
        }
    }
    while (offset < group_total(ctx)) {
        const uint32_t take = group_read_size(ctx, offset, scratch.n);

        if (!group_read_at(ctx, group_payload_addr(ctx, offset), od_mut_span_make(scratch.p, take))) {
            return GROUP_CHECK_IO;
        }
        crc = od_imgstore_crc32(crc, scratch.p, take);
        offset += take;
    }
    if (!group_media_current(ctx)) {
        return GROUP_CHECK_IO;
    }
    return crc == ctx->group.desc.digest ? GROUP_CHECK_MATCH : GROUP_CHECK_MISMATCH;
}

OD_IMGSTORE_CTX_API od_imgstore_group_result_t od_imgstore_ctx_group_finish(
    od_imgstore_ctx_t *ctx, uint32_t lease, od_mut_span_t scratch)
{
    uint8_t h[HDR_MAX_SIZE];
    od_imgstore_group_result_t result = OD_IMGSTORE_GROUP_FAILED;

    if (!group_owned(ctx, lease) || ctx->group.phase != OD_IMGSTORE_GROUP_WRITE_READY) {
        return result;
    }
    if (!od_mut_span_valid(scratch) || scratch.n == 0u) {
        goto cleanup;
    }
    const uint8_t head = ctx->group.desc.head;
    for (uint8_t j = 1u; j < ctx->group.desc.passes; ++j) {
        group_encode_header(ctx, j, h);
        if (!group_program(ctx, slot_addr(ctx, (uint8_t)(head + j)), od_span_make(h, header_size(ctx))) ||
            group_check_header(ctx, j, h) != GROUP_CHECK_MATCH) {
            goto cleanup;
        }
    }

    group_encode_header(ctx, 0u, h);
    result = OD_IMGSTORE_GROUP_UNCERTAIN;
    if (!group_program(ctx, slot_addr(ctx, head), od_span_make(h, header_size(ctx)))) {
        goto cleanup;
    }
    const group_check_t check = group_check_publication(ctx, scratch);
    if (check == GROUP_CHECK_MATCH) {
        result = OD_IMGSTORE_GROUP_COMMITTED;
    } else if (check == GROUP_CHECK_MISMATCH &&
               group_erase_verified(ctx, slot_addr(ctx, head), OD_NOR_SECTOR_SIZE)) {
        result = OD_IMGSTORE_GROUP_FAILED;
    }

cleanup:
    group_release(ctx);
    return result;
}

static bool group_erase_one(od_imgstore_ctx_t *ctx, uint8_t index)
{
    if (!group_acquire(ctx, true, true)) {
        return false;
    }
    const od_imgstore_group_kind_t kind = group_inspect(ctx, index, NULL);
    bool ok = false;

    if (kind != OD_IMGSTORE_GROUP_IO && kind != OD_IMGSTORE_GROUP_MEMBER
#if OD_CAP_SLOT_HINTS
        && (ctx->group.media.proof == OD_RAW_MEDIA_IDENTIFIED ?
            group_invalidate_slots(ctx, index, 1u) : hint_clear(ctx))
#endif
    ) {
#if OD_CAP_SLIDESHOW
        if (legacy_store(ctx)) {
            od_slideshow_slot_changed(index);
        }
#endif
        ok = group_erase_verified(ctx, slot_addr(ctx, index), ctx->info.slot_stride);
    }
    group_release(ctx);
    return ok;
}

static bool group_erase_all(od_imgstore_ctx_t *ctx)
{
    bool acquired = false;
    bool ok = false;

    if (ctx->group.phase != OD_IMGSTORE_GROUP_IDLE) {
        return false;
    }
#if OD_RAW_STORE_CONTEXTS
    if (!legacy_store(ctx)) {
        if (!group_acquire(ctx, true, true)) {
            return false;
        }
        acquired = true;
    }
#endif
    if (!acquired) {
        for (uint8_t i = 0; i < ctx->info.slot_count; ++i) {
            uint8_t h[HDR_MAX_SIZE];

            if (!group_header(ctx, i, h)) {
                goto cleanup;
            }
            if (group_magic(get32(h))) {
                acquired = group_acquire(ctx, true, true);
                if (!acquired) {
                    goto cleanup;
                }
                break;
            }
        }
    }
#if OD_CAP_SLOT_HINTS
    if (!hint_clear(ctx)) {
        goto cleanup;
    }
#endif
#if OD_CAP_SLIDESHOW
    if (legacy_store(ctx)) {
        od_slideshow_media_changed();
    }
#endif
    for (uint8_t i = 0; i < ctx->info.slot_count; ++i) {
        if (!group_slot_range(ctx, i) || !group_erase_verified(ctx, slot_addr(ctx, i), OD_NOR_SECTOR_SIZE)) {
            goto cleanup;
        }
    }
    ok = true;

cleanup:
    if (acquired) {
        group_release(ctx);
    }
    return ok;
}
#endif

static void encode_superblock(uint8_t sb[32], const od_imgstore_info_t *info, uint32_t identity_crc)
{
    memset(sb, 0, 32u);
    put32(&sb[0], SB_MAGIC);
    sb[4] = SB_VERSION;
    sb[5] = info->slot_count;
    put32(&sb[8], info->slot_stride);
    put32(&sb[12], identity_crc);
}

static bool write_superblock(od_imgstore_ctx_t *ctx, uint32_t identity_crc)
{
    uint8_t sb[32];

    encode_superblock(sb, &ctx->info, identity_crc);
    return store_program(ctx, 0u, sb, sizeof sb);
}

static bool store_geometry(uint32_t capacity, uint32_t slot_payload_max,
                           uint32_t header_bytes, od_imgstore_info_t *info)
{
    const uint32_t start = SB_SECTORS * OD_NOR_SECTOR_SIZE;
    if (slot_payload_max == 0u || capacity < start + header_bytes) {
        return false;
    }
    info->capacity = capacity;
    const uint32_t usable = capacity - start;
    if (slot_payload_max > usable - header_bytes) {
        return false;
    }

    /* A slot rewrite must never erase a sector belonging to a neighbour. */
    const uint32_t need = header_bytes + slot_payload_max;
    const uint32_t sectors = (need - 1u) / OD_NOR_SECTOR_SIZE + 1u;
    uint32_t count = (usable / OD_NOR_SECTOR_SIZE) / sectors;
    if (count > OD_STORE_SLOT_MAX) {
        count = OD_STORE_SLOT_MAX;
    }
    info->slot_stride = sectors * OD_NOR_SECTOR_SIZE;
    info->slot_count = (uint8_t)count;
    return count != 0u;
}

static uint32_t claimed_extent(uint8_t count, uint32_t stride)
{
    const uint32_t start = SB_SECTORS * OD_NOR_SECTOR_SIZE;
    if (count == 0u || count > OD_FLASH_SLOT_COUNT_MAX || stride == 0u ||
        stride % OD_NOR_SECTOR_SIZE != 0u || stride > (UINT32_MAX - start) / count) {
        return 0u;
    }
    return start + stride * count;
}

uint32_t od_imgstore_claimed_extent(od_span_t prefix)
{
    if (prefix.n < SB_PREFIX_SIZE || prefix.p == NULL) return UINT32_MAX;
    if (get32(prefix.p) != SB_MAGIC) return 0u;
    if (prefix.p[4] != SB_VERSION) return UINT32_MAX;
    const uint32_t extent = claimed_extent(prefix.p[5], get32(prefix.p + 8u));
    return extent != 0u ? extent : UINT32_MAX;
}

static od_imgstore_inspection_t decode_superblock(const uint8_t sb[SB_PREFIX_SIZE],
                                                   uint32_t identity_crc,
                                                   const od_imgstore_info_t *info)
{
    if (get32(sb) != SB_MAGIC) {
        for (size_t i = 0u; i < SB_PREFIX_SIZE; ++i) {
            if (sb[i] != 0xffu) {
                return OD_IMGSTORE_INSPECT_FOREIGN;
            }
        }
        return OD_IMGSTORE_INSPECT_ERASED_PREFIX;
    }

    if (sb[4] == 0xffu) {
        return OD_IMGSTORE_INSPECT_CORRUPT;
    }
    if (sb[4] != SB_VERSION) {
        return OD_IMGSTORE_INSPECT_UNSUPPORTED_VERSION;
    }
    const uint32_t stride = get32(sb + 8u);
    if (claimed_extent(sb[5], stride) == 0u) {
        return OD_IMGSTORE_INSPECT_CORRUPT;
    }
    if (sb[5] != info->slot_count || stride != info->slot_stride || get32(sb + 12u) != identity_crc) {
        return OD_IMGSTORE_INSPECT_MISMATCH;
    }
    return OD_IMGSTORE_INSPECT_COMPATIBLE;
}

static od_imgstore_inspection_t inspect_legacy_superblock(uint32_t identity_crc,
                                                          const od_imgstore_info_t *info,
                                                          bool *slot_count_changed)
{
    uint8_t sb[SB_PREFIX_SIZE];
    if (!od_flash_nor_read(0u, sb, sizeof sb)) {
        return OD_IMGSTORE_INSPECT_UNREADABLE;
    }
    const od_imgstore_inspection_t result = decode_superblock(sb, identity_crc, info);
    if (slot_count_changed != NULL && result == OD_IMGSTORE_INSPECT_MISMATCH) {
        const uint32_t stride = get32(sb + 8u);
        const uint32_t fits = (info->capacity - SB_SECTORS * OD_NOR_SECTOR_SIZE) / stride;
        const uint32_t count = fits > OD_STORE_SLOT_MAX ? OD_STORE_SLOT_MAX : fits;
        if (count == sb[5]) return result;
        *slot_count_changed = true;
        od_log_warn("imgstore: stored slot count %u, installed partition fits %u slots of %lu bytes",
                    (unsigned)sb[5], (unsigned)count, (unsigned long)stride);
    }
    return result;
}

od_imgstore_inspection_t od_imgstore_inspect(const od_hal_spi_pins_t *pins,
                                            uint32_t identity_crc, uint32_t slot_payload_max)
{
    od_imgstore_ctx_t *ctx = &s_store;
    if (ctx->info.mounted || ctx->writer.active) {
        return OD_IMGSTORE_INSPECT_BUSY;
    }
#if OD_IMGSTORE_GROUPS
    if (ctx->group.phase != OD_IMGSTORE_GROUP_IDLE) {
        return OD_IMGSTORE_INSPECT_BUSY;
    }
#endif

    od_flash_nor_info_t nor;
    od_imgstore_info_t geometry = {0};
    od_imgstore_inspection_t result = OD_IMGSTORE_INSPECT_UNREADABLE;
    if (od_flash_nor_init(pins, &nor)) {
        result = store_geometry(nor.size_bytes, slot_payload_max, header_size(ctx), &geometry)
                 ? inspect_legacy_superblock(identity_crc, &geometry, NULL) : OD_IMGSTORE_INSPECT_UNUSABLE_GEOMETRY;
    }
    od_flash_nor_deinit();
    return result;
}

#if OD_CAP_STORE_INITIALIZE
/* Every byte of the erased range reads back FF. */
static bool erased(od_imgstore_ctx_t *ctx, uint32_t addr, uint32_t bytes)
{
    uint8_t buf[64];

    for (uint32_t o = 0u; o < bytes; o += sizeof buf) {
        if (!store_read(ctx, addr + o, buf, sizeof buf)) {
            return false;
        }
        for (size_t i = 0u; i < sizeof buf; ++i) {
            if (buf[i] != 0xffu) {
                return false;
            }
        }
    }
    return true;
}

/* The header sector of each slot, erased and read back so it reads FREE. */
static bool erase_slot_headers(od_imgstore_ctx_t *ctx)
{
    for (uint8_t i = 0; i < ctx->info.slot_count; i++) {
        if (!erase_range(ctx, slot_addr(ctx, i), OD_NOR_SECTOR_SIZE) ||
            !erased(ctx, slot_addr(ctx, i), OD_NOR_SECTOR_SIZE)) {
            return false;
        }
    }
    return true;
}

/* Program the ownership mark into the first mark page of the freshly erased format sector and
 * read the page back. */
static bool program_mark(od_imgstore_ctx_t *ctx, const uint8_t mark[OD_STORE_MARK_SIZE])
{
    const uint32_t addr = (uint32_t)OD_STORE_MARK_PAGE_FIRST * OD_STORE_MARK_PAGE_SIZE;
    uint8_t page[OD_STORE_MARK_PAGE_SIZE];

    return store_program(ctx, addr, mark, OD_STORE_MARK_SIZE) &&
           store_read(ctx, addr, page, sizeof page) && od_store_mark_page_holds(page, mark);
}
#endif

/* The geometry in ctx->info, written fresh. */
static bool format_layout(od_imgstore_ctx_t *ctx, uint32_t identity_crc)
{
    /* Invalidate the old geometry before erasing anything it may still reference. */
    if (!erase_range(ctx, 0u, SB_SECTORS * OD_NOR_SECTOR_SIZE)) {
        return false;
    }
    /* Erase the header sector of each slot so it reads FREE. */
    for (uint8_t i = 0; i < ctx->info.slot_count; i++) {
        if (!erase_range(ctx, slot_addr(ctx, i), OD_NOR_SECTOR_SIZE)) {
            return false;
        }
    }
    /* Publish the new geometry only after every slot header has been erased. */
    return write_superblock(ctx, identity_crc);
}

#if OD_CAP_STORE_INITIALIZE
/* Format sector, slot headers, prefix once, then the mark; each step read back before the
 * next. */
static bool initialize_layout(od_imgstore_ctx_t *ctx, uint32_t identity_crc,
                              const uint8_t mark[OD_STORE_MARK_SIZE])
{
    uint8_t want[SB_PREFIX_SIZE];
    uint8_t got[SB_PREFIX_SIZE];

    if (!erase_range(ctx, 0u, SB_SECTORS * OD_NOR_SECTOR_SIZE) ||
        !erased(ctx, 0u, SB_SECTORS * OD_NOR_SECTOR_SIZE) ||
        !erase_slot_headers(ctx) || !write_superblock(ctx, identity_crc)) {
        return false;
    }
    encode_superblock(want, &ctx->info, identity_crc);
    return store_read(ctx, 0u, got, sizeof got) && memcmp(want, got, sizeof got) == 0 &&
           program_mark(ctx, mark);
}
#endif

static bool mount_legacy(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
                         uint32_t slot_payload_max, bool allow_format,
                         bool observe_legacy)
{
    od_imgstore_ctx_t *ctx = &s_store;
    bool slot_count_changed = false;
    od_flash_nor_info_t nor;

#if !OD_CAP_SLIDESHOW
    (void)observe_legacy;
#endif
    if (!transfer_idle() && !ctx->writer.active) {
        return false;
    }
#if OD_IMGSTORE_GROUPS
    if (ctx->group.phase != OD_IMGSTORE_GROUP_IDLE) {
        return false;
    }
#endif
    memset(&ctx->info, 0, sizeof ctx->info);
    if (ctx->writer.active) {
        transfer_release();
        memset(&ctx->writer, 0, sizeof ctx->writer);
    }
#if !OD_RAW_STORE_CONTEXTS && OD_CAP_SLIDESHOW && OD_CAP_STORE_INVENTORY
    s_observed = observe_legacy;
#endif

    if (!allow_format && slot_payload_max == 0u) {
        goto cleanup;
    }
    if (!od_flash_nor_init(pins, &nor) || slot_payload_max == 0u) {
        goto cleanup;
    }

    if (!store_geometry(nor.size_bytes, slot_payload_max, header_size(ctx), &ctx->info)) {
        od_log_warn("imgstore: %u B payload does not fit %u B of flash",
                    (unsigned)slot_payload_max, (unsigned)nor.size_bytes);
        goto cleanup;
    }

    const od_imgstore_inspection_t inspected = inspect_legacy_superblock(identity_crc, &ctx->info, &slot_count_changed);
#if OD_IMGSTORE_PRESERVE_UNKNOWN_LAYOUT
    if (slot_count_changed || inspected == OD_IMGSTORE_INSPECT_UNSUPPORTED_VERSION ||
        inspected == OD_IMGSTORE_INSPECT_CORRUPT) {
        allow_format = false;
    }
#endif
    if (inspected != OD_IMGSTORE_INSPECT_COMPATIBLE) {
        if (!allow_format) {
            goto cleanup;
        }
        const bool fresh = inspected == OD_IMGSTORE_INSPECT_ERASED_PREFIX ||
                           inspected == OD_IMGSTORE_INSPECT_FOREIGN;
        if (!fresh && inspected != OD_IMGSTORE_INSPECT_CORRUPT &&
            inspected != OD_IMGSTORE_INSPECT_UNSUPPORTED_VERSION &&
            inspected != OD_IMGSTORE_INSPECT_MISMATCH) {
            goto cleanup;
        }
#if OD_IMGSTORE_GROUPS && OD_CAP_SLOT_HINTS
        if (!od_slot_hint_clear()) {
            goto cleanup;
        }
#endif
#if OD_CAP_SLIDESHOW
        od_slideshow_media_changed();
#endif
        /* Reformat rather than adopt. A superblock describing a different panel or a
         * different slot geometry cannot be reconciled with the slots behind it, and a
         * mismatched plane set rendered on this panel looks like a broken driver. */
        od_log_info("imgstore: formatting (%s)", fresh ? "no superblock" : "geometry changed");
        if (!format_layout(ctx, identity_crc)) {
            goto cleanup;
        }
    }

#if OD_IMGSTORE_GROUPS && OD_CAP_SLOT_HINTS
    ctx->hint_layout = identity_crc;
#endif
    ctx->info.mounted = true;
    od_log_info("imgstore: %u slots x %u B", (unsigned)ctx->info.slot_count,
                (unsigned)ctx->info.slot_stride);
#if OD_CAP_SLIDESHOW
    const uint8_t cursor = observe_legacy ? od_slideshow_cursor() : OD_SLIDESHOW_NONE;
    if (cursor != OD_SLIDESHOW_NONE) {
        od_imgstore_slot_t slot;
        (void)od_imgstore_slot(cursor, &slot);
    }
#endif

cleanup:
    if (!ctx->info.mounted && !allow_format) {
        memset(&ctx->info, 0, sizeof ctx->info);
        od_flash_nor_deinit();
    }
#if OD_CAP_SLIDESHOW
    if (!ctx->info.mounted && observe_legacy) {
        od_slideshow_media_changed();
    }
#endif
    return ctx->info.mounted;
}

bool od_imgstore_mount(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
                       uint32_t slot_payload_max)
{
    return mount_legacy(pins, identity_crc, slot_payload_max, true, true);
}

#if OD_STORE_REGISTRY
bool od_imgstore_mount_existing(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
                                uint32_t slot_payload_max, bool observe_legacy)
{
    return mount_legacy(pins, identity_crc, slot_payload_max, false, observe_legacy);
}

#if OD_CAP_STORE_INITIALIZE
bool od_imgstore_initialize(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
                            uint32_t slot_payload_max, const uint8_t mark[OD_STORE_MARK_SIZE])
{
    od_imgstore_ctx_t *ctx = &s_store;
    od_flash_nor_info_t nor;
    bool ok;

    if (ctx->info.mounted || ctx->writer.active || !transfer_idle()) {
        return false;
    }
#if OD_CAP_SLIDESHOW
    od_slideshow_media_changed();
#endif
    memset(&ctx->info, 0, sizeof ctx->info);
    ok = od_flash_nor_init(pins, &nor) &&
         store_geometry(nor.size_bytes, slot_payload_max, header_size(ctx), &ctx->info) &&
         initialize_layout(ctx, identity_crc, mark);
    memset(&ctx->info, 0, sizeof ctx->info);
    od_flash_nor_deinit();
    return ok && od_imgstore_mount_existing(pins, identity_crc, slot_payload_max, true);
}
#endif
#endif

void od_imgstore_unmount(void)
{
    od_imgstore_ctx_t *ctx = &s_store;
#if OD_IMGSTORE_GROUPS
    if (ctx->group.phase != OD_IMGSTORE_GROUP_IDLE) {
        return;
    }
#endif
#if OD_CAP_SLIDESHOW
    od_slideshow_media_changed();
#endif
    if (ctx->writer.active) {
        transfer_release();
        memset(&ctx->writer, 0, sizeof ctx->writer);
    }
    ctx->info.mounted = false;
    od_flash_nor_deinit();
}

const od_imgstore_info_t *od_imgstore_status(void) { return &s_store.info; }

#if OD_RAW_STORE_CONTEXTS
static od_imgstore_inspection_t inspect_device(const od_flash_nor_device_t *dev,
                                               uint32_t identity_crc, uint32_t slot_payload_max,
                                               bool write_once, od_imgstore_info_t *geometry)
{
    uint8_t sb[SB_PREFIX_SIZE];
    if (dev == NULL || !dev->info.present) {
        return OD_IMGSTORE_INSPECT_UNREADABLE;
    }
    const uint32_t header_bytes = write_once ? HDR_WRITE_ONCE_SIZE : HDR_REWRITE_SIZE;
    if (!store_geometry(dev->info.size_bytes, slot_payload_max, header_bytes, geometry)) {
        return OD_IMGSTORE_INSPECT_UNUSABLE_GEOMETRY;
    }
    return od_flash_nor_device_read(dev, 0u, od_mut_span_make(sb, sizeof sb))
         ? decode_superblock(sb, identity_crc, geometry) : OD_IMGSTORE_INSPECT_UNREADABLE;
}

od_imgstore_inspection_t od_imgstore_ctx_inspect(uint8_t route, uint32_t identity_crc,
                                                uint32_t slot_payload_max, bool write_once)
{
    od_imgstore_info_t geometry = {0};
    return inspect_device(od_imgstore_ctx_app_device(route), identity_crc, slot_payload_max,
                          write_once, &geometry);
}

bool od_imgstore_ctx_mount(od_imgstore_ctx_t *ctx, uint8_t route, uint32_t identity_crc,
                           uint32_t slot_payload_max, bool write_once)
{
    od_imgstore_info_t geometry = {0};
    if (ctx == NULL || ctx->info.mounted) {
        return false;
    }
    const od_flash_nor_device_t *dev = od_imgstore_ctx_app_device(route);
    if (inspect_device(dev, identity_crc, slot_payload_max, write_once, &geometry) !=
        OD_IMGSTORE_INSPECT_COMPATIBLE || od_imgstore_ctx_app_device(route) != dev) {
        return false;
    }
    ctx->device = dev;
    ctx->route = route;
    ctx->write_once = write_once;
#if OD_IMGSTORE_GROUPS && OD_CAP_SLOT_HINTS
    ctx->hint_layout = identity_crc;
    od_slot_hint_ctx_init(&ctx->hints, route);
#endif
    ctx->info = geometry;
    ctx->info.mounted = true;
    return true;
}

#if OD_CAP_STORE_INITIALIZE
bool od_imgstore_ctx_initialize(od_imgstore_ctx_t *ctx, uint8_t route, uint32_t identity_crc,
                                uint32_t slot_payload_max, bool write_once,
                                const uint8_t mark[OD_STORE_MARK_SIZE])
{
    const od_flash_nor_device_t *dev = od_imgstore_ctx_app_device(route);
    bool ok;

    if (ctx == NULL || ctx->info.mounted || dev == NULL || !dev->info.present) {
        return false;
    }
    memset(ctx, 0, sizeof *ctx);
    ctx->device = dev;
    ctx->route = route;
    ctx->write_once = write_once;
    ok = store_geometry(dev->info.size_bytes, slot_payload_max,
                        write_once ? HDR_WRITE_ONCE_SIZE : HDR_REWRITE_SIZE, &ctx->info) &&
         initialize_layout(ctx, identity_crc, mark);
    memset(ctx, 0, sizeof *ctx);
    return ok && od_imgstore_ctx_mount(ctx, route, identity_crc, slot_payload_max, write_once);
}
#endif

bool od_imgstore_ctx_unmount(od_imgstore_ctx_t *ctx)
{
    if (ctx == NULL || ctx->writer.active) {
        return false;
    }
#if OD_IMGSTORE_GROUPS
    if (ctx->group.phase != OD_IMGSTORE_GROUP_IDLE) {
        return false;
    }
#endif
    memset(ctx, 0, sizeof *ctx);
    return true;
}

const od_imgstore_info_t *od_imgstore_ctx_status(const od_imgstore_ctx_t *ctx) { return &ctx->info; }
#endif

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_storing(od_imgstore_ctx_t *ctx)
{
#if OD_IMGSTORE_GROUPS
    if (ctx->group.phase == OD_IMGSTORE_GROUP_WRITE || ctx->group.phase == OD_IMGSTORE_GROUP_VERIFY_WRITE ||
        ctx->group.phase == OD_IMGSTORE_GROUP_WRITE_READY) {
        return true;
    }
#endif
    return ctx->writer.active;
}

/* An ordinary slot header. `out` arrives zeroed. */
static void decode_ordinary(const uint8_t *h, uint32_t stride, bool write_once,
                            od_imgstore_slot_t *out)
{
    const uint32_t header_bytes = write_once ? HDR_WRITE_ONCE_SIZE : HDR_REWRITE_SIZE;

    if (get32(&h[0]) != HDR_MAGIC) {
        out->state = OD_SLOT_FREE;
        return;
    }
    out->state         = h[4];
    out->colour_scheme = h[5];
    out->pass_count    = h[6];
    out->width         = (uint16_t)(h[8] | (h[9] << 8));
    out->height        = (uint16_t)(h[10] | (h[11] << 8));
    out->payload_len   = get32(&h[12]);
    /* A torn program can land digest bits before the slot is marked VALID. */
    if (out->state == OD_SLOT_WRITING) {
        out->digest = UINT32_MAX;
    } else if (out->state != OD_SLOT_FREE) {
        out->digest = get32(&h[16]);
    }
    /* VALID vouches for the fields beside it only if they all landed. A length that does not
     * fit the slot would make od_imgstore_read() read into the neighbour. */
    if (out->state == OD_SLOT_VALID &&
        (out->payload_len == 0u || out->payload_len > stride - header_bytes
#if OD_RAW_STORE_CONTEXTS || OD_IMGSTORE_WRITE_ONCE_HEADER
         || (write_once &&
             get32(&h[HDR_CHECK_OFF]) != od_imgstore_crc32(0u, h, HDR_CHECK_OFF))
#endif
         )) {
        out->state = OD_SLOT_BAD;
    }
}

#if OD_IMGSTORE_GROUPS
OD_IMGSTORE_CTX_API bool od_imgstore_ctx_slot_inspect(od_imgstore_ctx_t *ctx, uint8_t index,
                                                      od_imgstore_slot_t *out,
                                                      od_imgstore_group_kind_t *kind_out,
                                                      od_imgstore_group_t *group)
#else
static bool read_slot(od_imgstore_ctx_t *ctx, uint8_t index, od_imgstore_slot_t *out)
#endif
{
    uint8_t h[HDR_MAX_SIZE];

#if OD_IMGSTORE_GROUPS
    if (ctx->group.phase != OD_IMGSTORE_GROUP_IDLE) {
        return false;
    }
#endif
    if (!ctx->info.mounted || index >= ctx->info.slot_count || out == NULL) {
        return false;
    }
    OD_SLIDE(header());
    if (!store_read(ctx, slot_addr(ctx, index), h, header_size(ctx))) {
        return false;
    }
    memset(out, 0, sizeof *out);
#if OD_IMGSTORE_GROUPS
    if (kind_out != NULL) {
        *kind_out = OD_IMGSTORE_GROUP_ORDINARY;
    }
    if (group_magic(get32(h))) {
        od_imgstore_group_t g;
        od_imgstore_group_kind_t kind;
#if OD_RAW_STORE_CONTEXTS
        if (!legacy_store(ctx)) {
            kind = od_imgstore_ctx_group_inspect(ctx, index, &g);
            if (kind == OD_IMGSTORE_GROUP_ORDINARY) {
                return false;
            }
        } else
#endif
        {
            kind = group_classify(ctx, index, h, &g);
        }

        if (kind == OD_IMGSTORE_GROUP_IO) {
            return false;
        }
        if (kind_out != NULL) {
            *kind_out = kind;
        }
        if (group != NULL && (kind == OD_IMGSTORE_GROUP_HEAD || kind == OD_IMGSTORE_GROUP_MEMBER)) {
            *group = g;
        }
        if (kind == OD_IMGSTORE_GROUP_MEMBER) {
            out->state = OD_FLASH_SLOT_MEMBER;
        } else if (kind == OD_IMGSTORE_GROUP_ORPHAN) {
            out->state = OD_SLOT_WRITING;
            out->digest = UINT32_MAX;
        } else {
            /* The ordinary slot API has no mode qualification or verified draw lease. */
            out->state = OD_SLOT_BAD;
            if (kind == OD_IMGSTORE_GROUP_HEAD) {
                out->colour_scheme = g.scheme;
                out->width = g.width;
                out->height = g.height;
                out->pass_count = g.passes;
                out->payload_len = g.frame_bytes * g.passes;
                out->digest = g.digest;
            }
        }
        return true;
    }
#endif
    decode_ordinary(h, ctx->info.slot_stride, write_once_header(ctx), out);
    return true;
}

#if OD_IMGSTORE_DECODE
_Static_assert(OD_IMGSTORE_PREFIX_SIZE == SB_PREFIX_SIZE, "superblock prefix");
_Static_assert(OD_IMGSTORE_SLOT_HEADER_SIZE <= HDR_MAX_SIZE, "slot header decode");
#if OD_IMGSTORE_WRITE_ONCE_HEADER
_Static_assert(OD_IMGSTORE_SLOT_HEADER_SIZE == HDR_CHECK_OFF + 4u, "slot header decode");
#endif

od_imgstore_inspection_t od_imgstore_decode_prefix(od_span_t prefix, uint32_t capacity,
                                                   uint32_t identity_crc,
                                                   uint32_t slot_payload_max,
                                                   od_imgstore_info_t *geometry)
{
    if (geometry == NULL || !od_span_valid(prefix) || prefix.n != SB_PREFIX_SIZE) {
        return OD_IMGSTORE_INSPECT_UNREADABLE;
    }
    memset(geometry, 0, sizeof *geometry);
    if (!store_geometry(capacity, slot_payload_max, header_size(&s_store), geometry)) {
        return OD_IMGSTORE_INSPECT_UNUSABLE_GEOMETRY;
    }
    return decode_superblock(prefix.p, identity_crc, geometry);
}

#if OD_CAP_STORE_INITIALIZE
bool od_imgstore_encode_prefix(uint32_t capacity, uint32_t identity_crc, uint32_t slot_payload_max,
                               uint8_t prefix[SB_PREFIX_SIZE],
                               od_imgstore_info_t *geometry)
{
    if (prefix == NULL || geometry == NULL) {
        return false;
    }
    memset(geometry, 0, sizeof *geometry);
    if (!store_geometry(capacity, slot_payload_max, header_size(&s_store), geometry)) {
        return false;
    }
    encode_superblock(prefix, geometry, identity_crc);
    return true;
}
#endif

uint32_t od_imgstore_slot_address(const od_imgstore_info_t *geometry, uint8_t index)
{
    return SB_SECTORS * OD_NOR_SECTOR_SIZE + (uint32_t)index * geometry->slot_stride;
}

bool od_imgstore_decode_slot(const od_imgstore_info_t *geometry, od_span_t header,
                             od_imgstore_slot_t *out)
{
    if (geometry == NULL || out == NULL || !od_span_valid(header) ||
        header.n != OD_IMGSTORE_SLOT_HEADER_SIZE || geometry->slot_stride <= header_size(&s_store)) {
        return false;
    }
    memset(out, 0, sizeof *out);
    decode_ordinary(header.p, geometry->slot_stride, write_once_header(&s_store), out);
    return true;
}
#endif

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_slot(od_imgstore_ctx_t *ctx, uint8_t index,
                                              od_imgstore_slot_t *out)
{
#if OD_IMGSTORE_GROUPS
    if (ctx->group.phase != OD_IMGSTORE_GROUP_IDLE) {
        return false;
    }
#if OD_CAP_SLIDESHOW && OD_CAP_GROUP_SELECTION
    od_imgstore_group_kind_t kind;
    od_imgstore_group_t group;
    const bool ok = od_imgstore_ctx_slot_inspect(ctx, index, out, &kind, &group);
    if (legacy_store(ctx) && ok && kind == OD_IMGSTORE_GROUP_HEAD) {
        const od_slideshow_identity_t identity = {
            .digest = group.digest, .fingerprint = group.key, .role = OD_SLIDESHOW_ROLE_HEAD,
        };
        od_slideshow_observe_identity(index, &identity);
        return true;
    }
#else
    const bool ok = od_imgstore_ctx_slot_inspect(ctx, index, out, NULL, NULL);
#endif
#else
    const bool ok = read_slot(ctx, index, out);
#endif
#if OD_CAP_SLIDESHOW
    if (legacy_store(ctx)) {
        od_slideshow_observe_slot(index, ok ? out : NULL);
    }
#endif
    return ok;
}

#if OD_CAP_SLIDESHOW
OD_IMGSTORE_CTX_API uint8_t od_imgstore_ctx_playable(od_imgstore_ctx_t *ctx, od_mut_span_t mask)
{
    const uint8_t count = ctx->info.slot_count;
#if OD_IMGSTORE_GROUPS
    if (ctx->group.phase != OD_IMGSTORE_GROUP_IDLE) {
        return 0u;
    }
#endif
    if (!ctx->info.mounted || ctx->writer.active || !od_mut_span_valid(mask) ||
        mask.n < OD_SHUFFLE_BYTES(count)) {
        return 0u;
    }
    memset(mask.p, 0, OD_SHUFFLE_BYTES(count));
    for (uint8_t i = 0; i < count; ++i) {
        od_imgstore_slot_t slot;
        if (od_imgstore_ctx_slot(ctx, i, &slot) && slot.state == OD_SLOT_VALID) {
            mask.p[i >> 3] |= (uint8_t)(1u << (i & 7u));
        }
    }
    return count;
}
#endif

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_erase(od_imgstore_ctx_t *ctx, uint8_t index)
{
    if (!ctx->info.mounted || index >= ctx->info.slot_count || ctx->writer.active ||
        !transfer_idle()) {
        return false;
    }
#if OD_IMGSTORE_GROUPS
    const od_imgstore_group_kind_t kind = od_imgstore_ctx_group_inspect(ctx, index, NULL);
    if (kind == OD_IMGSTORE_GROUP_IO || kind == OD_IMGSTORE_GROUP_MEMBER) {
        return false;
    }
    if (kind != OD_IMGSTORE_GROUP_ORDINARY) {
        return group_erase_one(ctx, index);
    }
#if OD_CAP_SLOT_HINTS
    if (!group_invalidate_ordinary(ctx, index)) {
        return false;
    }
#endif
#endif
#if OD_CAP_SLIDESHOW
    if (legacy_store(ctx)) {
        od_slideshow_slot_changed(index);
    }
#endif
    return erase_range(ctx, slot_addr(ctx, index), ctx->info.slot_stride);
}

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_erase_all(od_imgstore_ctx_t *ctx)
{
    if (!ctx->info.mounted || ctx->writer.active || !transfer_idle()) {
        return false;
    }
#if OD_IMGSTORE_GROUPS
    return group_erase_all(ctx);
#else
    for (uint8_t i = 0; i < ctx->info.slot_count; i++) {
        if (!erase_range(ctx, slot_addr(ctx, i), OD_NOR_SECTOR_SIZE)) {
            return false;
        }
    }
    return true;
#endif
}

bool od_imgstore_erase_part(const od_hal_spi_pins_t *pins)
{
    od_imgstore_ctx_t *ctx = &s_store;
    od_flash_nor_info_t nor;
    const uint32_t start = SB_SECTORS * OD_NOR_SECTOR_SIZE;
    bool ok = false;

#if OD_IMGSTORE_GROUPS
    if (ctx->group.phase != OD_IMGSTORE_GROUP_IDLE) {
        return false;
    }
#endif
    if (ctx->writer.active || !transfer_idle()) {
        return false;
    }
    ctx->info.mounted = false;
    if (!od_flash_nor_init(pins, &nor)) {
        goto cleanup;
    }
#if OD_IMGSTORE_GROUPS && OD_CAP_SLOT_HINTS
    const bool hints_ok = od_slot_hint_clear();
    od_slot_hint_bind(NULL, 0u);
    ok = erase_range(ctx, start, nor.size_bytes - start) && hints_ok;
#else
    ok = erase_range(ctx, start, nor.size_bytes - start);
#endif

cleanup:
    od_flash_nor_deinit();
    return ok;
}

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_begin(od_imgstore_ctx_t *ctx, uint8_t index, uint16_t w,
                                               uint16_t h, uint8_t scheme, uint8_t passes,
                                               uint32_t payload_len)
{
    bool ok = false;

    if (!ctx->info.mounted || index >= ctx->info.slot_count || ctx->writer.active || !transfer_idle() ||
        payload_len == 0u || payload_len > ctx->info.slot_stride - header_size(ctx)) {
        return false;
    }
#if OD_IMGSTORE_GROUPS
    if (!od_imgstore_ctx_group_allows_ordinary(ctx, index)) {
        return false;
    }
#if OD_CAP_SLOT_HINTS
    if (!group_invalidate_ordinary(ctx, index)) {
        return false;
    }
#endif
#endif
    if (!transfer_claim()) {
        return false;
    }
#if OD_CAP_SLIDESHOW
    if (legacy_store(ctx)) {
        od_slideshow_slot_changed(index);
    }
#endif
    if (!erase_range(ctx, slot_addr(ctx, index), ctx->info.slot_stride)) {
        goto cleanup;
    }

#if OD_RAW_STORE_CONTEXTS || OD_IMGSTORE_WRITE_ONCE_HEADER
#if OD_RAW_STORE_CONTEXTS
    if (write_once_header(ctx))
#endif
    {
        ctx->writer.payload_len = payload_len;
        ctx->writer.w = w;
        ctx->writer.h = h;
        ctx->writer.scheme = scheme;
        ctx->writer.passes = passes;
    }
#endif
#if OD_RAW_STORE_CONTEXTS || !OD_IMGSTORE_WRITE_ONCE_HEADER
#if OD_RAW_STORE_CONTEXTS
    else
#endif
    {
        uint8_t hdr[HDR_REWRITE_SIZE];
        memset(hdr, 0, sizeof hdr);
        put32(&hdr[0], HDR_MAGIC);
        hdr[4] = OD_SLOT_WRITING;      /* flipped to VALID only after the payload is down */
        hdr[5] = scheme;
        hdr[6] = passes;
        hdr[8] = (uint8_t)w; hdr[9] = (uint8_t)(w >> 8);
        hdr[10] = (uint8_t)h; hdr[11] = (uint8_t)(h >> 8);
        put32(&hdr[12], payload_len);
        /* Digest left ERASED (0xFF), not zeroed. Zeroing it would make the real CRC
         * unreachable: programming can only clear bits, and 0 AND anything is 0. */
        hdr[16] = 0xFFu; hdr[17] = 0xFFu; hdr[18] = 0xFFu; hdr[19] = 0xFFu;

        if (!store_program(ctx, slot_addr(ctx, index), hdr, sizeof hdr)) {
            goto cleanup;
        }
    }
#endif

    ctx->writer.active = true;
    ctx->writer.index = index;
    ctx->writer.addr = slot_addr(ctx, index) + header_size(ctx);
    ctx->writer.remaining = payload_len;
    ctx->writer.crc = 0u;
    ok = true;

cleanup:
    if (!ok) {
        transfer_release();
    }
    return ok;
}

OD_IMGSTORE_CTX_API void od_imgstore_ctx_abort(od_imgstore_ctx_t *ctx);

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_write(od_imgstore_ctx_t *ctx, od_span_t data)
{
    if (!ctx->writer.active || !od_span_valid(data) || data.n == 0u || data.n > ctx->writer.remaining) {
        return false;
    }
    uint32_t off = 0u;

    while (off < data.n) {
        /* Split at the page boundary. A program that crosses one wraps within the page and
         * silently destroys the bytes already written, reporting success. */
        uint32_t room = OD_NOR_PAGE_SIZE - (ctx->writer.addr % OD_NOR_PAGE_SIZE);
        uint32_t chunk = (uint32_t)data.n - off;
        if (chunk > room) {
            chunk = room;
        }
        if (!store_program(ctx, ctx->writer.addr, data.p + off, chunk)) {
#if OD_RAW_STORE_CONTEXTS
            if (!legacy_store(ctx)) {
                od_imgstore_ctx_abort(ctx);
            }
#endif
            return false;
        }
        ctx->writer.crc = od_imgstore_crc32(ctx->writer.crc, data.p + off, chunk);
        ctx->writer.addr += chunk;
        off += chunk;
    }
    ctx->writer.remaining -= (uint32_t)data.n;
    return true;
}

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_finish(od_imgstore_ctx_t *ctx, uint32_t *digest_out)
{
    uint8_t hdr[HDR_MAX_SIZE];

    if (!ctx->writer.active) {
        return false;
    }
    /* Short payloads stay WRITING, which mount reads as free. Declaring a length and then
     * sending less is a failed transfer, not a smaller image. */
    if (ctx->writer.remaining != 0u) {
        od_log_warn("imgstore: %u bytes short, slot left invalid", (unsigned)ctx->writer.remaining);
        od_imgstore_ctx_abort(ctx);
        return false;
    }
    /* 0xFF EVERYWHERE EXCEPT THE FIELDS BEING PROGRAMMED. A page program ANDs with what is
     * already there, so 0xFF leaves a byte untouched -- that is what makes this a partial
     * update of a page that already holds the geometry, without an erase. Reading the header
     * back and rewriting it whole would work too, but only by accident: it would re-AND every
     * byte with itself and mask a field that was not actually reachable. */
    const uint32_t addr = slot_addr(ctx, ctx->writer.index);
    const uint32_t header_bytes = header_size(ctx);
    bool ok;
    memset(hdr, 0xFF, header_bytes);
#if OD_RAW_STORE_CONTEXTS || OD_IMGSTORE_WRITE_ONCE_HEADER
#if OD_RAW_STORE_CONTEXTS
    if (write_once_header(ctx))
#endif
    {
        put32(&hdr[0], HDR_MAGIC);
        hdr[5] = ctx->writer.scheme;
        hdr[6] = ctx->writer.passes;
        hdr[7] = 0u;
        hdr[8] = (uint8_t)ctx->writer.w; hdr[9] = (uint8_t)(ctx->writer.w >> 8);
        hdr[10] = (uint8_t)ctx->writer.h; hdr[11] = (uint8_t)(ctx->writer.h >> 8);
        put32(&hdr[12], ctx->writer.payload_len);
        hdr[4] = OD_SLOT_VALID;
        put32(&hdr[16], ctx->writer.crc);
        put32(&hdr[HDR_CHECK_OFF], od_imgstore_crc32(0u, hdr, HDR_CHECK_OFF));
        ok = store_program(ctx, addr, hdr, header_bytes);
    }
#endif
#if OD_RAW_STORE_CONTEXTS || !OD_IMGSTORE_WRITE_ONCE_HEADER
#if OD_RAW_STORE_CONTEXTS
    else
#endif
    {
        /* Digest first, then the state byte in a program of its own: VALID must not land before
         * the digest it vouches for, and a page program's bytes are not ordered. */
        put32(&hdr[16], ctx->writer.crc);      /* 0xFFFFFFFF -> crc, bits cleared only */
        ok = store_program(ctx, addr, hdr, header_bytes);
        memset(&hdr[16], 0xFF, 4u);
        hdr[4] = OD_SLOT_VALID;        /* 0xFE -> 0xFC, bits cleared only */
        ok = ok && store_program(ctx, addr, hdr, header_bytes);
    }
#endif
    if (ok && digest_out != NULL) {
        *digest_out = ctx->writer.crc;
    }
    od_imgstore_ctx_abort(ctx);
    return ok;
}

OD_IMGSTORE_CTX_API void od_imgstore_ctx_abort(od_imgstore_ctx_t *ctx)
{
    if (ctx->writer.active) {
        /* Left as WRITING deliberately. Erasing here would take hundreds of milliseconds on a
         * path that may be unwinding from a transport failure; mount treats WRITING as free
         * and reclaims it lazily. */
        memset(&ctx->writer, 0, sizeof ctx->writer);
        transfer_release();
    }
}

#if OD_RAW_STORE_CONTEXTS
bool od_imgstore_ctx_written_crc(od_imgstore_ctx_t *ctx, uint32_t *crc_out)
{
    uint8_t buf[64];
    uint32_t crc = 0u;

    if (!ctx->writer.active) {
        return false;
    }
    for (uint32_t addr = slot_addr(ctx, ctx->writer.index) + header_size(ctx);
         addr < ctx->writer.addr; addr += sizeof buf) {
        const uint32_t n = ctx->writer.addr - addr < sizeof buf ? ctx->writer.addr - addr
                                                                : (uint32_t)sizeof buf;
        if (!store_read(ctx, addr, buf, n)) {
            return false;
        }
        crc = od_imgstore_crc32(crc, buf, n);
    }
    *crc_out = crc;
    return true;
}

bool od_imgstore_written_crc(uint32_t *crc_out)
{
    return od_imgstore_ctx_written_crc(&s_store, crc_out);
}

bool od_imgstore_written_matches(void)
{
    uint32_t held;

    return s_store.writer.active && s_store.writer.remaining == 0u &&
           od_imgstore_written_crc(&held) && held == s_store.writer.crc;
}
#endif

OD_IMGSTORE_CTX_API bool od_imgstore_ctx_read(od_imgstore_ctx_t *ctx, uint8_t index, uint32_t offset,
                                              od_mut_span_t dst)
{
    od_imgstore_slot_t slot;

    if (!od_imgstore_ctx_slot(ctx, index, &slot) || slot.state != OD_SLOT_VALID) {
        return false;
    }
    if (offset > slot.payload_len || dst.n > slot.payload_len - offset) {
        return false;
    }
    const bool ok = store_read(ctx, slot_addr(ctx, index) + header_size(ctx) + offset, dst.p, (uint32_t)dst.n);
#if OD_CAP_SLIDESHOW
    if (legacy_store(ctx) && !ok && dst.p != NULL && dst.n != 0u) {
        od_slideshow_observe_slot(index, NULL);
    }
#endif
    return ok;
}

#if OD_IMGSTORE_GROUPS
od_imgstore_group_kind_t od_imgstore_group_inspect(uint8_t index, od_imgstore_group_t *out)
{
    return od_imgstore_ctx_group_inspect(&s_store, index, out);
}

#if OD_CAP_SLOT_HINTS
od_imgstore_group_kind_t od_imgstore_group_inspect_playable(uint8_t index, bool host_recheck,
                                                            od_imgstore_group_t *out)
{
    return od_imgstore_ctx_group_inspect_playable(&s_store, index, host_recheck, out);
}
#endif

bool od_imgstore_group_allows_ordinary(uint8_t index)
{
    return od_imgstore_ctx_group_allows_ordinary(&s_store, index);
}

od_imgstore_group_dest_t od_imgstore_group_destination(uint8_t head, uint8_t passes)
{
    return od_imgstore_ctx_group_destination(&s_store, head, passes);
}

uint32_t od_imgstore_group_frame_capacity(void)
{
    return od_imgstore_ctx_group_frame_capacity(&s_store);
}

bool od_imgstore_group_can_begin(const od_imgstore_group_t *desc)
{
    return od_imgstore_ctx_group_can_begin(&s_store, desc);
}

bool od_imgstore_group_begin(const od_imgstore_group_t *desc, uint32_t *lease)
{
    return od_imgstore_ctx_group_begin(&s_store, desc, lease);
}

bool od_imgstore_group_write(uint32_t lease, od_span_t bytes)
{
    return od_imgstore_ctx_group_write(&s_store, lease, bytes);
}

bool od_imgstore_group_verify_begin(uint32_t lease)
{
    return od_imgstore_ctx_group_verify_begin(&s_store, lease);
}

bool od_imgstore_group_replay_begin(const od_imgstore_group_t *expected, uint32_t *lease)
{
    return od_imgstore_ctx_group_replay_begin(&s_store, expected, lease);
}

od_imgstore_group_step_t od_imgstore_group_next(uint32_t lease, od_mut_span_t scratch,
                                                od_imgstore_group_chunk_t *out)
{
    return od_imgstore_ctx_group_next(&s_store, lease, scratch, out);
}

bool od_imgstore_group_accept(uint32_t lease, bool pixels_ok)
{
    return od_imgstore_ctx_group_accept(&s_store, lease, pixels_ok);
}

#if OD_CAP_SLOT_HINTS
bool od_imgstore_group_accept_checked(uint32_t lease, uint32_t invalid_offset, uint8_t code)
{
    return od_imgstore_ctx_group_accept_checked(&s_store, lease, invalid_offset, code);
}
#endif

bool od_imgstore_group_replay_start(uint32_t lease)
{
    return od_imgstore_ctx_group_replay_start(&s_store, lease);
}

void od_imgstore_group_abort(uint32_t lease)
{
    od_imgstore_ctx_group_abort(&s_store, lease);
}

od_imgstore_group_result_t od_imgstore_group_finish(uint32_t lease, od_mut_span_t scratch)
{
    return od_imgstore_ctx_group_finish(&s_store, lease, scratch);
}

bool od_imgstore_slot_inspect(uint8_t index, od_imgstore_slot_t *out, od_imgstore_group_kind_t *kind,
                              od_imgstore_group_t *group)
{
    return od_imgstore_ctx_slot_inspect(&s_store, index, out, kind, group);
}
#endif

bool od_imgstore_storing(void)
{
    return od_imgstore_ctx_storing(&s_store);
}

bool od_imgstore_slot(uint8_t index, od_imgstore_slot_t *out)
{
    return od_imgstore_ctx_slot(&s_store, index, out);
}

#if OD_CAP_SLIDESHOW
uint8_t od_imgstore_playable(od_mut_span_t mask)
{
    return od_imgstore_ctx_playable(&s_store, mask);
}

#endif

bool od_imgstore_erase(uint8_t index)
{
    return od_imgstore_ctx_erase(&s_store, index);
}

bool od_imgstore_erase_all(void)
{
    return od_imgstore_ctx_erase_all(&s_store);
}

bool od_imgstore_begin(uint8_t index, uint16_t w, uint16_t h, uint8_t scheme, uint8_t passes,
                       uint32_t payload_len)
{
    return od_imgstore_ctx_begin(&s_store, index, w, h, scheme, passes, payload_len);
}

bool od_imgstore_write(const uint8_t *data, uint32_t len)
{
    return od_imgstore_ctx_write(&s_store, od_span_make(data, len));
}

bool od_imgstore_finish(uint32_t *digest_out)
{
    return od_imgstore_ctx_finish(&s_store, digest_out);
}

void od_imgstore_abort(void)
{
    od_imgstore_ctx_abort(&s_store);
}

bool od_imgstore_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len)
{
    return od_imgstore_ctx_read(&s_store, index, offset, od_mut_span_make(dst, len));
}
