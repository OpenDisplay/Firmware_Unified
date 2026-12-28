/* od_cfg_index -- a MAP of the stored config, not a copy of it.
 *
 * The drive packets are too big to keep resident: a single waveform is 539 bytes and a BG22
 * carries 32 KB of RAM in total. So this keeps one 6-byte entry per indexed packet -- the
 * 0xAE-0xB2 range; legacy (< 0x80) packets are stepped over, never recorded -- what it is,
 * which instance, where its body starts and how long it is -- and anything that needs bytes
 * reads them on demand through od_hal_nvs, which takes a read offset for exactly this reason.
 * 32 entries is 192 bytes.
 *
 * THE MEDIUM IS THE SOURCE OF TRUTH, NOT A BUFFER. Indexing the config assembler's workspace
 * would be cheaper -- the payload is already sitting there after a load -- but that buffer is
 * reused while a client is writing a new config, so a read during an upload would return
 * bytes from a half-assembled record. Wrong bytes, not a failure. Reading through the HAL
 * cannot do that.
 *
 * WHY AN INDEX AND NOT A RE-WALK. Re-walking means re-reading and re-parsing for every field,
 * and the walk has to stop at the first unknown legacy id. An index is built once, so a later
 * lookup is a bounds check and one partial read.
 *
 * THE ENTRIES ARE OFFSETS, SO THEY GO STALE. Rebuild after any config write. Two configs that
 * both carry drive packets will resolve old offsets to plausible-looking wrong bytes rather
 * than to an error.
 */
#ifndef OD_CFG_INDEX_H
#define OD_CFG_INDEX_H

#include <stdbool.h>
#include <stdint.h>

#include "od_caps.h"
#include "od_span.h"
#include "opendisplay_structs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OD_CFG_INDEX_MAX 32u

/* 0xB3 display_controller (OD_PKT_DISPLAY_CONTROLLER, opendisplay_structs.h; docs/
 * CONFIG_DRIVEN_DISPLAY.md, "Built-in controller drivers"). Indexed only where a target sets
 * OD_CFG_INDEX_CONTROLLER=1; everywhere else it is skipped like any unknown length-prefixed id. */
#ifndef OD_CFG_INDEX_CONTROLLER
#define OD_CFG_INDEX_CONTROLLER 0
#endif

typedef struct {
    uint8_t  type;      /* config packet id: 0xAE..0xB2 */
    uint8_t  instance;  /* instance_number -- body[0], NOT the header byte */
    uint8_t  sub;       /* body[1]: mode_index for 0xAE, lut_slot for 0xAF */
    uint16_t offset;    /* byte offset of the packet BODY within the payload */
    uint16_t len;       /* body length in bytes */
} od_cfg_entry_t;

typedef struct od_cfg_index_snapshot {
    od_cfg_entry_t entries[OD_CFG_INDEX_MAX];
    uint8_t count;
#if OD_CAP_PANEL_CANDIDATES
    uint8_t alt_count;
    uint8_t alt_dropped[32];
#endif
} od_cfg_index_snapshot_t;

/* IDENTITY IS IN THE BODY, NOT THE HEADER.
 *
 * A packet is [packet_number][packet_type][body]. It is tempting to read packet_number as the
 * instance, and py-opendisplay's serializer does write the instance index there -- but the web
 * toolbox writes a RUNNING COUNTER, and the shipping parsers read neither: they take
 * instance_number from body[0]. So packet_number is a don't-care byte that two writers already
 * disagree about, and matching on it would make a config built by the toolbox fail to find its
 * own packets. */

/* Build the index by walking the stored record once.
 * Returns the entry count, or -1 if nothing is stored or the record header is not ours. */
int od_cfg_index_build(void);

enum od_cfg_walk_status {
    OD_CFG_WALK_COMPLETE,
    OD_CFG_WALK_ABSENT,
    OD_CFG_WALK_TRUNCATED,
    OD_CFG_WALK_MALFORMED,
    OD_CFG_WALK_IO,
    OD_CFG_WALK_CHANGED,
};

/* Rule used by the caller's default-drive LUT lookup. */
enum od_cfg_lut_match {
    OD_CFG_LUT_MATCH_SLOT_ID,    /* match low slot bits when reserved bits are clear */
    OD_CFG_LUT_MATCH_PLAIN_SLOT, /* match the plain slot byte exactly */
};

#ifndef OD_CFG_DEFAULT_LUT_MATCH
#define OD_CFG_DEFAULT_LUT_MATCH OD_CFG_LUT_MATCH_SLOT_ID
#endif

typedef struct {
    enum od_cfg_walk_status status;
    uint32_t generation;
    od_cfg_entry_t panel;      /* first B1 for this display, including a short body */
    od_cfg_entry_t candidate;  /* first B4 for this display, including a short body */
    bool overflow;             /* an index entry was dropped for lack of space */
    bool panel_dropped;
    bool default_drive_dropped; /* a first B1, AE mode or AF matching lut_match was dropped */
    bool any_drive_dropped;     /* any display lost a required default or alternate entry */
    bool alternate_dropped;     /* this display's indexed alternate set lost space */
} od_cfg_index_inspection_t;

/* Build the resident index and inspect all packet boundaries up to the CRC, including packets
 * beyond the index capacity. Only COMPLETE establishes evidence. A zero entry length then
 * means that no record matched. This checks framing and identity reads. Interpret selected
 * bodies separately and use the offsets only while the reported generation is current. */
