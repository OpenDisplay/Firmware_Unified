/* od_cfg_index.c -- see od_cfg_index.h for why this is a map and not a copy. */
#include "od_cfg_index.h"

#include <string.h>

#include "od_config.h"
#include "od_config_store.h"
#include "od_config_tlv.h"
#include "od_hal_nvs.h"
#include "od_log.h"

static od_cfg_index_snapshot_t s_index;
static uint32_t s_blob_len;
static uint32_t s_gen;

#if OD_CAP_PANEL_CANDIDATES
/* Default entries grow from the front. Alternate entries use the remaining slots from
 * the back so that even interleaved wrappers cannot displace a default entry. */
static bool alt_dropped(const od_cfg_index_snapshot_t *index, uint8_t instance)
{
    return (index->alt_dropped[instance / 8u] & (1u << (instance % 8u))) != 0u;
}

static void drop_alt(od_cfg_index_snapshot_t *index, uint8_t instance, od_cfg_index_inspection_t *inspection)
{
    if (inspection != NULL) {
        inspection->overflow = true;
        inspection->any_drive_dropped = true;
    }
    index->alt_dropped[instance / 8u] |= (uint8_t)(1u << (instance % 8u));
    unsigned dst = OD_CFG_INDEX_MAX;
    for (unsigned src = OD_CFG_INDEX_MAX; src > OD_CFG_INDEX_MAX - index->alt_count;) {
        const od_cfg_entry_t *e = &index->entries[--src];
        if (e->instance != instance) {
            index->entries[--dst] = *e;
        }
    }
    index->alt_count = (uint8_t)(OD_CFG_INDEX_MAX - dst);
}
#endif

/* Read from the PAYLOAD, hiding the record header. od_hal_nvs_read offsets are into the whole
 * record, and every offset this module stores is payload-relative. */
static bool read_payload(uint32_t off, void *dst, uint32_t len)
{
    return od_hal_nvs_read(OD_CONFIG_STORE_HEADER_SIZE + off, dst, len) == OD_HAL_NVS_OK;
}

struct cfg_source {
    od_span_t payload; /* Null for a committed record. */
    uint32_t len;
};

struct cfg_packet {
    uint16_t start;
    od_cfg_entry_t body;
};

