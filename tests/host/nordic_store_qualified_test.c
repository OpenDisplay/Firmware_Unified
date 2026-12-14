/* nordic_store_qualified: the qualified operations od_store_nordic.c adds in the
 * CONFIG_OD_NORDIC_STORE_QUALIFIED test build -- adoption, uploads, erase, display and the
 * physical factory reset -- on the module flash and EN04 U5, driven through the target hooks in
 * the order shared code calls them. Over the real legacy store, carrier session, store records
 * (od_store_records.c on od_hal_nvs_records.c and od_ab_record.c) and the two faked parts of
 * nordic_store_fakes.inc. The records partition is a 16 KiB array behind the flash_area calls.
 *
 * Every case also asserts that the part not addressed was never written and that no module
 * transaction ran while U5 was selected. */
#include "nordic_store_fakes.inc"

#include <sys/types.h>
#include <zephyr/storage/flash_map.h>

#include "od_store_adopt.h"
#include "od_store_display.h"
#include "od_store_erase.h"
#include "od_store_records.h"
#include "od_store_reset.h"
#include "od_store_write.h"

/* ---- the records partition ---------------------------------------------------------------- */

static uint8_t rec_mem[0x4000];

int flash_area_open(uint8_t id, const struct flash_area **fa)
{
    static const struct flash_area area = { 7u };

    *fa = &area;
    return id == 7u ? 0 : -1;
}

int flash_area_read(const struct flash_area *fa, off_t off, void *dst, size_t len)
{
    (void)fa;
    if (off < 0 || (size_t)off + len > sizeof rec_mem) {
        return -1;
    }
    memcpy(dst, &rec_mem[off], len);
    return 0;
}

int flash_area_write(const struct flash_area *fa, off_t off, const void *src, size_t len)
{
    const uint8_t *s = src;

    (void)fa;
    if (off < 0 || (size_t)off + len > sizeof rec_mem) {
        return -1;
    }
    for (size_t i = 0u; i < len; i++) {
        rec_mem[(size_t)off + i] &= s[i];
    }
    return 0;
}

int flash_area_erase(const struct flash_area *fa, off_t off, size_t len)
{
    (void)fa;
    if (off < 0 || (size_t)off + len > sizeof rec_mem) {
        return -1;
    }
    memset(&rec_mem[off], 0xFF, len);
    return 0;
}

/* ---- the rest of the target ---------------------------------------------------------------- */

static unsigned draws;
static uint8_t drawn[FRAME];
static unsigned services;

void od_watchdog_app_service(void)
{
    ++services;
}

static bool xfer_busy;
bool od_xfer_active(void) { return xfer_busy; }

/* Called between the first and second chunk the panel takes. */
static void (*mid_draw)(void);
static unsigned refreshes;

/* As opendisplay_display.c streams it: in chunks, then the check, then the refresh. */
bool opendisplay_display_draw_staged(uint32_t len)
{
    ++draws;
    if (len != FRAME) {
        return false;
    }
    for (uint32_t off = 0u; off < len; off += 1024u) {
        const uint32_t n = len - off < 1024u ? len - off : 1024u;
        if (!od_store_nordic_staged_read(off, drawn + off, n)) {
            return false;
        }
        if (off == 0u && mid_draw != NULL) {
            mid_draw();
        }
    }
    if (!od_store_nordic_staged_verified()) {
        return false;
    }
    ++refreshes;
    return true;
}

/* ---- helpers ------------------------------------------------------------------------------ */

/* A byte the panel has not taken yet changes on the part: slot 1, payload offset 3000. */
static uint32_t mid_flip_at(uint8_t id)
{
    const od_imgstore_info_t g = id == OD_STORE_NORDIC_MODULE_ID ? *od_store_status() : u5_geometry();
    return od_imgstore_slot_address(&g, 1u) + 256u + 3000u; /* past the 256-byte header */
}
static void mid_flip_module(void) { mod_mem[mid_flip_at(OD_STORE_NORDIC_MODULE_ID)] ^= 0x10u; }
static void mid_flip_u5(void) { u5_mem[mid_flip_at(OD_STORE_NORDIC_CARRIER_ID)] ^= 0x10u; }
static void mid_flip_restore(uint8_t id)
{
    if (id == OD_STORE_NORDIC_MODULE_ID) {
        mid_flip_module();
    } else {
        mid_flip_u5();
    }
}

static uint8_t mod_before[MODULE_SIZE];
static uint8_t u5_before[CARRIER_SIZE];

static void keep(void)
{
    memcpy(mod_before, mod_mem, sizeof mod_before);
    memcpy(u5_before, u5_mem, sizeof u5_before);
}

static bool module_untouched(void) { return memcmp(mod_before, mod_mem, sizeof mod_mem) == 0; }
static bool u5_untouched(void) { return memcmp(u5_before, u5_mem, sizeof u5_mem) == 0; }

/* Both parts formatted and the module mounted, over a records partition holding `records`. */
static void board_over(uint8_t records)
{
    memset(rec_mem, records, sizeof rec_mem);
    memcpy(u5_uid, (const uint8_t[16]){ 0xC5u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u,
                                        12u, 13u, 14u, 15u }, 16u);
    memcpy(mod_uid, (const uint8_t[16]){ 0x3Du, 9u, 8u, 7u, 6u, 5u, 4u, 3u, 2u, 1u, 0u, 1u, 2u,
                                         3u, 4u, 5u }, 16u);
    memcpy(mod_id, (const uint8_t[3]){ 0x85u, 0x60u, 0x15u }, 3u);
    u5_ignore_program = false;
    mod_ignore_program = false;
    mid_draw = NULL;
    fresh_board(true);
    cfg.display_count = 1u;
    cfg.displays[0].pixel_width = 296u;
    cfg.displays[0].pixel_height = 152u;
    cfg.displays[0].color_scheme = 1u;
    v_cs_overlap = v_u5_unpowered = 0u;
    u5_spi_programs = u5_spi_erases = 0u;
}

