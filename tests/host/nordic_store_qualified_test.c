/* nordic_store_qualified: the qualified operations od_store_nordic.c adds in the
 * CONFIG_OD_NORDIC_STORE_QUALIFIED test build -- adoption by ownership mark, uploads, erase,
 * display and the physical factory reset -- on the module flash and EN04 U5, driven through
 * shared od_store_adopt.c and od_store_reset.c or the target hooks in the order shared code calls
 * them. Over the real legacy store, carrier session, mark log and the two faked parts of
 * nordic_store_fakes.inc.
 *
 * Every case also asserts that the part not addressed was never written and that no module
 * transaction ran while U5 was selected. */
#include "nordic_store_fakes.inc"

#include "od_hal_crypto.h"
#include "od_store_adopt.h"
#include "od_store_display.h"
#include "od_store_erase.h"
#include "od_store_mark.h"
#include "od_store_reset.h"
#include "od_store_write.h"

/* ---- randomness and authority ------------------------------------------------------------ */

static uint64_t rng_state = 1u;

/* A distinct nonce for every mark. */
enum od_hal_crypto_status od_hal_crypto_random(uint8_t *out, uint16_t len)
{
    for (size_t i = 0u; i < len; i++) {
        rng_state = rng_state * 6364136223846793005u + 1442695040888963407u;
        out[i] = (uint8_t)(rng_state >> 56);
    }
    return OD_HAL_CRYPTO_OK;
}

