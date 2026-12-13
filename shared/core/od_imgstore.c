/* od_imgstore.c -- see od_imgstore.h. */
#include "od_imgstore.h"

#include <string.h>

#include "od_config_store.h"
#include "od_flash_nor.h"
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

_Static_assert(OD_STORE_SLOT_MAX >= 1u && OD_STORE_SLOT_MAX <= OD_FLASH_SLOT_COUNT_MAX,
               "Image store slot cap must fit the protocol slot range");

#define HDR_MAGIC  0x4C53444Fu      /* "ODSL" */
/* OD_IMGSTORE_WRITE_ONCE_HEADER: for parts that corrupt a byte range programmed twice, measured
 * on the XIAO module's Puya P25Q16H. The header owns its page and is programmed once, complete, at
 * finish, so an unfinished slot has no magic and reads as free. */
#ifndef OD_IMGSTORE_WRITE_ONCE_HEADER
#define OD_IMGSTORE_WRITE_ONCE_HEADER 0
#endif
#if OD_IMGSTORE_WRITE_ONCE_HEADER
#define HDR_SIZE   256u
/* CRC-32 of header bytes [0, 20), written in the same single program as everything else. The
 * header lands all at once or not at all only if the part says so; this is how a torn program
 * that left magic and VALID down but not the length or digest reads as BAD instead. */
#define HDR_CHECK_OFF 20u
#else
#define HDR_SIZE   32u              /* fits one page, so VALID is a single-page rewrite */
#endif

#define ERASE_TIMEOUT_MS  400u
#define PROGRAM_TIMEOUT_MS 20u

static od_imgstore_info_t s_info;

/* In-flight write. No payload buffer -- see the header. */
static struct {
    bool     active;
    uint8_t  index;
    uint32_t addr;        /* next flash address to program */
    uint32_t remaining;
    uint32_t crc;
#if OD_IMGSTORE_WRITE_ONCE_HEADER
    uint32_t payload_len;
    uint16_t w, h;
    uint8_t scheme, passes;
#endif
} s_w;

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

static uint32_t slot_addr(uint8_t i)
{
    return (SB_SECTORS * OD_NOR_SECTOR_SIZE) + ((uint32_t)i * s_info.slot_stride);
}

static bool erase_range(uint32_t addr, uint32_t bytes)
{
    for (uint32_t o = 0; o < bytes; o += OD_NOR_SECTOR_SIZE) {
        if (!od_flash_nor_erase_sector_sync(addr + o, ERASE_TIMEOUT_MS)) {
            return false;
        }
    }
    return true;
}

#if OD_IMGSTORE_GROUPS
#define GROUP_MAGIC 0x314D444Fu  /* "ODM1" */
#define GROUP_HEADER_SIZE 32u

_Static_assert(GROUP_HEADER_SIZE <= HDR_SIZE && HDR_SIZE <= OD_NOR_PAGE_SIZE,
               "Group header must fit the slot header reservation");

typedef enum {
    GROUP_IDLE = 0,
    GROUP_LOCKED,
    GROUP_WRITE,
    GROUP_VERIFY_WRITE,
    GROUP_WRITE_READY,
    GROUP_VERIFY_REPLAY,
#if OD_CAP_SLOT_HINTS
    GROUP_CONFIRM_REPLAY,
#endif
    GROUP_REPLAY_READY,
    GROUP_REPLAY,
} group_phase_t;

static struct {
    od_raw_media_t media;
    od_imgstore_group_t desc;
    group_phase_t phase;
    uint32_t lease;
    uint32_t offset;
    uint32_t crc;
    od_span_t pending;
    uint32_t checkpoints[OD_IMGSTORE_GROUP_MAX_PASSES];
    bool pixels_ok;
#if OD_CAP_SLOT_HINTS
    uint32_t config_generation;
    uint32_t invalid_offset;
    uint32_t failed_crc;
    uint32_t failed_offset;
    uint8_t invalid_code;
    uint8_t failed_code;
    bool failed_pixels_ok;
#endif
} s_group;

static uint32_t s_group_lease;

#if OD_CAP_SLOT_HINTS
static uint32_t s_hint_layout;

static void group_bind_hints(const od_raw_media_t *media)
{
    od_slot_hint_identity_t identity = {
        .start = media->start, .length = media->length,
        .medium = media->medium, .config_crc = s_hint_layout,
    };

    if (media->proof != OD_RAW_MEDIA_IDENTIFIED) {
        return;
    }
#if OD_SLOT_HINT_PERSIST
    if (!od_slot_hint_app_config_fingerprint(s_group.config_generation, &identity.config_crc) ||
        !od_slot_hint_app_owner_id(identity.owner)) {
        od_slot_hint_bind(NULL, s_group.config_generation);
        return;
    }
#endif
    _Static_assert(OD_SLOT_HINT_ID_SIZE == OD_RAW_ID_SIZE, "hint identity size");
    memcpy(identity.board, media->board, sizeof identity.board);
    memcpy(identity.serial, media->serial, sizeof identity.serial);
    od_slot_hint_bind(&identity, s_group.config_generation);
}

/* A mutation may damage a continuation whose head is outside the range. */
static bool group_invalidate_slots(uint8_t first, uint8_t count)
{
    const uint8_t preceding = first < OD_IMGSTORE_GROUP_MAX_PASSES - 1u ?
                              first : OD_IMGSTORE_GROUP_MAX_PASSES - 1u;
    return od_slot_hint_invalidate((uint8_t)(first - preceding), (uint8_t)(count + preceding));
}
#endif

static void group_release(void)
{
    memset(&s_group, 0, sizeof s_group);
    od_raw_app_release();
}

static bool group_owned(uint32_t lease)
{
    return lease != 0u && lease == s_group.lease && s_group.phase != GROUP_IDLE;
}

static bool group_acquire(bool explicit_erase)
{
    if (!s_info.mounted || s_w.active || s_group.phase != GROUP_IDLE || !od_raw_app_acquire()) {
        return false;
    }
    s_group.phase = GROUP_LOCKED;
    s_group.media = od_raw_app_probe();
    const od_raw_media_t *m = &s_group.media;

    if (m->continuity == 0u || m->medium == 0u || m->length != s_info.capacity ||
        m->start > m->capacity || m->length > m->capacity - m->start ||
        m->start % OD_NOR_SECTOR_SIZE != 0u ||
        (m->proof != OD_RAW_MEDIA_IDENTIFIED &&
         !(explicit_erase && m->fixed && m->proof == OD_RAW_MEDIA_ORDINARY_ONLY))) {
        group_release();
        return false;
    }
    if (++s_group_lease == 0u) {
        ++s_group_lease;
    }
    s_group.lease = s_group_lease;
#if OD_CAP_SLOT_HINTS
    s_group.config_generation = od_config_store_generation();
    if ((s_group.config_generation & 1u) != 0u) {
        group_release();
        return false;
    }
    group_bind_hints(m);
#endif
    return true;
}

