/* See od_epd_cfg.h. The packet offsets below are asserted against the wire structs. */
#include "od_epd_cfg.h"

#include "od_cfg_index.h"
#include "od_config_store.h"
#include "od_epd.h"
#include "od_epd_lut.h"
#include "od_log.h"
#include "od_slideshow.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#if OD_CAP_PANEL_CANDIDATES
#include "od_drive_app.h"
#if OD_IDENT_NATIVE_PANELS
#include "od_ident_app.h"
#endif
#endif

#include <stddef.h>
#include <string.h>

#define MODE_OFF_NAME      2u
#define MODE_OFF_SCHEME   14u
#define MODE_OFF_PASSES   15u
#define MODE_OFF_TMIN     16u
#define MODE_OFF_SLOT     19u
#define MODE_OFF_VSN1     27u
#define MODE_OFF_SEQLEN   35u
#define MODE_OFF_SEQ      37u

#define LUT_OFF_CRC        2u
#define LUT_OFF_DATA       4u

#define PANEL_OFF_FLAGS      1u
#define PANEL_OFF_IDLE       2u
#define PANEL_OFF_TIMEOUT    3u
#define PANEL_OFF_FIXED      5u
#define PANEL_OFF_CODEMAP    7u
#define PANEL_OFF_SLEEPLEN  12u
#define PANEL_OFF_SLEEPSEQ  13u

OD_STATIC_ASSERT(sizeof(struct DisplayModeHead) == MODE_OFF_SEQ, "0xAE head size");
OD_STATIC_ASSERT(offsetof(struct DisplayModeHead, seq_len) == MODE_OFF_SEQLEN, "0xAE seq_len");
OD_STATIC_ASSERT(offsetof(struct DisplayModeHead, color_scheme) == MODE_OFF_SCHEME, "0xAE scheme");
OD_STATIC_ASSERT(sizeof(struct DisplayLutHead) == LUT_OFF_DATA, "0xAF head size");
OD_STATIC_ASSERT(offsetof(struct DisplayLutHead, crc16) == LUT_OFF_CRC, "0xAF crc");
OD_STATIC_ASSERT(sizeof(struct DisplayPanelHead) == PANEL_OFF_SLEEPSEQ, "0xB1 head size");
OD_STATIC_ASSERT(OD_EPD_ESC_WINDOW == OD_SEQ_ESC_WINDOW, "WINDOW escape value");
OD_STATIC_ASSERT(OD_EPD_ESC_FILL == OD_SEQ_ESC_FILL, "FILL escape value");
OD_STATIC_ASSERT(OD_EPD_ESC_PIXEL_XFORM == OD_SEQ_ESC_PIXEL_XFORM, "PIXEL_XFORM escape value");
OD_STATIC_ASSERT(OD_EPD_ESC_TEMP_PATCH == OD_SEQ_ESC_TEMP_PATCH, "TEMP_PATCH escape value");

#define RAW_BUSY_POLL_MS 2u

/* DriveSeqPinRef -> DisplayConfig pin byte, filled at load. */
#define PINREF_AUX_COUNT 6u
static uint8_t s_aux_pins[PINREF_AUX_COUNT];
static uint8_t s_named_pins[6];   /* RESET, DC, CS, CS_2, DATA, CLK */

static od_epd_t s_epd;
static od_panel_desc_t s_desc;
static const od_epd_cfg_bus_t *s_bus;
static bool s_loaded;
static bool s_in_pass;
static bool s_live_drive_begin;
static int s_last_rc;
/* This display's 0xAE entries in packet order. The packet's mode_index (od_cfg_entry_t.sub) is
 * the mode's identity, not its position; the first packet with a given index wins. */
static uint8_t s_mode_entry[OD_CFG_INDEX_MAX];
static uint8_t s_mode_entries;
static uint8_t s_desc_diag;
static uint16_t s_inline_expect;
static uint8_t s_instance;

#if OD_CAP_PANEL_CANDIDATES
static int s_alt_slot_limit;
static bool s_probing;
static bool s_drive_view;
static bool s_drive_resolved;
static uint32_t s_probe_gen;
/* Two bits per display instance, keyed by the config generation. */
static uint8_t s_probe_outcomes[64];

typedef enum {
    PROBE_NONE = 0,
    PROBE_MATCH,
    PROBE_NO_MATCH,
    PROBE_FAILED,
} probe_outcome_t;

static probe_outcome_t cached_probe_outcome(uint8_t instance, uint32_t generation)
{
    if (s_probe_gen != generation) {
        return PROBE_NONE;
    }
    return (s_probe_outcomes[instance / 4u] >> ((instance % 4u) * 2u)) & 3u;
}

static void set_probe_outcome(probe_outcome_t outcome)
{
    const unsigned shift = (s_instance % 4u) * 2u;
    uint8_t *byte = &s_probe_outcomes[s_instance / 4u];

    *byte = (uint8_t)((*byte & ~(3u << shift)) | ((unsigned)outcome << shift));
}

bool od_epd_cfg_drive_view(void)
{
    return s_drive_view;
}

bool od_epd_cfg_drive_resolved(void)
{
    return s_drive_resolved;
}

bool od_epd_cfg_probing(void)
{
    return s_probing;
}

void od_epd_cfg_forget_probe(void)
{
    set_probe_outcome(PROBE_NONE);
}

static int drive_count(void)
{
    return s_alt_slot_limit != 0 ? s_alt_slot_limit : od_cfg_index_count();
}

static const od_cfg_entry_t *drive_entry(int i)
{
    return s_alt_slot_limit != 0 ? od_cfg_alt_entry(s_instance, i) : od_cfg_index_entry(i);
}
#else
#define drive_count od_cfg_index_count
#define drive_entry od_cfg_index_entry
#endif

/* Load-failure stage, for od_epd_desc_diag(). Stage is in bits 7..5 (0 is success).
 * The packet count in bits 4..0 comes from the default index to keep binding private. */
enum {
    LOAD_OK = 0,
    LOAD_NO_INDEX = 1,
    LOAD_NO_PANEL = 2,
    LOAD_PANEL_READ = 3,
    LOAD_INIT = 4,
};