bool od_store_initialize_authorized(const od_cmd_ctx_t *ctx)
{
    (void)ctx;
    return true;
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

/* Both parts formatted, unmarked, and the module mounted. */
static void board(void)
{
    memcpy(dev_uid, (const uint8_t[8]){ 0xD0u, 0x0Du, 1u, 2u, 3u, 4u, 5u, 6u }, 8u);
    memset(mod_mem, 0xFF, sizeof mod_mem);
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

static bool isolated(void)
{
    return v_cs_overlap == 0u && v_u5_unpowered == 0u && v_unadmitted == 0u &&
           v_drop_driven == 0u && mod_foreign_opens == 0u;
}

/* ADOPT under the proof INFO issued, through shared od_store_adopt(). The wire error. */
static uint8_t adopt_under(uint8_t id, uint64_t proof, uint64_t *fresh)
{
    bool uncertain = false;

    return od_store_adopt(binding(id), proof, true, true, fresh, &uncertain);
}

/* ADOPT as STORE INFO offers it. Returns the new proof, or zero. */
static uint64_t adopt(uint8_t id)
{
    od_store_inventory_snapshot_t s;
    uint64_t fresh = 0u;

    if (snap(id, &s) != 0u || (s.flags & OD_STORE_FLAG_ADOPT) == 0u ||
        adopt_under(id, s.proof, &fresh) != 0u) {
        return 0u;
    }
    return snap(id, &s) == 0u && s.state == OD_STORE_STATE_AVAILABLE && s.proof == fresh ? fresh
                                                                                          : 0u;
}

/* ---- marks ---------------------------------------------------------------------------------- */

static uint8_t *mem(uint8_t id)
{
    return id == OD_STORE_NORDIC_MODULE_ID ? mod_mem : u5_mem;
}

static const uint8_t *before(uint8_t id)
{
    return id == OD_STORE_NORDIC_MODULE_ID ? mod_before : u5_before;
}

static uint32_t part_size(uint8_t id)
{
    return id == OD_STORE_NORDIC_MODULE_ID ? MODULE_SIZE : CARRIER_SIZE;
}

/* The medium a mark on this part names: JEDEC, then the unique ID with its last three bytes folded
 * onto its first three. */
static void medium(uint8_t id, uint8_t out[OD_STORE_MARK_ID_SIZE])
{
    const uint8_t *jedec = id == OD_STORE_NORDIC_MODULE_ID ? mod_id : u5_id;
    const uint8_t *uid = id == OD_STORE_NORDIC_MODULE_ID ? mod_uid : u5_uid;

    memcpy(out, jedec, 3u);
    memcpy(&out[3], uid, 13u);
    for (unsigned i = 0u; i < 3u; i++) {
        out[3u + i] ^= uid[13u + i];
    }
}

static uint32_t bind_of(uint8_t id)
{
    return od_store_mark_bind_raw(mem(id), 0u, part_size(id));
}

/* The mark in this page names this device, this part and its layout. Its nonce, or zero. */
static uint64_t mark_in(uint8_t id, uint8_t page)
{
    const uint8_t *p = &mem(id)[(uint32_t)page * OD_STORE_MARK_PAGE_SIZE];
    uint8_t device[OD_STORE_MARK_ID_SIZE] = { 0 };
    uint8_t med[OD_STORE_MARK_ID_SIZE];
    od_store_mark_t m;

    memcpy(device, dev_uid, sizeof dev_uid);
    medium(id, med);
    if (!od_store_mark_page_holds(p, p) || !od_store_mark_decode(p, &m)) {
        return 0u;
    }
    return od_store_mark_adopted(&m, device, med, bind_of(id));
}

/* Since keep(), only this mark page of the part changed. */
static bool only_page_changed(uint8_t id, uint8_t page)
{
    const uint32_t at = (uint32_t)page * OD_STORE_MARK_PAGE_SIZE;

    return memcmp(mem(id), before(id), at) == 0 &&
           memcmp(&mem(id)[at + OD_STORE_MARK_PAGE_SIZE], &before(id)[at + OD_STORE_MARK_PAGE_SIZE],
                  part_size(id) - at - OD_STORE_MARK_PAGE_SIZE) == 0;
}

/* A valid mark in this page naming another bind, as a layout written over this one would. */
static void foreign_layout_mark(uint8_t id, uint8_t page)
{
    od_store_mark_t m = { .nonce = 0x1234u, .bind = bind_of(id) ^ 1u };
    uint8_t enc[OD_STORE_MARK_SIZE];

    memcpy(m.device, dev_uid, sizeof dev_uid);
    medium(id, m.medium);
    od_store_mark_encode(&m, enc);
    memcpy(&mem(id)[(uint32_t)page * OD_STORE_MARK_PAGE_SIZE], enc, sizeof enc);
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

static void marks(void)
{
    static const uint8_t ids[2] = { OD_STORE_NORDIC_MODULE_ID, OD_STORE_NORDIC_CARRIER_ID };
    od_store_inventory_snapshot_t st;
    uint64_t fresh, proof;

    for (unsigned k = 0u; k < 2u; k++) {
        const uint8_t id = ids[k];

        CASE("ADOPT writes the mark in page 1 of an unmarked part, and it reads back");
        board();
        keep();
        CHECK(snap(id, &st) == 0u && (st.flags & OD_STORE_FLAG_ADOPT) != 0u);
        proof = st.proof;
        CHECK(adopt_under(id, proof, &fresh) == 0u && fresh != 0u && fresh != proof);
        CHECK(mark_in(id, 1u) != 0u && only_page_changed(id, 1u) && isolated());
        CHECK(snap(id, &st) == 0u && st.state == OD_STORE_STATE_AVAILABLE && st.proof == fresh &&
              (st.flags & OD_STORE_FLAG_ADOPTED) != 0u);

        CASE("an adopted store refuses ADOPT with CONFLICT and writes nothing");
        keep();
        CHECK(adopt_under(id, fresh, &proof) == OD_ERR_STORE_CONFLICT && proof == 0u);
        CHECK(only_page_changed(id, 1u) && memcmp(mem(id), before(id), part_size(id)) == 0);

        CASE("the mark goes in the lowest erased page above the highest page in use");
        board();
        mem(id)[3u * OD_STORE_MARK_PAGE_SIZE + 100u] = 0x00u;
        CHECK(module_mount(IDENTITY, FRAME));
        keep();
        CHECK(adopt(id) != 0u && mark_in(id, 4u) != 0u && only_page_changed(id, 4u));

        CASE("a mark log whose last page is not erased: CAPACITY, nothing written");
        board();
        mem(id)[15u * OD_STORE_MARK_PAGE_SIZE + 255u] = 0x7Fu;
        CHECK(module_mount(IDENTITY, FRAME));
        keep();
        CHECK(snap(id, &st) == 0u && (st.flags & OD_STORE_FLAG_ADOPT) != 0u);
        CHECK(adopt_under(id, st.proof, &fresh) == OD_ERR_STORE_CAPACITY && fresh == 0u);
        CHECK(memcmp(mem(id), before(id), part_size(id)) == 0);
        CHECK(snap(id, &st) == 0u && st.state == OD_STORE_STATE_READ_ONLY);

        CASE("after a reboot the store reads adopted from the mark naming this device and part");
        board();
        CHECK(adopt(id) != 0u);
        CHECK(module_mount(IDENTITY, FRAME));
        CHECK(snap(id, &st) == 0u && st.state == OD_STORE_STATE_AVAILABLE &&
              (st.flags & OD_STORE_FLAG_ADOPTED) != 0u);

        CASE("the same mark read by another device: unadopted, ADOPT offered");
        dev_uid[7] ^= 0x01u;
        CHECK(module_mount(IDENTITY, FRAME));
        CHECK(snap(id, &st) == 0u && st.state == OD_STORE_STATE_READ_ONLY &&
              (st.flags & OD_STORE_FLAG_ADOPT) != 0u);
        dev_uid[7] ^= 0x01u;

        CASE("the same mark on another part: unadopted, ADOPT offered");
        (id == OD_STORE_NORDIC_MODULE_ID ? mod_uid : u5_uid)[5] ^= 0x01u;
        CHECK(module_mount(IDENTITY, FRAME));
        CHECK(snap(id, &st) == 0u && st.state == OD_STORE_STATE_READ_ONLY &&
              (st.flags & OD_STORE_FLAG_ADOPT) != 0u);
        (id == OD_STORE_NORDIC_MODULE_ID ? mod_uid : u5_uid)[5] ^= 0x01u;

        CASE("a later mark naming another layout supersedes ours: unadopted");
        foreign_layout_mark(id, 2u);
        CHECK(module_mount(IDENTITY, FRAME));
        CHECK(snap(id, &st) == 0u && st.state == OD_STORE_STATE_READ_ONLY &&
              (st.flags & OD_STORE_FLAG_ADOPT) != 0u);
        CHECK(adopt(id) != 0u && mark_in(id, 3u) != 0u);
    }

    CASE("legacy access counts as adopted only while the module carries our mark");
    board();
    CHECK(od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_UNADOPTED);
    CHECK(adopt(OD_STORE_NORDIC_CARRIER_ID) != 0u && od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_UNADOPTED);
    CHECK(adopt(OD_STORE_NORDIC_MODULE_ID) != 0u && od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_ADOPTED);
    CHECK(module_mount(IDENTITY, FRAME) && od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_ADOPTED);
    dev_uid[0] ^= 0x01u;
    CHECK(module_mount(IDENTITY, FRAME) && od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_UNADOPTED);
    dev_uid[0] ^= 0x01u;
    CHECK(module_mount(IDENTITY, FRAME) && od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_ADOPTED);
    fail_mark_reads = true;
    CHECK(module_mount(IDENTITY, FRAME) && od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_UNREADABLE);
    fail_mark_reads = false;
    CHECK(module_mount(IDENTITY, FRAME) && od_store_adopt_app_legacy_mark(false) == OD_LEGACY_MARK_ADOPTED);
}

static void kit73_discovery(void)
{
    od_store_inventory_snapshot_t m, c;

    CASE("only a loaded Seeed kit73 config declares U5 for board type 11");
    board();
    cfg.manufacturer_data.board_type = 11u;
    cfg.loaded = false;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_ABSENT);
    cfg.loaded = true;
    cfg.manufacturer_data.manufacturer_id = 2u;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_ABSENT);
    cfg.manufacturer_data.manufacturer_id = 1u;
    cfg.manufacturer_data.board_type = 7u;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_ABSENT);
    CHECK(rail_rises == 0u && u5_commands == 0u);

    cfg.manufacturer_data.board_type = 11u;
    keep();
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_READ_ONLY);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_READ_ONLY);
    CHECK(m.region_bytes == MODULE_SIZE && c.region_bytes == CARRIER_SIZE);
    CHECK(od_store_registry_legacy(od_store_inventory_app_registry())->id == OD_STORE_NORDIC_MODULE_ID);
    CHECK(!rail_on && carrier_parked() && module_untouched() && u5_untouched() && isolated());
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