static void board(void)
{
    board_over(0xFFu);
}

static bool isolated(void)
{
    return v_cs_overlap == 0u && v_u5_unpowered == 0u && v_unadmitted == 0u &&
           v_drop_driven == 0u && mod_foreign_opens == 0u;
}

/* Adoption as od_store_adopt.c drives it. Returns the new proof, or zero. */
static uint64_t adopt(uint8_t id)
{
    od_store_inventory_snapshot_t s;
    od_store_adopt_lease_t lease;
    uint64_t nonce = 0u;

    if (snap(id, &s) != 0u || (s.flags & OD_STORE_FLAG_ADOPT) == 0u) {
        return 0u;
    }
    if (od_store_adopt_app_open(binding(id), s.proof, &lease) != 0u) {
        return 0u;
    }
    if (od_store_records_load(lease.records) != OD_STORE_RECORD_OK ||
        od_store_records_adopt_check(lease.records, &lease.evidence) != OD_STORE_RECORD_OK ||
        od_store_adopt_app_recheck(binding(id), s.proof) != 0u ||
        od_store_records_adopt(lease.records, &lease.evidence, &nonce) != OD_STORE_RECORD_OK) {
        od_store_adopt_app_finish(binding(id), 0u, true);
        return 0u;
    }
    od_store_adopt_app_finish(binding(id), nonce, false);
    return snap(id, &s) == 0u && s.state == OD_STORE_STATE_AVAILABLE ? s.proof : 0u;
}

static void frame(uint8_t *buf, uint8_t seed)
{
    for (uint32_t i = 0u; i < FRAME; i++) {
        buf[i] = (uint8_t)(seed + i * 7u);
    }
}

typedef enum { CUT_NONE, CUT_RAIL, CUT_ABORT, CUT_IGNORE } cut_t;

/* Programs and erases either part has taken, on the bus. */
static unsigned media_writes(void)
{
    return mod_mutations + u5_spi_programs + u5_spi_erases;
}

static unsigned writes_at_cut;

static void cut(cut_t how)
{
    writes_at_cut = media_writes();
    switch (how) {
    case CUT_RAIL:
        /* The session closes under the binding and another opens: a new power epoch, with
         * the same part answering. */
        od_carrier_nor_abort();
        now_us += 2000000u;
        (void)od_carrier_nor_open();
        break;
    case CUT_ABORT: od_carrier_nor_request_abort(); break;
    case CUT_IGNORE: u5_ignore_program = true; break;
    default: break;
    }
}

/* One qualified upload as od_store_write.c drives it, with a cut before the stage given
 * (0 acquire-to-open, 1 mid-write, 2 before commit). The verdict is commit's. */
static bool upload(uint8_t id, uint64_t proof, uint8_t slot, uint8_t seed, cut_t how, int at,
                   uint32_t *crc)
{
    static uint8_t buf[FRAME];
    od_store_write_lease_t lease;
    bool ok;

    frame(buf, seed);
    *crc = od_imgstore_crc32(0u, buf, FRAME);
    if (od_store_write_app_acquire(binding(id), proof, &lease) != 0u) {
        return false;
    }
    if (at == 0) {
        cut(how);
    }
    ok = od_store_write_app_current() && od_store_write_app_open(slot, FRAME) == 0u;
    for (uint32_t off = 0u; ok && off < FRAME; off += 1000u) {
        if (at == 1 && off == 8000u) {
            cut(how);
        }
        ok = od_store_write_app_current() &&
             od_store_write_app_write(od_span_make(&buf[off], 1000u));
    }
    if (at == 2) {
        cut(how);
    }
    ok = ok && od_store_write_app_current() && od_store_write_app_commit();
    /* As od_store_write_release(): cleanup and invalidation follow the medium. */
    {
        const bool current = od_store_write_app_current();
        od_store_write_app_release(current, !current);
    }
    return ok;
}

static bool slot_of(uint8_t id, uint64_t proof, uint8_t slot, od_store_slot_t *out)
{
    od_store_inventory_snapshot_t s;
    bool ok;

    if (snap(id, &s) != 0u || s.proof != proof ||
        od_store_inventory_app_open(binding(id), proof) != 0u) {
        return false;
    }
    ok = od_store_inventory_app_slot(slot, out);
    return od_store_inventory_app_close() == 0u && ok;
}

static uint8_t erase(uint8_t id, uint64_t proof, int slot)
{
    od_store_erase_lease_t lease;
    uint8_t err = od_store_erase_app_open(binding(id), proof, &lease);
    uint8_t fin;

    if (err != 0u) {
        return err;
    }
    err = od_store_erase_app_check(binding(id), slot < 0 ? 0u : (uint8_t)slot);
    if (err == 0u) {
        err = slot < 0 ? od_store_erase_app_all(binding(id))
                       : od_store_erase_app_slot(binding(id), (uint8_t)slot);
    }
    fin = od_store_erase_app_finish(binding(id));
    return err != 0u ? err : fin;
}

static bool show(uint8_t id, uint64_t proof, uint8_t slot, uint32_t digest)
{
    od_store_display_identity_t image;
    bool ok;

    memset(&image, 0, sizeof image);
    image.ref.store_id = id;
    image.ref.slot = slot;
    image.proof = proof;
    image.digest = digest;
    if (od_store_display_app_busy() || od_store_inventory_app_open(binding(id), proof) != 0u) {
        return false;
    }
    ok = od_store_display_app_check(&image) == 0u && od_store_display_app_prepare(&image) &&
         od_store_display_app_draw_pass(&image, 0u);
    od_store_display_app_finish();
    return od_store_inventory_app_close() == 0u && ok;
}

