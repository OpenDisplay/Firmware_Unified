/* nordic_initialize: owner-confirmed initialization of the module flash and EN04 U5 in the
 * CONFIG_OD_NORDIC_STORE_QUALIFIED test build. The offer comes from od_store_nordic.c's inventory
 * snapshot, as STORE INFO issues it; INITIALIZE runs the dispatcher's first steps here and the rest
 * through shared od_store_adopt.c, over the real legacy store, carrier session, mark log and the
 * two faked parts of nordic_store_fakes.inc.
 *
 * Cuts are taken from inside the format, at the n-th program or erase it sends, then the
 * inventory is rebuilt as a reboot would: no cut leaves a store AVAILABLE before a fresh
 * consent or adoption, and none brings an earlier incarnation back. */
#include "nordic_store_fakes.inc"

#include "od_cfg_index.h"
#include "od_flash_reload.h"
#include "od_hal_crypto.h"
#include "od_store_adopt.h"
#include "od_store_mark.h"
#include "od_store_reset.h"

/* ---- randomness ---------------------------------------------------------------------------- */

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

/* ---- the rest of the target ---------------------------------------------------------------- */

typedef enum { CUT_NONE, CUT_MEDIA, CUT_RAIL, CUT_TAMPER, CUT_FAIL_READS, CUT_READS_BUSY } cut_t;

static unsigned services;
static unsigned writes; /* programs and erases either part was sent */
/* The media write that cuts, or for CUT_TAMPER, CUT_FAIL_READS and CUT_READS_BUSY the watchdog
 * service; zero: none. */
static unsigned cut_at;
static cut_t cut_how;
static bool cut_done;
static uint8_t *tamper; /* CUT_TAMPER: a byte of the format sector that changes */

static void cut_now(void)
{
    cut_done = true;
    switch (cut_how) {
    case CUT_MEDIA:
        /* Power gone from the part: nothing more it is sent lands. */
        u5_ignore_program = true;
        mod_ignore_program = true;
        break;
    case CUT_RAIL:
        od_carrier_nor_abort();
        now_us += 2000000u;
        (void)od_carrier_nor_open();
        mod_ignore_program = true;
        break;
    case CUT_TAMPER: *tamper ^= 0x01u; break;
    case CUT_FAIL_READS: mod_fail_reads = true; break;
    case CUT_READS_BUSY: /* reads fail, and U5 stays busy so its session cannot close */
        mod_fail_reads = true;
        u5_busy = true;
        break;
    default: break;
    }
}

void od_watchdog_app_service(void)
{
    ++services;
    if ((cut_how == CUT_TAMPER || cut_how == CUT_FAIL_READS || cut_how == CUT_READS_BUSY) &&
        cut_at != 0u && services == cut_at) {
        cut_now();
    }
}

static void media_write(void)
{
    ++writes;
    if (cut_how != CUT_TAMPER && cut_how != CUT_FAIL_READS && cut_how != CUT_READS_BUSY &&
        cut_at != 0u && writes == cut_at) {
        cut_now();
    }
}

bool od_xfer_active(void) { return false; }
bool opendisplay_display_draw_staged(uint32_t len)
{
    (void)len;
    return false;
}

static bool authorized = true;
bool od_store_initialize_authorized(const od_cmd_ctx_t *ctx)
{
    (void)ctx;
    return authorized;
}

/* ---- helpers ------------------------------------------------------------------------------ */

static uint8_t mod_before[MODULE_SIZE];
static uint8_t u5_before[CARRIER_SIZE];

static void keep(void)
{
    memcpy(mod_before, mod_mem, sizeof mod_before);
    memcpy(u5_before, u5_mem, sizeof u5_before);
}

static bool module_untouched(void) { return memcmp(mod_before, mod_mem, sizeof mod_mem) == 0; }
static bool u5_untouched(void) { return memcmp(u5_before, u5_mem, sizeof u5_mem) == 0; }

static bool blank(const uint8_t *p, size_t n)
{
    for (size_t i = 0u; i < n; i++) {
        if (p[i] != 0xFFu) {
            return false;
        }
    }
    return true;
}

static bool isolated(void)
{
    return v_cs_overlap == 0u && v_u5_unpowered == 0u && v_unadmitted == 0u &&
           v_drop_driven == 0u && mod_foreign_opens == 0u;
}

/* INITIALIZE's SCRUB flag for the next command. */
static bool scrub;

/* Both parts formatted for IDENTITY, the module mounted, nothing adopted. */
static void board(void)
{
    memcpy(dev_uid, (const uint8_t[8]){ 0xD0u, 0x0Du, 1u, 2u, 3u, 4u, 5u, 6u }, 8u);
    memset(mod_mem, 0xFF, sizeof mod_mem);
    on_u5_pin_command = NULL;
    scrub = false;
    u5_ignore_program = mod_ignore_program = false;
    mod_fail_reads = false;
    cut_at = 0u;
    cut_done = false;
    on_media_write = media_write;
    authorized = true;
    fresh_board(true);
    cfg.display_count = 1u;
    cfg.displays[0].pixel_width = 296u;
    cfg.displays[0].pixel_height = 152u;
    cfg.displays[0].color_scheme = 1u;
    v_cs_overlap = v_u5_unpowered = 0u;
}

/* The inventory as boot builds it, for a config with this replay identity. */
static void reboot(uint32_t identity)
{
    u5_ignore_program = mod_ignore_program = false;
    cut_at = 0u;
    (void)od_carrier_nor_close();
    (void)module_mount(identity, FRAME);
}

/* The prefix a format writes for this part under this identity. */
static void layout(uint32_t capacity, uint32_t identity, uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE])
{
    od_imgstore_info_t g;

    CHECK(od_imgstore_encode_prefix(capacity, identity, FRAME, prefix, &g));
}

/* The dispatcher's single offer: the store and proof the last INFO offered INITIALIZE for. Any
 * later INFO replaces or clears it; every INITIALIZE consumes it. */
static uint8_t offer_id;
static uint64_t offer_proof;