static bool read_source(const struct cfg_source *source, uint32_t off, void *dst, uint32_t len)
{
    if (source->payload.p == NULL) {
        return read_payload(off, dst, len);
    }
    od_span_t tail;
    if (!od_span_split(source->payload, off, NULL, &tail) || !od_span_has(tail, len)) {
        return false;
    }
    memcpy(dst, tail.p, len);
    return true;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static enum od_cfg_walk_status open_committed(struct cfg_source *source)
{
    uint8_t hdr[OD_CONFIG_STORE_HEADER_SIZE];
    uint32_t len;
    const int rc = od_hal_nvs_size(&len);

    if (rc != OD_HAL_NVS_OK) {
        return rc == OD_HAL_NVS_ENOENT ? OD_CFG_WALK_ABSENT : OD_CFG_WALK_IO;
    }
    if (len <= OD_CONFIG_STORE_HEADER_SIZE) {
        return OD_CFG_WALK_TRUNCATED;
    }
    if (od_hal_nvs_read(0u, hdr, sizeof hdr) != OD_HAL_NVS_OK) {
        return OD_CFG_WALK_IO;
    }
    const uint32_t data_len = le32(&hdr[12]);
    if (le32(&hdr[0]) != OD_CONFIG_STORE_MAGIC || data_len > OD_CONFIG_MAX_SIZE) {
        return OD_CFG_WALK_MALFORMED;
    }
    if (data_len > len - OD_CONFIG_STORE_HEADER_SIZE) {
        return OD_CFG_WALK_TRUNCATED;
    }
    *source = (struct cfg_source){.len = data_len};
    return OD_CFG_WALK_COMPLETE;
}

static enum od_cfg_walk_status next_packet(const struct cfg_source *source, uint32_t off,
                                           struct cfg_packet *packet)
{
    const uint32_t remain = source->len - OD_CFG_TLV_CRC_LEN - off;
    uint8_t ph[4];
    uint32_t hdr = 2u;
    uint16_t len;

    if (remain < hdr) {
        return OD_CFG_WALK_TRUNCATED;
    }
    if (!read_source(source, off, ph, hdr)) {
        return OD_CFG_WALK_IO;
    }
    if (ph[1] >= OD_CFG_TLV_LEN_PREFIXED_MIN) {
        hdr = 4u;
        if (remain < hdr) {
            return OD_CFG_WALK_TRUNCATED;
        }
        if (!read_source(source, off, ph, hdr)) {
            return OD_CFG_WALK_IO;
        }
        len = (uint16_t)((uint16_t)ph[2] | ((uint16_t)ph[3] << 8));
    } else {
        len = od_config_tlv_body_size(ph[1]);
        if (len == 0u) {
            od_log_warn("cfg index: unknown legacy packet 0x%02X at %u, abandoning %u B",
                        (unsigned)ph[1], (unsigned)off, (unsigned)(source->len - off));
            return OD_CFG_WALK_MALFORMED;
        }
    }
    if (len > remain - hdr) {
        return OD_CFG_WALK_TRUNCATED;
    }
    *packet = (struct cfg_packet){
        .start = (uint16_t)off,
        .body = {.type = ph[1], .offset = (uint16_t)(off + hdr), .len = len},
    };
    return OD_CFG_WALK_COMPLETE;
}

static bool default_indexed_type(uint8_t type)
{
    switch (type) {
    case OD_PKT_DISPLAY_MODE:
    case OD_PKT_DISPLAY_LUT:
    case OD_PKT_DISPLAY_CAL:
    case OD_PKT_DISPLAY_PANEL:
    case OD_PKT_ACTION_TABLE:
#if OD_CFG_INDEX_CONTROLLER
    case OD_PKT_DISPLAY_CONTROLLER:
#endif
        return true;
    default:
        return false;
    }
}

static bool read_entry_identity(const struct cfg_source *source, od_cfg_entry_t *entry)
{
    uint8_t bytes[2] = {0u, 0u};
    const bool ok = read_source(source, entry->offset, bytes, entry->len >= 2u ? 2u : 1u);

    entry->instance = bytes[0];
    entry->sub = bytes[1];
    return ok;
}

#if OD_CAP_PANEL_CANDIDATES
static void index_alt_entry(od_cfg_index_snapshot_t *index, const od_cfg_entry_t *entry,
                            od_cfg_index_inspection_t *inspection)
{
    const uint8_t sub_mask = entry->type == OD_PKT_DISPLAY_PANEL ? 0u :
                             entry->type == OD_PKT_DISPLAY_LUT ? OD_LUT_SLOT_ID_MASK : 0xFFu;

    if (alt_dropped(index, entry->instance)) {
        return;
    }
    for (unsigned i = 0; i < index->alt_count; ++i) {
        const od_cfg_entry_t *e = &index->entries[OD_CFG_INDEX_MAX - 1u - i];

        if (e->type == entry->type && e->instance == entry->instance &&
            (e->sub & sub_mask) == (entry->sub & sub_mask)) {
            return;
        }
    }
    if (index->count + index->alt_count == OD_CFG_INDEX_MAX) {
        drop_alt(index, entry->instance, inspection);
    } else {
        index->entries[OD_CFG_INDEX_MAX - ++index->alt_count] = *entry;
    }
}

static bool read_alt_entry(const struct cfg_source *source, const od_cfg_entry_t *wrapper,
                           od_cfg_entry_t *entry)
{
    struct DisplayAltHead head;
    uint16_t min_len;

    entry->len = 0u;
    if (wrapper->len < sizeof(head) + 2u) {
        return true;
    }
    if (!read_source(source, wrapper->offset, &head, sizeof(head))) {
        return false;
    }
    switch (head.inner_id) {
    case OD_PKT_DISPLAY_PANEL: min_len = sizeof(struct DisplayPanelHead); break;
    case OD_PKT_DISPLAY_MODE:  min_len = sizeof(struct DisplayModeHead); break;
    case OD_PKT_DISPLAY_LUT:   min_len = sizeof(struct DisplayLutHead); break;
    default: return true;
    }
    const uint16_t len = wrapper->len - sizeof(head);
    if (len < min_len) {
        return true;
    }
    *entry = (od_cfg_entry_t){
        .type = head.inner_id, .offset = (uint16_t)(wrapper->offset + sizeof(head)), .len = len,
    };
    if (!read_entry_identity(source, entry)) {
        return false;
    }
    if (head.instance_number != entry->instance ||
        (entry->type == OD_PKT_DISPLAY_LUT && (entry->sub & 0x70u) != 0u)) {
        entry->len = 0u;
    }
    return true;
}
#endif

struct drive_key {
    uint8_t type, instance, sub;
};

static struct drive_key drive_key(const od_cfg_entry_t *entry, enum od_cfg_lut_match lut_match)
{
    const uint8_t disallowed_lut_bits = 0x70u |
        (lut_match == OD_CFG_LUT_MATCH_PLAIN_SLOT ? OD_LUT_SLOT_COMPRESSED : 0u);
    struct drive_key key = {entry->type, entry->instance, entry->sub};

    switch (entry->type) {
    case OD_PKT_DISPLAY_PANEL: key.sub = 0u; break;
    case OD_PKT_DISPLAY_MODE: break;
    case OD_PKT_DISPLAY_LUT:
        if ((entry->sub & disallowed_lut_bits) != 0u) {
            key.type = 0u;
        }
        key.sub &= OD_LUT_SLOT_ID_MASK;
        break;
    default: key.type = 0u; break;
    }
    return key;
}

static bool same_key(struct drive_key a, struct drive_key b)
{
    return a.type == b.type && a.instance == b.instance && a.sub == b.sub;
}

static bool default_drive_missing(const od_cfg_index_snapshot_t *index, const od_cfg_entry_t *entry,
                                  enum od_cfg_lut_match lut_match)
{
    const struct drive_key key = drive_key(entry, lut_match);
    if (key.type == 0u) {
        return false;
    }
    for (unsigned i = 0; i < index->count; ++i) {
        if (same_key(key, drive_key(&index->entries[i], lut_match))) {
            return false;
        }
    }
    return true;
}

static enum od_cfg_walk_status walk_index(const struct cfg_source *source, od_cfg_index_snapshot_t *index,
                                           uint8_t instance, od_cfg_entry_t *candidate,
                                           enum od_cfg_lut_match lut_match,
                                           od_cfg_index_inspection_t *inspection, uint16_t *displays)
{
    unsigned display_count = 0u;
    const bool checked = inspection != NULL;

    if (source->len < OD_CFG_TLV_HEADER_LEN + OD_CFG_TLV_CRC_LEN) {
        return OD_CFG_WALK_TRUNCATED;
    }
    const uint32_t end = source->len - OD_CFG_TLV_CRC_LEN;
    for (uint32_t off = OD_CFG_TLV_HEADER_LEN; off < end;) {
#if !OD_CAP_PANEL_CANDIDATES
        if (index->count == OD_CFG_INDEX_MAX && !checked) {
            break;
        }
#endif
        struct cfg_packet packet;
        const enum od_cfg_walk_status status = next_packet(source, off, &packet);
        if (status != OD_CFG_WALK_COMPLETE) {
            return status;
        }
        od_cfg_entry_t entry = packet.body;
        off = (uint32_t)entry.offset + entry.len;
        if (displays != NULL && entry.type == OD_PKT_DISPLAY &&
            entry.len == sizeof(struct DisplayConfig) && display_count < OD_CONFIG_MAX_DISPLAYS) {
            displays[display_count++] = entry.offset;
        }
        if (entry.len == 0u) {
            continue;
        }
        /* A short body with an instance byte still wins over a later record. */
        if (entry.type == OD_PKT_DISPLAY_CANDIDATE && candidate != NULL && candidate->len == 0u) {
            if (!read_source(source, entry.offset, &entry.instance, 1u)) {
                return OD_CFG_WALK_IO;
            }
            if (entry.instance == instance) {
                *candidate = entry;
            }
        }
#if OD_CAP_PANEL_CANDIDATES
        if (entry.type == OD_PKT_DISPLAY_ALT) {
            od_cfg_entry_t inner;
            if (!read_alt_entry(source, &entry, &inner)) {
                return OD_CFG_WALK_IO;
            }
            if (inner.len != 0u) {
                index_alt_entry(index, &inner, inspection);
            }
        }
#endif
        if (!default_indexed_type(entry.type)) {
            if (source->payload.p == NULL && entry.type >= OD_CFG_TLV_LEN_PREFIXED_MIN &&
#if OD_CAP_PANEL_CANDIDATES
                entry.type != OD_PKT_DISPLAY_ALT && entry.type != OD_PKT_DISPLAY_CANDIDATE) {
#else
                (entry.type != OD_PKT_DISPLAY_CANDIDATE || !checked)) {
#endif
                od_log_info("cfg index: skipping unknown 0x%02X (%u B) at %u",
                            (unsigned)entry.type, (unsigned)entry.len, (unsigned)packet.start);
            }
            continue;
        }
        if (index->count == OD_CFG_INDEX_MAX && !checked) {
            continue;
        }
        if (!read_entry_identity(source, &entry) && checked) {
            return OD_CFG_WALK_IO;
        }
        if (checked && entry.type == OD_PKT_DISPLAY_PANEL &&
            entry.instance == instance && inspection->panel.len == 0u) {
            inspection->panel = entry;
            inspection->panel_dropped = index->count == OD_CFG_INDEX_MAX;
        }
        if (index->count == OD_CFG_INDEX_MAX) {
            inspection->overflow = true;
            const bool missing = default_drive_missing(index, &entry, lut_match);
            inspection->any_drive_dropped |= missing;
            inspection->default_drive_dropped |= entry.instance == instance && missing;
        } else {
#if OD_CAP_PANEL_CANDIDATES
            if (index->count + index->alt_count == OD_CFG_INDEX_MAX) {
                drop_alt(index, index->entries[OD_CFG_INDEX_MAX - index->alt_count].instance, inspection);
            }
#endif
            index->entries[index->count++] = entry;
        }
    }
    return OD_CFG_WALK_COMPLETE;
}

static int build_index(uint8_t instance, od_cfg_entry_t *candidate,
                       enum od_cfg_lut_match lut_match, od_cfg_index_inspection_t *inspection)
{
    struct cfg_source source = {0};
    s_gen = od_config_store_generation();
    enum od_cfg_walk_status status = open_committed(&source);
    const bool opened = status == OD_CFG_WALK_COMPLETE;

    memset(&s_index, 0, sizeof s_index);
    s_blob_len = source.len;
    if (candidate != NULL) {
        candidate->len = 0u;
    }
    if (opened) {
        status = walk_index(&source, &s_index, instance, candidate, lut_match, inspection, NULL);
    }
#if OD_CAP_PANEL_CANDIDATES
    /* An interrupted walk cannot establish that an alternate set is complete. */
    if (status != OD_CFG_WALK_COMPLETE) {
        s_index.alt_count = 0u;
    }
#endif
    if (inspection != NULL) {
#if OD_CAP_PANEL_CANDIDATES
        inspection->alternate_dropped = alt_dropped(&s_index, instance);
#endif
        inspection->generation = s_gen;
        inspection->status = (s_gen & 1u) != 0u || !od_cfg_index_current()
                           ? OD_CFG_WALK_CHANGED : status;
    } else if (s_index.count == OD_CFG_INDEX_MAX) {
        od_log_warn("cfg index: full at %u entries, rest of the config not indexed",
                    (unsigned)s_index.count);
    }
    return opened ? (int)s_index.count : -1;
}

void od_cfg_index_build_checked(uint8_t instance, enum od_cfg_lut_match lut_match,
                                od_cfg_index_inspection_t *out)
{
    *out = (od_cfg_index_inspection_t){0};
    (void)build_index(instance, &out->candidate, lut_match, out);
}

#if OD_CAP_IMGSTORE
void od_cfg_index_snapshot(uint8_t instance, enum od_cfg_lut_match lut_match,
                           od_cfg_index_snapshot_t *index, od_cfg_index_inspection_t *out)
{
    const uint32_t generation = od_config_store_generation();
    struct cfg_source source = {0};

    memset(index, 0, sizeof *index);
    *out = (od_cfg_index_inspection_t){.generation = generation};
    out->status = open_committed(&source);
    if (out->status == OD_CFG_WALK_COMPLETE) {
        out->status = walk_index(&source, index, instance, &out->candidate, lut_match, out, NULL);
    }
#if OD_CAP_PANEL_CANDIDATES
    out->alternate_dropped = alt_dropped(index, instance);
#endif
    if ((generation & 1u) != 0u || generation != od_config_store_generation()) {
        out->status = OD_CFG_WALK_CHANGED;
    }
}

const od_cfg_entry_t *od_cfg_snapshot_entry(const od_cfg_index_snapshot_t *index, uint8_t instance,
                                             bool alternate, unsigned i)
{
    const od_cfg_entry_t *e = NULL;
    if (!alternate && i < index->count) {
        e = &index->entries[i];
    }
#if OD_CAP_PANEL_CANDIDATES
    if (alternate && i < index->alt_count && !alt_dropped(index, instance)) {
        e = &index->entries[OD_CFG_INDEX_MAX - 1u - i];
    }
#endif
    return e != NULL && e->instance == instance ? e : NULL;
}
#endif

int od_cfg_index_count(void) { return (int)s_index.count; }

const od_cfg_entry_t *od_cfg_index_entry(int i)
{
    return (i >= 0 && i < (int)s_index.count) ? &s_index.entries[i] : NULL;
}

int od_cfg_index_build(void)
{
    return build_index(0u, NULL, OD_CFG_LUT_MATCH_SLOT_ID, NULL);
}

#if OD_CAP_PANEL_CANDIDATES
int od_cfg_index_build_for_candidate(uint8_t instance, od_cfg_entry_t *candidate)
{
    return build_index(instance, candidate, OD_CFG_LUT_MATCH_SLOT_ID, NULL);
}

const od_cfg_entry_t *od_cfg_alt_entry(uint8_t instance, int i)
{
    if (i < 0 || i >= s_index.alt_count || !od_cfg_index_current() || alt_dropped(&s_index, instance)) {
        return NULL;
    }
    const od_cfg_entry_t *e = &s_index.entries[OD_CFG_INDEX_MAX - 1u - (unsigned)i];
    return e->instance == instance ? e : NULL;
}

int od_cfg_alt_slot_limit(uint8_t instance)
{
    for (int i = 0; i < s_index.alt_count; ++i) {
        if (od_cfg_alt_entry(instance, i) != NULL) {
            return s_index.alt_count;
        }
    }
    return 0;
}
#endif

const od_cfg_entry_t *od_cfg_find(uint8_t type, uint8_t nth)
{
    uint8_t seen = 0;
    for (uint8_t i = 0; i < s_index.count; i++) {
        if (s_index.entries[i].type == type) {
            if (seen == nth) {
                return &s_index.entries[i];
            }
            seen++;
        }
    }
    return NULL;
}

uint32_t od_cfg_read(const od_cfg_entry_t *e, uint16_t off, uint8_t *dst, uint16_t len)
{
    if (e == NULL || dst == NULL || off >= e->len) {
        return 0u;
    }
    uint16_t avail = (uint16_t)(e->len - off);
    if (len > avail) {
        len = avail;
    }
    if (!read_payload((uint32_t)e->offset + off, dst, len)) {
        return 0u;
    }
    return len;
}

uint32_t od_cfg_blob_len(void) { return s_blob_len; }

bool od_cfg_index_current(void) { return s_gen == od_config_store_generation(); }

/* 0xAE body: [instance][mode_index][name:12][color_scheme][passes]... */
#define MODE0_OFF_SCHEME 14u

bool od_cfg_has_drive_data(uint8_t instance, uint8_t color_scheme)
{
    const od_cfg_entry_t *panel = NULL;
    const od_cfg_entry_t *mode0 = NULL;
    uint8_t h[2];

#if OD_CONFIG_STORE_LOCKING
    /* Discovery can run while a panel worker is using s_index. */
    struct cfg_source source;
    od_cfg_index_snapshot_t snapshot = {0};
    const od_cfg_index_snapshot_t *index = &snapshot;
    if (open_committed(&source) != OD_CFG_WALK_COMPLETE) {
        return false;
    }
    (void)walk_index(&source, &snapshot, instance, NULL, OD_CFG_LUT_MATCH_SLOT_ID, NULL, NULL);
#else
    const od_cfg_index_snapshot_t *index = &s_index;
    if (od_cfg_index_build() < 0) {
        return false;
    }
#endif
    for (int i = 0; i < (int)index->count; i++) {
        const od_cfg_entry_t *e = &index->entries[i];

        if (e->instance != instance) {
            continue;
        }
        /* First match wins, as everywhere else: a short first copy is not rescued by a later
         * one. */
        if (e->type == OD_PKT_DISPLAY_PANEL && panel == NULL) {
            panel = e;
        } else if (e->type == OD_PKT_DISPLAY_MODE && e->sub == 0u && mode0 == NULL) {
            mode0 = e;
        }
    }
    if (panel == NULL || panel->len < sizeof(struct DisplayPanelHead) || mode0 == NULL ||
        mode0->len <= sizeof(struct DisplayModeHead) ||
        od_cfg_read(mode0, MODE0_OFF_SCHEME, h, sizeof h) != sizeof h) {
        return false;
    }
    /* Mode 0 is what a client that knows nothing about modes gets: single pass, in the 0x20
     * scheme's 2.x pixel format (0xFF = the panel's own). */
    return h[1] == 1u && (h[0] == 0xFFu || h[0] == color_scheme);
}

static bool map_variable(uint8_t scheme)
{
    return scheme == OD_COLOR_SCHEME_GRAY4 || scheme == OD_COLOR_SCHEME_BWRY;
}

static bool read_map(const struct cfg_source *source, const od_cfg_entry_t *panel,
                     uint8_t scheme, uint16_t panel_ic, uint8_t map[4])
{
    struct DisplayPanelHead head;
    const bool gray4 = scheme == OD_COLOR_SCHEME_GRAY4;
    const bool reverse = panel_ic == 0x0028u || panel_ic == 0x0048u;
    const uint8_t fallback[] = {gray4 ? 3u : 0u, gray4 && reverse ? 2u : 1u,
                                gray4 && reverse ? 1u : 2u, gray4 ? 0u : 3u};

    memcpy(map, fallback, sizeof fallback);
    if (panel == NULL || panel->len < sizeof head) {
        return true;
    }
    if (!read_source(source, panel->offset, &head, sizeof head)) {
        return false;
    }
    if (!gray4 || (head.panel_flags & OD_PANEL_FLAG_GRAY4_MAP) != 0u) {
        for (unsigned i = 0; i < 4u; ++i) {
            map[i] = head.code_map[i] & 3u;
        }
    }
    return true;
}

static uint8_t pack_map(const uint8_t map[4])
{
    return (uint8_t)(map[0] | (map[1] << 2) | (map[2] << 4) | (map[3] << 6));
}

static const od_cfg_entry_t *indexed_panel(const od_cfg_index_snapshot_t *index, uint8_t instance)
{
    for (unsigned i = 0u; i < index->count; ++i) {
        const od_cfg_entry_t *e = &index->entries[i];
        if (e->type == OD_PKT_DISPLAY_PANEL && e->instance == instance) {
            return e;
        }
    }
    return NULL;
}

void od_cfg_gray4_code_map(uint8_t instance, uint16_t panel_ic, uint8_t out[4])
{
    const struct cfg_source source = {0};
    (void)od_cfg_index_build();
    (void)read_map(&source, indexed_panel(&s_index, instance), OD_COLOR_SCHEME_GRAY4, panel_ic, out);
}

static void frame_identity(const struct DisplayConfig *d, uint8_t map, od_mut_span_t out)
{
    uint16_t width = 0u;
    uint16_t stride = 0u;

    if (d->frame_split == OD_FRAME_SPLIT_HALVES) {
        width = d->part_width != 0u ? d->part_width : d->pixel_width / 2u;
        stride = d->part_stride != 0u ? d->part_stride : width;
    }
    const uint8_t identity[] = {
        (uint8_t)d->pixel_width, (uint8_t)(d->pixel_width >> 8),
        (uint8_t)d->pixel_height, (uint8_t)(d->pixel_height >> 8),
        (uint8_t)width, (uint8_t)(width >> 8), (uint8_t)stride, (uint8_t)(stride >> 8),
        d->color_scheme, d->frame_split, d->frame_scan, d->plane_invert, d->pixel_pack, d->row_order,
        map,
    };

    _Static_assert(sizeof identity == OD_CFG_FRAME_IDENTITY_SIZE, "ODF identity size");
    memcpy(out.p, identity, sizeof identity);
}

bool od_cfg_frame_identity_bytes(const struct DisplayConfig *d, od_mut_span_t out)
{
    const struct cfg_source source = {0};
    uint8_t map[4] = {0};

    if (d == NULL || !od_span_has(od_mut_span_const(out), OD_CFG_FRAME_IDENTITY_SIZE)) {
        return false;
    }
    if (map_variable(d->color_scheme)) {
        (void)od_cfg_index_build();
        (void)read_map(&source, indexed_panel(&s_index, d->instance_number),
                       d->color_scheme, d->panel_ic_type, map);
    }
    frame_identity(d, pack_map(map), out);
    return true;
}

#if OD_CAP_IMGSTORE
bool od_cfg_frame_identity_from_panel(const struct DisplayConfig *display,
                                     const od_cfg_entry_t *panel, od_mut_span_t out)
{
    const struct cfg_source source = {0};
    uint8_t map[4] = {0};
    if (!od_span_has(od_mut_span_const(out), OD_CFG_FRAME_IDENTITY_SIZE) ||
        (map_variable(display->color_scheme) &&
         !read_map(&source, panel, display->color_scheme, display->panel_ic_type, map))) {
        return false;
    }
    frame_identity(display, pack_map(map), out);
    return true;
}
#endif

uint32_t od_cfg_frame_identity(const struct DisplayConfig *d)
{
    uint8_t identity[OD_CFG_FRAME_IDENTITY_SIZE];

    return od_cfg_frame_identity_bytes(d, od_mut_span_make(identity, sizeof identity)) ?
           od_config_store_crc32(identity, sizeof identity) : 0u;
}

static bool frame_evidence(const struct cfg_source *source, const struct DisplayConfig *display,
                           const od_cfg_entry_t *legacy, const od_cfg_entry_t *checked,
                           od_cfg_frame_evidence_t *out)
{
    uint8_t map[4] = {0};
    uint8_t identity[OD_CFG_FRAME_IDENTITY_SIZE];

    out->map_variable = map_variable(display->color_scheme);
    if (out->map_variable &&
        !read_map(source, legacy, display->color_scheme, display->panel_ic_type, map)) {
        return false;
    }
    frame_identity(display, pack_map(map), od_mut_span_make(identity, sizeof identity));
    out->map_prefix_crc = od_config_store_crc32(identity, sizeof identity - 1u);
    out->legacy_crc = od_config_store_crc32_update(out->map_prefix_crc, &identity[sizeof identity - 1u], 1u);
    out->checked_crc = out->legacy_crc;
    if (out->map_variable && legacy != checked) {
        if (!read_map(source, checked, display->color_scheme, display->panel_ic_type, map)) {
            return false;
        }
        const uint8_t code = pack_map(map);
        out->checked_crc = od_config_store_crc32_update(out->map_prefix_crc, &code, 1u);
    }
    return true;
}

static bool candidate_readable(const struct cfg_source *source, const od_cfg_entry_t *candidate)
{
    uint8_t bytes[32];

    for (uint32_t off = 0u; off < candidate->len;) {
        const uint32_t remain = candidate->len - off;
        const uint32_t n = remain < sizeof bytes ? remain : sizeof bytes;
        if (!read_source(source, candidate->offset + off, bytes, n)) {
            return false;
        }
        off += n;
    }
    return true;
}

bool od_cfg_frame_evidence(const struct DisplayConfig *display, enum od_cfg_lut_match lut_match,
                           uint32_t generation, enum od_cfg_executor_map executor,
                           od_cfg_frame_evidence_t *out)
{
    struct cfg_source source = {0};
    od_cfg_index_snapshot_t index = {0};
    od_cfg_index_inspection_t inspection = {0};
    od_cfg_frame_evidence_t evidence = {.generation = generation};

    if (display == NULL || out == NULL ||
        (executor != OD_CFG_EXECUTOR_INDEXED && executor != OD_CFG_EXECUTOR_FULL) ||
        (generation & 1u) != 0u || generation != od_config_store_generation() ||
        open_committed(&source) != OD_CFG_WALK_COMPLETE ||
        walk_index(&source, &index, display->instance_number, &inspection.candidate,
                   lut_match, &inspection, NULL) != OD_CFG_WALK_COMPLETE ||
        !candidate_readable(&source, &inspection.candidate)) {
        return false;
    }
    const od_cfg_entry_t *legacy = indexed_panel(&index, display->instance_number);
    const od_cfg_entry_t *checked = inspection.panel_dropped ? &inspection.panel : legacy;
    if (!frame_evidence(&source, display, legacy, checked, &evidence) ||
        generation != od_config_store_generation()) {
        return false;
    }
    evidence.executor_crc = executor == OD_CFG_EXECUTOR_INDEXED ? evidence.legacy_crc : evidence.checked_crc;
    *out = evidence;
    return true;
}

#if OD_CAP_IMGSTORE
struct cfg_generation {
    struct cfg_source source;
#if OD_CAP_PANEL_CANDIDATES
    od_cfg_index_snapshot_t index;
#else
    /* Two generations stay live across NVS reads. Without alternates only the
     * lookup keys and the last indexed offset are needed for coverage. */
    struct drive_key keys[OD_CFG_INDEX_MAX];
    uint16_t last;
#endif
    bool overflow;
    bool required_dropped;
    uint16_t displays[OD_CONFIG_MAX_DISPLAYS];
    uint8_t instances[OD_CONFIG_MAX_DISPLAYS];
    od_cfg_entry_t panels[OD_CONFIG_MAX_DISPLAYS];
};

#if OD_CAP_PANEL_CANDIDATES
static bool walk_generation(struct cfg_generation *gen, enum od_cfg_lut_match lut_match)
{
    od_cfg_index_inspection_t inspection = {0};
    if (walk_index(&gen->source, &gen->index, 0u, NULL, lut_match, &inspection, gen->displays) !=
        OD_CFG_WALK_COMPLETE) {
        return false;
    }
    gen->overflow = inspection.overflow;
    gen->required_dropped = inspection.any_drive_dropped;
    return true;
}
#else
static bool missing_key(const struct cfg_generation *gen, const od_cfg_entry_t *entry,
                        enum od_cfg_lut_match lut_match)
{
    const struct drive_key key = drive_key(entry, lut_match);
    if (key.type == 0u) {
        return false;
    }
    for (unsigned i = 0u; i < OD_CFG_INDEX_MAX; ++i) {
        if (same_key(key, gen->keys[i])) {
            return false;
        }
    }
    return true;
}

static bool walk_generation(struct cfg_generation *gen, enum od_cfg_lut_match lut_match)
{
    unsigned count = 0u, displays = 0u;

    if (gen->source.len < OD_CFG_TLV_HEADER_LEN + OD_CFG_TLV_CRC_LEN) {
        return false;
    }
    const uint32_t end = gen->source.len - OD_CFG_TLV_CRC_LEN;
    for (uint32_t off = OD_CFG_TLV_HEADER_LEN; off < end;) {
        struct cfg_packet packet;
        od_cfg_entry_t *entry = &packet.body;
        if (next_packet(&gen->source, off, &packet) != OD_CFG_WALK_COMPLETE) {
            return false;
        }
        off = (uint32_t)entry->offset + entry->len;
        if (entry->type == OD_PKT_DISPLAY && entry->len == sizeof(struct DisplayConfig) &&
            displays < OD_CONFIG_MAX_DISPLAYS) {
            gen->displays[displays++] = entry->offset;
        }
        if (entry->len == 0u || !default_indexed_type(entry->type)) {
            continue;
        }
        if (!read_entry_identity(&gen->source, entry)) {
            return false;
        }
        if (count < OD_CFG_INDEX_MAX) {
            gen->keys[count++] = drive_key(entry, lut_match);
            gen->last = entry->offset;
        } else {
            gen->overflow = true;
            gen->required_dropped |= missing_key(gen, entry, lut_match);
        }
    }
    return true;
}
#endif

enum cfg_coverage {
    CFG_NOT_DROPPED,
    CFG_DROPPED,
    CFG_REQUIRED_DROPPED,
};

static bool read_packet_coverage(struct cfg_generation *gen, struct cfg_packet *packet,
                                 enum od_cfg_lut_match lut_match, enum cfg_coverage *coverage)
{
    od_cfg_entry_t *entry = &packet->body;

    *coverage = CFG_NOT_DROPPED;
    if (entry->len == 0u) {
        return true;
    }
    if (entry->type == OD_PKT_DISPLAY_CANDIDATE) {
        return read_entry_identity(&gen->source, entry);
    }
#if OD_CAP_PANEL_CANDIDATES
    if (entry->type == OD_PKT_DISPLAY_ALT) {
        od_cfg_entry_t inner;
        if (!read_alt_entry(&gen->source, entry, &inner)) {
            return false;
        }
        if (inner.len != 0u && alt_dropped(&gen->index, inner.instance)) {
            *coverage = CFG_REQUIRED_DROPPED;
        }
        return true;
    }
#endif
    if (!default_indexed_type(entry->type)) {
        return true;
    }
    if (!read_entry_identity(&gen->source, entry)) {
        return false;
    }
    if (entry->type == OD_PKT_DISPLAY_PANEL) {
        for (unsigned i = 0u; i < OD_CONFIG_MAX_DISPLAYS && gen->displays[i] != 0u; ++i) {
            if (entry->instance == gen->instances[i] && gen->panels[i].len == 0u) {
                gen->panels[i] = *entry;
            }
        }
    }
#if OD_CAP_PANEL_CANDIDATES
    if (gen->index.count == OD_CFG_INDEX_MAX &&
        entry->offset > gen->index.entries[OD_CFG_INDEX_MAX - 1u].offset) {
        *coverage = default_drive_missing(&gen->index, entry, lut_match) ?
                    CFG_REQUIRED_DROPPED : CFG_DROPPED;
    }
#else
    if (entry->offset > gen->last) {
        *coverage = missing_key(gen, entry, lut_match) ? CFG_REQUIRED_DROPPED : CFG_DROPPED;
    }
#endif
    return true;
}

static bool packet_equal(const struct cfg_source *old, const struct cfg_packet *a,
                         const struct cfg_source *candidate, const struct cfg_packet *b)
{
    uint32_t len = (uint32_t)a->body.offset + a->body.len - a->start;
    uint32_t off = 0u;
    uint8_t bytes[32];

    if (a->body.type != b->body.type || a->body.len != b->body.len || b->start == 0u) {
        return false;
    }
    while (off < len) {
        const uint32_t n = len - off < sizeof bytes ? len - off : sizeof bytes;
        if (!read_source(old, a->start + off, bytes, n) ||
            memcmp(bytes, candidate->payload.p + b->start + off, n) != 0) {
            return false;
        }
        off += n;
    }
    return true;
}

static bool read_instances(struct cfg_generation *gen)
{
    for (unsigned i = 0u; i < OD_CONFIG_MAX_DISPLAYS && gen->displays[i] != 0u; ++i) {
        if (!read_source(&gen->source, gen->displays[i], &gen->instances[i], 1u)) {
            return false;
        }
    }
    return true;
}

static bool generation_frame_evidence(const struct cfg_generation *gen, unsigned i,
                                      od_cfg_frame_evidence_t *out)
{
    struct DisplayConfig display;

    if (!read_source(&gen->source, gen->displays[i], &display, sizeof display)) {
        return false;
    }
    const od_cfg_entry_t *checked = &gen->panels[i];
#if OD_CAP_PANEL_CANDIDATES
    const od_cfg_entry_t *legacy = indexed_panel(&gen->index, display.instance_number);
#else
    /* The first panel found during the paired walk serves both views if it fit. */
    const od_cfg_entry_t *legacy = checked->len != 0u && checked->offset <= gen->last ? checked : NULL;
#endif
    return frame_evidence(&gen->source, &display, legacy, checked->len != 0u ? checked : NULL, out);
}

static bool same_frame_identities(const struct cfg_generation *old, const struct cfg_generation *next)
{
    for (unsigned i = 0u; i < OD_CONFIG_MAX_DISPLAYS; ++i) {
        if (old->displays[i] == 0u && next->displays[i] == 0u) {
            return true;
        }
        od_cfg_frame_evidence_t a, b;
        if (old->displays[i] == 0u || next->displays[i] == 0u ||
            old->instances[i] != next->instances[i] ||
            !generation_frame_evidence(old, i, &a) || !generation_frame_evidence(next, i, &b) ||
            a.legacy_crc != b.legacy_crc || a.checked_crc != b.checked_crc) {
            return false;
        }
    }
    return true;
}

static bool admit_overflow(struct cfg_generation *next, enum od_cfg_lut_match lut_match)
{
    struct cfg_generation old = {0};

    const enum od_cfg_walk_status status = open_committed(&old.source);
    if (status == OD_CFG_WALK_ABSENT) {
        return !next->required_dropped;
    }
    if (status != OD_CFG_WALK_COMPLETE || !walk_generation(&old, lut_match)) {
        return false;
    }
    if (!old.overflow) {
        return !next->required_dropped;
    }
    if (old.required_dropped && !next->required_dropped) {
        return true;
    }
    if (!read_instances(&old) || !read_instances(next)) {
        return false;
    }

    /* Pair records by ordinal, preserving the bytes of over-capacity records even when
     * changes earlier in the config move them to a different byte offset. */
    const uint32_t old_end = old.source.len - OD_CFG_TLV_CRC_LEN;
    const uint32_t next_end = next->source.len - OD_CFG_TLV_CRC_LEN;
    uint32_t old_off = OD_CFG_TLV_HEADER_LEN;
    uint32_t next_off = OD_CFG_TLV_HEADER_LEN;
    while (old_off < old_end || next_off < next_end) {
        struct cfg_packet a = {0}, b = {0};
        enum cfg_coverage before = CFG_NOT_DROPPED, after = CFG_NOT_DROPPED;

        if (old_off < old_end) {
            if (next_packet(&old.source, old_off, &a) != OD_CFG_WALK_COMPLETE ||
                !read_packet_coverage(&old, &a, lut_match, &before)) {
                return false;
            }
            old_off = (uint32_t)a.body.offset + a.body.len;
        }
        if (next_off < next_end) {
            if (next_packet(&next->source, next_off, &b) != OD_CFG_WALK_COMPLETE ||
                !read_packet_coverage(next, &b, lut_match, &after)) {
                return false;
            }
            next_off = (uint32_t)b.body.offset + b.body.len;
        }
        if ((after == CFG_REQUIRED_DROPPED && before != CFG_REQUIRED_DROPPED) ||
            (before != CFG_NOT_DROPPED && !packet_equal(&old.source, &a, &next->source, &b))) {
            return false;
        }
    }
    return same_frame_identities(&old, next);
}

/* Keep the compact index off the caller's stack during the separate CMAC check. */
#if !OD_CAP_PANEL_CANDIDATES && (defined(__GNUC__) || defined(__clang__))
__attribute__((noinline))
#endif
bool od_cfg_index_admit(od_span_t payload, enum od_cfg_lut_match lut_match, uint32_t *generation)
{
    if (generation == NULL || !od_span_valid(payload) || payload.n > OD_CONFIG_MAX_SIZE) {
        return false;
    }
    struct cfg_generation next = {.source = {.payload = payload, .len = (uint32_t)payload.n}};
    const uint32_t before = od_config_store_generation();

    if ((before & 1u) != 0u ||
        !walk_generation(&next, lut_match) ||
        (next.overflow && !admit_overflow(&next, lut_match)) ||
        before != od_config_store_generation()) {
        return false;
    }
    *generation = before;
    return true;
}
#endif