/* ---- cases -------------------------------------------------------------------------------- */

static bool blank(const uint8_t *p, size_t n)
{
    for (size_t i = 0u; i < n; i++) {
        if (p[i] != 0xFFu) {
            return false;
        }
    }
    return true;
}

/* First: the partition is prepared once, at its first access after boot. */
static void residue_from_the_older_layout(void)
{
    od_store_inventory_snapshot_t m;

    CASE("older-layout bytes in the records partition are erased at first access, then adoptable");
    board_over(0x5Au); /* the module mount is the first access */
    CHECK(blank(rec_mem, sizeof rec_mem));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_READ_ONLY &&
          (m.flags & OD_STORE_FLAG_ADOPT) != 0u);
    CHECK(adopt(OD_STORE_NORDIC_MODULE_ID) != 0u);

    CASE("later, the same bytes are not erased: the store is quarantined");
    board();
    memset(rec_mem, 0x5A, sizeof rec_mem);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && !blank(rec_mem, sizeof rec_mem));
    CHECK(m.state == OD_STORE_STATE_QUARANTINED && m.flags == 0u);
}

static void unadopted_offers_adopt_only(void)
{
    od_store_inventory_snapshot_t m, c;
    od_store_write_lease_t lease;

    CASE("unadopted: both stores read-only, ADOPT offered, nothing else");
    board();
    keep();
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_READ_ONLY);
    CHECK(m.flags == (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPT));
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_READ_ONLY);
    CHECK(c.flags == (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPT));
    CHECK(module_untouched() && u5_untouched() && isolated());

    CASE("a stale proof is refused before any medium is touched");
    CHECK(od_store_write_app_acquire(binding(OD_STORE_NORDIC_MODULE_ID), m.proof + 99u, &lease) ==
          OD_ERR_STORE_STALE);
    CHECK(od_store_write_app_acquire(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof + 99u,
                                     &lease) == OD_ERR_STORE_STALE);
    CHECK(module_untouched() && u5_untouched());
}

static void adoption(void)
{
    od_store_inventory_snapshot_t m, c;
    uint64_t pm, pc;

    CASE("adopting writes only the records; the stores become available with a fresh proof");
    board();
    keep();
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    pm = adopt(OD_STORE_NORDIC_MODULE_ID);
    CHECK(pm != 0u && pm != m.proof);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(pc != 0u && pc != c.proof);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.proof == pm);
    CHECK(m.flags == (OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_ADOPTED |
                      OD_STORE_FLAG_WRITE_DIRECT | OD_STORE_FLAG_WRITE_PIPE |
                      OD_STORE_FLAG_DISPLAY | OD_STORE_FLAG_ERASE | OD_STORE_FLAG_ERASE_ALL));
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.proof == pc &&
          c.state == OD_STORE_STATE_AVAILABLE);
    CHECK(module_untouched() && u5_untouched() && mod_mutations == 0u && u5_mutations == 0u &&
          u5_spi_programs == 0u && u5_spi_erases == 0u && isolated());

    CASE("the adoption survives a reboot of the inventory: records, not RAM");
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_AVAILABLE);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_AVAILABLE);

    CASE("records changed behind the inventory: every incarnation change is a new proof");
    {
        static uint8_t adopted[sizeof rec_mem];
        uint64_t p1, p2;

        memcpy(adopted, rec_mem, sizeof rec_mem);
        CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
        p1 = m.proof;
        memset(rec_mem, 0xFF, sizeof rec_mem);
        CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_READ_ONLY);
        CHECK(m.proof != p1);
        p2 = m.proof;
        memcpy(rec_mem, adopted, sizeof rec_mem);
        CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_AVAILABLE);
        CHECK(m.proof != p2 && m.proof != p1);
    }

    CASE("a part changed between adoption's open and its recheck is not adopted");
    board();
    {
        od_store_adopt_lease_t lease;
        CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
        CHECK(od_store_adopt_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof, &lease) == 0u);
        u5_uid[7] ^= 0x10u;
        CHECK(od_store_adopt_app_recheck(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
              OD_ERR_STORE_STALE);
        od_store_adopt_app_finish(binding(OD_STORE_NORDIC_CARRIER_ID), 0u, true);
        CHECK(!rail_on);
        CHECK(module_mount(IDENTITY, FRAME));
        u5_uid[7] ^= 0x10u;
    }

    CASE("a different part at the same place is not the adopted store");
    board();
    CHECK(adopt(OD_STORE_NORDIC_CARRIER_ID) != 0u);
    u5_uid[0] ^= 1u;
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state != OD_STORE_STATE_AVAILABLE &&
          (c.flags & OD_STORE_FLAG_WRITE_DIRECT) == 0u);

    CASE("a part whose unique ID reads unstable has no evidence and is not offered adoption");
    board();
    u5_uid[0] = 0xFFu;
    memset(u5_uid, 0xFF, sizeof u5_uid);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && (c.flags & OD_STORE_FLAG_ADOPT) == 0u);
}