#if OD_CAP_SLOT_HINTS
static bool group_invalidate_ordinary(uint8_t index)
{
    if (!group_acquire(false)) {
        return od_slot_hint_clear();
    }
    const bool ok = group_invalidate_slots(index, 1u);
    group_release();
    return ok;
}
#endif

static bool group_media_current(void)
{
    od_raw_app_service();
    const od_raw_media_t current = od_raw_app_probe();
    const od_raw_media_t *bound = &s_group.media;

    return s_info.mounted &&
#if OD_CAP_SLOT_HINTS
           s_group.config_generation == od_config_store_generation() &&
#endif
           current.proof == bound->proof && current.medium == bound->medium &&
           current.continuity == bound->continuity && current.fixed == bound->fixed &&
           current.start == bound->start && current.length == bound->length &&
           current.capacity == bound->capacity &&
           memcmp(current.board, bound->board, sizeof current.board) == 0 &&
           memcmp(current.serial, bound->serial, sizeof current.serial) == 0;
}

static bool group_slot_range(uint8_t index)
{
    const uint32_t first = SB_SECTORS * OD_NOR_SECTOR_SIZE;

    return s_info.mounted && index < s_info.slot_count && s_info.capacity > first &&
           s_info.slot_stride >= OD_NOR_SECTOR_SIZE &&
           s_info.slot_stride % OD_NOR_SECTOR_SIZE == 0u &&
           index < (s_info.capacity - first) / s_info.slot_stride;
}

static bool group_valid(const od_imgstore_group_t *g)
{
    return g != NULL && g->passes >= 2u && g->passes <= OD_IMGSTORE_GROUP_MAX_PASSES &&
           group_slot_range(g->head) && g->passes <= s_info.slot_count - g->head &&
           group_slot_range((uint8_t)(g->head + g->passes - 1u)) &&
           g->width != 0u && g->height != 0u && g->frame_bytes != 0u &&
           g->frame_bytes <= s_info.slot_stride - HDR_SIZE &&
           g->frame_bytes <= UINT32_MAX / g->passes;
}

static bool group_same(const od_imgstore_group_t *a, const od_imgstore_group_t *b)
{
    return a->head == b->head && a->passes == b->passes && a->mode == b->mode &&
           a->scheme == b->scheme && a->width == b->width && a->height == b->height &&
           a->frame_bytes == b->frame_bytes && a->digest == b->digest && a->key == b->key;
}

static bool group_read_at(uint32_t address, od_mut_span_t out)
{
    if (!od_mut_span_valid(out) || out.n == 0u || address > s_info.capacity ||
        out.n > s_info.capacity - address) {
        return false;
    }
    if (s_group.phase == GROUP_IDLE) {
        return od_flash_nor_read(address, out.p, (uint32_t)out.n);
    }
    return group_media_current() && od_raw_app_read(s_group.media.start + address, out);
}