static void busy_after_adopt_mark(void)
{
    if (u5_spi_programs != 0u) {
        u5_busy = true;
    }
}

static void adoption(void)
{
    od_store_inventory_snapshot_t m, c;
    uint64_t pm, pc;

    CASE("adopting writes only a mark page; the stores become available with a fresh proof");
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
    CHECK(only_page_changed(OD_STORE_NORDIC_MODULE_ID, 1u) &&
          only_page_changed(OD_STORE_NORDIC_CARRIER_ID, 1u) && u5_mutations == 0u &&
          u5_spi_erases == 0u && isolated());

    CASE("the adoption survives a reboot of the inventory: the marks, not RAM");
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_AVAILABLE);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_AVAILABLE);

    CASE("the mark erased behind the inventory: the next mount reads unadopted, new proof");
    {
        uint64_t p1;

        CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
        p1 = m.proof;
        memset(&mod_mem[OD_STORE_MARK_PAGE_SIZE], 0xFF, OD_STORE_MARK_PAGE_SIZE);
        CHECK(module_mount(IDENTITY, FRAME));
        CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_READ_ONLY);
        CHECK(m.proof != p1);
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

    CASE("mark-page I/O fails ADOPT before a page is written");
    board();
    keep();
    const uint8_t ids[] = { OD_STORE_NORDIC_MODULE_ID, OD_STORE_NORDIC_CARRIER_ID };
    for (size_t i = 0u; i < sizeof ids; ++i) {
        uint64_t fresh = UINT64_MAX;
        bool uncertain = true;
        CHECK(snap(ids[i], &c) == 0u && c.proof != 0u);
        fail_mark_reads = true;
        CHECK(od_store_adopt(binding(ids[i]), c.proof, true, true, &fresh, &uncertain) ==
              OD_ERR_STORE_IO);
        fail_mark_reads = false;
        CHECK(fresh == 0u && !uncertain && module_untouched() && u5_untouched() && isolated());
    }

    CASE("carrier ADOPT retires the proof when release fails after writing the mark");
    board();
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.proof != 0u);
    uint64_t fresh = UINT64_MAX;
    bool uncertain = false;
    on_u5_pin_command = busy_after_adopt_mark;
    CHECK(od_store_adopt(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof, true, true, &fresh,
                         &uncertain) == OD_ERR_STORE_STALE);
    on_u5_pin_command = NULL;
    CHECK(fresh == 0u && uncertain && od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY);
    u5_busy = false;
    od_carrier_nor_service();
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_AVAILABLE);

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