static void uploads_land_on_the_addressed_part_only(void)
{
    static uint8_t want[FRAME];
    od_store_slot_t s;
    uint64_t pm, pc;
    uint32_t crc;

    CASE("a U5 upload programs U5 through od_flash_nor; the module is never written");
    board();
    pm = adopt(OD_STORE_NORDIC_MODULE_ID);
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
    reset_counts();
    keep();
    CHECK(upload(OD_STORE_NORDIC_CARRIER_ID, pc, 1u, 0x40u, CUT_NONE, -1, &crc));
    CHECK(module_untouched() && mod_mutations == 0u);
    CHECK(!u5_untouched() && u5_spi_programs > 0u && isolated());
    CHECK(slot_of(OD_STORE_NORDIC_CARRIER_ID, pc, 1u, &s));
    CHECK(s.state == OD_SLOT_VALID && s.digest == crc && s.payload_len == FRAME);
    CHECK(!rail_on && carrier_parked());

    CASE("the U5 bytes are the frame, at the slot's payload");
    frame(want, 0x40u);
    {
        const od_imgstore_info_t g = u5_geometry();
        const uint32_t at = od_imgstore_slot_address(&g, 1u) + 256u;
        CHECK(memcmp(&u5_mem[at], want, FRAME) == 0);
    }

    CASE("a module upload after a U5 one restores the parked module and leaves U5 alone");
    keep();
    CHECK(upload(OD_STORE_NORDIC_MODULE_ID, pm, 2u, 0x50u, CUT_NONE, -1, &crc));
    CHECK(u5_untouched() && !module_untouched() && isolated());
    CHECK(slot_of(OD_STORE_NORDIC_MODULE_ID, pm, 2u, &s));
    CHECK(s.state == OD_SLOT_VALID && s.digest == crc);

    CASE("the legacy path still reaches the module after U5 was driven");
    CHECK(upload(OD_STORE_NORDIC_CARRIER_ID, pc, 3u, 0x60u, CUT_NONE, -1, &crc));
    keep();
    (void)module_upload(5u, 0x77u);
    CHECK(u5_untouched() && !module_untouched() && isolated());
    CHECK(slot_of(OD_STORE_NORDIC_MODULE_ID, pm, 5u, &s) && s.state == OD_SLOT_VALID);
}

/* A legacy module access between two U5 writes: the module wakes, and U5's next transaction
 * parks it again. */
static void legacy_between_u5_writes(void)
{
    static uint8_t buf[FRAME];
    od_store_write_lease_t lease;
    od_store_slot_t s;
    uint64_t pc;

    CASE("a legacy module read in the middle of a U5 upload; the upload still lands");
    board();
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
    frame(buf, 0x5Au);
    keep();
    CHECK(od_store_write_app_acquire(binding(OD_STORE_NORDIC_CARRIER_ID), pc, &lease) == 0u);
    CHECK(od_store_write_app_open(2u, FRAME) == 0u);
    CHECK(od_store_write_app_write(od_span_make(buf, 8000u)));
    od_flash_store_wake();
    CHECK(od_store_slot(0u, &s));
    od_flash_store_sleep();
    CHECK(od_store_write_app_write(od_span_make(&buf[8000], FRAME - 8000u)));
    CHECK(od_store_write_app_commit());
    od_store_write_app_release(true, false);
    CHECK(module_untouched() && isolated());
    CHECK(slot_of(OD_STORE_NORDIC_CARRIER_ID, pc, 2u, &s) && s.state == OD_SLOT_VALID &&
          s.digest == od_imgstore_crc32(0u, buf, FRAME));
}

static void continuity_failures(void)
{
    static const cut_t hows[] = { CUT_RAIL, CUT_ABORT };
    static const char *const names[] = { "rail", "abort" };
    od_store_inventory_snapshot_t s;
    od_store_slot_t slot;
    uint32_t crc;

    /* The U5 session closing under an upload fails the upload as an I/O error: nothing more is
     * written or published, and the store keeps its proof. */
    for (size_t h = 0u; h < sizeof hows / sizeof hows[0]; h++) {
        for (int at = 0; at < 3; at++) {
            od_imgstore_info_t g;
            uint64_t proof;

            CASE(names[h]);
            board();
            proof = adopt(OD_STORE_NORDIC_CARRIER_ID);
            CHECK(proof != 0u);
            g = u5_geometry();
            keep();
            CHECK(!upload(OD_STORE_NORDIC_CARRIER_ID, proof, 4u, 0x33u, hows[h], at, &crc));
            CHECK(module_untouched());
            CHECK(isolated());
            CHECK(media_writes() == writes_at_cut);
            if (at == 0) {
                CHECK(u5_untouched());
            }
            CHECK(u5_mem[od_imgstore_slot_address(&g, 4u) + 4u] != OD_SLOT_VALID);
            CHECK(!rail_on || od_carrier_nor_state() != OD_CARRIER_NOR_OPEN);
            CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &s) == 0u && s.proof == proof);
        }
    }

    CASE("a U5 program the part ignores fails commit's verification");
    board();
    {
        const uint64_t pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
        u5_ignore_program = true;
        CHECK(!upload(OD_STORE_NORDIC_CARRIER_ID, pc, 0u, 0x10u, CUT_NONE, -1, &crc));
        u5_ignore_program = false;
        CASE("a slot header the part ignores at commit is not published");
        CHECK(!upload(OD_STORE_NORDIC_CARRIER_ID, pc, 0u, 0x10u, CUT_IGNORE, 2, &crc));
        u5_ignore_program = false;
        CHECK(slot_of(OD_STORE_NORDIC_CARRIER_ID, pc, 0u, &slot) && slot.state == OD_SLOT_FREE);
    }

    for (uint8_t id = 1u; id <= 2u; id++) {
        static uint8_t buf[FRAME];
        od_store_write_lease_t lease;
        bool *ignore = id == OD_STORE_NORDIC_MODULE_ID ? &mod_ignore_program : &u5_ignore_program;
        uint64_t proof;

        CASE("a payload page the part drops is caught by commit's read-back; nothing published");
        board();
        proof = adopt(id);
        frame(buf, 0x44u);
        CHECK(od_store_write_app_acquire(binding(id), proof, &lease) == 0u);
        CHECK(od_store_write_app_open(2u, FRAME) == 0u);
        *ignore = true;
        CHECK(od_store_write_app_write(od_span_make(buf, 1000u)));
        *ignore = false;
        CHECK(od_store_write_app_write(od_span_make(buf + 1000u, FRAME - 1000u)));
        CHECK(!od_store_write_app_commit());
        od_store_write_app_release(true, false);
        CHECK(slot_of(id, proof, 2u, &slot) && slot.state == OD_SLOT_FREE);

        CASE("a header the part drops at commit is not reported committed");
        CHECK(od_store_write_app_acquire(binding(id), proof, &lease) == 0u);
        CHECK(od_store_write_app_open(2u, FRAME) == 0u);
        CHECK(od_store_write_app_write(od_span_make(buf, FRAME)));
        *ignore = true;
        CHECK(!od_store_write_app_commit());
        *ignore = false;
        od_store_write_app_release(true, false);
        CHECK(slot_of(id, proof, 2u, &slot) && slot.state == OD_SLOT_FREE);
    }

    CASE("a session reopened under the lease takes no more DATA, though the same part answers");
    board();
    {
        static uint8_t buf[FRAME];
        od_store_write_lease_t lease;
        const uint64_t pc = adopt(OD_STORE_NORDIC_CARRIER_ID);

        frame(buf, 0x45u);
        CHECK(od_store_write_app_acquire(binding(OD_STORE_NORDIC_CARRIER_ID), pc, &lease) == 0u);
        CHECK(od_store_write_app_open(2u, FRAME) == 0u);
        CHECK(od_store_write_app_write(od_span_make(buf, 1000u)));
        cut(CUT_RAIL);
        CHECK(!od_store_write_app_write(od_span_make(buf + 1000u, 1000u)));
        CHECK(media_writes() == writes_at_cut);
        od_store_write_app_release(false, true);
    }
}