/* STORE INFO as od_cmd_store.c issues it, for the owner. */
static uint8_t info(uint8_t id, od_store_inventory_snapshot_t *s)
{
    const uint8_t err = snap(id, s);

    offer_id = err == 0u && (s->flags & OD_STORE_FLAG_INITIALIZE) != 0u ? id : 0u;
    offer_proof = offer_id != 0u ? s->proof : 0u;
    return err;
}

/* STORE INITIALIZE as od_cmd_store.c drives it: the offer is consumed, steps 1 to 3 from a fresh
 * snapshot, then od_store_initialize(). */
static uint8_t initialize_cmd(uint8_t id, uint64_t proof, uint8_t expected, uint64_t *fresh,
                              bool *uncertain)
{
    const bool offered = offer_id == id && offer_proof == proof;
    od_store_inventory_snapshot_t s;
    uint8_t err;

    offer_id = 0u;
    offer_proof = 0u;
    *fresh = 0u;
    *uncertain = false;
    err = snap(id, &s);
    if (err != 0u) {
        return err;
    }
    if (s.proof != proof) {
        return OD_ERR_STORE_STALE;
    }
    if (s.state == OD_STORE_STATE_ABSENT || s.state == OD_STORE_STATE_UNKNOWN) {
        return OD_ERR_STORE_UNAVAILABLE;
    }
    if (s.state == OD_STORE_STATE_READ_ONLY || s.state == OD_STORE_STATE_AVAILABLE) {
        return OD_ERR_STORE_CONFLICT;
    }
    if ((s.flags & OD_STORE_FLAG_INITIALIZE) == 0u) {
        return OD_ERR_STORE_UNSUPPORTED;
    }
    return od_store_initialize(NULL, binding(id), proof, s.state == expected, offered, scrub, true,
                               true, fresh, uncertain);
}

/* INFO, then INITIALIZE for the state it reported. Returns the new proof, or zero. */
static uint64_t initialize(uint8_t id)
{
    od_store_inventory_snapshot_t s;
    uint64_t fresh = 0u;
    bool uncertain;

    if (info(id, &s) != 0u || (s.flags & OD_STORE_FLAG_INITIALIZE) == 0u ||
        initialize_cmd(id, s.proof, s.state, &fresh, &uncertain) != 0u) {
        return 0u;
    }
    return fresh;
}

static bool all_free(uint8_t id, uint64_t proof)
{
    od_store_slot_t slots[8];
    od_store_inventory_snapshot_t s;

    if (snap(id, &s) != 0u || s.proof != proof || s.slot_count == 0u) {
        return false;
    }
    for (uint8_t start = 0u; start < s.slot_count; start = (uint8_t)(start + 8u)) {
        const unsigned left = (unsigned)s.slot_count - start;
        const uint8_t n = (uint8_t)(left < 8u ? left : 8u);
        if (list(id, proof, start, n, slots) != 0u) {
            return false;
        }
        for (uint8_t i = 0u; i < n; i++) {
            if (slots[i].state != OD_SLOT_FREE) {
                return false;
            }
        }
    }
    return true;
}

static bool available(uint8_t id, uint64_t proof)
{
    od_store_inventory_snapshot_t s;

    return snap(id, &s) == 0u && s.state == OD_STORE_STATE_AVAILABLE && s.proof == proof &&
           (s.flags & OD_STORE_FLAG_ADOPTED) != 0u;
}

/* Adoption as od_store_adopt.c drives it. */
static uint64_t adopt(uint8_t id)
{
    od_store_inventory_snapshot_t s;
    uint64_t fresh = 0u;
    bool uncertain;

    if (snap(id, &s) != 0u || (s.flags & OD_STORE_FLAG_ADOPT) == 0u ||
        od_store_adopt(binding(id), s.proof, true, true, &fresh, &uncertain) != 0u) {
        return 0u;
    }
    return fresh;
}

static uint8_t *mem(uint8_t id) { return id == OD_STORE_NORDIC_MODULE_ID ? mod_mem : u5_mem; }
static uint32_t size(uint8_t id) { return id == OD_STORE_NORDIC_MODULE_ID ? MODULE_SIZE : CARRIER_SIZE; }

/* Leave the part blank, or holding bytes no layout recognizes, and rebuild the inventory. */
static void part_blank(uint8_t id)
{
    memset(mem(id), 0xFF, size(id));
    reboot(IDENTITY);
}

static void part_foreign(uint8_t id)
{
    memset(mem(id), 0xFF, size(id));
    memcpy(mem(id), "FAT16   not an image store", 26u);
    mem(id)[0x1000u + 77u] = 0x12u; /* in the first slot's header sector */
    reboot(IDENTITY);
}

/* ---- cases -------------------------------------------------------------------------------- */

static const uint8_t ids[2] = { OD_STORE_NORDIC_MODULE_ID, OD_STORE_NORDIC_CARRIER_ID };

static void restore_uids(void)
{
    memcpy(mod_uid, (const uint8_t[16]){ 0x3Du, 9u, 8u, 7u, 6u, 5u, 4u, 3u, 2u, 1u, 0u, 1u, 2u, 3u,
                                         4u, 5u }, 16u);
    memcpy(u5_uid, (const uint8_t[16]){ 0xC5u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u,
                                        13u, 14u, 15u }, 16u);
}