static void u5_close_failures(void)
{
    const uint8_t id = OD_STORE_NORDIC_CARRIER_ID;
    const uint8_t peer = OD_STORE_NORDIC_MODULE_ID;
    od_store_inventory_snapshot_t s;
    od_store_erase_lease_t lease;
    od_store_slot_t slot;
    uint32_t module_crc, crc;

    board();
    const uint64_t pm = adopt(peer);
    uint64_t pc = adopt(id);
    CHECK(pm != 0u && pc != 0u);
    CHECK(upload(peer, pm, 1u, 0x42u, CUT_NONE, -1, &module_crc));
    CHECK(upload(id, pc, 1u, 0x61u, CUT_NONE, -1, &crc));
    reset_counts();
    keep();

    for (unsigned i = 0u; i < 2u; ++i) {
        if (i == 0u) {
            CASE("U5 busy at inventory close retires only the carrier proof");
            CHECK(od_store_inventory_app_open(binding(id), pc) == 0u);
            CHECK(od_store_inventory_app_slot(1u, &slot) && slot.state == OD_SLOT_VALID &&
                  slot.digest == crc);
            u5_busy = true;
            CHECK(od_store_inventory_app_close() == OD_ERR_STORE_IO);
        } else {
            CASE("U5 busy at erase lease release retires only the carrier proof");
            CHECK(od_store_erase_app_open(binding(id), pc, &lease) == 0u);
            CHECK(od_store_erase_app_check(binding(id), 1u) == 0u);
            u5_busy = true;
            CHECK(od_store_erase_app_finish(binding(id)) == OD_ERR_STORE_IO);
        }
        CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY && rail_on);
        CHECK(od_store_inventory_app_open(binding(id), pc) == OD_ERR_STORE_STALE);
        CHECK(snap(id, &s) == OD_ERR_STORE_BUSY);
        u5_busy = false;
        od_carrier_nor_service();
        CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on);
        CHECK(od_store_inventory_app_open(binding(id), pc) == OD_ERR_STORE_STALE);
        CHECK(snap(id, &s) == 0u && s.state == OD_STORE_STATE_AVAILABLE &&
              s.proof != 0u && s.proof != pc);
        pc = s.proof;
        CHECK(slot_of(id, pc, 1u, &slot) && slot.state == OD_SLOT_VALID && slot.digest == crc);
        CHECK(slot_of(peer, pm, 1u, &slot) && slot.state == OD_SLOT_VALID &&
              slot.digest == module_crc);
        CHECK(module_untouched() && mod_mutations == 0u && u5_untouched() && isolated());
    }
}