/* A U5 session, device or context that fails to open is an I/O error, not a medium change:
 * the operation fails with nothing held and the proof stands, so the same proof works once the
 * part answers again. */
static void u5_open_failures(void)
{
    od_store_inventory_snapshot_t s;
    od_store_write_lease_t w;
    od_store_erase_lease_t e;
    od_store_slot_t slot;
    uint32_t crc;
    uint64_t pc;

    CASE("a rail refused at open: IO, nothing held, the proof kept");
    board();
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(pc != 0u);
    keep();
    cfg.system_config.pwr_pin = (uint8_t)(RAIL + 1u);
    CHECK(od_store_write_app_acquire(binding(OD_STORE_NORDIC_CARRIER_ID), pc, &w) ==
          OD_ERR_STORE_IO);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), pc) ==
          OD_ERR_STORE_IO);
    cfg.system_config.pwr_pin = RAIL;
    CHECK(!rail_on && od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    CHECK(u5_untouched() && module_untouched() && isolated());
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &s) == 0u && s.proof == pc &&
          s.state == OD_STORE_STATE_AVAILABLE);

    CASE("the device fails to initialize in an open session: IO, session closed, proof kept");
    u5_spi_mute = true;
    CHECK(od_store_write_app_acquire(binding(OD_STORE_NORDIC_CARRIER_ID), pc, &w) ==
          OD_ERR_STORE_IO);
    CHECK(od_store_erase_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), pc, &e) ==
          OD_ERR_STORE_IO);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), pc) ==
          OD_ERR_STORE_IO);
    u5_spi_mute = false;
    CHECK(!rail_on && od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    CHECK(u5_untouched() && module_untouched() && isolated());
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &s) == 0u && s.proof == pc &&
          s.state == OD_STORE_STATE_AVAILABLE);

    CASE("a retry under the same proof succeeds without re-adoption");
    CHECK(upload(OD_STORE_NORDIC_CARRIER_ID, pc, 3u, 0x61u, CUT_NONE, -1, &crc));
    CHECK(slot_of(OD_STORE_NORDIC_CARRIER_ID, pc, 3u, &slot) && slot.state == OD_SLOT_VALID);
    CHECK(show(OD_STORE_NORDIC_CARRIER_ID, pc, 3u, crc));
}