static void offers(void)
{
    od_store_inventory_snapshot_t s, again;
    uint64_t fresh;
    bool uncertain;

    for (unsigned k = 0u; k < 2u; k++) {
        const uint8_t id = ids[k];

        CASE("a blank part reads BLANK and INFO offers INITIALIZE under a stable proof");
        board();
        part_blank(id);
        keep();
        CHECK(info(id, &s) == 0u && s.state == OD_STORE_STATE_BLANK &&
              s.flags == OD_STORE_FLAG_INITIALIZE && s.proof != 0u);
        CHECK(s.region_bytes == size(id) && s.erase_bytes == 4096u && s.slot_count == 0u);
        CHECK(snap(id, &again) == 0u && again.proof == s.proof);
        CHECK(module_untouched() && u5_untouched() && isolated());

        CASE("an erased prefix over a non-blank format sector is not BLANK and not offered");
        mem(id)[4000u] = 0x00u;
        CHECK(snap(id, &s) == 0u && s.state == OD_STORE_STATE_UNKNOWN && s.flags == 0u &&
              s.proof == 0u);

        CASE("a foreign part is offered; a changed format sector is a new proof");
        part_foreign(id);
        CHECK(snap(id, &s) == 0u && s.state == OD_STORE_STATE_FOREIGN &&
              s.flags == OD_STORE_FLAG_INITIALIZE);
        mem(id)[100u] ^= 0x01u;
        CHECK(snap(id, &again) == 0u && again.proof != 0u && again.proof != s.proof);

        CASE("the format sector reads differently on the second pass: no offer");
        part_foreign(id);
        services = 0u;
        cut_done = false;
        tamper = &mem(id)[2500u];
        cut_how = CUT_TAMPER;
        cut_at = 2u; /* the snapshot's second read pass */
        CHECK(snap(id, &s) == 0u && cut_done && s.flags == 0u && s.proof == 0u);
        cut_at = 0u;
        CHECK(snap(id, &s) == 0u && s.state == OD_STORE_STATE_FOREIGN &&
              s.flags == OD_STORE_FLAG_INITIALIZE);

        if (id == OD_STORE_NORDIC_MODULE_ID) {
            CASE("the module's prefix is read again for the offer, not taken from the mount");
            part_foreign(id);
            memset(mod_mem, 0xFF, sizeof mod_mem);
            CHECK(snap(id, &s) == 0u && s.state == OD_STORE_STATE_BLANK &&
                  s.flags == OD_STORE_FLAG_INITIALIZE);
        }

        CASE("a layout this config does not mount is INCOMPATIBLE and offered");
        board();
        reboot(IDENTITY ^ 1u);
        CHECK(snap(id, &s) == 0u && s.state == OD_STORE_STATE_INCOMPATIBLE &&
              s.flags == OD_STORE_FLAG_INITIALIZE);

        CASE("a compatible layout is READ_ONLY with ADOPT, never INITIALIZE; INITIALIZE: CONFLICT");
        board();
        keep();
        CHECK(info(id, &s) == 0u && s.state == OD_STORE_STATE_READ_ONLY &&
              (s.flags & OD_STORE_FLAG_INITIALIZE) == 0u);
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
              OD_ERR_STORE_CONFLICT);
        CHECK(module_untouched() && u5_untouched());

        CASE("a part without a unique ID is not offered");
        board();
        memset(id == OD_STORE_NORDIC_MODULE_ID ? mod_uid : u5_uid, 0xFF, 16u);
        part_blank(id);
        CHECK(snap(id, &s) == 0u && (s.flags & OD_STORE_FLAG_INITIALIZE) == 0u && s.proof == 0u);
        restore_uids();

        CASE("no layout inputs (no display config): no offer");
        board();
        part_blank(id);
        od_store_nordic_reload(0u, 0u);
        CHECK(snap(id, &s) == 0u && (s.flags & OD_STORE_FLAG_INITIALIZE) == 0u);
    }
}

static void initializes(void)
{
    uint8_t want[OD_IMGSTORE_PREFIX_SIZE];
    od_store_inventory_snapshot_t s;
    uint64_t fresh;
    bool uncertain;

    for (unsigned k = 0u; k < 2u; k++) {
        const uint8_t id = ids[k];

        CASE("INFO writes nothing; INITIALIZE formats, adopts and leaves every slot free");
        board();
        part_foreign(id);
        keep();
        CHECK(info(id, &s) == 0u && s.state == OD_STORE_STATE_FOREIGN);
        CHECK(module_untouched() && u5_untouched());
        writes = 0u;
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_FOREIGN, &fresh, &uncertain) == 0u &&
              !uncertain);
        CHECK(fresh != 0u && fresh != s.proof);
        /* The newly mounted module is left in deep power-down with its bus closed. */
        CHECK(id != OD_STORE_NORDIC_MODULE_ID || (mod_dpd && !mod_open && !od_flash_store_awake()));
        CHECK(writes > 2u);
        layout(size(id), IDENTITY, want);
        CHECK(memcmp(mem(id), want, sizeof want) == 0);
        CHECK(available(id, fresh) && all_free(id, fresh));
        CHECK(id == OD_STORE_NORDIC_MODULE_ID ? u5_untouched() : module_untouched());
        CHECK(isolated());
        if (id == OD_STORE_NORDIC_MODULE_ID) {
            CHECK(od_store_status()->mounted && !od_flash_store_awake());
        } else {
            CHECK(!rail_on && carrier_parked());
        }

        CASE("the new incarnation survives a reboot, from the mark");
        reboot(IDENTITY);
        CHECK(snap(id, &s) == 0u && s.state == OD_STORE_STATE_AVAILABLE);
        CHECK(all_free(id, s.proof));

        CASE("a blank part initializes the same way");
        board();
        part_blank(id);
        fresh = initialize(id);
        CHECK(fresh != 0u && available(id, fresh) && all_free(id, fresh));

        CASE("an adopted store left INCOMPATIBLE by a config change: images dropped, new nonce");
        board();
        {
            const uint64_t old_proof = adopt(id);

            CHECK(old_proof != 0u);
            if (id == OD_STORE_NORDIC_MODULE_ID) {
                (void)module_upload(0u, 0x42u);
            } else {
                u5_slot(0u, 0x01u, 0x1234u, true);
            }
            reboot(IDENTITY ^ 1u);
            CHECK(snap(id, &s) == 0u && s.state == OD_STORE_STATE_INCOMPATIBLE &&
                  s.flags == OD_STORE_FLAG_INITIALIZE);
            fresh = initialize(id);
            CHECK(fresh != 0u && fresh != old_proof && available(id, fresh) &&
                  all_free(id, fresh));

            CASE("the old layout's config back: the new layout is INCOMPATIBLE, not AVAILABLE");
            reboot(IDENTITY);
            CHECK(snap(id, &s) == 0u && s.state == OD_STORE_STATE_INCOMPATIBLE);
        }
    }
}