static bool load_result(uint8_t stage)
{
    int n = od_cfg_index_count();

    s_desc_diag = (uint8_t)(((unsigned)stage << 5) | ((unsigned)(n < 0 ? 0 : n) & 0x1Fu));
    return stage == LOAD_OK;
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint16_t min16(uint32_t a, uint32_t b)
{
    return (uint16_t)(a < b ? a : b);
}

/* --- od_epd io ------------------------------------------------------------------------------ */

static void io_cmd(uint8_t c)
{
    s_bus->cmd(c);
}

static void io_data(const uint8_t *d, size_t n)
{
    if (d != NULL && n != 0u) {
        s_bus->data(d, n);
    }
}

static void io_reset(uint32_t hold_ms)
{
    s_bus->reset(hold_ms == 0u ? 1u : hold_ms);
}

/* No BUSY pin reads as idle, so od_epd falls back to the descriptor's fixed delay. */
static bool io_busy_level(void)
{
    const int level = s_bus->busy_read();

    if (level < 0) {
        return s_desc.busy_idle_level != 0u;
    }
    return level != 0;
}

static void io_delay_ms(uint32_t ms)
{
    s_bus->delay_ms(ms);
}

static const od_cfg_entry_t *mode_entry(uint8_t mode)
{
    for (uint8_t i = 0u; i < s_mode_entries; i++) {
        const od_cfg_entry_t *e = drive_entry((int)s_mode_entry[i]);

        if (e != NULL && e->sub == mode) {
            return e;
        }
    }
    return NULL;
}

/* A deflated sequence (seq_len bit 15) is inflated whole into one buffer, which serves the
 * walk; only the active mode's sequence is ever resident. Without the inflater (no LUT cache on
 * this target) a compressed mode reads as absent. */
#if OD_EPD_LUT_CACHE > 0
#ifndef OD_EPD_SEQ_INFLATE_MAX
#define OD_EPD_SEQ_INFLATE_MAX OD_LUT_MAX_BYTES
#endif
OD_STATIC_ASSERT(OD_EPD_SEQ_INFLATE_MAX >= 512u && OD_EPD_SEQ_INFLATE_MAX <= OD_LUT_MAX_BYTES,
                 "inflated sequence buffer: the largest generated sequence is ~500 B");

static uint8_t s_seq_buf[OD_EPD_SEQ_INFLATE_MAX];
static uint16_t s_seq_buf_len;
static uint8_t s_seq_buf_mode;
static uint32_t s_seq_buf_gen;
static bool s_seq_buf_valid;

static uint16_t seq_reader(void *ctx, uint16_t off, uint8_t *dst, uint16_t len)
{
    return (uint16_t)od_cfg_read((const od_cfg_entry_t *)ctx, (uint16_t)(MODE_OFF_SEQ + off),
                                 dst, len);
}

static bool seq_inflate(uint8_t mode, const od_cfg_entry_t *e, uint16_t stored)
{
    const uint32_t gen = od_config_store_generation();
    uint16_t out = 0u;

    if (s_seq_buf_valid && s_seq_buf_mode == mode && s_seq_buf_gen == gen) {
        return true;
    }
    s_seq_buf_valid = false;
    if (!od_lut_inflate(seq_reader, (void *)e, stored, s_seq_buf, sizeof(s_seq_buf), &out) ||
        out == 0u) {
        od_log_warn("drive: mode %u sequence inflate failed", (unsigned)mode);
        return false;
    }
    s_seq_buf_len = out;
    s_seq_buf_mode = mode;
    s_seq_buf_gen = gen;
    s_seq_buf_valid = true;
    return true;
}
#endif

/* The stored seq_len word and the entry, or NULL. *stored is the low 15 bits. */
static const od_cfg_entry_t *mode_seq(uint8_t mode, uint16_t *stored, bool *compressed)
{
    const od_cfg_entry_t *e = mode_entry(mode);
    uint8_t w[2];
    uint16_t v;

    if (e == NULL || e->len < MODE_OFF_SEQ ||
        od_cfg_read(e, MODE_OFF_SEQLEN, w, sizeof(w)) != sizeof(w)) {
        return NULL;
    }
    v = rd16(w);
    *stored = (uint16_t)(v & OD_MODE_SEQ_LEN_MASK);
    *compressed = (v & OD_MODE_SEQ_COMPRESSED) != 0u;
    if (*stored == 0u || (uint32_t)MODE_OFF_SEQ + *stored > e->len) {
        return NULL;
    }
    return e;
}

static uint16_t io_seq_read(uint8_t mode, uint16_t off, uint8_t *dst, uint16_t len)
{
    uint16_t stored;
    bool compressed;
    const od_cfg_entry_t *e = mode_seq(mode, &stored, &compressed);

    if (e == NULL) {
        return 0u;
    }
    if (compressed) {
#if OD_EPD_LUT_CACHE > 0
        if (!seq_inflate(mode, e, stored) || (uint32_t)off + len > s_seq_buf_len) {
            return 0u;
        }
        memcpy(dst, &s_seq_buf[off], len);
        return len;
#else
        return 0u;
#endif
    }
    return (uint16_t)od_cfg_read(e, (uint16_t)(MODE_OFF_SEQ + off), dst, len);
}

typedef enum {
    MODE_READ_HEADER,
    MODE_READ_VALIDATE,
    MODE_READ_LOAD,
} mode_read_t;

static bool read_mode(const od_cfg_entry_t *e, od_epd_mode_t *out, mode_read_t action)
{
    uint8_t h[MODE_OFF_SEQ];

#if OD_EPD_LUT_CACHE == 0
    (void)action;
#endif

    if (out == NULL || e == NULL || e->len < MODE_OFF_SEQ ||
        od_cfg_read(e, 0u, h, sizeof(h)) != sizeof(h)) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    memcpy(out->name, &h[MODE_OFF_NAME], sizeof(out->name));
    out->name[sizeof(out->name) - 1u] = '\0';
    out->color_scheme = h[MODE_OFF_SCHEME];
    out->passes = h[MODE_OFF_PASSES];
    memcpy(out->lut_slot, &h[MODE_OFF_SLOT], OD_EPD_MAX_PASSES);
    memcpy(out->vsn1, &h[MODE_OFF_VSN1], OD_EPD_MAX_PASSES);
    out->temp_min_c = (int8_t)h[MODE_OFF_TMIN];
    out->temp_max_c = (int8_t)h[MODE_OFF_TMIN + 1u];
    out->temp_policy = h[MODE_OFF_TMIN + 2u];
    {
        const uint16_t v = rd16(&h[MODE_OFF_SEQLEN]);
        const uint16_t stored = (uint16_t)(v & OD_MODE_SEQ_LEN_MASK);

        if (out->passes == 0u || out->passes > OD_EPD_MAX_PASSES ||
            stored == 0u || (uint32_t)MODE_OFF_SEQ + stored > e->len) {
            od_log_warn("drive: mode %u rejected", (unsigned)e->sub);
            return false;
        }
        out->seq_len = stored;
        if ((v & OD_MODE_SEQ_COMPRESSED) != 0u) {
#if OD_EPD_LUT_CACHE > 0
            if (action == MODE_READ_LOAD) {
                if (!seq_inflate(e->sub, e, stored)) {
                    return false;
                }
                out->seq_len = s_seq_buf_len;
            } else if (action == MODE_READ_VALIDATE) {
                if (!od_lut_validate_deflate(seq_reader, (void *)e, stored, sizeof(s_seq_buf),
                                             &out->seq_len) || out->seq_len == 0u) {
                    return false;
                }
            }
#else
            od_log_warn("drive: mode %u is compressed; no inflater on this target",
                        (unsigned)e->sub);
            return false;
#endif
        }
    }
    return true;
}

static bool io_mode_read(uint8_t index, od_epd_mode_t *out)
{
    return read_mode(mode_entry(index), out, MODE_READ_LOAD);
}

static const od_cfg_entry_t *view_entry(const od_cfg_index_snapshot_t *index, uint8_t instance,
                                        bool alternate, unsigned i)
{
#if OD_CAP_IMGSTORE
    if (index != NULL) {
        return od_cfg_snapshot_entry(index, instance, alternate, i);
    }
#else
    (void)index;
#endif
#if OD_CAP_PANEL_CANDIDATES
    if (alternate) {
        return od_cfg_alt_entry(instance, (int)i);
    }
#else
    (void)alternate;
#endif
    const od_cfg_entry_t *e = od_cfg_index_entry((int)i);
    return e != NULL && e->instance == instance ? e : NULL;
}

/* The first matching record in the selected set wins. Plain-slot adapters ignore
 * compressed records. Other adapters match the slot ID with reserved bits clear. */
static const od_cfg_entry_t *view_find(const od_cfg_index_snapshot_t *index, uint8_t instance,
                                       bool alternate, uint8_t type, uint8_t sub)
{
    const uint8_t disallowed = 0x70u |
        (OD_CFG_DEFAULT_LUT_MATCH == OD_CFG_LUT_MATCH_PLAIN_SLOT ? OD_LUT_SLOT_COMPRESSED : 0u);
    for (unsigned i = 0u; i < OD_CFG_INDEX_MAX; ++i) {
        const od_cfg_entry_t *e = view_entry(index, instance, alternate, i);
        if (e == NULL || e->type != type) {
            continue;
        }
        if (type == OD_PKT_DISPLAY_MODE && e->sub != sub) {
            continue;
        }
        if (type == OD_PKT_DISPLAY_LUT &&
            ((e->sub & OD_LUT_SLOT_ID_MASK) != sub || (e->sub & disallowed) != 0u)) {
            continue;
        }
        return e;
    }
    return NULL;
}

static const od_cfg_entry_t *find_lut(uint8_t slot)
{
    if (slot >= OD_LUT_SLOT_MAX) {
        return NULL;
    }
#if OD_CAP_PANEL_CANDIDATES
    const bool alternate = s_alt_slot_limit != 0;
#else
    const bool alternate = false;
#endif
    return view_find(NULL, s_instance, alternate, OD_PKT_DISPLAY_LUT, slot);
}

#if OD_EPD_LUT_CACHE > 0
static uint32_t cfg_gen(void)
{
    return od_config_store_generation();
}

/* An inline table from the running CMD_DRIVE_WRITE_START shadows the stored slot; a stored
 * deflated slot is served from its inflated copy. NULL: read the stored bytes directly. */
static const od_lut_cache_entry_t *lut_cached(uint8_t slot)
{
    const od_lut_cache_entry_t *c = od_lut_cache_find(s_instance, slot, true, 0u);

    return c != NULL ? c : od_lut_cache_find(s_instance, slot, false, cfg_gen());
}

static uint16_t cfg_reader(void *ctx, uint16_t off, uint8_t *dst, uint16_t len)
{
    return (uint16_t)od_cfg_read((const od_cfg_entry_t *)ctx, (uint16_t)(LUT_OFF_DATA + off),
                                 dst, len);
}
#endif

static uint16_t io_lut_read(uint8_t slot, uint16_t off, uint8_t *dst, uint16_t len)
{
    const od_cfg_entry_t *e;
#if OD_EPD_LUT_CACHE > 0
    const od_lut_cache_entry_t *c = lut_cached(slot);

    if (c != NULL) {
        if ((uint32_t)off + len > c->len) {
            return 0u;
        }
        memcpy(dst, &c->data[off], len);
        return len;
    }
#endif
    e = find_lut(slot);
    if (e == NULL || (e->sub & OD_LUT_SLOT_COMPRESSED) != 0u) {
        return 0u;
    }
    return (uint16_t)od_cfg_read(e, (uint16_t)(LUT_OFF_DATA + off), dst, len);
}

enum lut_read_status { LUT_READ_OK, LUT_READ_ABSENT, LUT_READ_INCOMPLETE };

/* The packet CRC covers the stored representation. Lint the decoded bytes, streaming
 * plain tables and leaving inflation to the caller's cache or inspection workspace. */
static enum lut_read_status read_lut(const od_cfg_entry_t *e, uint8_t family, bool live_begin,
                                     uint16_t *len_out, bool *compressed, uint32_t *plain_crc_out)
{
    uint8_t hdr[LUT_OFF_DATA], bytes[64];
    uint16_t crc = 0xFFFFu;
    uint32_t plain_crc = 0u;
    od_lut_lint_t lint;

    if (e == NULL) {
        return LUT_READ_ABSENT;
    }
    if (e->len <= LUT_OFF_DATA || od_cfg_read(e, 0u, hdr, sizeof hdr) != sizeof hdr) {
        return LUT_READ_INCOMPLETE;
    }
    const uint16_t len = e->len - LUT_OFF_DATA;
    *compressed = (e->sub & OD_LUT_SLOT_COMPRESSED) != 0u;
    if (len > OD_EPD_LUT_BYTES) {
        return LUT_READ_ABSENT;
    }
    od_lut_lint_begin(&lint, family);
    for (uint16_t off = 0u; off < len;) {
        const uint16_t n = min16(len - off, sizeof bytes);
        if (od_cfg_read(e, LUT_OFF_DATA + off, bytes, n) != n) {
            return LUT_READ_INCOMPLETE;
        }
        crc = od_lut_crc16(crc, bytes, n);
        if (!*compressed) {
            od_lut_lint_feed(&lint, bytes, n);
            if (plain_crc_out != NULL) {
                plain_crc = od_config_store_crc32_update(plain_crc, bytes, n);
            }
        }
        off += n;
    }
    const unsigned slot = e->sub & OD_LUT_SLOT_ID_MASK;
    if (crc != rd16(hdr + LUT_OFF_CRC)) {
        od_log_warn("drive: lut slot %u CRC mismatch", slot);
        return LUT_READ_ABSENT;
    }
    /* Live begin reports a short analog header before the family-body lint. */
    if (!*compressed && !(live_begin && len < sizeof s_epd.lut_hdr) && !od_lut_lint_done(&lint)) {
        od_log_warn("drive: lut slot %u failed family %u lint", slot, (unsigned)family);
        return LUT_READ_ABSENT;
    }
    *len_out = len;
    if (plain_crc_out != NULL) {
        *plain_crc_out = plain_crc;
    }
    return LUT_READ_OK;
}

static bool io_lut_info(uint8_t slot, uint16_t *len_out)
{
    if (len_out != NULL) {
        *len_out = 0u;
    }
#if OD_EPD_LUT_CACHE > 0
    const od_lut_cache_entry_t *cached = lut_cached(slot);
    if (cached != NULL) {
        if (len_out != NULL) {
            *len_out = cached->len;
        }
        return true;
    }
#endif
    const od_cfg_entry_t *e = find_lut(slot);
    uint16_t len;
    bool compressed;
    const enum lut_read_status status =
        read_lut(e, s_desc.lut_family, s_live_drive_begin, &len, &compressed, NULL);
    if (status != LUT_READ_OK) {
        return status == LUT_READ_INCOMPLETE && s_live_drive_begin;
    }
    if (!compressed && s_live_drive_begin && len < sizeof s_epd.lut_hdr) {
        return true;
    }
    if (compressed) {
#if OD_EPD_LUT_CACHE > 0
        od_lut_cache_entry_t *c = od_lut_cache_claim();
        uint16_t out = 0u;

        if (c == NULL ||
            !od_lut_inflate(cfg_reader, (void *)e, len, c->data, sizeof(c->data), &out)) {
            od_log_warn("drive: lut slot %u inflate refused", (unsigned)slot);
            return false;
        }
        if (s_live_drive_begin && out < sizeof s_epd.lut_hdr) {
            return true;
        }
        if (!od_lut_lint(s_desc.lut_family, c->data, out)) {
            od_log_warn("drive: lut slot %u failed family %u lint", (unsigned)slot,
                        (unsigned)s_desc.lut_family);
            return false;
        }
        c->used = true;
        c->is_inline = false;
        c->instance = s_instance;
        c->slot = slot;
        c->len = out;
        c->gen = cfg_gen();
        len = out;
#else
        return false;
#endif
    }
    if (len_out != NULL) {
        *len_out = len;
    }
    return true;
}

/* 0xFF when the reference names nothing wired. Aux pins treat 0x00 as unwired too: legacy
 * configs carry 0 in those ex-reserved bytes. */
static uint8_t resolve_pin_ref(uint8_t ref)
{
    uint8_t raw = 0xFFu;

    if (ref < PINREF_AUX_COUNT) {
        raw = s_aux_pins[ref] == 0x00u ? 0xFFu : s_aux_pins[ref];
    } else if (ref >= OD_SEQ_PINREF_RESET && ref <= OD_SEQ_PINREF_CLK) {
        raw = s_named_pins[ref - OD_SEQ_PINREF_RESET];
    }
    return raw;
}

static bool io_set_pin(uint8_t ref, uint8_t level)
{
    const uint8_t pin = resolve_pin_ref(ref);

    if (pin == 0xFFu) {
        od_log_warn("drive: SET_PIN ref 0x%02X unwired", (unsigned)ref);
        return false;
    }
    return s_bus->pin_write(pin, level);
}

static bool io_cs_select(uint8_t which)
{
    return s_bus->cs_select(which);
}

static bool io_read_bytes(uint8_t ref, uint8_t *dst, uint8_t n)
{
    const uint8_t pin = resolve_pin_ref(ref);

    return pin != 0xFFu && s_bus->read_bytes(pin, dst, n);
}

#if OD_EPD_WITH_PIN_CHECK
static bool io_pin_supported(uint8_t escape, uint8_t ref, uint8_t arg)
{
    const uint8_t pin = resolve_pin_ref(ref);
    const od_epd_cfg_spi_pins_t pins = {
        .data_pin = s_named_pins[OD_SEQ_PINREF_DATA - OD_SEQ_PINREF_RESET],
        .clk_pin = s_named_pins[OD_SEQ_PINREF_CLK - OD_SEQ_PINREF_RESET],
        .cs_pin = s_named_pins[OD_SEQ_PINREF_CS - OD_SEQ_PINREF_RESET],
        .dc_pin = s_named_pins[OD_SEQ_PINREF_DC - OD_SEQ_PINREF_RESET],
    };

    return pin != 0xFFu && (s_bus->pin_supported == NULL ||
                           s_bus->pin_supported(pins, escape, pin, arg));
}
#endif

/* Optional hooks are filled at load from what the bus offers; a NULL one makes od_epd refuse
 * the matching escape at validation with SEQ_UNSUPPORTED before any panel I/O. */
static od_epd_io_t s_io = {
    .cmd = io_cmd,
    .data = io_data,
    .reset = io_reset,
    .busy_level = io_busy_level,
    .delay_ms = io_delay_ms,
    .seq_read = io_seq_read,
    .mode_read = io_mode_read,
    .lut_info = io_lut_info,
    .lut_read = io_lut_read,
    .config_gen = od_config_store_generation,
};

/* A pass streams its sequence and waveform from the stored config and pauses at the image
 * marker while the frame arrives, so a config write is refused for exactly that span
 * (od_config_store_hold_writes); every path that ends a pass comes through here. */
static void set_in_pass(bool on)
{
    s_in_pass = on;
    od_config_store_hold_writes(on);
}

static void bind_io(const struct DisplayConfig *d, const od_epd_cfg_bus_t *bus)
{
    s_aux_pins[0] = d->aux_pin_1;
    s_aux_pins[1] = d->aux_pin_2;
    s_aux_pins[2] = d->aux_pin_3;
    s_aux_pins[3] = d->aux_pin_4;
    s_aux_pins[4] = d->aux_pin_5;
    s_aux_pins[5] = d->aux_pin_6;
    s_named_pins[0] = d->reset_pin;
    s_named_pins[1] = d->dc_pin;
    s_named_pins[2] = d->cs_pin;
    s_named_pins[3] = d->cs_pin_2;
    s_named_pins[4] = d->data_pin;
    s_named_pins[5] = d->clk_pin;
    s_io.set_pin = bus->pin_write != NULL ? io_set_pin : NULL;
    /* Offered only where a distinct second CS is wired, so a split-controller sequence on a
     * single-CS board is refused at validation instead of halfway through a pass. */
    s_io.cs_select = (bus->cs_select != NULL && d->cs_pin != 0xFFu &&
                      d->cs_pin_2 != 0xFFu && d->cs_pin_2 != d->cs_pin)
                   ? io_cs_select : NULL;
    s_io.read_bytes = bus->read_bytes != NULL ? io_read_bytes : NULL;
    s_io.faulted = bus->faulted;
#if OD_EPD_WITH_PIN_CHECK
    s_io.pin_supported = io_pin_supported;
#endif
#if OD_EPD_WITH_CANDIDATE_ESC
    s_io.temperature_c = bus->temperature_c;
#endif
}

/* --- session -------------------------------------------------------------------------------- */

static const od_cfg_entry_t *indexed_mode(uint8_t instance, int alt_limit, uint8_t mode)
{
    return view_find(NULL, instance, alt_limit != 0, OD_PKT_DISPLAY_MODE, mode);
}

static bool drive_bus_supported(const od_epd_cfg_bus_t *bus)
{
    return bus != NULL && bus->cmd != NULL && bus->data != NULL && bus->reset != NULL &&
           bus->busy_read != NULL && bus->delay_ms != NULL && bus->now_ms != NULL;
}

#if OD_CAP_PANEL_CANDIDATES
static bool mode_contract(const od_cfg_entry_t *e, uint8_t fields[3])
{
    uint8_t head[MODE_OFF_SEQ];
    uint8_t tail[OD_DRIVE_MODE_EXT_OFF_FLAGS + 1u];
    const uint8_t flags = OD_DRIVE_MODE_FLAG_AREA | OD_DRIVE_MODE_FLAG_FAST;

    if (od_cfg_read(e, 0u, head, sizeof(head)) != sizeof(head)) {
        return false;
    }
    const uint16_t at = MODE_OFF_SEQ + (rd16(&head[MODE_OFF_SEQLEN]) & OD_MODE_SEQ_LEN_MASK);
    const uint16_t n = at < e->len ? min16(e->len - at, sizeof(tail)) : 0u;
    if (n != 0u && od_cfg_read(e, at, tail, n) != n) {
        return false;
    }
    fields[0] = head[MODE_OFF_SCHEME];
    fields[1] = head[MODE_OFF_PASSES];
    fields[2] = od_drive_mode_ext_parse(tail, n).flags & flags;
    return true;
}

static bool alternate_usable(const od_cfg_index_snapshot_t *index, uint8_t instance)
{
    bool panel = false;
    bool mode0 = false;

    for (unsigned i = 0u; i < OD_CFG_INDEX_MAX; ++i) {
        const od_cfg_entry_t *e = view_entry(index, instance, true, i);

        if (e == NULL) {
            continue;
        }
        if (e->type == OD_PKT_DISPLAY_PANEL) {
            panel = true;
        } else if (e->type == OD_PKT_DISPLAY_MODE) {
            uint8_t alt[3], base[3];
            const od_cfg_entry_t *match = view_find(index, instance, false, OD_PKT_DISPLAY_MODE, e->sub);
            if (match == NULL || !mode_contract(e, alt) || !mode_contract(match, base) ||
                memcmp(alt, base, sizeof alt) != 0) {
                return false;
            }
            mode0 |= e->sub == 0u;
        }
    }
    return panel && mode0;
}

static probe_outcome_t probe_candidate(const struct DisplayConfig *d, const od_cfg_entry_t *e)
{
    struct DisplayCandidateHead head;
    uint8_t body[UINT8_MAX + 2u * OD_EPD_SCRATCH_LEN];
    od_span_t seq, tail, expect, mask;
    probe_outcome_t outcome = PROBE_NONE;
    bool panel_up = false;

    if (od_cfg_read(e, 0u, (uint8_t *)&head, sizeof(head)) != sizeof(head) ||
        head.probe_len == 0u || head.match_len == 0u || head.match_len > OD_EPD_SCRATCH_LEN) {
        return PROBE_NONE;
    }
    const uint16_t n = head.probe_len + 2u * head.match_len;
    if (od_cfg_read(e, sizeof(head), body, n) != n ||
        !od_span_split(od_span_make(body, n), head.probe_len, &seq, &tail) ||
        !od_span_split(tail, head.match_len, &expect, &mask) ||
        !od_epd_check_probe(&s_epd, seq, mask)) {
        return PROBE_NONE;
    }

    od_config_store_hold_writes(true);
    if (!od_cfg_index_current()) {
        goto cleanup;
    }
    s_probing = true;
    OD_SLIDE(probe(true));
    panel_up = od_drive_app_panel_up(d);
    if (!panel_up) {
        goto cleanup;
    }
    outcome = PROBE_FAILED;
    s_epd.bus_faulted = false;   /* the probe has its own hardware session */
    if (od_epd_run_probe(&s_epd, seq) != OD_EPD_RC_OK) {
        goto cleanup;
    }
    outcome = PROBE_NO_MATCH;
    for (size_t i = 0; i < mask.n; ++i) {
        if ((s_epd.scratch[i] & mask.p[i]) != (expect.p[i] & mask.p[i])) {
            goto cleanup;
        }
    }
    outcome = PROBE_MATCH;

cleanup:
    if (panel_up) {
        od_drive_app_panel_down();
    }
    OD_SLIDE_IF(s_probing, probe(false));
    s_probing = false;
    od_config_store_hold_writes(false);
    return od_cfg_index_current() ? outcome : PROBE_NONE;
}

static int bound_alt_limit(const struct DisplayConfig *d, const od_cfg_entry_t *candidate)
{
    const uint32_t gen = od_config_store_generation();
    const int limit = od_cfg_alt_slot_limit(s_instance);

    s_drive_resolved = candidate->len == 0u;
    if (candidate->len == 0u || limit == 0
#if OD_IDENT_NATIVE_PANELS
        || od_ident_app_native_panel(d)
#endif
    ) {
        return 0;
    }
    if (s_probe_gen != gen) {
        memset(s_probe_outcomes, 0, sizeof(s_probe_outcomes));
        s_probe_gen = gen;
    }
    probe_outcome_t outcome = cached_probe_outcome(s_instance, gen);
    if (outcome == PROBE_NONE && alternate_usable(NULL, s_instance)) {
        s_epd.io = &s_io;
        outcome = probe_candidate(d, candidate);
        if (outcome != PROBE_NONE) {
            set_probe_outcome(outcome);
            od_log_info("display %u: panel probe %s, using %s drive set", (unsigned)s_instance,
                        outcome == PROBE_MATCH ? "matched" :
                        outcome == PROBE_NO_MATCH ? "did not match" : "failed",
                        outcome == PROBE_MATCH ? "alternate" : "default");
        }
    }
    s_drive_resolved = outcome == PROBE_MATCH || outcome == PROBE_NO_MATCH;
    return outcome == PROBE_MATCH ? limit : 0;
}

static bool load_view(const struct DisplayConfig *d, const od_epd_cfg_bus_t *bus, bool for_drive)
#else
bool od_epd_cfg_load(const struct DisplayConfig *d, const od_epd_cfg_bus_t *bus)
#endif
{
    const od_cfg_entry_t *panel = NULL;
    uint8_t body[PANEL_OFF_SLEEPSEQ + OD_EPD_SLEEP_SEQ_MAX];
    uint16_t got;

    s_loaded = false;
#if OD_CAP_PANEL_CANDIDATES
    s_drive_view = for_drive;
    s_alt_slot_limit = 0;
#endif
    set_in_pass(false);
    if (d == NULL || !drive_bus_supported(bus)) {
        return false;
    }
#if OD_CAP_PANEL_CANDIDATES
    od_cfg_entry_t candidate;
    if (od_cfg_index_build_for_candidate(d->instance_number, for_drive ? &candidate : NULL) < 0) {
#else
    if (od_cfg_index_build() < 0) {
#endif
        return load_result(LOAD_NO_INDEX);
    }
    s_bus = bus;
    s_instance = d->instance_number;
#if OD_CAP_PANEL_CANDIDATES
    bind_io(d, bus);
    s_alt_slot_limit = for_drive ? bound_alt_limit(d, &candidate) : 0;
    if (!od_cfg_index_current()) {
        return load_result(LOAD_NO_INDEX);
    }
#endif
    s_inline_expect = 0u;
#if OD_EPD_LUT_CACHE > 0
    /* Inline tables live for one drive; inflated slots are re-made from the config just loaded
     * (the generation key alone misses a store that bypasses od_config_store). */
    od_lut_cache_clear();
#if OD_CAP_PANEL_CANDIDATES
    s_seq_buf_valid = false;
#endif
#endif
    memset(&s_desc, 0, sizeof(s_desc));
    s_mode_entries = 0u;
    s_desc.width = d->pixel_width;
    s_desc.height = d->pixel_height;
    s_desc.colour_scheme = d->color_scheme;
    s_desc.frame_parts = d->frame_split == OD_FRAME_SPLIT_HALVES ? 2u : 1u;

    for (int i = 0; i < drive_count(); i++) {
        const od_cfg_entry_t *e = drive_entry(i);
        uint8_t instance;

        if (e == NULL) {
            continue;
        }
        /* First match wins for every duplicated drive packet (0xB1, 0xAE per mode_index, 0xAF
         * per slot), as in od_cfg_find, the 0xB2 table and BG22. */
        if (e->type == OD_PKT_DISPLAY_PANEL && e->instance == d->instance_number) {
            if (panel == NULL) {
                panel = e;
            }
        } else if (e->type == OD_PKT_DISPLAY_MODE && s_mode_entries < OD_CFG_INDEX_MAX &&
                   od_cfg_read(e, 0u, &instance, 1u) == 1u && instance == d->instance_number) {
            s_mode_entry[s_mode_entries++] = (uint8_t)i;
            /* od_epd bounds a mode number by mode_count: one past the highest index. Gaps
             * read as absent (io_mode_read fails -> BAD_MODE). */
            if (e->sub >= s_desc.mode_count) {
                s_desc.mode_count = (uint8_t)(e->sub == 0xFFu ? 0xFFu : e->sub + 1u);
            }
        }
    }
    if (panel == NULL || panel->len < PANEL_OFF_SLEEPSEQ || s_mode_entries == 0u) {
        return load_result(LOAD_NO_PANEL);
    }
    memset(body, 0, sizeof(body));
    got = min16(panel->len, sizeof(body));
    if (od_cfg_read(panel, 0u, body, got) != got) {
        return load_result(LOAD_PANEL_READ);
    }
    s_desc.busy_usable = (body[PANEL_OFF_FLAGS] & OD_PANEL_FLAG_BUSY_USABLE) != 0u;
    s_desc.busy_idle_level = body[PANEL_OFF_IDLE];
    s_desc.busy_timeout_ms = rd16(&body[PANEL_OFF_TIMEOUT]);
    s_desc.busy_fixed_delay_ms = rd16(&body[PANEL_OFF_FIXED]);
    memcpy(s_desc.code_map, &body[PANEL_OFF_CODEMAP], sizeof(s_desc.code_map));
    s_desc.sleep_seq_len = body[PANEL_OFF_SLEEPLEN];
    if (s_desc.sleep_seq_len > OD_EPD_SLEEP_SEQ_MAX ||
        (uint32_t)PANEL_OFF_SLEEPSEQ + s_desc.sleep_seq_len > got) {
        s_desc.sleep_seq_len = 0u;
    }
    memcpy(s_desc.sleep_seq, &body[PANEL_OFF_SLEEPSEQ], OD_EPD_SLEEP_SEQ_MAX);
    {
        /* 0xB1 tail v1 after sleep_seq: only lut_family and busy_timeout_s mean anything here;
         * the rest is host information. Unknown versions are read as v1 (append-only). */
        uint8_t ext[OD_PANEL_EXT_V1_LEN];
        const uint16_t at = (uint16_t)(PANEL_OFF_SLEEPSEQ + body[PANEL_OFF_SLEEPLEN]);
        uint16_t n = 0u;

        memset(ext, 0, sizeof(ext));
        if (body[PANEL_OFF_SLEEPLEN] <= OD_EPD_SLEEP_SEQ_MAX && panel->len > at) {
            n = min16((uint32_t)(panel->len - at), sizeof(ext));
            if (od_cfg_read(panel, at, ext, n) != n) {
                n = 0u;
            }
        }
        if (n > OD_PANEL_EXT_FAMILY && ext[OD_PANEL_EXT_VERSION] >= 1u &&
            ext[OD_PANEL_EXT_FAMILY] < OD_LUT_FAMILY_COUNT) {
            s_desc.lut_family = ext[OD_PANEL_EXT_FAMILY];
        }
        if (n > OD_PANEL_EXT_TIMEOUT_S && ext[OD_PANEL_EXT_VERSION] >= 1u &&
            ext[OD_PANEL_EXT_TIMEOUT_S] != 0u) {
            s_desc.busy_timeout_ms = (uint32_t)ext[OD_PANEL_EXT_TIMEOUT_S] * 1000u;
        }
    }

#if !OD_CAP_PANEL_CANDIDATES
    bind_io(d, bus);
#endif

    if (od_epd_init(&s_epd, &s_desc, &s_io) != OD_EPD_RC_OK) {
        return load_result(LOAD_INIT);
    }
    s_loaded = true;
    return load_result(LOAD_OK);
}

#if OD_CAP_PANEL_CANDIDATES
bool od_epd_cfg_load(const struct DisplayConfig *d, const od_epd_cfg_bus_t *bus)
{
    return load_view(d, bus, false);
}

bool od_epd_cfg_load_for_drive(const struct DisplayConfig *d, const od_epd_cfg_bus_t *bus)
{
    return load_view(d, bus, true);
}
#endif

uint8_t od_epd_desc_diag(void)
{
    return s_desc_diag;
}

bool od_epd_cfg_loaded(void)
{
    return s_loaded;
}

uint8_t od_epd_cfg_busy_idle_level(void)
{
    return s_desc.busy_idle_level;
}

bool od_epd_cfg_busy_usable(void)
{
    return s_desc.busy_usable;
}

static void mode_header(const od_epd_mode_t *m, od_epd_cfg_mode_t *out)
{
    if (out != NULL) {
        out->passes = m->passes;
        out->color_scheme = m->color_scheme;
        out->temp_min_c = m->temp_min_c;
        out->temp_max_c = m->temp_max_c;
        out->temp_policy = m->temp_policy;
    }
}

static bool config_index_ready(void)
{
    return (od_cfg_index_current() && od_cfg_blob_len() != 0u) || od_cfg_index_build() >= 0;
}

bool od_epd_cfg_inspect_mode(uint8_t instance, od_epd_cfg_view_t view, uint8_t mode,
                             od_epd_cfg_mode_t *out)
{
    od_epd_mode_t m;
    int alt_limit = 0;

    if (mode == UINT8_MAX || out == NULL || !config_index_ready()) {
        return false;
    }
    if (view != OD_EPD_CFG_VIEW_DEFAULT) {
#if OD_CAP_PANEL_CANDIDATES
        if (view == OD_EPD_CFG_VIEW_ALTERNATE) {
            alt_limit = od_cfg_alt_slot_limit(instance);
        }
#endif
        if (alt_limit == 0) {
            return false;
        }
    }
    if (!read_mode(indexed_mode(instance, alt_limit, mode), &m, MODE_READ_HEADER)) {
        return false;
    }
    mode_header(&m, out);
    return true;
}

#if OD_CAP_PANEL_CANDIDATES
od_epd_cfg_view_t od_epd_cfg_cached_view(uint8_t instance)
{
    switch (cached_probe_outcome(instance, od_config_store_generation())) {
    case PROBE_MATCH:
        return OD_EPD_CFG_VIEW_ALTERNATE;
    case PROBE_NO_MATCH:
        return OD_EPD_CFG_VIEW_DEFAULT;
    default:
        return OD_EPD_CFG_VIEW_UNRESOLVED;
    }
}
#endif


#if OD_CAP_IMGSTORE
#ifndef OD_EPD_STORED_CONTROLLER_PLANES
#define OD_EPD_STORED_CONTROLLER_PLANES 1
#endif

struct stored_mode {
    od_cfg_index_snapshot_t index;
    od_cfg_index_inspection_t inspection;
    od_epd_mode_t mode;
    const od_cfg_entry_t *panel;
    const od_cfg_entry_t *entry;
    uint8_t instance;
    bool alternate;
};

static const od_cfg_entry_t *stored_find(const struct stored_mode *s, bool alt, uint8_t type,
                                         uint8_t sub)
{
    return view_find(&s->index, s->instance, alt, type, sub);
}

static bool stored_index(const struct DisplayConfig *display, uint32_t generation,
                          struct stored_mode *s)
{
    if (display == NULL || generation != od_config_store_generation()) {
        return false;
    }
    s->instance = display->instance_number;
    od_cfg_index_snapshot(s->instance, OD_CFG_DEFAULT_LUT_MATCH, &s->index, &s->inspection);
    if (s->inspection.status != OD_CFG_WALK_COMPLETE || s->inspection.generation != generation ||
        s->inspection.default_drive_dropped) {
        return false;
    }
    const od_cfg_entry_t *controller = stored_find(s, false, OD_PKT_DISPLAY_CONTROLLER, 0u);
    /* A version-0 B3 can explicitly select the command-driven controller (class 0). */
    uint8_t head[12];
    return controller == NULL ||
           (od_cfg_read(controller, 0u, head, sizeof head) == sizeof head &&
            head[1] == 0u && head[2] == 0u);
}

#if OD_CAP_PANEL_CANDIDATES
static bool stored_candidate_shape(od_span_t recipe, od_span_t *sequence, od_span_t *mask)
{
    od_span_t head, tail, expected;
    if (!od_span_split(recipe, sizeof(struct DisplayCandidateHead), &head, &tail) ||
        head.p[1] == 0u || head.p[2] == 0u || head.p[2] > OD_EPD_SCRATCH_LEN ||
        !od_span_split(tail, head.p[1], sequence, &expected) ||
        !od_span_split(expected, head.p[2], NULL, mask) || mask->n != head.p[2]) {
        return false;
    }
    for (size_t i = 0u; i < mask->n; ++i) {
        if (mask->p[i] != 0u) {
            return true;
        }
    }
    return false;
}

static bool stored_candidate_read(const od_cfg_entry_t *candidate, od_span_t recipe)
{
    uint8_t bytes[32];
    uint16_t mask_at = 0u;
    uint8_t mask_bits = 0u;

    for (uint16_t off = 0u; off < candidate->len;) {
        const uint16_t n = min16(candidate->len - off, sizeof bytes);
        if (od_cfg_read(candidate, off, bytes, n) != n ||
            (recipe.p != NULL && memcmp(recipe.p + off, bytes, n) != 0)) {
            return false;
        }
        if (off == 0u) {
            const uint16_t size = sizeof(struct DisplayCandidateHead);
            if (n < size || bytes[1] == 0u || bytes[2] == 0u || bytes[2] > OD_EPD_SCRATCH_LEN ||
                candidate->len != size + bytes[1] + 2u * bytes[2]) {
                return false;
            }
            mask_at = size + bytes[1] + bytes[2];
        }
        for (uint16_t i = 0u; i < n; ++i) {
            if (off + i >= mask_at) {
                mask_bits |= bytes[i];
            }
        }
        off += n;
    }
    return mask_bits != 0u;
}

static bool stored_alternate_usable(const struct stored_mode *s)
{
    return s->inspection.candidate.len != 0u && !s->inspection.alternate_dropped &&
           alternate_usable(&s->index, s->instance);
}
#endif

static bool stored_open(const struct DisplayConfig *display, uint32_t generation,
                         od_epd_cfg_view_t view, uint8_t mode, struct stored_mode *s)
{
    if (mode == 0u || mode == UINT8_MAX ||
        (view != OD_EPD_CFG_VIEW_DEFAULT && view != OD_EPD_CFG_VIEW_ALTERNATE) ||
        !stored_index(display, generation, s)) {
        return false;
    }
    s->alternate = view == OD_EPD_CFG_VIEW_ALTERNATE;
    if (s->inspection.candidate.len != 0u) {
#if OD_CAP_PANEL_CANDIDATES
        if (!stored_candidate_read(&s->inspection.candidate, od_span_none())) {
            return false;
        }
#else
        return false;
#endif
    }
    if (s->alternate) {
#if OD_CAP_PANEL_CANDIDATES
        if (!stored_alternate_usable(s)) {
            return false;
        }
#else
        return false;
#endif
    }
    s->panel = stored_find(s, s->alternate, OD_PKT_DISPLAY_PANEL, 0u);
    s->entry = stored_find(s, s->alternate, OD_PKT_DISPLAY_MODE, mode);
    return s->panel != NULL && s->panel->len >= PANEL_OFF_SLEEPSEQ &&
           read_mode(s->entry, &s->mode, MODE_READ_HEADER) && s->mode.passes >= 2u;
}

static bool stored_record_crc(const od_cfg_entry_t *entry, uint8_t type, uint32_t *crc)
{
    const uint16_t len = entry != NULL ? entry->len : 0u;
    const uint8_t header[] = {type, (uint8_t)len, (uint8_t)(len >> 8)};
    uint8_t bytes[64];

    *crc = od_config_store_crc32_update(*crc, header, sizeof header);
    for (uint16_t off = 0u; off < len;) {
        const uint16_t n = min16(len - off, sizeof bytes);
        if (od_cfg_read(entry, off, bytes, n) != n) {
            return false;
        }
        *crc = od_config_store_crc32_update(*crc, bytes, n);
        off += n;
    }
    return true;
}

static bool stored_identity(const struct stored_mode *s, const struct DisplayConfig *display,
                             uint32_t *crc)
{
    uint8_t base[OD_CFG_FRAME_IDENTITY_SIZE];
    const od_cfg_entry_t *panel = s->inspection.panel.len != 0u ? &s->inspection.panel : NULL;
    const uint8_t binding[] = {(uint8_t)display->panel_ic_type, (uint8_t)(display->panel_ic_type >> 8),
                               s->alternate ? 1u : 0u};

    if (!od_cfg_frame_identity_from_panel(display, panel, od_mut_span_make(base, sizeof base))) {
        return false;
    }
    *crc = od_config_store_crc32_update(*crc, base, sizeof base);
    *crc = od_config_store_crc32_update(*crc, binding, sizeof binding);
    return true;
}

static bool stored_k(const struct stored_mode *s, const struct DisplayConfig *display,
                     uint32_t *result)
{
    uint32_t crc = od_config_store_crc32((const uint8_t *)"ODK1", 4u);
    if (!stored_identity(s, display, &crc) ||
        !stored_record_crc(s->panel, OD_PKT_DISPLAY_PANEL, &crc) ||
        !stored_record_crc(s->entry, OD_PKT_DISPLAY_MODE, &crc)) {
        return false;
    }
    for (uint8_t pass = 0u; pass < s->mode.passes; ++pass) {
        const uint8_t slot = s->mode.lut_slot[pass];
        const od_cfg_entry_t *lut = NULL;
        if (slot != UINT8_MAX) {
            if (slot >= OD_LUT_SLOT_MAX) {
                return false;
            }
            lut = stored_find(s, s->alternate, OD_PKT_DISPLAY_LUT, slot);
            if (lut == NULL || lut->len <= LUT_OFF_DATA) {
                return false;
            }
        }
        if (!stored_record_crc(lut, OD_PKT_DISPLAY_LUT, &crc)) {
            return false;
        }
    }
    *result = crc;
    return true;
}

bool od_epd_cfg_stored_fingerprint(const struct DisplayConfig *display, uint32_t generation,
                                   od_epd_cfg_view_t view, uint8_t mode, uint32_t *out)
{
    struct stored_mode s;
    uint32_t crc;
    if (out == NULL || !stored_open(display, generation, view, mode, &s) ||
        !stored_k(&s, display, &crc) || generation != od_config_store_generation()) {
        return false;
    }
    *out = crc;
    return true;
}

bool od_epd_cfg_stored_recipe(const struct DisplayConfig *display, uint32_t generation,
                              od_span_t recipe)
{
    struct stored_mode s;
    if (!od_span_valid(recipe) || !stored_index(display, generation, &s)) {
        return false;
    }
    const od_cfg_entry_t *candidate = &s.inspection.candidate;
    if (recipe.n != candidate->len) {
        return false;
    }
    if (recipe.n != 0u) {
#if OD_CAP_PANEL_CANDIDATES
        if (!stored_alternate_usable(&s) || !stored_candidate_read(candidate, recipe)) {
            return false;
        }
#else
        return false;
#endif
    }
    return generation == od_config_store_generation();
}

/* Keep the behavior digest independent of the name, compression and sleep ending. */
static bool stored_panel(const struct stored_mode *s, const struct DisplayConfig *display,
                         od_panel_desc_t *desc, uint32_t *behavior)
{
    uint8_t body[PANEL_OFF_SLEEPSEQ];
    if (od_cfg_read(s->panel, 0u, body, sizeof body) != sizeof body) {
        return false;
    }
    const uint8_t flags = body[PANEL_OFF_FLAGS];
    const uint8_t sleep_len = body[PANEL_OFF_SLEEPLEN];
    const uint16_t tail_at = PANEL_OFF_SLEEPSEQ + sleep_len;
    const uint8_t known = OD_PANEL_FLAG_BUSY_USABLE | OD_PANEL_FLAG_LUT_SUPPORTED | OD_PANEL_FLAG_GRAY4_MAP;
    if ((flags & ~known) != 0u || body[PANEL_OFF_IDLE] > 1u || sleep_len > sizeof desc->sleep_seq ||
        tail_at > s->panel->len ||
        (sleep_len != 0u && od_cfg_read(s->panel, PANEL_OFF_SLEEPSEQ, desc->sleep_seq, sleep_len) != sleep_len)) {
        return false;
    }

    uint8_t tail[OD_PANEL_EXT_V1_LEN] = {0};
    const uint16_t tail_len = s->panel->len - tail_at;
    if (tail_len != 0u &&
        (tail_len > sizeof tail || od_cfg_read(s->panel, tail_at, tail, tail_len) != tail_len ||
         tail[OD_PANEL_EXT_VERSION] != 1u || tail[OD_PANEL_EXT_FAMILY] >= OD_LUT_FAMILY_COUNT)) {
        return false;
    }
    desc->width = display->pixel_width;
    desc->height = display->pixel_height;
    desc->colour_scheme = display->color_scheme;
    desc->frame_parts = display->frame_split == OD_FRAME_SPLIT_HALVES ? 2u : 1u;
    desc->busy_usable = (flags & OD_PANEL_FLAG_BUSY_USABLE) != 0u;
    desc->busy_idle_level = body[PANEL_OFF_IDLE];
    desc->busy_timeout_ms = tail[OD_PANEL_EXT_TIMEOUT_S] != 0u ?
        (uint32_t)tail[OD_PANEL_EXT_TIMEOUT_S] * 1000u : rd16(body + PANEL_OFF_TIMEOUT);
    desc->busy_fixed_delay_ms = rd16(body + PANEL_OFF_FIXED);
    desc->lut_family = tail[OD_PANEL_EXT_FAMILY];
    desc->sleep_seq_len = sleep_len;
    memcpy(desc->code_map, body + PANEL_OFF_CODEMAP, sizeof desc->code_map);

    *behavior = od_config_store_crc32_update(*behavior, body + PANEL_OFF_FLAGS,
                                             PANEL_OFF_CODEMAP + sizeof desc->code_map - PANEL_OFF_FLAGS);
    const uint8_t effective[] = {desc->lut_family, (uint8_t)desc->busy_timeout_ms,
        (uint8_t)(desc->busy_timeout_ms >> 8), (uint8_t)(desc->busy_timeout_ms >> 16)};
    *behavior = od_config_store_crc32_update(*behavior, effective, sizeof effective);
    return true;
}

static bool stored_waveform(const od_cfg_entry_t *e, uint8_t family, od_mut_span_t scratch,
                             uint16_t *decoded_len, uint32_t *decoded_crc)
{
    uint32_t raw_crc;
    uint16_t len;
    bool compressed;
    if (read_lut(e, family, false, &len, &compressed, &raw_crc) != LUT_READ_OK) {
        return false;
    }
    *decoded_len = len;
    if (compressed) {
#if OD_EPD_LUT_CACHE > 0
        const uint16_t cap = scratch.n < OD_LUT_MAX_BYTES ? (uint16_t)scratch.n : OD_LUT_MAX_BYTES;
        if (cap == 0u || !od_lut_inflate(cfg_reader, (void *)e, len, scratch.p, cap, decoded_len) ||
            !od_lut_lint(family, scratch.p, *decoded_len)) {
            return false;
        }
        raw_crc = od_config_store_crc32(scratch.p, *decoded_len);
#else
        (void)scratch;
        return false;
#endif
    }
    *decoded_crc = raw_crc;
    return *decoded_len >= 7u;
}

static bool stored_mode_sequence(const od_cfg_entry_t *e, od_mut_span_t scratch,
                                  od_span_t *seq, uint8_t behavior[3])
{
    uint8_t word[2], tail[OD_DRIVE_MODE_EXT_OFF_ALIGN + 1u];
    if (od_cfg_read(e, MODE_OFF_SEQLEN, word, sizeof word) != sizeof word) {
        return false;
    }
    const uint16_t size = rd16(word);
    const uint16_t stored = size & OD_MODE_SEQ_LEN_MASK;
    const uint16_t tail_at = MODE_OFF_SEQ + stored;
    if (stored == 0u || tail_at > e->len) {
        return false;
    }

    const uint16_t tail_len = e->len - tail_at;
    if (tail_len > sizeof tail ||
        (tail_len != 0u && (od_cfg_read(e, tail_at, tail, tail_len) != tail_len ||
                           tail[0] != OD_DRIVE_MODE_EXT_VERSION))) {
        return false;
    }
    const uint8_t mode_flags = tail_len > OD_DRIVE_MODE_EXT_OFF_FLAGS ? tail[OD_DRIVE_MODE_EXT_OFF_FLAGS] : 0u;
    if ((mode_flags & ~(OD_DRIVE_MODE_FLAG_EXPERIMENTAL | OD_DRIVE_MODE_FLAG_AREA)) != 0u ||
        (tail_len > OD_DRIVE_MODE_EXT_OFF_SCRUB &&
         tail[OD_DRIVE_MODE_EXT_OFF_SCRUB] != OD_DRIVE_MODE_SCRUB_NONE)) {
        return false;
    }
    behavior[0] = mode_flags & OD_DRIVE_MODE_FLAG_AREA;
    behavior[1] = tail_len > OD_DRIVE_MODE_EXT_OFF_HOLD ? tail[OD_DRIVE_MODE_EXT_OFF_HOLD] : 0u;
    if (behavior[1] == UINT8_MAX) {
        behavior[1] = 0u; /* Both 00 and FF mean no hold mask. */
    }
    behavior[2] = tail_len > OD_DRIVE_MODE_EXT_OFF_HELD_K ? tail[OD_DRIVE_MODE_EXT_OFF_HELD_K] :
                                                         OD_DRIVE_MODE_HELD_K_NONE;
    uint16_t len = stored;
    if ((size & OD_MODE_SEQ_COMPRESSED) != 0u) {
#if OD_EPD_LUT_CACHE > 0
        const uint16_t cap = scratch.n < OD_EPD_SEQ_INFLATE_MAX ? (uint16_t)scratch.n : OD_EPD_SEQ_INFLATE_MAX;
        if (cap == 0u || !od_lut_inflate(seq_reader, (void *)e, stored, scratch.p, cap, &len)) {
            return false;
        }
#else
        return false;
#endif
    } else if (!od_span_has(od_mut_span_const(scratch), stored) ||
               od_cfg_read(e, MODE_OFF_SEQ, scratch.p, stored) != stored) {
        return false;
    }
    *seq = od_span_make(scratch.p, len);
    return len != 0u;
}

static void stored_bus_limits(const struct DisplayConfig *d, const od_epd_cfg_bus_t *bus,
                               od_epd_io_t *io, od_epd_stored_limits_t *limits, uint32_t *behavior)
{
    uint8_t aux[] = {d->aux_pin_1, d->aux_pin_2, d->aux_pin_3, d->aux_pin_4,
                     d->aux_pin_5, d->aux_pin_6};
    const uint8_t named[] = {d->reset_pin, d->dc_pin, d->cs_pin, d->cs_pin_2, d->data_pin, d->clk_pin};

    for (unsigned i = 0u; i < sizeof aux; ++i) {
        if (aux[i] == 0u) {
            aux[i] = 0xFFu;
        }
    }
    /* Qualification binds the resolved wiring used by the mode, sleep and probe. */
    if (behavior != NULL) {
        *behavior = od_config_store_crc32_update(*behavior, aux, sizeof aux);
        *behavior = od_config_store_crc32_update(*behavior, named, sizeof named);
        *behavior = od_config_store_crc32_update(*behavior, &d->busy_pin, 1u);
    }

    io->set_pin = bus->pin_write != NULL ? io_set_pin : NULL;
    io->read_bytes = bus->read_bytes != NULL ? io_read_bytes : NULL;
    io->cs_select = bus->cs_select != NULL && d->cs_pin != 0xFFu && d->cs_pin_2 != 0xFFu &&
        d->cs_pin != d->cs_pin_2 ? io_cs_select : NULL;
#if OD_EPD_WITH_CANDIDATE_ESC
    io->temperature_c = bus->temperature_c;
#endif
#if OD_EPD_WITH_PIN_CHECK
    const od_epd_cfg_spi_pins_t spi = {
        .data_pin = d->data_pin, .clk_pin = d->clk_pin, .cs_pin = d->cs_pin, .dc_pin = d->dc_pin,
    };
#endif
    for (unsigned i = 0u; i < sizeof aux + sizeof named; ++i) {
        const bool is_aux = i < sizeof aux;
        const unsigned ref = is_aux ? i : OD_SEQ_PINREF_RESET + i - sizeof aux;
        const uint8_t pin = is_aux ? aux[i] : named[i - sizeof aux];
        if (pin == 0xFFu) {
            continue;
        }
        if (io->set_pin != NULL) {
            for (uint8_t level = 0u; level < 3u; ++level) {
#if OD_EPD_WITH_PIN_CHECK
                if (bus->pin_supported != NULL &&
                    !bus->pin_supported(spi, OD_EPD_ESC_SET_PIN, pin, level)) {
                    continue;
                }
#endif
                limits->set_pins[level] |= UINT32_C(1) << ref;
            }
        }
        if (io->read_bytes != NULL) {
            for (uint8_t n = 0u; n < OD_EPD_SCRATCH_LEN; ++n) {
#if OD_EPD_WITH_PIN_CHECK
                if (bus->pin_supported != NULL &&
                    !bus->pin_supported(spi, OD_EPD_ESC_READ_SCRATCH, pin, (uint8_t)(n + 1u))) {
                    continue;
                }
#endif
                limits->read_pins[n] |= UINT32_C(1) << ref;
            }
        }
    }
}

static bool stored_waves(const struct stored_mode *s, uint8_t family, od_mut_span_t scratch,
                          od_epd_stored_limits_t *limits, uint32_t *behavior)
{
    for (uint8_t pass = 0u; pass < s->mode.passes; ++pass) {
        const uint8_t slot = s->mode.lut_slot[pass];
        const uint8_t patch = s->mode.vsn1[pass];
        uint32_t crc = 0u;
        uint16_t len = 0u;
        if (slot == UINT8_MAX) {
            if (patch != 0u) {
                return false;
            }
        } else if (slot >= OD_LUT_SLOT_MAX ||
                   !stored_waveform(stored_find(s, s->alternate, OD_PKT_DISPLAY_LUT, slot),
                                    family, scratch, &len, &crc)) {
            return false;
        }
        limits->lut_len[pass] = len;
        const uint8_t wave[] = {slot, patch, (uint8_t)len, (uint8_t)(len >> 8),
            (uint8_t)crc, (uint8_t)(crc >> 8), (uint8_t)(crc >> 16), (uint8_t)(crc >> 24)};
        *behavior = od_config_store_crc32_update(*behavior, wave, sizeof wave);
    }
    return true;
}

bool od_epd_cfg_preflight_stored(const struct DisplayConfig *display, uint32_t generation,
                                 od_epd_cfg_view_t view, uint8_t mode, const od_epd_cfg_bus_t *bus,
                                 od_mut_span_t scratch, od_epd_cfg_stored_mode_t *out)
{
    struct stored_mode s;
    od_epd_cfg_stored_mode_t result = {0};
    od_panel_desc_t desc = {0};
    od_epd_io_t io = {0};
    od_epd_stored_limits_t limits = {0};
    od_span_t seq;
    uint8_t mode_behavior[3];
    uint32_t behavior = 0u;

    if (out == NULL || !drive_bus_supported(bus) || !od_mut_span_valid(scratch) ||
        !stored_open(display, generation, view, mode, &s) ||
        !stored_identity(&s, display, &behavior) || !stored_panel(&s, display, &desc, &behavior)) {
        return false;
    }
    result.passes = s.mode.passes;
    result.color_scheme = s.mode.color_scheme == UINT8_MAX ? display->color_scheme : s.mode.color_scheme;
    result.temp_policy = s.mode.temp_policy;
    result.temp_min_c = s.mode.temp_min_c;
    result.temp_max_c = s.mode.temp_max_c;
    /* The live executor treats 0/0 as an undeclared window. */
    if (display->color_scheme == OD_COLOR_SCHEME_GRAY8 || result.temp_policy > OD_DRIVE_TEMP_REJECT ||
        (result.temp_policy != OD_DRIVE_TEMP_ADVISORY &&
         ((result.temp_min_c == 0 && result.temp_max_c == 0) ||
          result.temp_min_c > result.temp_max_c || result.temp_max_c == OD_EPD_TEMP_UNKNOWN)) ||
        od_color_display_geometry(display, result.color_scheme, &result.geometry) != OD_COLOR_OK ||
        result.geometry.total_bytes == 0u || result.geometry.total_bytes > UINT32_MAX / result.passes ||
        (result.geometry.layout == OD_COLOR_LAYOUT_SPLIT_HALVES && !OD_CAP_DUAL_CS) ||
        (result.geometry.layout == OD_COLOR_LAYOUT_CONTROLLER_PLANES && !OD_EPD_STORED_CONTROLLER_PLANES)) {
        return false;
    }
    result.total_bytes = result.geometry.total_bytes * result.passes;
    stored_bus_limits(display, bus, &io, &limits, &behavior);
    const od_span_t sleep = od_span_make(desc.sleep_seq, desc.sleep_seq_len);
    if (od_epd_check_stored_sequence(&desc, &io, sleep, &limits) != OD_EPD_RC_OK) {
        return false;
    }
    result.sleep_crc = od_config_store_crc32(sleep.p, sleep.n);
    limits.geometry = &result.geometry;
    limits.passes = result.passes;
    if (!stored_waves(&s, desc.lut_family, scratch, &limits, &behavior) ||
        !stored_mode_sequence(s.entry, scratch, &seq, mode_behavior) ||
        od_epd_check_stored_sequence(&desc, &io, seq, &limits) != OD_EPD_RC_OK ||
        !stored_k(&s, display, &result.fingerprint) || generation != od_config_store_generation()) {
        return false;
    }
    const uint8_t metadata[] = {mode, result.color_scheme, result.passes,
                                (uint8_t)seq.n, (uint8_t)(seq.n >> 8)};
    behavior = od_config_store_crc32_update(behavior, metadata, sizeof metadata);
    behavior = od_config_store_crc32_update(behavior, mode_behavior, sizeof mode_behavior);
    result.behavior_crc = od_config_store_crc32_update(behavior, seq.p, seq.n);
    *out = result;
    return true;
}

bool od_epd_cfg_stored_qualified(const struct DisplayConfig *display, uint32_t generation,
                                 uint32_t board, const od_epd_cfg_stored_qualification_t *qualification,
                                 const od_epd_cfg_bus_t *bus, od_mut_span_t scratch,
                                 od_epd_cfg_stored_mode_t *out)
{
    if (display == NULL || bus == NULL || out == NULL || qualification == NULL ||
        qualification->board != board ||
        qualification->panel_ic != display->panel_ic_type ||
        !od_epd_cfg_stored_recipe(display, generation, qualification->recipe)) {
        return false;
    }
    const od_epd_cfg_view_t view = qualification->view;
    if (qualification->recipe.n == 0u) {
        if (view != OD_EPD_CFG_VIEW_DEFAULT) {
            return false;
        }
    } else {
#if OD_CAP_PANEL_CANDIDATES
        od_epd_io_t io = {0};
        od_epd_stored_limits_t limits = {0};
        od_span_t sequence, mask;
        stored_bus_limits(display, bus, &io, &limits, NULL);
        if (view == OD_EPD_CFG_VIEW_UNRESOLVED || od_epd_cfg_cached_view(display->instance_number) != view ||
            !stored_candidate_shape(qualification->recipe, &sequence, &mask) ||
            !od_epd_check_stored_probe(&io, sequence, mask, &limits)) {
            return false;
        }
#else
        return false;
#endif
    }
    od_epd_cfg_stored_mode_t result;
    if (!od_epd_cfg_preflight_stored(display, generation, view, qualification->mode, bus, scratch, &result) ||
        result.behavior_crc != qualification->behavior_crc || result.sleep_crc != qualification->sleep_crc ||
        (qualification->temp_policies & (1u << result.temp_policy)) == 0u ||
        (result.temp_policy != OD_DRIVE_TEMP_ADVISORY &&
         (result.temp_min_c < qualification->temp_min_c || result.temp_max_c > qualification->temp_max_c))) {
        return false;
    }
    if (generation != od_config_store_generation()) {
        return false;
    }
#if OD_CAP_PANEL_CANDIDATES
    if (qualification->recipe.n != 0u && od_epd_cfg_cached_view(display->instance_number) != view) {
        return false;
    }
#endif
    *out = result;
    return true;
}
#endif
bool od_epd_cfg_select(uint8_t mode, od_epd_cfg_mode_t *out)
{
    if (!s_loaded || od_epd_select_mode(&s_epd, mode) != OD_EPD_RC_OK) {
        return false;
    }
    mode_header(&s_epd.active, out);
    return true;
}

bool od_epd_cfg_code_map(uint8_t out[4])
{
    if (!s_loaded || out == NULL) {
        return false;
    }
    memcpy(out, s_desc.code_map, sizeof(s_desc.code_map));
    return true;
}

uint8_t od_epd_cfg_mode_count(void)
{
    return s_loaded ? s_desc.mode_count : 0u;
}

bool od_epd_cfg_has_drive_data(const struct DisplayConfig *d)
{
    return d != NULL && od_cfg_has_drive_data(d->instance_number, d->color_scheme);
}

static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool mode_name_is(const od_cfg_entry_t *e, const char *name)
{
    char n[12];

    if (od_cfg_read(e, MODE_OFF_NAME, (uint8_t *)n, sizeof n) != sizeof n) {
        return false;
    }
    for (size_t k = 0u; k < sizeof n; ++k) {
        if (lower(n[k]) != lower(name[k])) {
            return false;
        }
        if (name[k] == '\0') {
            return true;
        }
    }
    return name[sizeof n] == '\0';
}

int od_epd_cfg_find_mode(const char *name)
{
    if (!s_loaded || name == NULL) {
        return -1;
    }
    for (uint8_t i = 0u; i < s_mode_entries; i++) {
        const od_cfg_entry_t *e = drive_entry((int)s_mode_entry[i]);

        /* A packet shadowed by an earlier one with the same mode_index is not that mode. */
        if (e != NULL && mode_entry(e->sub) == e && mode_name_is(e, name)) {
            return (int)e->sub;
        }
    }
    return -1;
}

/* min == max == 0 is the zero-filled "no window declared". */
static bool mode_temp_ok(const od_epd_cfg_mode_t *m, int8_t t)
{
    return (m->temp_min_c == 0 && m->temp_max_c == 0) ||
           (t >= m->temp_min_c && t <= m->temp_max_c);
}

static bool read_loaded_mode(uint8_t mode, od_epd_cfg_mode_t *out)
{
    od_epd_mode_t m;

    if (!s_loaded || mode >= s_desc.mode_count || !io_mode_read(mode, &m)) {
        return false;
    }
    mode_header(&m, out);
    return true;
}

uint8_t od_epd_cfg_prepare_mode(uint8_t *mode, int8_t temp_c, od_epd_cfg_mode_t *out,
                                od_epd_cfg_mode_t *asked)
{
    od_epd_cfg_mode_t hdr;

    if (mode == NULL || !read_loaded_mode(*mode, &hdr)) {
        return OD_ERR_DRIVE_BAD_MODE;
    }
    if (asked != NULL) {
        *asked = hdr;
    }
    if (temp_c != OD_EPD_CFG_TEMP_UNKNOWN && !mode_temp_ok(&hdr, temp_c)) {
        if (hdr.temp_policy == OD_DRIVE_TEMP_REJECT) {
            return OD_ERR_DRIVE_TEMP_RANGE;
        }
        /* SUBSTITUTE falls back to mode 0, the panel's default full refresh, and only when
         * mode 0's own window covers the reading. */
        if (hdr.temp_policy == OD_DRIVE_TEMP_SUBSTITUTE) {
            if (*mode == 0u || !read_loaded_mode(0u, &hdr) || !mode_temp_ok(&hdr, temp_c)) {
                return OD_ERR_DRIVE_TEMP_RANGE;
            }
            *mode = 0u;
        }
    }
    if (out != NULL) {
        *out = hdr;
    }
    return 0u;
}

uint8_t od_epd_cfg_select_policy(uint8_t *mode, int8_t temp_c, od_epd_cfg_mode_t *out)
{
    const uint8_t rc = od_epd_cfg_prepare_mode(mode, temp_c, NULL, NULL);

    if (rc != 0u) {
        return rc;
    }
    return od_epd_cfg_select(*mode, out) ? 0u : OD_ERR_DRIVE_BAD_MODE;
}

static bool mode_usable(const od_epd_cfg_mode_t *m, int8_t temp_c)
{
    return temp_c == OD_EPD_CFG_TEMP_UNKNOWN || m->temp_policy == OD_DRIVE_TEMP_ADVISORY ||
           mode_temp_ok(m, temp_c);
}

int od_epd_cfg_find_usable_mode(const char *name, int8_t temp_c)
{
    const int m = od_epd_cfg_find_mode(name);
    od_epd_cfg_mode_t h;

    return m >= 0 && read_loaded_mode((uint8_t)m, &h) && mode_usable(&h, temp_c) ? m : -1;
}

bool od_epd_cfg_has_usable_default_mode(uint8_t instance, const char *name, int8_t temp_c)
{
    bool has_panel = false;

    if (name == NULL || !config_index_ready()) {
        return false;
    }
    for (int i = 0; i < od_cfg_index_count(); ++i) {
        const od_cfg_entry_t *e = od_cfg_index_entry(i);

        if (e != NULL && e->type == OD_PKT_DISPLAY_PANEL && e->instance == instance) {
            uint8_t head[PANEL_OFF_SLEEPSEQ];

            has_panel = od_cfg_read(e, 0u, head, sizeof head) == sizeof head;
            break;
        }
    }
    if (!has_panel) {
        return false;
    }
    for (int i = 0; i < od_cfg_index_count(); ++i) {
        const od_cfg_entry_t *e = od_cfg_index_entry(i);
        if (e != NULL && e->type == OD_PKT_DISPLAY_MODE && e->instance == instance &&
            e == indexed_mode(instance, 0, e->sub) && mode_name_is(e, name)) {
            od_epd_mode_t m;
            od_epd_cfg_mode_t h;

            if (e->sub == UINT8_MAX || !read_mode(e, &m, MODE_READ_VALIDATE)) {
                return false;
            }
            mode_header(&m, &h);
            return mode_usable(&h, temp_c);
        }
    }
    return false;
}

void od_epd_cfg_set_window(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t planes)
{
    od_epd_set_window(&s_epd, x, y, w, h, planes);
}

static void set_pass_result(int rc)
{
    s_last_rc = rc;
#if OD_CAP_PANEL_CANDIDATES
    if (rc == OD_EPD_RC_BUSY) {
        od_epd_cfg_forget_probe();
    }
#endif
#if OD_CAP_SLIDESHOW
    if (s_epd.bus_faulted) {
        od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
    }
#endif
}

bool od_epd_cfg_finish_with_tail(uint8_t mode)
{
    if (!s_in_pass) {
        return false;
    }
#if OD_CAP_SLIDESHOW
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
#endif
    set_pass_result(od_epd_finish_with_tail(&s_epd, mode));   /* still held: the tail is read from storage */
    set_in_pass(false);
    return s_last_rc == OD_EPD_RC_OK;
}

#if OD_EPD_WITH_CANDIDATE_ESC
static bool begin_pass(uint8_t pass, bool allow_fast_tail)
#else
bool od_epd_cfg_begin_pass(uint8_t pass)
#endif
{
    if (!s_loaded) {
        s_epd.io_started = false;
        s_last_rc = OD_EPD_RC_ARG;
        return false;
    }
    set_in_pass(true);   /* before the walk reads the stored sequence */
#if OD_EPD_WITH_CANDIDATE_ESC
    const int tail_mode = allow_fast_tail ? od_epd_cfg_find_mode("fast") : -1;
    set_pass_result(od_epd_begin_pass_with_tail(&s_epd, pass, tail_mode));
#else
    set_pass_result(od_epd_begin_pass(&s_epd, pass));
#endif
    set_in_pass(s_last_rc == OD_EPD_RC_OK);
    return s_in_pass;
}

#if OD_EPD_WITH_CANDIDATE_ESC
bool od_epd_cfg_begin_pass(uint8_t pass)
{
    return begin_pass(pass, false);
}

bool od_epd_cfg_begin_pass_with_fast_tail(void)
{
    return begin_pass(0u, true);
}
#endif

void od_epd_cfg_raw_detach(void)
{
    s_epd.busy_wait = OD_EPD_WAIT_FULL;   /* the host can start a refresh itself */
    set_in_pass(false);
}

bool od_epd_cfg_write(const uint8_t *data, size_t len)
{
    if (!s_in_pass) {
        return false;
    }
    const int rc = od_epd_write_image_chunk(&s_epd, data, len);
    if (s_epd.bus_faulted) {
        set_pass_result(rc);
        set_in_pass(false);
    }
    return rc == OD_EPD_RC_OK;
}

bool od_epd_cfg_next_plane(void)
{
    if (!s_in_pass) {
        return false;
    }
    set_pass_result(od_epd_next_plane(&s_epd));
    if (s_last_rc != OD_EPD_RC_OK) {
        set_in_pass(false);        /* the walk is over; nothing reads the config any more */
    }
    return s_last_rc == OD_EPD_RC_OK;
}

bool od_epd_cfg_finish(void)
{
    if (!s_in_pass) {
        s_last_rc = OD_EPD_RC_STATE;
        return false;
    }
#if OD_CAP_SLIDESHOW
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
#endif
    set_pass_result(od_epd_finish_pass(&s_epd));   /* still held: the tail is read from storage */
    set_in_pass(false);
    return s_last_rc == OD_EPD_RC_OK;
}

void od_epd_cfg_sleep(void)
{
    set_in_pass(false);
    if (s_loaded) {
        (void)od_epd_sleep(&s_epd);
    }
}

int od_epd_cfg_last_rc(void)
{
    return s_last_rc;
}

#if OD_CAP_DRIVE_WRITE
bool od_epd_cfg_begin_drive_pass(uint8_t pass)
{
    s_live_drive_begin = true;
    const bool ok = od_epd_cfg_begin_pass(pass);
    s_live_drive_begin = false;
    return ok;
}

uint8_t od_epd_cfg_drive_begin_error(void)
{
    return od_epd_drive_begin_error(s_last_rc, s_epd.io_started);
}
#else
#define od_epd_cfg_begin_drive_pass od_epd_cfg_begin_pass
#endif

/* --- multi-pass stream ---------------------------------------------------------------------- */

/* Bytes the marker the walk is paused on takes (see od_epd_cfg_stream_t). */
static uint32_t marker_budget(const od_epd_cfg_stream_t *s)
{
    const uint8_t part = s_epd.img_part;
    const uint8_t of = s_epd.img_of == 0u ? 1u : s_epd.img_of;
    return od_epd_image_budget(s->layout, s->frame_bytes, s->plane_size, s->part_bytes, part, of);
}

bool od_epd_cfg_inline_expect(uint16_t prefix_len)
{
#if OD_EPD_LUT_CACHE > 0
    s_inline_expect = prefix_len;
    return s_loaded && prefix_len > OD_LUT_INLINE_HDR;
#else
    (void)prefix_len;
    return false;
#endif
}

int od_epd_cfg_check_pass(uint8_t pass)
{
    return s_loaded ? od_epd_check_pass(&s_epd, pass) : OD_EPD_RC_ARG;
}

#if OD_EPD_LUT_CACHE > 0
/* One inline table header or body chunk. Tables are checked as each completes; the pass begins
 * when the whole prefix is in (od_epd_cfg_stream_write). */
static bool inline_feed(od_epd_cfg_stream_t *s, const uint8_t *d, uint32_t n)
{
    while (n > 0u) {
        od_lut_cache_entry_t *c = (od_lut_cache_entry_t *)s->in_entry;

        if (s->in_hdr_n < OD_LUT_INLINE_HDR) {
            s->in_hdr[s->in_hdr_n++] = *d++;
            n--;
            if (s->in_hdr_n < OD_LUT_INLINE_HDR) {
                continue;
            }
            s->in_len = rd16(&s->in_hdr[1]);
            s->in_got = 0u;
            if (s->in_hdr[0] >= OD_LUT_SLOT_MAX || s->in_len == 0u ||
                s->in_len > OD_LUT_MAX_BYTES ||
                od_lut_cache_find(s_instance, s->in_hdr[0], true, 0u) != NULL ||
                (c = od_lut_cache_claim()) == NULL) {
                od_log_error("drive: inline table %u refused", (unsigned)s->in_hdr[0]);
                return false;
            }
            c->used = false;
            c->is_inline = false;
            s->in_entry = c;
            continue;
        }
        {
            uint32_t take = (uint32_t)(s->in_len - s->in_got);

            if (take > n) {
                take = n;
            }
            memcpy(&c->data[s->in_got], d, take);
            s->in_got = (uint16_t)(s->in_got + take);
            d += take;
            n -= take;
        }
        if (s->in_got == s->in_len) {
            if (od_lut_crc16(0xFFFFu, c->data, s->in_len) != rd16(&s->in_hdr[3]) ||
                !od_lut_lint(s_desc.lut_family, c->data, s->in_len)) {
                od_log_error("drive: inline table %u CRC/lint failed", (unsigned)s->in_hdr[0]);
                return false;
            }
            c->used = true;
            c->is_inline = true;
            c->instance = s_instance;
            c->slot = s->in_hdr[0];
            c->len = s->in_len;
            c->gen = 0u;
            s->in_entry = NULL;
            s->in_hdr_n = 0u;
            s->in_tables++;
        }
    }
    return true;
}
#endif

bool od_epd_cfg_stream_init(od_epd_cfg_stream_t *s, const od_color_geometry_t *frame,
                            uint8_t passes, bool compressed, const uint8_t *tail,
                            uint16_t tail_len)
{
    const uint32_t prefix = s_inline_expect;
    const uint64_t total = frame != NULL
                         ? (uint64_t)frame->total_bytes * passes + prefix : 0u;

    if (s == NULL || total == 0u || total > UINT32_MAX) {
        return false;
    }
    if (compressed) {
        uint32_t declared;

        if (tail == NULL || tail_len < 4u) {
            return false;
        }
        declared = (uint32_t)tail[0] | ((uint32_t)tail[1] << 8)
                 | ((uint32_t)tail[2] << 16) | ((uint32_t)tail[3] << 24);
        if (declared != (uint32_t)total) {
            od_log_error("drive: declared %u != passes*frame %u", (unsigned)declared,
                         (unsigned)total);
            return false;
        }
    }
    memset(s, 0, sizeof(*s));
    s_inline_expect = 0u;
    s->prefix_len = prefix;
    s->frame_bytes = frame->total_bytes;
    s->total_bytes = (uint32_t)total;
    s->passes = passes;
    s->layout = (uint8_t)frame->layout;
    s->part_bytes[0] = frame->part_bytes[0];
    s->part_bytes[1] = frame->part_bytes[1];
    s->plane_size = frame->layout == OD_COLOR_LAYOUT_CONTROLLER_PLANES ? frame->part_bytes[0] : 0u;
    s->marker_end = marker_budget(s);
    return true;
}

bool od_epd_cfg_stream_write(od_epd_cfg_stream_t *s, uint32_t stream_offset,
                             const uint8_t *data, size_t len, void (*phase)(bool refreshing))
{
    size_t off = 0u;

    if (s == NULL) {
        return false;
    }
#if OD_CAP_DRIVE_WRITE
    s->write_error = OD_ERR_DRIVE_BAD_SIZE;
#endif
    if (data == NULL) {
        return false;
    }
    while (off < len && stream_offset + (uint32_t)off < s->prefix_len) {
#if OD_EPD_LUT_CACHE > 0
        const uint32_t at = stream_offset + (uint32_t)off;
        uint32_t take = s->prefix_len - at;

        if (take > len - off) {
            take = (uint32_t)(len - off);
        }
        if (!inline_feed(s, data + off, take)) {
            return false;
        }
        off += take;
        if (at + take == s->prefix_len) {
            if (s->in_hdr_n != 0u || s->in_tables == 0u) {
                od_log_error("drive: inline prefix ends inside a table");
                return false;
            }
            if (!od_epd_cfg_begin_drive_pass(0u)) {
#if OD_CAP_DRIVE_WRITE
                s->write_error = od_epd_cfg_drive_begin_error();
#endif
                od_log_error("drive: pass 0 begin failed after inline tables (rc %d)",
                             od_epd_cfg_last_rc());
                return false;
            }
            /* The budget depends on the marker the walk is paused on, which only exists now. */
            s->marker_end = marker_budget(s);
        }
#else
        return false;
#endif
    }
    if (off < len && stream_offset + (uint32_t)off < s->prefix_len) {
        return false;
    }
    if (off == len) {
        return true;
    }
#if OD_CAP_DRIVE_WRITE
    s->write_error = OD_ERR_DRIVE_RUNTIME;
#endif
    stream_offset -= s->prefix_len;
    while (off < len) {
        const uint32_t logical = stream_offset + (uint32_t)off;
        const uint32_t frame_end = (uint32_t)(s->pass + 1u) * s->frame_bytes;
        const uint32_t frame_start = frame_end - s->frame_bytes;
        uint32_t chunk = (uint32_t)(len - off);

        if (logical >= frame_end || logical < frame_start) {
            return false;
        }
        /* The marker's budget is spent but the frame is not: the next bytes belong to the
         * sequence's next image marker (plane 1, slice 1, ...). */
        if (logical == s->marker_end) {
            if (!od_epd_cfg_next_plane()) {
                od_log_error("drive: sequence has no image marker for offset %u",
                             (unsigned)logical);
                return false;
            }
            s->marker_end = logical + marker_budget(s);
        }
        if (s->marker_end > frame_end) {
            s->marker_end = frame_end;
        }
        if (logical > s->marker_end) {
            return false;
        }
        if (chunk > s->marker_end - logical) {
            chunk = s->marker_end - logical;
        }
        if (!od_epd_cfg_write(data + off, chunk)) {
            return false;
        }
        off += chunk;

        if (logical + chunk == frame_end && s->pass + 1u < s->passes) {
            if (phase != NULL) {
                phase(true);
            }
            if (!od_epd_cfg_finish()) {
                od_log_error("drive: pass %u refresh failed (rc %d)", (unsigned)s->pass, s_last_rc);
                return false;
            }
            s->pass++;
            if (!od_epd_cfg_begin_drive_pass(s->pass)) {
                od_log_error("drive: pass %u begin failed", (unsigned)s->pass);
                return false;
            }
            s->marker_end = frame_end + marker_budget(s);
            if (phase != NULL) {
                phase(false);
            }
        }
    }
    return true;
}

/* --- raw session ---------------------------------------------------------------------------- */

void od_epd_cfg_raw_cmd(const uint8_t *data, uint16_t len)
{
    if (s_bus == NULL || data == NULL || len == 0u) {
        return;
    }
    s_bus->cmd(data[0]);
    if (len > 1u) {
        s_bus->data(&data[1], (size_t)(len - 1u));
    }
}

void od_epd_cfg_raw_data(const uint8_t *data, uint16_t len)
{
    if (s_bus != NULL && data != NULL && len != 0u) {
        s_bus->data(data, len);
    }
}

/* Raw BUSY ignores the descriptor's busy_usable flag: a host debugging a panel asks what the pin
 * says, and a panel whose BUSY is marked unusable is exactly the one being characterised. */
static bool raw_busy_now(void)
{
    const int level = s_bus->busy_read();

    return level >= 0 && level != (s_desc.busy_idle_level != 0u);
}

void od_epd_cfg_raw_busy(uint32_t timeout_ms, uint16_t *elapsed_ms_out, bool *still_busy_out)
{
    uint32_t t0;
    uint32_t waited = 0u;

    if (s_bus == NULL) {
        if (elapsed_ms_out != NULL) {
            *elapsed_ms_out = 0u;
        }
        if (still_busy_out != NULL) {
            *still_busy_out = false;
        }
        return;
    }
    t0 = s_bus->now_ms();
    while (raw_busy_now()) {
        waited = s_bus->now_ms() - t0;
        if (waited >= timeout_ms) {
            break;
        }
        s_bus->delay_ms(RAW_BUSY_POLL_MS);
    }
    waited = s_bus->now_ms() - t0;
    if (elapsed_ms_out != NULL) {
        *elapsed_ms_out = (uint16_t)(waited > 0xFFFFu ? 0xFFFFu : waited);
    }
    if (still_busy_out != NULL) {
        *still_busy_out = raw_busy_now();
    }
}

void od_epd_cfg_raw_reset(uint8_t hold_ms)
{
    if (s_bus != NULL) {
        s_bus->reset(hold_ms == 0u ? 1u : hold_ms);
    }
}

#if OD_EPD_WITH_ASYNC
od_epd_t *od_epd_cfg_selected(void)
{
    return s_loaded && !s_in_pass ? &s_epd : NULL;
}
#endif