static void erases(void)
{
    od_store_slot_t s;
    uint64_t pm, pc;
    uint32_t crc;

    CASE("erase one U5 slot: verified free, the module untouched");
    board();
    pm = adopt(OD_STORE_NORDIC_MODULE_ID);
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(upload(OD_STORE_NORDIC_CARRIER_ID, pc, 1u, 1u, CUT_NONE, -1, &crc));
    CHECK(upload(OD_STORE_NORDIC_CARRIER_ID, pc, 2u, 2u, CUT_NONE, -1, &crc));
    CHECK(upload(OD_STORE_NORDIC_MODULE_ID, pm, 1u, 3u, CUT_NONE, -1, &crc));
    keep();
    CHECK(erase(OD_STORE_NORDIC_CARRIER_ID, pc, 1) == 0u);
    CHECK(module_untouched() && isolated());
    CHECK(slot_of(OD_STORE_NORDIC_CARRIER_ID, pc, 1u, &s) && s.state == OD_SLOT_FREE);
    CHECK(slot_of(OD_STORE_NORDIC_CARRIER_ID, pc, 2u, &s) && s.state == OD_SLOT_VALID);

    CASE("erase all on the module: every slot free, U5 untouched");
    keep();
    CHECK(erase(OD_STORE_NORDIC_MODULE_ID, pm, -1) == 0u);
    CHECK(u5_untouched() && isolated());
    for (uint8_t i = 0u; i < od_store_status()->slot_count; i++) {
        CHECK(slot_of(OD_STORE_NORDIC_MODULE_ID, pm, i, &s) && s.state == OD_SLOT_FREE);
    }

    CASE("erase all on U5");
    keep();
    CHECK(erase(OD_STORE_NORDIC_CARRIER_ID, pc, -1) == 0u);
    CHECK(module_untouched() && slot_of(OD_STORE_NORDIC_CARRIER_ID, pc, 2u, &s) &&
          s.state == OD_SLOT_FREE);

    CASE("a U5 erase the part ignores is reported, not verified");
    CHECK(upload(OD_STORE_NORDIC_CARRIER_ID, pc, 2u, 2u, CUT_NONE, -1, &crc));
    u5_ignore_program = true;
    CHECK(erase(OD_STORE_NORDIC_CARRIER_ID, pc, 2) == OD_ERR_STORE_IO);
    u5_ignore_program = false;

    board();
    pm = adopt(OD_STORE_NORDIC_MODULE_ID);
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);

    CASE("erase all reads each header sector back: bytes left beside a FREE header are IO");
    for (uint8_t id = 1u; id <= 2u; id++) {
        const od_imgstore_info_t g = id == OD_STORE_NORDIC_MODULE_ID ? *od_store_status()
                                                                     : u5_geometry();
        const uint64_t p = id == OD_STORE_NORDIC_MODULE_ID ? pm : pc;
        uint8_t *mem = id == OD_STORE_NORDIC_MODULE_ID ? mod_mem : u5_mem;
        bool *ignore = id == OD_STORE_NORDIC_MODULE_ID ? &mod_ignore_program : &u5_ignore_program;

        mem[od_imgstore_slot_address(&g, 1u) + 1024u] = 0u;
        *ignore = true;
        CHECK(erase(id, p, -1) == OD_ERR_STORE_IO);
        CASE("erase one slot reads the whole slot back");
        mem[od_imgstore_slot_address(&g, 1u) + g.slot_stride - 1u] = 0u;
        CHECK(erase(id, p, 1) == OD_ERR_STORE_IO);
        *ignore = false;
        CHECK(erase(id, p, 1) == 0u && erase(id, p, -1) == 0u);
    }
}

static void displays(void)
{
    static uint8_t want[FRAME];
    uint64_t pm, pc;
    uint32_t crc, crc_m;

    CASE("display a U5 image: the whole payload is checked, then drawn as stored");
    board();
    pm = adopt(OD_STORE_NORDIC_MODULE_ID);
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(upload(OD_STORE_NORDIC_CARRIER_ID, pc, 1u, 0x21u, CUT_NONE, -1, &crc));
    CHECK(upload(OD_STORE_NORDIC_MODULE_ID, pm, 1u, 0x31u, CUT_NONE, -1, &crc_m));
    draws = 0u;
    keep();
    CHECK(show(OD_STORE_NORDIC_CARRIER_ID, pc, 1u, crc));
    frame(want, 0x21u);
    CHECK(draws == 1u && memcmp(drawn, want, FRAME) == 0);
    CHECK(module_untouched() && u5_untouched() && isolated());

    CASE("display a module image");
    CHECK(show(OD_STORE_NORDIC_MODULE_ID, pm, 1u, crc_m));
    frame(want, 0x31u);
    CHECK(draws == 2u && memcmp(drawn, want, FRAME) == 0);

    CASE("a digest that does not match the reference is a conflict; nothing drawn");
    CHECK(!show(OD_STORE_NORDIC_CARRIER_ID, pc, 1u, crc ^ 1u) && draws == 2u);

    CASE("a corrupt payload under a valid header is refused before the panel");
    {
        const od_imgstore_info_t g = u5_geometry();
        u5_mem[od_imgstore_slot_address(&g, 1u) + 256u + 777u] ^= 0x01u;
    }
    CHECK(!show(OD_STORE_NORDIC_CARRIER_ID, pc, 1u, crc) && draws == 2u);

    CASE("a U5 listing whose session closed under it closes cleanly; the proof stands");
    {
        od_store_inventory_snapshot_t c;
        CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), pc) == 0u);
        cut(CUT_RAIL);
        CHECK(od_store_inventory_app_close() == 0u);
        CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.proof == pc);
    }

    CASE("an empty slot is refused");
    CHECK(!show(OD_STORE_NORDIC_CARRIER_ID, pc, 7u, crc) && draws == 2u);

    for (unsigned how = 0u; how < 2u; how++) {
        static void (*const during[2])(void) = { mid_flip_module, mid_flip_u5 };
        const uint8_t id = how == 0u ? OD_STORE_NORDIC_MODULE_ID : OD_STORE_NORDIC_CARRIER_ID;
        uint64_t proof;
        uint32_t digest;

        CASE("bytes changed while the panel takes the frame: no refresh");
        board();
        proof = adopt(id);
        CHECK(upload(id, proof, 1u, 0x52u, CUT_NONE, -1, &digest));
        refreshes = 0u;
        mid_draw = during[how];
        CHECK(!show(id, proof, 1u, digest) && refreshes == 0u);
        mid_draw = NULL;
        CASE("the same image with its bytes restored is shown");
        mid_flip_restore(id);
        CHECK(show(id, proof, 1u, digest) && refreshes == 1u);
    }

    CASE("the panel takes the staged frame in order only");
    board();
    pm = adopt(OD_STORE_NORDIC_MODULE_ID);
    CHECK(upload(OD_STORE_NORDIC_MODULE_ID, pm, 1u, 0x53u, CUT_NONE, -1, &crc_m));
    {
        od_store_display_identity_t image;
        static uint8_t buf[FRAME];

        memset(&image, 0, sizeof image);
        image.ref.store_id = OD_STORE_NORDIC_MODULE_ID;
        image.ref.slot = 1u;
        image.proof = pm;
        image.digest = crc_m;
        CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), pm) == 0u);
        CHECK(od_store_display_app_check(&image) == 0u && od_store_display_app_prepare(&image));
        CHECK(od_store_nordic_staged_read(0u, buf, 100u));
        CHECK(!od_store_nordic_staged_read(0u, buf, 100u)); /* the same bytes twice */
        CHECK(!od_store_nordic_staged_verified());
        od_store_display_app_finish();
        (void)od_store_inventory_app_close();
        CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), pm) == 0u);
        CHECK(od_store_display_app_check(&image) == 0u && od_store_display_app_prepare(&image));
        CHECK(od_store_nordic_staged_read(0u, buf, 100u));
        CHECK(!od_store_nordic_staged_verified()); /* not every byte streamed */
        od_store_display_app_finish();
        (void)od_store_inventory_app_close();
    }
}