static void refusals(void)
{
    od_store_inventory_snapshot_t s, again;
    uint64_t fresh;
    bool uncertain;

    for (unsigned k = 0u; k < 2u; k++) {
        const uint8_t id = ids[k];

        CASE("the format sector changed between INFO and INITIALIZE: STALE, no writes");
        board();
        part_blank(id);
        CHECK(info(id, &s) == 0u);
        mem(id)[2000u] = 0x00u;
        keep();
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
              OD_ERR_STORE_STALE);
        CHECK(!uncertain && module_untouched() && u5_untouched());

        CASE("the layout inputs changed between INFO and INITIALIZE: STALE, no writes");
        board();
        part_blank(id);
        CHECK(info(id, &s) == 0u);
        od_store_nordic_reload(IDENTITY, FRAME);
        keep();
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
              OD_ERR_STORE_STALE);
        CHECK(module_untouched() && u5_untouched());

        if (id == OD_STORE_NORDIC_CARRIER_ID) {
            CASE("a config write that keeps the module's proof retires U5's offer: STALE");
            board();
            part_blank(id);
            CHECK(info(id, &s) == 0u);
            CHECK(od_store_nordic_keep(IDENTITY, FRAME));
            keep();
            CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
                  OD_ERR_STORE_STALE);
            CHECK(u5_untouched());
        }

        CASE("a state other than the one offered: CONFLICT, no writes, the offer's proof stands");
        board();
        part_blank(id);
        CHECK(info(id, &s) == 0u);
        keep();
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_FOREIGN, &fresh, &uncertain) ==
              OD_ERR_STORE_CONFLICT);
        CHECK(module_untouched() && u5_untouched());
        CHECK(snap(id, &again) == 0u && again.proof == s.proof);

        CASE("the offer consumed by that attempt: CONFIRMATION, no writes");
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
              OD_ERR_STORE_CONFIRMATION);
        CHECK(module_untouched() && u5_untouched());

        CASE("an INFO for the other store replaced the offer: CONFIRMATION");
        CHECK(info(id, &s) == 0u && info(ids[1u - k], &again) == 0u);
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
              OD_ERR_STORE_CONFIRMATION);
        CHECK(module_untouched() && u5_untouched());

        CASE("authority gone at the first durable write: FORBIDDEN, no writes");
        CHECK(info(id, &s) == 0u);
        authorized = false;
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
              OD_ERR_STORE_FORBIDDEN);
        authorized = true;
        CHECK(!uncertain && module_untouched() && u5_untouched());

        CASE("a failed read under the lock: IO, no writes, the proof stands");
        CHECK(info(id, &s) == 0u);
        cut_how = CUT_FAIL_READS;
        services = 0u;
        cut_at = 3u; /* the open's first read pass; INITIALIZE's snapshot read at 1 and 2 */
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
              OD_ERR_STORE_IO);
        cut_at = 0u;
        mod_fail_reads = false;
        CHECK(cut_done && !uncertain && module_untouched() && u5_untouched());
        CHECK(snap(id, &again) == 0u && again.proof == s.proof &&
              again.flags == OD_STORE_FLAG_INITIALIZE);

        CASE("the format sector changed under the lock, before the first write: STALE");
        CHECK(info(id, &s) == 0u);
        services = 0u;
        cut_done = false;
        tamper = &mem(id)[3000u];
        cut_how = CUT_TAMPER;
        cut_at = 5u; /* the recheck's first read pass, after the snapshot's and the open's */
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
              OD_ERR_STORE_STALE);
        cut_at = 0u;
        CHECK(cut_done && !uncertain);
        CHECK(snap(id, &again) == 0u && again.proof != s.proof);
        *tamper ^= 0x01u;
        CHECK(module_untouched() && u5_untouched());

        CASE("the open's two reads disagree: STALE, and the offer is retired");
        CHECK(info(id, &s) == 0u);
        services = 0u;
        cut_done = false;
        tamper = &mem(id)[3000u];
        cut_how = CUT_TAMPER;
        cut_at = 4u; /* the open's second read pass */
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
              OD_ERR_STORE_STALE);
        cut_at = 0u;
        *tamper ^= 0x01u;
        CHECK(cut_done && !uncertain && module_untouched() && u5_untouched());
        CHECK(snap(id, &again) == 0u && again.state == OD_STORE_STATE_BLANK &&
              again.proof != 0u && again.proof != s.proof);

        CASE("a store lease already held: BUSY");
        CHECK(info(id, &s) == 0u);
        CHECK(od_store_reset_app_acquire());
        CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
              OD_ERR_STORE_BUSY);
        od_store_reset_app_release();

        CASE("a stale proof is refused before any medium is touched");
        CHECK(info(id, &s) == 0u);
        CHECK(initialize_cmd(id, s.proof + 99u, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
              OD_ERR_STORE_STALE);
        CHECK(od_store_initialize_app_open(binding(id), s.proof + 99u,
                                           &(od_store_initialize_lease_t){ 0 }) ==
              OD_ERR_STORE_STALE);
        CHECK(module_untouched() && u5_untouched());
    }
}