static bool group_header(uint8_t index, uint8_t out[HDR_SIZE])
{
    return group_slot_range(index) &&
           group_read_at(slot_addr(index), od_mut_span_make(out, HDR_SIZE));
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

static bool group_decode(uint8_t index, const uint8_t h[HDR_SIZE], od_imgstore_group_t *out)
{
    const od_imgstore_group_t g = {
        .head = h[24], .passes = h[6], .mode = h[25], .scheme = h[5],
        .width = (uint16_t)(h[8] | (h[9] << 8)),
        .height = (uint16_t)(h[10] | (h[11] << 8)),
        .frame_bytes = get32(h + 12), .digest = get32(h + 16), .key = get32(h + 20),
    };

    if (get32(h) != GROUP_MAGIC || h[4] != OD_SLOT_VALID || h[26] != 0u || h[27] != 0u ||
        get32(h + 28) != od_imgstore_crc32(0u, h, 28u) ||
        !group_all_erased(od_span_make(h + GROUP_HEADER_SIZE, HDR_SIZE - GROUP_HEADER_SIZE)) ||
        !group_valid(&g) || h[7] >= g.passes || index != g.head + h[7]) {
        return false;
    }
    *out = g;
    return true;
}

static od_imgstore_group_kind_t group_classify(uint8_t index, const uint8_t h[HDR_SIZE],
                                                od_imgstore_group_t *out)
{
    od_imgstore_group_t g;

    if (!group_magic(get32(h))) {
        return OD_IMGSTORE_GROUP_ORDINARY;
    }
    if (!group_decode(index, h, &g)) {
        return OD_IMGSTORE_GROUP_BAD;
    }
    for (uint8_t j = 0; j < g.passes; ++j) {
        const uint8_t member = (uint8_t)(g.head + j);
        uint8_t other_header[HDR_SIZE];
        od_imgstore_group_t other;

        if (member == index) {
            continue;
        }
        if (!group_header(member, other_header)) {
            return OD_IMGSTORE_GROUP_IO;
        }
        if (!group_decode(member, other_header, &other) || !group_same(&g, &other)) {
            return index == g.head ? OD_IMGSTORE_GROUP_BAD : OD_IMGSTORE_GROUP_ORPHAN;
        }
    }
    if (out != NULL) {
        *out = g;
    }
    return index == g.head ? OD_IMGSTORE_GROUP_HEAD : OD_IMGSTORE_GROUP_MEMBER;
}

static od_imgstore_group_kind_t group_inspect(uint8_t index, od_imgstore_group_t *out)
{
    uint8_t h[HDR_SIZE];

    return group_header(index, h) ? group_classify(index, h, out) : OD_IMGSTORE_GROUP_IO;
}

od_imgstore_group_kind_t od_imgstore_group_inspect(uint8_t index, od_imgstore_group_t *out)
{
    return s_group.phase == GROUP_IDLE && !s_w.active ? group_inspect(index, out)
                                                       : OD_IMGSTORE_GROUP_IO;
}

#if OD_CAP_SLOT_HINTS
od_imgstore_group_kind_t od_imgstore_group_inspect_playable(uint8_t index, bool host_recheck,
                                                           od_imgstore_group_t *out)
{
    od_imgstore_group_t desc;
    if (!group_acquire(true)) {
        return OD_IMGSTORE_GROUP_IO;
    }
    od_imgstore_group_kind_t kind = group_inspect(index, &desc);
    if (!group_media_current()) {
        kind = OD_IMGSTORE_GROUP_IO;
    } else if (kind == OD_IMGSTORE_GROUP_HEAD || kind == OD_IMGSTORE_GROUP_MEMBER) {
        if (out != NULL) {
            *out = desc;
        }
        if (kind == OD_IMGSTORE_GROUP_HEAD &&
            (s_group.media.proof != OD_RAW_MEDIA_IDENTIFIED ||
             (!host_recheck && od_slot_hint_contains(desc.head, desc.digest, desc.key)))) {
            kind = OD_IMGSTORE_GROUP_BAD;
        }
    }
    group_release();
    return kind;
}
#endif

bool od_imgstore_group_allows_ordinary(uint8_t index)
{
    const od_imgstore_group_kind_t kind = od_imgstore_group_inspect(index, NULL);
    return kind == OD_IMGSTORE_GROUP_ORDINARY || kind == OD_IMGSTORE_GROUP_ORPHAN;
}

static bool group_erase_verified(uint32_t address, uint32_t bytes)
{
    uint8_t block[64];

    for (uint32_t off = 0; off < bytes; off += OD_NOR_SECTOR_SIZE) {
        const uint32_t sector = address + off;
        const bool erased = s_group.phase == GROUP_IDLE
                          ? od_flash_nor_erase_sector_sync(sector, ERASE_TIMEOUT_MS)
                          : group_media_current() && od_raw_app_erase_sector(s_group.media.start + sector);
        if (!erased) {
            return false;
        }
        for (uint32_t part = 0; part < OD_NOR_SECTOR_SIZE; part += sizeof block) {
            if (!group_read_at(address + off + part, od_mut_span_make(block, sizeof block)) ||
                !group_all_erased(od_span_make(block, sizeof block))) {
                return false;
            }
        }
    }
    return true;
}

static od_imgstore_group_dest_t group_destination(uint8_t head, uint8_t passes)
{
    uint8_t h[HDR_SIZE];
    od_imgstore_group_t found;

    if (!group_header(head, h)) {
        return OD_IMGSTORE_GROUP_DEST_IO;
    }
    const od_imgstore_group_kind_t head_kind = group_classify(head, h, &found);
    if (head_kind == OD_IMGSTORE_GROUP_HEAD) {
        return found.passes == passes ? OD_IMGSTORE_GROUP_DEST_AVAILABLE
                                      : OD_IMGSTORE_GROUP_DEST_CONFLICT;
    }

    for (uint8_t j = 0; j < passes; ++j) {
        const uint8_t index = (uint8_t)(head + j);

        if (j != 0u && !group_header(index, h)) {
            return OD_IMGSTORE_GROUP_DEST_IO;
        }
        const od_imgstore_group_kind_t kind = j == 0u ? head_kind
                                                      : group_classify(index, h, NULL);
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

od_imgstore_group_dest_t od_imgstore_group_destination(uint8_t head, uint8_t passes)
{
    if (!s_info.mounted || s_w.active || s_group.phase != GROUP_IDLE) {
        return OD_IMGSTORE_GROUP_DEST_IO;
    }
    if (passes < 2u || passes > OD_IMGSTORE_GROUP_MAX_PASSES ||
        !group_slot_range(head) || passes > s_info.slot_count - head ||
        !group_slot_range((uint8_t)(head + passes - 1u))) {
        return OD_IMGSTORE_GROUP_DEST_CONFLICT;
    }
    return group_destination(head, passes);
}

uint32_t od_imgstore_group_frame_capacity(void)
{
    return s_info.mounted && s_info.slot_stride > HDR_SIZE ? s_info.slot_stride - HDR_SIZE : 0u;
}

bool od_imgstore_group_can_begin(const od_imgstore_group_t *desc)
{
    return !s_w.active && s_group.phase == GROUP_IDLE && group_valid(desc) &&
           group_destination(desc->head, desc->passes) == OD_IMGSTORE_GROUP_DEST_AVAILABLE;
}

bool od_imgstore_group_begin(const od_imgstore_group_t *desc, uint32_t *lease)
{
    bool ok = false;

    if (lease == NULL || !group_valid(desc) || !group_acquire(false)) {
        return false;
    }
    /* Recheck under the acquired medium and configuration hold before the first erase. */
    if (group_destination(desc->head, desc->passes) != OD_IMGSTORE_GROUP_DEST_AVAILABLE
#if OD_CAP_SLOT_HINTS
        || !group_invalidate_slots(desc->head, desc->passes)
#endif
    ) {
        goto cleanup;
    }
#if OD_CAP_SLIDESHOW
    for (uint8_t j = 0; j < desc->passes; ++j) {
        od_slideshow_slot_changed((uint8_t)(desc->head + j));
    }
#endif
    if (!group_erase_verified(slot_addr(desc->head), s_info.slot_stride)) {
        goto cleanup;
    }
    s_group.desc = *desc;
    s_group.phase = GROUP_WRITE;
    *lease = s_group.lease;
    ok = true;

cleanup:
    if (!ok) {
        group_release();
    }
    return ok;
}

static uint32_t group_total(void)
{
    return s_group.desc.frame_bytes * s_group.desc.passes;
}

static uint32_t group_payload_addr(uint32_t offset)
{
    const od_imgstore_group_t *g = &s_group.desc;
    const uint8_t index = (uint8_t)(g->head + offset / g->frame_bytes);

    return slot_addr(index) + HDR_SIZE + offset % g->frame_bytes;
}

static uint32_t group_read_size(uint32_t offset, size_t available)
{
    const uint32_t frame = s_group.desc.frame_bytes;
    const uint32_t left = frame - offset % frame;
    const uint32_t limit = left < OD_NOR_PAGE_SIZE ? left : OD_NOR_PAGE_SIZE;

    return available < limit ? (uint32_t)available : limit;
}

static bool group_program(uint32_t address, od_span_t bytes)
{
    return group_media_current() && od_raw_app_program_page(s_group.media.start + address, bytes);
}

bool od_imgstore_group_write(uint32_t lease, od_span_t bytes)
{
    if (!group_owned(lease) || s_group.phase != GROUP_WRITE) {
        return false;
    }
    if (!od_span_valid(bytes) || bytes.n == 0u || bytes.n > group_total() - s_group.offset) {
        group_release();
        return false;
    }
    const uint32_t frame = s_group.desc.frame_bytes;
    while (bytes.n != 0u) {
        const uint32_t in_pass = s_group.offset % frame;
        const uint32_t addr = group_payload_addr(s_group.offset);
        const uint32_t page_room = OD_NOR_PAGE_SIZE - addr % OD_NOR_PAGE_SIZE;
        uint32_t take = frame - in_pass;
        od_span_t chunk;

        if (in_pass == 0u && s_group.offset != 0u &&
            !group_erase_verified(addr - HDR_SIZE, s_info.slot_stride)) {
            group_release();
            return false;
        }
        if (take > page_room) {
            take = page_room;
        }
        if (take > bytes.n) {
            take = (uint32_t)bytes.n;
        }
        if (!od_span_split(bytes, take, &chunk, &bytes) || !group_program(addr, chunk)) {
            group_release();
            return false;
        }
        s_group.crc = od_imgstore_crc32(s_group.crc, chunk.p, take);
        s_group.offset += take;
    }
    return true;
}

static void group_scan_reset(group_phase_t phase)
{
    s_group.phase = phase;
    s_group.offset = 0u;
    s_group.crc = 0u;
    s_group.pending = od_span_none();
    s_group.pixels_ok = true;
#if OD_CAP_SLOT_HINTS
    s_group.invalid_offset = UINT32_MAX;
    s_group.invalid_code = 0u;
#endif
}

bool od_imgstore_group_verify_begin(uint32_t lease)
{
    if (!group_owned(lease) || s_group.phase != GROUP_WRITE) {
        return false;
    }
    if (s_group.offset != group_total() || s_group.crc != s_group.desc.digest) {
        group_release();
        return false;
    }
    group_scan_reset(GROUP_VERIFY_WRITE);
    return true;
}

bool od_imgstore_group_replay_begin(const od_imgstore_group_t *expected, uint32_t *lease)
{
    od_imgstore_group_t observed;

    if (lease == NULL || !group_valid(expected) || !group_acquire(false)) {
        return false;
    }
    if (group_inspect(expected->head, &observed) != OD_IMGSTORE_GROUP_HEAD ||
        !group_same(expected, &observed)) {
        group_release();
        return false;
    }
    s_group.desc = observed;
    group_scan_reset(GROUP_VERIFY_REPLAY);
    *lease = s_group.lease;
    return true;
}

static bool group_scanning(void)
{
    return s_group.phase == GROUP_VERIFY_WRITE || s_group.phase == GROUP_VERIFY_REPLAY ||
#if OD_CAP_SLOT_HINTS
           s_group.phase == GROUP_CONFIRM_REPLAY ||
#endif
           s_group.phase == GROUP_REPLAY;
}

static void group_scan_failed(void)
{
#if OD_CAP_SLOT_HINTS && OD_CAP_SLIDESHOW && OD_CAP_GROUP_SELECTION
    if (s_group.phase == GROUP_VERIFY_REPLAY || s_group.phase == GROUP_CONFIRM_REPLAY) {
        od_slideshow_observe_identity(s_group.desc.head, NULL);
    }
#endif
    if (s_group.phase == GROUP_REPLAY) {
        /* Keep the source pinned until the caller has stopped the panel and unwound. */
        s_group.phase = GROUP_LOCKED;
    } else {
        group_release();
    }
}

#if OD_CAP_SLOT_HINTS
static bool group_recheck_headers(void)
{
    od_imgstore_group_t observed;
    return group_inspect(s_group.desc.head, &observed) == OD_IMGSTORE_GROUP_HEAD &&
           group_same(&s_group.desc, &observed) && group_media_current();
}

static od_imgstore_group_step_t group_confirmation(void)
{
    if (!group_recheck_headers()) {
        group_scan_failed();
        return OD_IMGSTORE_GROUP_ERROR;
    }
    if (s_group.phase == GROUP_VERIFY_REPLAY) {
#if OD_CAP_SLIDESHOW && OD_CAP_GROUP_SELECTION
        od_slideshow_observe_identity(s_group.desc.head, NULL);
#endif
        s_group.failed_crc = s_group.crc;
        s_group.failed_pixels_ok = s_group.pixels_ok;
        s_group.failed_offset = s_group.invalid_offset;
        s_group.failed_code = s_group.invalid_code;
        group_scan_reset(GROUP_CONFIRM_REPLAY);
        return OD_IMGSTORE_GROUP_CONFIRM;
    }
    if (s_group.crc == s_group.failed_crc && s_group.pixels_ok == s_group.failed_pixels_ok &&
        (s_group.pixels_ok ? s_group.crc != s_group.desc.digest :
         s_group.invalid_offset != UINT32_MAX && s_group.invalid_offset == s_group.failed_offset &&
         s_group.invalid_code == s_group.failed_code)) {
        od_slot_hint_record(s_group.desc.head, s_group.desc.digest, s_group.desc.key);
    }
    group_release();
    return OD_IMGSTORE_GROUP_ERROR;
}
#endif

od_imgstore_group_step_t od_imgstore_group_next(uint32_t lease, od_mut_span_t scratch,
                                               od_imgstore_group_chunk_t *out)
{
    if (out == NULL) {
        return OD_IMGSTORE_GROUP_ERROR;
    }
    *out = (od_imgstore_group_chunk_t){ 0 };
    if (!group_owned(lease) || !group_scanning() || s_group.pending.n != 0u ||
        !od_mut_span_valid(scratch) || scratch.n == 0u) {
        return OD_IMGSTORE_GROUP_ERROR;
    }
    if (s_group.offset == group_total()) {
#if OD_CAP_SLOT_HINTS
        if (s_group.phase == GROUP_CONFIRM_REPLAY ||
            (s_group.phase == GROUP_VERIFY_REPLAY &&
             (!s_group.pixels_ok || s_group.crc != s_group.desc.digest))) {
            return group_confirmation();
        }
#endif
        if (!s_group.pixels_ok || s_group.crc != s_group.desc.digest || !group_media_current()) {
            group_scan_failed();
            return OD_IMGSTORE_GROUP_ERROR;
        }
        if (s_group.phase == GROUP_VERIFY_WRITE) {
            s_group.phase = GROUP_WRITE_READY;
        } else if (s_group.phase == GROUP_VERIFY_REPLAY) {
#if OD_CAP_SLOT_HINTS
            /* Eviction can remove the RAM entry while a durable hint still exists. */
            if ((OD_SLOT_HINT_PERSIST ||
                 od_slot_hint_contains(s_group.desc.head, s_group.desc.digest, s_group.desc.key)) &&
                (!group_recheck_headers() ||
                 !od_slot_hint_retire(s_group.desc.head, s_group.desc.digest, s_group.desc.key))) {
                group_scan_failed();
                return OD_IMGSTORE_GROUP_ERROR;
            }
#endif
            s_group.phase = GROUP_REPLAY_READY;
        }
        return OD_IMGSTORE_GROUP_DONE;
    }

    const uint32_t frame = s_group.desc.frame_bytes;
    const uint8_t pass = (uint8_t)(s_group.offset / frame);
    const uint32_t take = group_read_size(s_group.offset, scratch.n);
    const bool pass_end = (s_group.offset + take) % frame == 0u;

    if (!group_read_at(group_payload_addr(s_group.offset), od_mut_span_make(scratch.p, take)) ||
        (s_group.phase == GROUP_REPLAY && pass_end &&
         od_imgstore_crc32(s_group.crc, scratch.p, take) != s_group.checkpoints[pass])) {
        group_scan_failed();
        return OD_IMGSTORE_GROUP_ERROR;
    }
    s_group.pending = od_span_make(scratch.p, take);
    *out = (od_imgstore_group_chunk_t){
        .bytes = s_group.pending, .offset = s_group.offset,
        .pass = pass, .pass_end = pass_end,
    };
    return OD_IMGSTORE_GROUP_CHUNK;
}

bool od_imgstore_group_accept(uint32_t lease, bool pixels_ok)
{
    if (!group_owned(lease) || !group_scanning() || s_group.pending.n == 0u) {
        return false;
    }
    if ((!pixels_ok && s_group.phase == GROUP_REPLAY) || !group_media_current()) {
        group_scan_failed();
        return false;
    }
    const uint32_t take = (uint32_t)s_group.pending.n;
    const uint32_t end = s_group.offset + take;
    const uint32_t crc = od_imgstore_crc32(s_group.crc, s_group.pending.p, take);
    const uint32_t frame = s_group.desc.frame_bytes;

    if (end % frame == 0u) {
        const uint32_t pass = end / frame - 1u;
        if (s_group.phase == GROUP_REPLAY && crc != s_group.checkpoints[pass]) {
            group_scan_failed();
            return false;
        }
        if (s_group.phase == GROUP_VERIFY_REPLAY) {
            s_group.checkpoints[pass] = crc;
        }
    }
    s_group.pixels_ok = s_group.pixels_ok && pixels_ok;
    s_group.offset = end;
    s_group.crc = crc;
    s_group.pending = od_span_none();
    return true;
}

#if OD_CAP_SLOT_HINTS
bool od_imgstore_group_accept_checked(uint32_t lease, uint32_t invalid_offset, uint8_t code)
{
    if (invalid_offset == UINT32_MAX) {
        return od_imgstore_group_accept(lease, true);
    }
    if (!group_owned(lease) || !group_scanning() || invalid_offset < s_group.offset ||
        invalid_offset - s_group.offset >= s_group.pending.n) {
        return false;
    }
    if (s_group.pixels_ok) {
        s_group.invalid_offset = invalid_offset;
        s_group.invalid_code = code;
    }
    return od_imgstore_group_accept(lease, false);
}
#endif

bool od_imgstore_group_replay_start(uint32_t lease)
{
    od_imgstore_group_t observed;

    if (!group_owned(lease) || s_group.phase != GROUP_REPLAY_READY) {
        return false;
    }
    if (group_inspect(s_group.desc.head, &observed) != OD_IMGSTORE_GROUP_HEAD ||
        !group_same(&s_group.desc, &observed)) {
        group_release();
        return false;
    }
    group_scan_reset(GROUP_REPLAY);
    return true;
}

void od_imgstore_group_abort(uint32_t lease)
{
    if (group_owned(lease)) {
        group_release();
    }
}

typedef enum {
    GROUP_CHECK_IO = 0,
    GROUP_CHECK_MATCH,
    GROUP_CHECK_MISMATCH,
} group_check_t;

static void group_encode_header(uint8_t j, uint8_t h[HDR_SIZE])
{
    const od_imgstore_group_t *g = &s_group.desc;

    memset(h, 0xFF, HDR_SIZE);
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

static group_check_t group_check_header(uint8_t j, const uint8_t expected[HDR_SIZE])
{
    uint8_t h[HDR_SIZE];

    if (!group_header((uint8_t)(s_group.desc.head + j), h)) {
        return GROUP_CHECK_IO;
    }
    return memcmp(h, expected, sizeof h) == 0 ? GROUP_CHECK_MATCH : GROUP_CHECK_MISMATCH;
}

static group_check_t group_check_publication(od_mut_span_t scratch)
{
    uint32_t offset = 0u;
    uint32_t crc = 0u;
    uint8_t h[HDR_SIZE];

    for (uint8_t j = 0; j < s_group.desc.passes; ++j) {
        group_encode_header(j, h);
        const group_check_t check = group_check_header(j, h);
        if (check != GROUP_CHECK_MATCH) {
            return check;
        }
    }
    while (offset < group_total()) {
        const uint32_t take = group_read_size(offset, scratch.n);

        if (!group_read_at(group_payload_addr(offset), od_mut_span_make(scratch.p, take))) {
            return GROUP_CHECK_IO;
        }
        crc = od_imgstore_crc32(crc, scratch.p, take);
        offset += take;
    }
    if (!group_media_current()) {
        return GROUP_CHECK_IO;
    }
    return crc == s_group.desc.digest ? GROUP_CHECK_MATCH : GROUP_CHECK_MISMATCH;
}

od_imgstore_group_result_t od_imgstore_group_finish(uint32_t lease, od_mut_span_t scratch)
{
    uint8_t h[HDR_SIZE];
    od_imgstore_group_result_t result = OD_IMGSTORE_GROUP_FAILED;

    if (!group_owned(lease) || s_group.phase != GROUP_WRITE_READY) {
        return result;
    }
    if (!od_mut_span_valid(scratch) || scratch.n == 0u) {
        goto cleanup;
    }
    const uint8_t head = s_group.desc.head;
    for (uint8_t j = 1u; j < s_group.desc.passes; ++j) {
        group_encode_header(j, h);
        if (!group_program(slot_addr((uint8_t)(head + j)), od_span_make(h, sizeof h)) ||
            group_check_header(j, h) != GROUP_CHECK_MATCH) {
            goto cleanup;
        }
    }

    group_encode_header(0u, h);
    result = OD_IMGSTORE_GROUP_UNCERTAIN;
    if (!group_program(slot_addr(head), od_span_make(h, sizeof h))) {
        goto cleanup;
    }
    const group_check_t check = group_check_publication(scratch);
    if (check == GROUP_CHECK_MATCH) {
        result = OD_IMGSTORE_GROUP_COMMITTED;
    } else if (check == GROUP_CHECK_MISMATCH &&
               group_erase_verified(slot_addr(head), OD_NOR_SECTOR_SIZE)) {
        result = OD_IMGSTORE_GROUP_FAILED;
    }

cleanup:
    group_release();
    return result;
}

static bool group_erase_one(uint8_t index)
{
    if (!group_acquire(true)) {
        return false;
    }
    const od_imgstore_group_kind_t kind = group_inspect(index, NULL);
    bool ok = false;

    if (kind != OD_IMGSTORE_GROUP_IO && kind != OD_IMGSTORE_GROUP_MEMBER
#if OD_CAP_SLOT_HINTS
        && (s_group.media.proof == OD_RAW_MEDIA_IDENTIFIED ?
            group_invalidate_slots(index, 1u) : od_slot_hint_clear())
#endif
    ) {
#if OD_CAP_SLIDESHOW
        od_slideshow_slot_changed(index);
#endif
        ok = group_erase_verified(slot_addr(index), s_info.slot_stride);
    }
    group_release();
    return ok;
}

static bool group_erase_all(void)
{
    bool named = false;
    bool ok = true;

    if (s_group.phase != GROUP_IDLE) {
        return false;
    }
    for (uint8_t i = 0; i < s_info.slot_count; ++i) {
        uint8_t h[HDR_SIZE];

        if (!group_header(i, h)) {
            return false;
        }
        if (group_magic(get32(h))) {
            named = true;
            break;
        }
    }
    if (named && !group_acquire(true)) {
        return false;
    }
#if OD_CAP_SLOT_HINTS
    if (!od_slot_hint_clear()) {
        if (named) {
            group_release();
        }
        return false;
    }
#endif
#if OD_CAP_SLIDESHOW
    od_slideshow_media_changed();
#endif
    for (uint8_t i = 0; i < s_info.slot_count; ++i) {
        if (!group_slot_range(i) || !group_erase_verified(slot_addr(i), OD_NOR_SECTOR_SIZE)) {
            ok = false;
            break;
        }
    }
    if (named) {
        group_release();
    }
    return ok;
}
#endif

static bool write_superblock(uint32_t identity_crc)
{
    uint8_t sb[32];

    memset(sb, 0, sizeof sb);
    put32(&sb[0], SB_MAGIC);
    sb[4] = SB_VERSION;
    sb[5] = s_info.slot_count;
    put32(&sb[8], s_info.slot_stride);
    put32(&sb[12], identity_crc);

    return od_flash_nor_program_page_sync(0u, sb, sizeof sb, PROGRAM_TIMEOUT_MS);
}

static bool store_geometry(uint32_t capacity, uint32_t slot_payload_max, od_imgstore_info_t *info)
{
    const uint32_t start = SB_SECTORS * OD_NOR_SECTOR_SIZE;
    if (slot_payload_max == 0u || capacity < start + HDR_SIZE) {
        return false;
    }
    info->capacity = capacity;
    const uint32_t usable = capacity - start;
    if (slot_payload_max > usable - HDR_SIZE) {
        return false;
    }

    /* A slot rewrite must never erase a sector belonging to a neighbour. */
    const uint32_t need = HDR_SIZE + slot_payload_max;
    const uint32_t sectors = (need - 1u) / OD_NOR_SECTOR_SIZE + 1u;
    uint32_t count = (usable / OD_NOR_SECTOR_SIZE) / sectors;
    if (count > OD_STORE_SLOT_MAX) {
        count = OD_STORE_SLOT_MAX;
    }
    info->slot_stride = sectors * OD_NOR_SECTOR_SIZE;
    info->slot_count = (uint8_t)count;
    return count != 0u;
}

static od_imgstore_inspection_t inspect_superblock(uint32_t identity_crc,
                                                   const od_imgstore_info_t *info)
{
    uint8_t sb[32];
    if (!od_flash_nor_read(0u, sb, sizeof sb)) {
        return OD_IMGSTORE_INSPECT_UNREADABLE;
    }
    if (get32(sb) != SB_MAGIC) {
        for (size_t i = 0u; i < sizeof sb; ++i) {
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
    if (sb[5] == 0u || sb[5] > OD_FLASH_SLOT_COUNT_MAX ||
        stride == 0u || stride % OD_NOR_SECTOR_SIZE != 0u) {
        return OD_IMGSTORE_INSPECT_CORRUPT;
    }
    if (sb[5] != info->slot_count || stride != info->slot_stride || get32(sb + 12u) != identity_crc) {
        return OD_IMGSTORE_INSPECT_MISMATCH;
    }
    return OD_IMGSTORE_INSPECT_COMPATIBLE;
}

od_imgstore_inspection_t od_imgstore_inspect(const od_hal_spi_pins_t *pins,
                                            uint32_t identity_crc, uint32_t slot_payload_max)
{
    if (s_info.mounted || s_w.active) {
        return OD_IMGSTORE_INSPECT_BUSY;
    }
#if OD_IMGSTORE_GROUPS
    if (s_group.phase != GROUP_IDLE) {
        return OD_IMGSTORE_INSPECT_BUSY;
    }
#endif

    od_flash_nor_info_t nor;
    od_imgstore_info_t geometry = {0};
    od_imgstore_inspection_t result = OD_IMGSTORE_INSPECT_UNREADABLE;
    if (od_flash_nor_init(pins, &nor)) {
        result = store_geometry(nor.size_bytes, slot_payload_max, &geometry)
                 ? inspect_superblock(identity_crc, &geometry) : OD_IMGSTORE_INSPECT_UNUSABLE_GEOMETRY;
    }
    od_flash_nor_deinit();
    return result;
}

bool od_imgstore_mount(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
                       uint32_t slot_payload_max)
{
    od_flash_nor_info_t nor;

#if OD_IMGSTORE_GROUPS
    if (s_group.phase != GROUP_IDLE) {
        return false;
    }
#endif
    memset(&s_info, 0, sizeof s_info);
    memset(&s_w, 0, sizeof s_w);

    if (!od_flash_nor_init(pins, &nor) || slot_payload_max == 0u) {
        goto cleanup;
    }

    if (!store_geometry(nor.size_bytes, slot_payload_max, &s_info)) {
        od_log_warn("imgstore: %u B payload does not fit %u B of flash",
                    (unsigned)slot_payload_max, (unsigned)nor.size_bytes);
        goto cleanup;
    }

    const od_imgstore_inspection_t inspected = inspect_superblock(identity_crc, &s_info);
    if (inspected != OD_IMGSTORE_INSPECT_COMPATIBLE) {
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
        /* Invalidate the old geometry before erasing anything it may still reference. */
        if (!erase_range(0u, SB_SECTORS * OD_NOR_SECTOR_SIZE)) {
            goto cleanup;
        }
        /* Erase the header sector of each slot so it reads FREE. */
        for (uint8_t i = 0; i < s_info.slot_count; i++) {
            if (!erase_range(slot_addr(i), OD_NOR_SECTOR_SIZE)) {
                goto cleanup;
            }
        }
        /* Publish the new geometry only after every slot header has been erased. */
        if (!write_superblock(identity_crc)) {
            goto cleanup;
        }
    }

#if OD_IMGSTORE_GROUPS && OD_CAP_SLOT_HINTS
    s_hint_layout = identity_crc;
#endif
    s_info.mounted = true;
    od_log_info("imgstore: %u slots x %u B", (unsigned)s_info.slot_count,
                (unsigned)s_info.slot_stride);
#if OD_CAP_SLIDESHOW
    const uint8_t cursor = od_slideshow_cursor();
    if (cursor != OD_SLIDESHOW_NONE) {
        od_imgstore_slot_t slot;
        (void)od_imgstore_slot(cursor, &slot);
    }
#endif

cleanup:
#if OD_CAP_SLIDESHOW
    if (!s_info.mounted) {
        od_slideshow_media_changed();
    }
#endif
    return s_info.mounted;
}

void od_imgstore_unmount(void)
{
#if OD_IMGSTORE_GROUPS
    if (s_group.phase != GROUP_IDLE) {
        return;
    }
#endif
#if OD_CAP_SLIDESHOW
    od_slideshow_media_changed();
#endif
    memset(&s_w, 0, sizeof s_w);
    s_info.mounted = false;
    od_flash_nor_deinit();
}

const od_imgstore_info_t *od_imgstore_status(void) { return &s_info; }

bool od_imgstore_storing(void)
{
#if OD_IMGSTORE_GROUPS
    if (s_group.phase == GROUP_WRITE || s_group.phase == GROUP_VERIFY_WRITE ||
        s_group.phase == GROUP_WRITE_READY) {
        return true;
    }
#endif
    return s_w.active;
}

#if OD_IMGSTORE_GROUPS
bool od_imgstore_slot_inspect(uint8_t index, od_imgstore_slot_t *out,
                              od_imgstore_group_kind_t *kind_out, od_imgstore_group_t *group)
#else
static bool read_slot(uint8_t index, od_imgstore_slot_t *out)
#endif
{
    uint8_t h[HDR_SIZE];

#if OD_IMGSTORE_GROUPS
    if (s_group.phase != GROUP_IDLE) {
        return false;
    }
#endif
    if (!s_info.mounted || index >= s_info.slot_count || out == NULL) {
        return false;
    }
    if (!od_flash_nor_read(slot_addr(index), h, sizeof h)) {
        return false;
    }
    memset(out, 0, sizeof *out);
#if OD_IMGSTORE_GROUPS
    if (kind_out != NULL) {
        *kind_out = OD_IMGSTORE_GROUP_ORDINARY;
    }
    if (group_magic(get32(h))) {
        od_imgstore_group_t g;
        const od_imgstore_group_kind_t kind = group_classify(index, h, &g);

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
    if (get32(&h[0]) != HDR_MAGIC) {
        out->state = OD_SLOT_FREE;
        return true;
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
        (out->payload_len == 0u || out->payload_len > s_info.slot_stride - HDR_SIZE
#if OD_IMGSTORE_WRITE_ONCE_HEADER
         || get32(&h[HDR_CHECK_OFF]) != od_imgstore_crc32(0u, h, HDR_CHECK_OFF)
#endif
         )) {
        out->state = OD_SLOT_BAD;
    }
    return true;
}

bool od_imgstore_slot(uint8_t index, od_imgstore_slot_t *out)
{
#if OD_IMGSTORE_GROUPS
    if (s_group.phase != GROUP_IDLE) {
        return false;
    }
#if OD_CAP_SLIDESHOW && OD_CAP_GROUP_SELECTION
    od_imgstore_group_kind_t kind;
    od_imgstore_group_t group;
    const bool ok = od_imgstore_slot_inspect(index, out, &kind, &group);
    if (ok && kind == OD_IMGSTORE_GROUP_HEAD) {
        const od_slideshow_identity_t identity = {
            .digest = group.digest, .fingerprint = group.key, .role = OD_SLIDESHOW_ROLE_HEAD,
        };
        od_slideshow_observe_identity(index, &identity);
        return true;
    }
#else
    const bool ok = od_imgstore_slot_inspect(index, out, NULL, NULL);
#endif
#else
    const bool ok = read_slot(index, out);
#endif
#if OD_CAP_SLIDESHOW
    od_slideshow_observe_slot(index, ok ? out : NULL);
#endif
    return ok;
}

#if OD_CAP_SLIDESHOW
uint8_t od_imgstore_playable(od_mut_span_t mask)
{
    const uint8_t count = s_info.slot_count;
#if OD_IMGSTORE_GROUPS
    if (s_group.phase != GROUP_IDLE) {
        return 0u;
    }
#endif
    if (!s_info.mounted || s_w.active || !od_mut_span_valid(mask) ||
        mask.n < OD_SHUFFLE_BYTES(count)) {
        return 0u;
    }
    memset(mask.p, 0, OD_SHUFFLE_BYTES(count));
    for (uint8_t i = 0; i < count; ++i) {
        od_imgstore_slot_t slot;
        if (od_imgstore_slot(i, &slot) && slot.state == OD_SLOT_VALID) {
            mask.p[i >> 3] |= (uint8_t)(1u << (i & 7u));
        }
    }
    return count;
}
#endif

bool od_imgstore_erase(uint8_t index)
{
    if (!s_info.mounted || index >= s_info.slot_count || s_w.active) {
        return false;
    }
#if OD_IMGSTORE_GROUPS
    const od_imgstore_group_kind_t kind = od_imgstore_group_inspect(index, NULL);
    if (kind == OD_IMGSTORE_GROUP_IO || kind == OD_IMGSTORE_GROUP_MEMBER) {
        return false;
    }
    if (kind != OD_IMGSTORE_GROUP_ORDINARY) {
        return group_erase_one(index);
    }
#if OD_CAP_SLOT_HINTS
    if (!group_invalidate_ordinary(index)) {
        return false;
    }
#endif
#endif
#if OD_CAP_SLIDESHOW
    od_slideshow_slot_changed(index);
#endif
    return erase_range(slot_addr(index), s_info.slot_stride);
}

bool od_imgstore_erase_all(void)
{
    if (!s_info.mounted || s_w.active) {
        return false;
    }
#if OD_IMGSTORE_GROUPS
    return group_erase_all();
#else
    for (uint8_t i = 0; i < s_info.slot_count; i++) {
        if (!erase_range(slot_addr(i), OD_NOR_SECTOR_SIZE)) {
            return false;
        }
    }
    return true;
#endif
}

bool od_imgstore_erase_part(const od_hal_spi_pins_t *pins)
{
    od_flash_nor_info_t nor;
    const uint32_t start = SB_SECTORS * OD_NOR_SECTOR_SIZE;
    bool ok = false;

#if OD_IMGSTORE_GROUPS
    if (s_group.phase != GROUP_IDLE) {
        return false;
    }
#endif
    if (s_w.active) {
        return false;
    }
    s_info.mounted = false;
    if (!od_flash_nor_init(pins, &nor)) {
        goto cleanup;
    }
#if OD_IMGSTORE_GROUPS && OD_CAP_SLOT_HINTS
    const bool hints_ok = od_slot_hint_clear();
    od_slot_hint_bind(NULL, 0u);
    ok = erase_range(start, nor.size_bytes - start) && hints_ok;
#else
    ok = erase_range(start, nor.size_bytes - start);
#endif

cleanup:
    od_flash_nor_deinit();
    return ok;
}

bool od_imgstore_begin(uint8_t index, uint16_t w, uint16_t h, uint8_t scheme,
                       uint8_t passes, uint32_t payload_len)
{
    uint8_t hdr[HDR_SIZE];

    if (!s_info.mounted || index >= s_info.slot_count || s_w.active ||
        payload_len == 0u || payload_len > s_info.slot_stride - HDR_SIZE) {
        return false;
    }
#if OD_IMGSTORE_GROUPS
    if (!od_imgstore_group_allows_ordinary(index)) {
        return false;
    }
#if OD_CAP_SLOT_HINTS
    if (!group_invalidate_ordinary(index)) {
        return false;
    }
#endif
#endif
#if OD_CAP_SLIDESHOW
    od_slideshow_slot_changed(index);
#endif
    if (!erase_range(slot_addr(index), s_info.slot_stride)) {
        return false;
    }

#if OD_IMGSTORE_WRITE_ONCE_HEADER
    (void)hdr;
    s_w.payload_len = payload_len;
    s_w.w = w;
    s_w.h = h;
    s_w.scheme = scheme;
    s_w.passes = passes;
#else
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

    if (!od_flash_nor_program_page_sync(slot_addr(index), hdr, sizeof hdr,
                                        PROGRAM_TIMEOUT_MS)) {
        return false;
    }
#endif

    s_w.active = true;
    s_w.index = index;
    s_w.addr = slot_addr(index) + HDR_SIZE;
    s_w.remaining = payload_len;
    s_w.crc = 0u;
    return true;
}

bool od_imgstore_write(const uint8_t *data, uint32_t len)
{
    if (!s_w.active || data == NULL || len == 0u || len > s_w.remaining) {
        return false;
    }
    uint32_t off = 0u;

    while (off < len) {
        /* Split at the page boundary. A program that crosses one wraps within the page and
         * silently destroys the bytes already written, reporting success. */
        uint32_t room = OD_NOR_PAGE_SIZE - (s_w.addr % OD_NOR_PAGE_SIZE);
        uint32_t chunk = len - off;
        if (chunk > room) {
            chunk = room;
        }
        if (!od_flash_nor_program_page_sync(s_w.addr, data + off, chunk,
                                            PROGRAM_TIMEOUT_MS)) {
            return false;
        }
        s_w.crc = od_imgstore_crc32(s_w.crc, data + off, chunk);
        s_w.addr += chunk;
        off += chunk;
    }
    s_w.remaining -= len;
    return true;
}

bool od_imgstore_finish(uint32_t *digest_out)
{
    uint8_t hdr[HDR_SIZE];

    if (!s_w.active) {
        return false;
    }
    /* Short payloads stay WRITING, which mount reads as free. Declaring a length and then
     * sending less is a failed transfer, not a smaller image. */
    if (s_w.remaining != 0u) {
        od_log_warn("imgstore: %u bytes short, slot left invalid", (unsigned)s_w.remaining);
        od_imgstore_abort();
        return false;
    }
    /* 0xFF EVERYWHERE EXCEPT THE FIELDS BEING PROGRAMMED. A page program ANDs with what is
     * already there, so 0xFF leaves a byte untouched -- that is what makes this a partial
     * update of a page that already holds the geometry, without an erase. Reading the header
     * back and rewriting it whole would work too, but only by accident: it would re-AND every
     * byte with itself and mask a field that was not actually reachable. */
    memset(hdr, 0xFF, sizeof hdr);
#if OD_IMGSTORE_WRITE_ONCE_HEADER
    put32(&hdr[0], HDR_MAGIC);
    hdr[5] = s_w.scheme;
    hdr[6] = s_w.passes;
    hdr[7] = 0u;
    hdr[8] = (uint8_t)s_w.w; hdr[9] = (uint8_t)(s_w.w >> 8);
    hdr[10] = (uint8_t)s_w.h; hdr[11] = (uint8_t)(s_w.h >> 8);
    put32(&hdr[12], s_w.payload_len);
    hdr[4] = OD_SLOT_VALID;
    put32(&hdr[16], s_w.crc);
    put32(&hdr[HDR_CHECK_OFF], od_imgstore_crc32(0u, hdr, HDR_CHECK_OFF));
    const bool ok = od_flash_nor_program_page_sync(slot_addr(s_w.index), hdr, sizeof hdr,
                                                   PROGRAM_TIMEOUT_MS);
#else
    /* Digest first, then the state byte in a program of its own: VALID must not land before
     * the digest it vouches for, and a page program's bytes are not ordered. */
    put32(&hdr[16], s_w.crc);      /* 0xFFFFFFFF -> crc, bits cleared only */
    bool ok = od_flash_nor_program_page_sync(slot_addr(s_w.index), hdr, sizeof hdr,
                                             PROGRAM_TIMEOUT_MS);
    memset(&hdr[16], 0xFF, 4u);
    hdr[4] = OD_SLOT_VALID;        /* 0xFE -> 0xFC, bits cleared only */
    ok = ok && od_flash_nor_program_page_sync(slot_addr(s_w.index), hdr, sizeof hdr,
                                              PROGRAM_TIMEOUT_MS);
#endif
    if (ok && digest_out != NULL) {
        *digest_out = s_w.crc;
    }
    memset(&s_w, 0, sizeof s_w);
    return ok;
}

void od_imgstore_abort(void)
{
    if (s_w.active) {
        /* Left as WRITING deliberately. Erasing here would take hundreds of milliseconds on a
         * path that may be unwinding from a transport failure; mount treats WRITING as free
         * and reclaims it lazily. */
        memset(&s_w, 0, sizeof s_w);
    }
}

bool od_imgstore_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len)
{
    od_imgstore_slot_t slot;

    if (!od_imgstore_slot(index, &slot) || slot.state != OD_SLOT_VALID) {
        return false;
    }
    if (offset > slot.payload_len || len > slot.payload_len - offset) {
        return false;
    }
    const bool ok = od_flash_nor_read(slot_addr(index) + HDR_SIZE + offset, dst, len);
#if OD_CAP_SLIDESHOW
    if (!ok && dst != NULL && len != 0u) {
        od_slideshow_observe_slot(index, NULL);
    }
#endif
    return ok;
}