static void factory_reset(void)
{
    od_store_evidence_t inv[OD_STORE_RECORD_ACTIVE_MAX];
    od_store_evidence_t cur;
    size_t count = 9u;
    uint64_t pc;
    uint32_t crc;

    CASE("reset inventory: the provisioned module is the one implicit store");
    board();
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(upload(OD_STORE_NORDIC_CARRIER_ID, pc, 1u, 1u, CUT_NONE, -1, &crc));
    keep();
    CHECK(od_store_reset_app_acquire());
    CHECK(!od_store_reset_app_acquire());
    CHECK(od_store_reset_app_inventory(inv, &count) == 0u && count == 1u);
    CHECK(inv[0].id == OD_STORE_NORDIC_MODULE_ID && inv[0].length == MODULE_SIZE &&
          memcmp(inv[0].identity, mod_uid, 16u) == 0);
    CHECK(module_untouched() && u5_untouched() && mod_mutations == 0u && u5_mutations == 0u);

    CASE("probe 0 the module, 1 U5, then the end; no writes");
    CHECK(od_store_reset_app_probe(1u, &cur) == OD_STORE_RESET_PENDING);
    CHECK(cur.id == OD_STORE_NORDIC_CARRIER_ID && memcmp(cur.identity, u5_uid, 16u) == 0);
    CHECK(od_store_reset_app_probe(2u, &cur) == OD_STORE_RESET_SCAN_END);
    CHECK(module_untouched() && u5_untouched());

    CASE("scrub U5: every byte erased and read back blank; the module untouched");
    CHECK(od_store_reset_app_probe(1u, &cur) == OD_STORE_RESET_PENDING);
    services = 0u;
    CHECK(od_store_reset_app_scrub(&cur) == OD_STORE_RESET_VERIFIED);
    CHECK(blank(u5_mem, sizeof u5_mem) && module_untouched() && isolated());
    CHECK(services >= 2u * (CARRIER_SIZE / 4096u)); /* every sector erased, every sector read */

    CASE("scrub the module: blank, its legacy layout gone, U5 untouched");
    keep();
    CHECK(od_store_reset_app_probe(0u, &cur) == OD_STORE_RESET_PENDING);
    CHECK(cur.id == OD_STORE_NORDIC_MODULE_ID && memcmp(cur.identity, mod_uid, 16u) == 0);
    CHECK(od_store_reset_app_scrub(&cur) == OD_STORE_RESET_VERIFIED);
    CHECK(blank(mod_mem, sizeof mod_mem) && u5_untouched() && isolated());
    CHECK(!od_store_status()->mounted);
    od_store_reset_app_release();
    CHECK(!rail_on && carrier_parked());

    CASE("a scrub against evidence other than the pinned probe is refused");
    board();
    CHECK(od_store_reset_app_acquire());
    CHECK(od_store_reset_app_probe(0u, &cur) == OD_STORE_RESET_PENDING);
    {
        od_store_evidence_t module = cur;
        CHECK(od_store_reset_app_probe(1u, &cur) == OD_STORE_RESET_PENDING);
        keep();
        CHECK(od_store_reset_app_scrub(&module) == OD_STORE_RESET_UNPROVEN);
        CHECK(module_untouched() && u5_untouched());
    }

    CASE("a U5 erase the part ignores leaves the scrub unverified");
    CHECK(od_store_reset_app_probe(1u, &cur) == OD_STORE_RESET_PENDING);
    u5_ignore_program = true;
    CHECK(od_store_reset_app_scrub(&cur) == OD_STORE_RESET_IO);
    u5_ignore_program = false;

    od_store_reset_app_release();

    CASE("a module whose superblock is damaged is still in the reset inventory");
    board();
    mod_mem[0] ^= 1u;
    CHECK(od_store_reset_app_acquire());
    CHECK(od_store_reset_app_inventory(inv, &count) == 0u && count == 1u);
    CHECK(inv[0].id == OD_STORE_NORDIC_MODULE_ID);
    CASE("a module with a single non-erased byte anywhere is in the inventory");
    memset(mod_mem, 0xFF, sizeof mod_mem);
    mod_mem[MODULE_SIZE - 1u] = 0x7Fu;
    CHECK(od_store_reset_app_inventory(inv, &count) == 0u && count == 1u);
    CASE("only a module read back wholly erased is left out");
    mod_mem[MODULE_SIZE - 1u] = 0xFFu;
    CHECK(od_store_reset_app_inventory(inv, &count) == 0u && count == 0u);
    od_store_reset_app_release();

    CASE("no EN04 declared: U5 is ABSENT and never powered");
    board();
    declare_en04(false);
    reset_counts();
    CHECK(od_store_reset_app_acquire());
    CHECK(od_store_reset_app_probe(1u, &cur) == OD_STORE_RESET_ABSENT);
    CHECK(rail_rises == 0u && u5_commands == 0u);
    od_store_reset_app_release();

    CASE("an unreadable module makes the inventory RECOVERY");
    board();
    CHECK(od_store_reset_app_acquire());
    mod_fail_reads = true;
    CHECK(od_store_reset_app_inventory(inv, &count) == OD_ERR_STORE_RECOVERY);
    mod_fail_reads = false;
    od_store_reset_app_release();
}