/* Cut the initialization at every program or erase it sends, then reboot. */
static void cuts(void)
{
    static const cut_t hows[2] = { CUT_MEDIA, CUT_RAIL };
    od_store_inventory_snapshot_t s;
    uint64_t proof, fresh;
    bool uncertain;
    unsigned total;

    for (unsigned k = 0u; k < 2u; k++) {
        const uint8_t id = ids[k];

        board();
        part_foreign(id);
        CHECK(info(id, &s) == 0u);
        writes = 0u;
        CHECK(initialize_cmd(id, s.proof, s.state, &fresh, &uncertain) == 0u);
        total = writes;
        CHECK(total > 2u);

        for (unsigned h = 0u; h < 2u; h++) {
            if (hows[h] == CUT_RAIL && id == OD_STORE_NORDIC_MODULE_ID) {
                continue;
            }
            for (unsigned at = 1u; at <= total; at++) {
                uint8_t err;

                CASE("a cut inside initialization leaves no AVAILABLE store before fresh consent");
                board();
                (void)adopt(id); /* an earlier incarnation whose nonce must never return */
                part_foreign(id);
                CHECK(info(id, &s) == 0u);
                proof = s.proof;
                writes = 0u;
                cut_done = false;
                cut_how = hows[h];
                cut_at = at;
                err = initialize_cmd(id, proof, s.state, &fresh, &uncertain);
                cut_at = 0u;
                /* The mark is the last write and is read back, so every cut is felt. */
                CHECK(cut_done && err != 0u && fresh == 0u && uncertain);
                CHECK(!available(id, proof));

                reboot(IDENTITY);
                CHECK(snap(id, &s) == 0u);
                CHECK(isolated());
                if (s.state == OD_STORE_STATE_AVAILABLE) {
                    CASE("a cut after the mark landed: adopted by that mark, which was uncertain");
                    CHECK(at == total && uncertain && all_free(id, s.proof));
                    continue;
                }
                CHECK(s.state == OD_STORE_STATE_READ_ONLY ?
                          (s.flags & OD_STORE_FLAG_ADOPT) != 0u :
                          (s.flags & OD_STORE_FLAG_INITIALIZE) != 0u);

                CASE("after the cut, fresh consent or adoption completes it");
                fresh = s.state == OD_STORE_STATE_READ_ONLY ? adopt(id) : initialize(id);
                CHECK(fresh != 0u && available(id, fresh) && all_free(id, fresh));
            }
        }
    }
}

/* The programs and erases a whole initialization sends; the last is the mark. */
static unsigned mark_write;

/* U5 reads busy at the pins once every write was sent: the session cannot close after the
 * commit. */
static void busy_after_mark(void)
{
    if (writes >= mark_write) {
        u5_busy = true;
    }
}

static void failed_module_remount(void)
{
    const uint8_t id = OD_STORE_NORDIC_MODULE_ID;
    const uint8_t peer = OD_STORE_NORDIC_CARRIER_ID;
    od_store_inventory_snapshot_t offer, s;
    od_store_slot_t slot;
    uint64_t fresh;
    bool uncertain;

    CASE("the mark verifies but the module cannot reread its prefix at mount");
    board();
    part_blank(id);
    u5_slot(1u, OD_SLOT_VALID, 123u, true);
    const uint64_t carrier = adopt(peer);
    CHECK(carrier != 0u);
    keep();
    CHECK(info(id, &offer) == 0u && offer.state == OD_STORE_STATE_BLANK);
    mod_fail_prefix_after_mark = true;
    CHECK(initialize_cmd(id, offer.proof, offer.state, &fresh, &uncertain) == OD_ERR_STORE_IO);
    CHECK(uncertain && fresh == 0u && !od_store_status()->mounted && u5_untouched());
    CHECK(info(id, &s) == 0u && s.state == OD_STORE_STATE_UNKNOWN && !s.flags && !s.proof);

    CASE("INFO remounts the committed module without reboot or another write");
    mod_fail_prefix_after_mark = false;
    keep();
    writes = 0u;
    CHECK(info(id, &s) == 0u && s.state == OD_STORE_STATE_AVAILABLE);
    CHECK(s.proof != 0u && s.proof != offer.proof && (s.flags & OD_STORE_FLAG_ADOPTED) != 0u);
    CHECK((s.flags & OD_STORE_FLAG_INITIALIZE) == 0u && available(id, s.proof));
    CHECK(od_store_status()->mounted && mod_dpd && !mod_open && !od_flash_store_awake());
    CHECK(all_free(id, s.proof) && available(peer, carrier));
    CHECK(list(peer, carrier, 1u, 1u, &slot) == 0u && slot.state == OD_SLOT_VALID &&
          slot.digest == 123u);
    CHECK(writes == 0u && module_untouched() && u5_untouched() && isolated());
}

static void failed_close(void)
{
    const uint8_t id = OD_STORE_NORDIC_CARRIER_ID;
    od_store_inventory_snapshot_t s, busy;
    uint64_t fresh;
    bool uncertain;

    CASE("U5 busy at close after the commit: no proof installed, the carrier retired");
    board();
    part_blank(id);
    CHECK(info(id, &s) == 0u && s.state == OD_STORE_STATE_BLANK);
    writes = 0u;
    CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) == 0u);
    mark_write = writes;
    board();
    part_blank(id);
    CHECK(info(id, &s) == 0u && s.state == OD_STORE_STATE_BLANK);
    writes = 0u;
    on_u5_pin_command = busy_after_mark;
    CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
          OD_ERR_STORE_STALE);
    CHECK(uncertain && fresh == 0u);
    on_u5_pin_command = NULL;
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY && rail_on);
    CHECK(snap(id, &busy) == OD_ERR_STORE_BUSY);
    CHECK(od_store_initialize_app_open(binding(id), s.proof, &(od_store_initialize_lease_t){ 0 }) ==
          OD_ERR_STORE_STALE);

    CASE("recovery releases the rail; a fresh INFO is needed, the committed proof never returns");
    u5_busy = false;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on);
    CHECK(!available(id, fresh));
    CHECK(info(id, &s) == 0u && s.proof != 0u && s.proof != fresh);
    CHECK(s.state == OD_STORE_STATE_AVAILABLE && (s.flags & OD_STORE_FLAG_ADOPTED) != 0u);
    CHECK(all_free(id, s.proof) && isolated());

    CASE("a failed read at open, then a failed close: STALE, the offer retired");
    board();
    part_blank(id);
    keep();
    CHECK(info(id, &s) == 0u && s.state == OD_STORE_STATE_BLANK);
    services = 0u;
    cut_done = false;
    cut_how = CUT_READS_BUSY;
    cut_at = 3u; /* the open's first read pass; INITIALIZE's snapshot read at 1 and 2 */
    CHECK(initialize_cmd(id, s.proof, OD_STORE_STATE_BLANK, &fresh, &uncertain) ==
          OD_ERR_STORE_STALE);
    cut_at = 0u;
    mod_fail_reads = false;
    CHECK(cut_done && !uncertain && u5_untouched());
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY);
    u5_busy = false;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    CHECK(snap(id, &busy) == 0u && busy.state == OD_STORE_STATE_BLANK &&
          busy.flags == OD_STORE_FLAG_INITIALIZE && busy.proof != 0u && busy.proof != s.proof);
}