void od_cfg_index_build_checked(uint8_t instance, enum od_cfg_lut_match lut_match,
                                od_cfg_index_inspection_t *out);

#if OD_CAP_IMGSTORE
/* Inspect the full generation without changing the index used by an active driver. */
void od_cfg_index_snapshot(uint8_t instance, enum od_cfg_lut_match lut_match,
                           od_cfg_index_snapshot_t *index, od_cfg_index_inspection_t *out);
const od_cfg_entry_t *od_cfg_snapshot_entry(const od_cfg_index_snapshot_t *index, uint8_t instance,
                                             bool alternate, unsigned i);
#endif

int od_cfg_index_count(void);
const od_cfg_entry_t *od_cfg_index_entry(int i);

#if OD_CAP_PANEL_CANDIDATES
/* Also record the first candidate with this instance, or leave candidate->len zero. */
int od_cfg_index_build_for_candidate(uint8_t instance, od_cfg_entry_t *candidate);
/* Iterate the shared alternate slots for one display. The limit spans all displays' slots,
 * or is zero if this display has no available set. Entry returns NULL for other displays'
 * slots. Returned entries describe the inner packet body. */
int od_cfg_alt_slot_limit(uint8_t instance);
const od_cfg_entry_t *od_cfg_alt_entry(uint8_t instance, int i);
#endif

/* Find the Nth packet of a type (nth is 0-based). NULL when there is no such packet. */
const od_cfg_entry_t *od_cfg_find(uint8_t type, uint8_t nth);

/* Read `len` bytes of a packet body starting at `off` within that body. Returns bytes read.
 * This is the ONLY way to get config bytes through this module -- there is no resident copy
 * to hand out a pointer into. */
uint32_t od_cfg_read(const od_cfg_entry_t *e, uint16_t off, uint8_t *dst, uint16_t len);

/* Whether no config write or clear has happened since the last build (od_config_store's
 * generation). False means the offsets describe a previous config: rebuild before reading. */
bool od_cfg_index_current(void);

/* Payload length of the stored config, for diagnostics. */
uint32_t od_cfg_blob_len(void);

/* Builds a private index when OD_CONFIG_STORE_LOCKING is set, otherwise rebuilds the live one.
 * Can display `instance` be driven by a client that knows nothing
 * about modes? True when its first 0xB1 has a full head and its first 0xAE with mode_index 0
 * has a sequence, is single-pass and renders `color_scheme` (DisplayConfig 0x20's, or 0xFF).
 * False is the "needs migration" state: a 2.x config, or a 3.x config breaking the mode-0
 * invariant (docs/CONFIG_DRIVEN_DISPLAY.md, "Mode conventions"). */
bool od_cfg_has_drive_data(uint8_t instance, uint8_t color_scheme);

/* Rebuilds the index, then fills `out[level]` (level 0 black .. 3 white) with the 2-bit
 * GRAY4 panel code for display `instance`. The 0xB1 code_map is used only when its panel_flags
 * carry OD_PANEL_FLAG_GRAY4_MAP; otherwise (or without a 0xB1) the standard fallback applies:
 * (3,2,1,0) for panel_ic 0x0028 and 0x0048, (3,1,2,0) for every other panel. A 0xB1 without the
 * flag holds the BWRY identity map, which read as a GRAY4 map would invert the panel. */
void od_cfg_gray4_code_map(uint8_t instance, uint16_t panel_ic, uint8_t out[4]);

struct DisplayConfig;
#define OD_CFG_FRAME_IDENTITY_SIZE 15u

/* Serializes the legacy ODF1 identity into a span of at least 15 bytes. */
bool od_cfg_frame_identity_bytes(const struct DisplayConfig *d, od_mut_span_t out);

#if OD_CAP_IMGSTORE
/* Serialize the base identity using a checked first default panel record (or proven absence). */
bool od_cfg_frame_identity_from_panel(const struct DisplayConfig *display,
                                     const od_cfg_entry_t *panel, od_mut_span_t out);
#endif

/* CRC of the 15 ODF replay-identity bytes for a validated display layout. */
uint32_t od_cfg_frame_identity(const struct DisplayConfig *d);

enum od_cfg_executor_map {
    OD_CFG_EXECUTOR_UNKNOWN,
    OD_CFG_EXECUTOR_INDEXED,
    OD_CFG_EXECUTOR_FULL,
};

typedef struct {
    uint32_t generation;
    uint32_t legacy_crc;
    uint32_t checked_crc;
    uint32_t executor_crc;
    uint32_t map_prefix_crc; /* CRC of the identity bytes preceding the map byte. */
    bool map_variable;
} od_cfg_frame_evidence_t;

/* The caller supplies the generation of the loaded display and proves which default map its
 * ordinary executor selects. Hold that generation and the execution policy through store use.
 * False leaves out untouched. Missing or short panels use the defined fallback only after
 * a complete walk. */
bool od_cfg_frame_evidence(const struct DisplayConfig *display, enum od_cfg_lut_match lut_match,
                           uint32_t generation, enum od_cfg_executor_map executor,
                           od_cfg_frame_evidence_t *out);

#if OD_CAP_IMGSTORE
/* Validates a proposed config without replacing the live index. Commit only if *generation
 * is still current under the store lock. A refusal leaves *generation untouched. */
bool od_cfg_index_admit(od_span_t payload, enum od_cfg_lut_match lut_match, uint32_t *generation);
#endif

#ifdef __cplusplus
}
#endif
#endif /* OD_CFG_INDEX_H */