/* Legacy image access, as the legacy commands and playback reach it: the layout must be mounted
 * and a slot must read VALID. */
static bool legacy_reaches_module(void)
{
    od_store_slot_t s;
    bool reached;

    od_flash_store_wake();
    reached = od_store_status()->mounted &&
              (od_store_slot(1u, &s) || od_imgstore_begin(5u, 296u, 152u, 1u, 1u, FRAME));
    if (od_store_storing()) {
        od_imgstore_abort();
    }
    od_flash_store_sleep();
    return reached;
}

static void quarantine(void)
{
    static od_store_records_t records;
    od_store_inventory_snapshot_t m, c;
    od_store_evidence_t inv[OD_STORE_RECORD_ACTIVE_MAX];
    size_t count = 0u;
    uint64_t pm;
    uint32_t crc;

    CASE("unreadable records quarantine both parts: no slot list, no legacy access");
    board();
    pm = adopt(OD_STORE_NORDIC_MODULE_ID);
    CHECK(adopt(OD_STORE_NORDIC_CARRIER_ID) != 0u);
    CHECK(upload(OD_STORE_NORDIC_MODULE_ID, pm, 1u, 0x61u, CUT_NONE, -1, &crc));
    CHECK(legacy_reaches_module());
    rec_mem[8] ^= 1u; /* the first body byte, past the copy's marker */
    keep();
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_QUARANTINED &&
          m.flags == 0u);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_QUARANTINED &&
          c.flags == 0u);
    CHECK(!legacy_reaches_module() && !od_store_erase(1u) && !od_store_erase_all());
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), pm) != 0u);
    CHECK(module_untouched() && u5_untouched());

    CASE("a mount over records that block the module leaves its layout unmounted");
    CHECK(!module_mount(IDENTITY, FRAME));
    CHECK(!legacy_reaches_module());
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_QUARANTINED);
    CHECK(module_untouched());

    CASE("a reset left in progress blocks legacy access to the module in the same boot");
    board();
    (void)adopt(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(legacy_reaches_module());
    CHECK(od_store_reset_app_acquire());
    CHECK(od_store_reset_app_inventory(inv, &count) == 0u && count == 1u);
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_reset_begin(&records, inv, count) == OD_STORE_RECORD_OK);
    od_store_reset_app_release();
    keep();
    CHECK(!legacy_reaches_module());
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_QUARANTINED);
    CHECK(module_untouched());

    CASE("records that do not block the module leave legacy access alone");
    board();
    (void)adopt(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(od_store_reset_app_acquire());
    od_store_reset_app_release();
    CHECK(legacy_reaches_module());
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_READ_ONLY &&
          (m.flags & OD_STORE_FLAG_SLOT_LIST) != 0u);
}

static void exclusion(void)
{
    od_store_write_lease_t w;
    od_store_erase_lease_t e;
    uint64_t pm, pc;

    CASE("one lease at a time; display and reset wait for it");
    board();
    pm = adopt(OD_STORE_NORDIC_MODULE_ID);
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(od_store_write_app_acquire(binding(OD_STORE_NORDIC_CARRIER_ID), pc, &w) == 0u);
    CHECK(od_store_erase_app_open(binding(OD_STORE_NORDIC_MODULE_ID), pm, &e) ==
          OD_ERR_STORE_BUSY);
    CHECK(od_store_write_app_acquire(binding(OD_STORE_NORDIC_MODULE_ID), pm, &w) ==
          OD_ERR_STORE_BUSY);
    CHECK(od_store_display_app_busy() && !od_store_reset_app_acquire());
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), pm) ==
          OD_ERR_STORE_BUSY);
    od_store_write_app_release(true, false);
    CHECK(!od_store_display_app_busy() && !rail_on);

    CASE("a transfer that owns the panel makes display busy");
    xfer_busy = true;
    CHECK(od_store_display_app_busy());
    xfer_busy = false;

    CASE("a legacy upload in progress keeps the module from being parked for U5");
    od_flash_store_wake();
    CHECK(od_imgstore_begin(6u, 296u, 152u, 1u, 1u, FRAME));
    CHECK(od_store_write_app_acquire(binding(OD_STORE_NORDIC_CARRIER_ID), pc, &w) ==
          OD_ERR_STORE_BUSY);
    CASE("a legacy upload with the module bus asleep still keeps U5 from opening");
    od_flash_store_sleep();
    CHECK(od_store_storing());
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), pc) ==
          OD_ERR_STORE_BUSY);
    CHECK(!od_store_nordic_module_parked());
    od_flash_store_wake();
    od_imgstore_abort();
    od_flash_store_sleep();
}

int main(void)
{
    residue_from_the_older_layout();
    unadopted_offers_adopt_only();
    adoption();
    uploads_land_on_the_addressed_part_only();
    legacy_between_u5_writes();
    continuity_failures();
    u5_open_failures();
    erases();
    displays();
    factory_reset();
    quarantine();
    exclusion();
    return OD_CHECK_REPORT("nordic_store_qualified");
}