/* The carrier session cannot be opened for an offer: the offer is retired. */
static void open_refused(void)
{
    const uint8_t id = OD_STORE_NORDIC_CARRIER_ID;
    od_store_inventory_snapshot_t s, again;

    CASE("carrier pins gone at open: STALE, the offer retired, a new proof once they return");
    board();
    part_blank(id);
    keep();
    CHECK(info(id, &s) == 0u && s.flags == OD_STORE_FLAG_INITIALIZE);
    declare_en04(false);
    CHECK(od_store_initialize_app_open(binding(id), s.proof, &(od_store_initialize_lease_t){ 0 }) ==
          OD_ERR_STORE_STALE);
    declare_en04(true);
    CHECK(snap(id, &again) == 0u && again.state == OD_STORE_STATE_BLANK &&
          again.flags == OD_STORE_FLAG_INITIALIZE && again.proof != 0u && again.proof != s.proof);
    CHECK(u5_untouched());
}

/* Last: the fault latch lasts until reboot. */
static void faulted_open(void)
{
    const uint8_t id = OD_STORE_NORDIC_CARRIER_ID;
    od_store_inventory_snapshot_t s;

    CASE("a faulted U5 session at open: STALE, no writes, no offer while the fault holds");
    board();
    part_blank(id);
    keep();
    CHECK(info(id, &s) == 0u && s.flags == OD_STORE_FLAG_INITIALIZE);
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    u5_busy = true;
    CHECK(!od_carrier_nor_close());
    od_epd_nordic_delay_ms(OD_CARRIER_NOR_RECOVERY_MS);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_FAULTED);
    CHECK(od_store_initialize_app_open(binding(id), s.proof, &(od_store_initialize_lease_t){ 0 }) ==
          OD_ERR_STORE_STALE);
    CHECK((snap(id, &s) != 0u || (s.flags & OD_STORE_FLAG_INITIALIZE) == 0u) && s.proof == 0u);
    CHECK(u5_untouched());
}

/* Selects erase_residue for the cut_at-th program or erase only. */
static void residue_write(void)
{
    ++writes;
    erase_residue = writes == cut_at;
}

/* Leave one byte unerased by each sector erase in turn: the initialization fails before any
 * layout is published as AVAILABLE. */
static void residues(void)
{
    od_store_inventory_snapshot_t s;
    uint64_t fresh;
    bool uncertain;
    unsigned total;

    for (unsigned k = 0u; k < 2u; k++) {
        const uint8_t id = ids[k];
        unsigned hit = 0u;

        board();
        part_foreign(id);
        CHECK(info(id, &s) == 0u);
        writes = 0u;
        CHECK(initialize_cmd(id, s.proof, s.state, &fresh, &uncertain) == 0u);
        total = writes;

        for (unsigned at = 1u; at <= total; at++) {
            uint8_t err;

            CASE("an erase that leaves a byte behind fails the initialization: IO, not AVAILABLE");
            board();
            part_foreign(id);
            CHECK(info(id, &s) == 0u);
            writes = 0u;
            erase_residues = 0u;
            cut_at = at;
            on_media_write = residue_write;
            err = initialize_cmd(id, s.proof, s.state, &fresh, &uncertain);
            on_media_write = media_write;
            erase_residue = false;
            cut_at = 0u;
            if (erase_residues == 0u) {
                CHECK(err == 0u && available(id, fresh));
                continue;
            }
            ++hit;
            CHECK(err == OD_ERR_STORE_IO && uncertain && fresh == 0u);
            CHECK(snap(id, &s) == 0u && s.state != OD_STORE_STATE_AVAILABLE);
        }
        CHECK(hit > 1u); /* the superblock sector and at least one slot header sector */
    }
}

/* The mark in page 1 names this device, this part and the layout now on it. */
static bool marked_page_1(uint8_t id)
{
    const uint8_t *jedec = id == OD_STORE_NORDIC_MODULE_ID ? mod_id : u5_id;
    const uint8_t *uid = id == OD_STORE_NORDIC_MODULE_ID ? mod_uid : u5_uid;
    uint8_t device[OD_STORE_MARK_ID_SIZE] = { 0 };
    uint8_t medium[OD_STORE_MARK_ID_SIZE];
    od_store_mark_t m;

    memcpy(device, dev_uid, sizeof dev_uid);
    memcpy(medium, jedec, 3u);
    memcpy(&medium[3], uid, 13u);
    for (unsigned i = 0u; i < 3u; i++) {
        medium[3u + i] ^= uid[13u + i];
    }
    return od_store_mark_page_holds(&mem(id)[OD_STORE_MARK_PAGE_SIZE],
                                    &mem(id)[OD_STORE_MARK_PAGE_SIZE]) &&
           od_store_mark_decode(&mem(id)[OD_STORE_MARK_PAGE_SIZE], &m) &&
           od_store_mark_adopted(&m, device, medium,
                                 od_store_mark_bind_raw(mem(id), 0u, size(id))) != 0u &&
           blank(&mem(id)[2u * OD_STORE_MARK_PAGE_SIZE],
                 (OD_STORE_MARK_PAGE_LAST - 1u) * OD_STORE_MARK_PAGE_SIZE);
}

/* Sector erases of this part in the log, and whether the first `count` of them cover every
 * sector of the part once, the format sector first. */
static size_t erases_of(char part)
{
    size_t n = 0u;

    for (size_t i = 0u; i < erase_log_n; i++) {
        n += erase_log[i].part == part ? 1u : 0u;
    }
    return n;
}