static void check_slot_erases(uint8_t id, uint32_t addr, uint32_t stride)
{
    CHECK(erase_log_n == stride / OD_NOR_SECTOR_SIZE);
    for (size_t i = 0u; i < erase_log_n; ++i) {
        CHECK(erase_log[i].part == (id == OD_STORE_NORDIC_MODULE_ID ? 'M' : 'U'));
        CHECK(erase_log[i].addr == addr + i * OD_NOR_SECTOR_SIZE);
    }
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

        const uint32_t addr = od_imgstore_slot_address(&g, 1u);
        const uint32_t second = addr + OD_NOR_SECTOR_SIZE;
        mem[second - 1u] = 0u;
        *ignore = true;
        CHECK(erase(id, p, -1) == OD_ERR_STORE_IO);
        CASE("single erase checks through the last byte of the header sector");
        CHECK(erase(id, p, 1) == OD_ERR_STORE_IO);
        *ignore = false;
        fail_read_at = addr;
        CHECK(erase(id, p, 1) == OD_ERR_STORE_IO);
        fail_read_at = 0u;

        CASE("a later erase command failure or busy timeout fails the slot");
        fail_erase_at = second;
        CHECK(erase(id, p, 1) == OD_ERR_STORE_IO);
        fail_erase_at = 0u;
        busy_erase_at = second;
        CHECK(erase(id, p, 1) == OD_ERR_STORE_IO && stuck_busy);
        busy_erase_at = 0u;
        stuck_busy = false;

        CASE("a dirty second sector is outside verification but cannot pass upload CRC");
        dirty_erase_at = fail_read_at = second;
        erase_log_n = 0u;
        CHECK(erase(id, p, 1) == 0u && mem[second] == 0u);
        check_slot_erases(id, addr, g.slot_stride);
        fail_read_at = 0u;
        CHECK(slot_of(id, p, 1u, &s) && s.state == OD_SLOT_FREE);
        erase_log_n = 0u;
        CHECK(!upload(id, p, 1u, 1u, CUT_NONE, -1, &crc));
        check_slot_erases(id, addr, g.slot_stride);
        CHECK(slot_of(id, p, 1u, &s) && s.state != OD_SLOT_VALID);
        dirty_erase_at = 0u;
        CHECK(upload(id, p, 1u, 1u, CUT_NONE, -1, &crc));
        CHECK(slot_of(id, p, 1u, &s) && s.state == OD_SLOT_VALID && s.digest == crc);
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

/* The erase log since `from` covers every sector of the part once, the format sector first. */
static bool erased_in_order(char part, uint32_t size, size_t from)
{
    static bool seen[CARRIER_SIZE / 4096u];
    size_t n = 0u;
    bool first = true;

    memset(seen, 0, sizeof seen);
    for (size_t i = from; i < erase_log_n; i++) {
        if (erase_log[i].part != part) {
            continue;
        }
        if (first && erase_log[i].addr != 0u) {
            return false;
        }
        first = false;
        if (erase_log[i].addr >= size || seen[erase_log[i].addr / 4096u]) {
            return false;
        }
        seen[erase_log[i].addr / 4096u] = true;
        ++n;
    }
    return n == size / 4096u;
}

static void factory_reset(void)
{
    od_store_inventory_snapshot_t m, c;
    uint64_t pm, pc;
    uint32_t crc;

    CASE("factory reset erases the module and U5 sector by sector, each format sector first");
    board();
    pm = adopt(OD_STORE_NORDIC_MODULE_ID);
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(upload(OD_STORE_NORDIC_MODULE_ID, pm, 1u, 0x31u, CUT_NONE, -1, &crc));
    CHECK(upload(OD_STORE_NORDIC_CARRIER_ID, pc, 1u, 0x41u, CUT_NONE, -1, &crc));
    erase_log_n = 0u;
    services = 0u;
    CHECK(od_store_reset_run() == 0u);
    CHECK(blank(mod_mem, sizeof mod_mem) && blank(u5_mem, sizeof u5_mem) && isolated());
    CHECK(erased_in_order('M', MODULE_SIZE, 0u) && erased_in_order('U', CARRIER_SIZE, 0u));
    CHECK(erase_log_n == (MODULE_SIZE + CARRIER_SIZE) / 4096u);
    CHECK(services >= (MODULE_SIZE + CARRIER_SIZE) / 4096u);
    CHECK(!rail_on && carrier_parked());

    CASE("after the reset the module layout is unmounted and neither part reads adopted");
    CHECK(!od_store_status()->mounted && od_store_adopt_app_legacy_mark(false) != OD_LEGACY_MARK_ADOPTED);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state != OD_STORE_STATE_AVAILABLE);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state != OD_STORE_STATE_AVAILABLE);

    CASE("a second run erases both parts again");
    memset(mod_mem, 0x5A, 4096u);
    memset(&u5_mem[CARRIER_SIZE - 4096u], 0x5A, 4096u);
    erase_log_n = 0u;
    CHECK(od_store_reset_run() == 0u);
    CHECK(blank(mod_mem, sizeof mod_mem) && blank(u5_mem, sizeof u5_mem));
    CHECK(erased_in_order('M', MODULE_SIZE, 0u) && erased_in_order('U', CARRIER_SIZE, 0u));

    CASE("an unformatted module is still erased");
    board();
    memset(mod_mem, 0x00, 4096u);
    (void)module_mount(IDENTITY, FRAME);
    erase_log_n = 0u;
    CHECK(od_store_reset_run() == 0u && blank(mod_mem, sizeof mod_mem) &&
          erased_in_order('M', MODULE_SIZE, 0u));

    CASE("a U5 erase the part ignores: U5 counted unverified, the module still erased");
    board();
    u5_ignore_program = true;
    erase_log_n = 0u;
    CHECK(od_store_reset_run() == 1u);
    u5_ignore_program = false;
    CHECK(blank(mod_mem, sizeof mod_mem) && !blank(u5_mem, sizeof u5_mem));
    CHECK(!rail_on);

    CASE("no EN04 declared: U5 never powered, the module erased");
    board();
    declare_en04(false);
    reset_counts();
    keep();
    (void)od_store_reset_run();
    CHECK(rail_rises == 0u && u5_commands == 0u && u5_untouched());
    CHECK(blank(mod_mem, sizeof mod_mem));

    CASE("an unreadable module is left as it is and counted");
    board();
    mod_fail_reads = true;
    CHECK(od_store_reset_run() >= 1u);
    mod_fail_reads = false;
    CHECK(blank(u5_mem, sizeof u5_mem));

    CASE("reset waits for a held lease");
    board();
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
    {
        od_store_write_lease_t w;
        CHECK(od_store_write_app_acquire(binding(OD_STORE_NORDIC_CARRIER_ID), pc, &w) == 0u);
        keep();
        CHECK(od_store_reset_run() == 1u && module_untouched());
        od_store_write_app_release(true, false);
    }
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
    marks();
    kit73_discovery();
    unadopted_offers_adopt_only();
    adoption();
    uploads_land_on_the_addressed_part_only();
    legacy_between_u5_writes();
    continuity_failures();
    u5_open_failures();
    u5_close_failures();
    erases();
    displays();
    factory_reset();
    exclusion();
    return OD_CHECK_REPORT("nordic_store_qualified");
}