static bool scrubbed_in_order(char part, uint32_t bytes)
{
    static bool seen[CARRIER_SIZE / 4096u];
    size_t n = 0u;

    memset(seen, 0, sizeof seen);
    for (size_t i = 0u; i < erase_log_n && n < bytes / 4096u; i++) {
        const uint32_t a = erase_log[i].addr;
        if (erase_log[i].part != part) {
            continue;
        }
        if ((n == 0u && a != 0u) || a >= bytes || seen[a / 4096u]) {
            return false;
        }
        seen[a / 4096u] = true;
        ++n;
    }
    return n == bytes / 4096u;
}

static void marks_and_scrub(void)
{
    uint8_t want[OD_IMGSTORE_PREFIX_SIZE];
    od_store_inventory_snapshot_t s;
    uint64_t fresh;
    bool uncertain;
    unsigned total;

    for (unsigned k = 0u; k < 2u; k++) {
        const uint8_t id = ids[k];
        const char part = id == OD_STORE_NORDIC_MODULE_ID ? 'M' : 'U';

        CASE("INITIALIZE writes the layout, then the ADOPTED mark in page 1; no scrub");
        board();
        part_foreign(id);
        mem(id)[size(id) - 10u] = 0x00u; /* past every slot header: no scrub, no erase here */
        erase_log_n = 0u;
        writes = 0u;
        fresh = initialize(id);
        total = writes;
        layout(size(id), IDENTITY, want);
        CHECK(fresh != 0u && memcmp(mem(id), want, sizeof want) == 0 && marked_page_1(id));
        CHECK(erases_of(part) < size(id) / 4096u && mem(id)[size(id) - 10u] == 0x00u);
        CHECK(available(id, fresh));

        CASE("the mark is the last write: cut there, the layout stands unadopted, ADOPT offered");
        board();
        part_foreign(id);
        CHECK(info(id, &s) == 0u);
        writes = 0u;
        cut_done = false;
        cut_how = CUT_MEDIA;
        cut_at = total;
        CHECK(initialize_cmd(id, s.proof, s.state, &fresh, &uncertain) != 0u && cut_done &&
              uncertain);
        cut_at = 0u;
        reboot(IDENTITY);
        CHECK(memcmp(mem(id), want, sizeof want) == 0 &&
              blank(&mem(id)[OD_STORE_MARK_PAGE_SIZE], OD_STORE_MARK_PAGE_SIZE));
        CHECK(snap(id, &s) == 0u && s.state == OD_STORE_STATE_READ_ONLY &&
              (s.flags & OD_STORE_FLAG_ADOPT) != 0u);

        CASE("SCRUB erases and reads back every sector, the format sector first, then formats");
        board();
        part_foreign(id);
        mem(id)[size(id) - 10u] = 0x00u;
        scrub = true;
        erase_log_n = 0u;
        services = 0u;
        fresh = initialize(id);
        scrub = false;
        CHECK(fresh != 0u && scrubbed_in_order(part, size(id)) && marked_page_1(id));
        CHECK(mem(id)[size(id) - 10u] == 0xFFu && available(id, fresh) && all_free(id, fresh));
        CHECK(services >= size(id) / 4096u && isolated());

        CASE("a scrubbed sector that reads back unerased fails INITIALIZE: IO, not AVAILABLE");
        board();
        part_foreign(id);
        CHECK(info(id, &s) == 0u);
        scrub = true;
        writes = 0u;
        erase_residues = 0u;
        cut_at = 100u; /* a scrub erase in the middle of the part */
        on_media_write = residue_write;
        CHECK(initialize_cmd(id, s.proof, s.state, &fresh, &uncertain) == OD_ERR_STORE_IO &&
              fresh == 0u && uncertain && erase_residues == 1u);
        on_media_write = media_write;
        erase_residue = false;
        cut_at = 0u;
        scrub = false;
        CHECK(writes == 100u); /* nothing written after the failed sector */
        CHECK(snap(id, &s) == 0u && s.state != OD_STORE_STATE_AVAILABLE);
    }
}

static void after_factory_reset(void)
{
    uint64_t pm, pc;

    CASE("factory reset erases both parts; both then read BLANK and initialize");
    board();
    pm = adopt(OD_STORE_NORDIC_MODULE_ID);
    pc = adopt(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(pm != 0u && pc != 0u);
    CHECK(od_store_reset_run() == 0u);
    CHECK(blank(mod_mem, sizeof mod_mem) && blank(u5_mem, sizeof u5_mem));
    reboot(IDENTITY);
    for (unsigned k = 0u; k < 2u; k++) {
        od_store_inventory_snapshot_t s;
        uint64_t fresh;

        CHECK(info(ids[k], &s) == 0u && s.state == OD_STORE_STATE_BLANK &&
              s.flags == OD_STORE_FLAG_INITIALIZE);
        fresh = initialize(ids[k]);
        CHECK(fresh != 0u && fresh != pm && fresh != pc);
        CHECK(available(ids[k], fresh) && all_free(ids[k], fresh));
    }
    CHECK(isolated());
}

/* NVM supplies the same packet stream with or without the disabled U5 declaration. */
static uint8_t stored_board;
static bool stored_flash;

bool initConfigStorage(void) { return true; }

bool loadConfig(uint8_t *data, uint32_t *len)
{
    const struct SystemConfig system = { .pwr_pin = RAIL };
    const struct ManufacturerData board_data = { .manufacturer_id = 1u, .board_type = stored_board };
    const struct DisplayConfig display = {
        .pixel_width = 800u, .pixel_height = 480u, .color_scheme = OD_COLOR_SCHEME_BWGBRY
    };
    const struct FlashConfig flash = {
        .bus_instance = 0xFFu, .flags = 0u, .mosi_pin = MOSI, .sck_pin = SCK, .cs_pin = CS,
        .power_pin = RAIL, .power_active = 1u, .miso_pin = MISO, .wp_pin = 0xFFu, .hold_pin = 0xFFu
    };
    const struct { uint8_t id; const void *body; size_t size; } packets[] = {
        { OD_PKT_SYSTEM, &system, sizeof system },
        { OD_PKT_MANUFACTURER, &board_data, sizeof board_data },
        { OD_PKT_DISPLAY, &display, sizeof display },
        { OD_PKT_FLASH, &flash, sizeof flash },
    };
    size_t n = 3u;
    if (*len < n + 2u) {
        return false;
    }
    data[2] = 1u;
    for (unsigned i = 0; i < (stored_flash ? 4u : 3u); ++i) {
        if (*len < n + packets[i].size + 4u) {
            return false;
        }
        data[n++] = 0u;
        data[n++] = packets[i].id;
        memcpy(data + n, packets[i].body, packets[i].size);
        n += packets[i].size;
    }
    *len = n + 2u;
    data[0] = (uint8_t)*len;
    data[1] = (uint8_t)(*len >> 8);
    const uint16_t crc = od_config_tlv_crc16(od_span_make(data, n));
    data[n] = (uint8_t)crc;
    data[n + 1u] = (uint8_t)(crc >> 8);
    return true;
}

static void legacy_commit(void)
{
    static uint8_t image[FRAME];
    static uint8_t readback[FRAME];
    od_store_slot_t slot;

    board();
    memset(image, 0xAA, sizeof image);
    const uint32_t addr = od_imgstore_slot_address(od_store_status(), 0u);
    enum { CORRUPT, READ_ERROR, SHORT, RETRY };
    CASE("legacy commit: corrupt payload, failed read, short upload, then clean retry");
    for (unsigned i = CORRUPT; i <= RETRY; ++i) {
        dirty_erase_at = i == CORRUPT ? addr + OD_NOR_SECTOR_SIZE : 0u;
        CHECK(od_flash_store_begin(0u, 296u, 152u, 1u, FRAME));
        CHECK(od_store_write(image, i == SHORT ? FRAME - 1u : FRAME));
        if (i == CORRUPT) {
            CHECK(mod_mem[dirty_erase_at] == 0u);
        }
        mod_fail_reads = i == READ_ERROR;
        const unsigned before = writes;
        CHECK(od_flash_store_finish() == (i == RETRY));
        CHECK(i == RETRY || writes == before);
        mod_fail_reads = false;
        CHECK(!od_store_storing() && !od_flash_store_awake() && mod_dpd && !mod_open);
        CHECK(module_mount(IDENTITY, FRAME));
        od_flash_store_wake();
        CHECK(od_store_slot(0u, &slot));
        CHECK(slot.state == (i == RETRY ? OD_SLOT_VALID : OD_SLOT_FREE));
        if (i == RETRY) {
            CHECK(od_store_read(0u, 0u, readback, FRAME));
            CHECK(memcmp(readback, image, FRAME) == 0);
        }
        od_flash_store_sleep();
    }
    CHECK(slot.digest == od_imgstore_crc32(0u, image, FRAME));
}

static void preset_upgrade(uint8_t board_type)
{
    od_store_inventory_snapshot_t m, c;
    od_store_slot_t slot;
    static uint8_t image[800u * 480u / 2u];
    uint64_t proof = 0u;

    CASE("an old config, the U5 preset and an old-host rewrite preserve the legacy image");
    board();
    stored_board = board_type;
    stored_flash = false;
    module_unmount();
    CHECK(loadGlobalConfig(&cfg));
    const uint32_t identity = od_cfg_frame_identity(&cfg.displays[0]);
    CHECK(od_imgstore_mount(&module_pins, identity, sizeof image));
    od_flash_store_mounted();
    memset(image, 0x52, sizeof image);
    CHECK(od_flash_store_begin(0u, 800u, 480u, OD_COLOR_SCHEME_BWGBRY, sizeof image));
    CHECK(od_store_write(image, sizeof image) && od_flash_store_finish());
    const uint32_t digest = od_imgstore_crc32(0u, image, sizeof image);
    module_unmount();
    memset(u5_mem, 0xFF, sizeof u5_mem);
    keep();
    for (unsigned pass = 0u; pass < 3u; ++pass) {
        stored_flash = pass == 1u;
        reset_counts();
        mode[CS] = mode[SCK] = mode[MISO] = mode[MOSI] = MODE_OUT;
        od_flash_reload_config(&cfg);
        CHECK(cfg.loaded && cfg.flash_config_count == (stored_flash ? 1u : 0u));
        CHECK(od_cfg_frame_identity(&cfg.displays[0]) == identity);
        CHECK(flash_powerdowns == 0u && carrier_parked());
        CHECK(od_store_registry_legacy(od_store_inventory_app_registry())->id == OD_STORE_NORDIC_MODULE_ID);
        CHECK(info(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_READ_ONLY);
        CHECK(m.proof != 0u && (pass == 0u || m.proof == proof));
        proof = m.proof;
        CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 1u, &slot) == 0u);
        CHECK(slot.state == OD_SLOT_VALID && slot.digest == digest);
        CHECK(u5_commands == 0u && rail_rises == 0u);
        CHECK(info(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_BLANK);
        CHECK(c.flags == OD_STORE_FLAG_INITIALIZE && c.region_bytes == CARRIER_SIZE);
        CHECK(mod_mutations == 0u && u5_mutations == 0u && module_untouched() && u5_untouched());
        CHECK(!rail_on && carrier_parked() && isolated());
    }
    const uint64_t carrier = initialize(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(carrier != 0u && module_untouched() && !u5_untouched() && isolated());
    keep();
    for (unsigned pass = 0u; pass < 2u; ++pass) {
        stored_flash = pass == 0u;
        reset_counts();
        od_flash_reload_config(&cfg);
        CHECK(cfg.loaded && cfg.flash_config_count == (stored_flash ? 1u : 0u));
        CHECK(info(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.proof == proof);
        CHECK(available(OD_STORE_NORDIC_CARRIER_ID, carrier));
        CHECK(rail_rises == 0u && u5_commands == 0u && flash_powerdowns == 0u);
        CHECK(module_untouched() && u5_untouched() && clean() && isolated());
    }
}

int main(void)
{
    legacy_commit();
    preset_upgrade(1u);
    preset_upgrade(11u);
    offers();
    initializes();
    refusals();
    cuts();
    residues();
    marks_and_scrub();
    after_factory_reset();
    failed_module_remount();
    failed_close();
    open_refused();
    faulted_open();
    return OD_CHECK_REPORT("nordic_initialize");
}
