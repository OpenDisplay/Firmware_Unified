/* nordic_slideshow: the action runner and the ordered slideshow across the module flash and EN04
 * U5 in the qualified Nordic test build. The real od_action, od_slideshow, od_slideshow_sources and
 * od_store_display run over the real od_store_nordic, carrier session, ownership marks, slideshow
 * preference object and the two faked parts of nordic_store_fakes.inc; the loop's calls are
 * od_action_app_nordic.c's. The config index and the panel are faked: a table of HOST, TIMER and
 * BUTTON entries, and a draw that streams the staged image. Every case also asserts that no module transaction ran while U5 was selected. */
#include "nordic_store_fakes.inc"

#include <sys/types.h>
#include <zephyr/storage/flash_map.h>

#include "od_action.h"
#include "od_action_app.h"
#include "od_action_nordic.h"
#include "od_cfg_index.h"
#include "od_claim_mode.h"
#include "od_config_tlv.h"
#include "od_hal_crypto.h"
#include "od_log.h"
#include "od_sec2.h"
#include "od_slideshow.h"
#include "od_slideshow_sources.h"
#include "od_spi_raw_app.h"
#include "od_store_adopt.h"
#include "od_store_display.h"
#include "od_store_write.h"
#include "od_xfer.h"
#include "od_txq.h"
#include "od_xfer_app.h"

int fake_irq_depth;

/* flash_cmd_nordic exercises the pipe half of the callback. */
#define ARG_UNUSED(arg) ((void)(arg))
static struct bt_conn *s_conn;
static uint32_t s_link_closes;
static volatile uint8_t s_adv_txp_pending;
static void bt_conn_unref(struct bt_conn *conn) { (void)conn; }
static void od_health_app_link_closed(void) {}
static void opendisplay_cs_on_disconnected(struct bt_conn *conn) { (void)conn; }
static void smp_drop_partial(void) {}
static unsigned pipe_closes;
static void opendisplay_pipe_on_connection_closed(void) { ++pipe_closes; }
static void od_adv_app_boost(void) {}
static void opendisplay_idle_wake(void) {}
#include "nordic_disconnect.inc"

/* ---- the od_records partition: the slideshow preference ---------------------------------- */

static uint8_t rec_mem[0x4000];

int flash_area_open(uint8_t id, const struct flash_area **fa)
{
    static const struct flash_area area = { 7u };

    *fa = &area;
    return id == 7u ? 0 : -1;
}

static unsigned rec_reads;

int flash_area_read(const struct flash_area *fa, off_t off, void *dst, size_t len)
{
    (void)fa;
    ++rec_reads;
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

/* ---- the config index: one 0xB2 table ----------------------------------------------------- */

static uint8_t table_body[128];
static od_cfg_entry_t table_entry;
static bool table_present;
static bool index_current = true;
static unsigned index_builds;

const od_cfg_entry_t *od_cfg_find(uint8_t type, uint8_t nth)
{
    return type == OD_PKT_ACTION_TABLE && nth == 0u && table_present ? &table_entry : NULL;
}

uint32_t od_cfg_read(const od_cfg_entry_t *e, uint16_t off, uint8_t *dst, uint16_t len)
{
    if (e != &table_entry || (uint32_t)off + len > e->len) {
        return 0u;
    }
    memcpy(dst, &table_body[off], len);
    return len;
}

bool od_cfg_index_current(void) { return index_current; }
int od_cfg_index_build(void)
{
    ++index_builds;
    index_current = true;
    return table_present ? 1 : 0;
}

/* Entries of one step each: HOST 1 NEXT, HOST 2 PREV, HOST 3 SHUFFLE, BUTTON mask 0x04 NEXT,
 * HOST 4 DISPLAY_SLOT 0, BOOT NEXT, TIMER every `minutes` NEXT (none when zero) and, with
 * `temp`, TEMP_ENTER 30..40 C an LED flash. */
static void table_with(uint16_t minutes, bool temp)
{
    static const uint8_t entries[][10] = {
        { 10u, OD_TRIG_HOST, 1u, 0u, 1u, 1u, OD_ACTION_EFF_DISPLAY_NEXT, 0u, 0u, 0u },
        { 10u, OD_TRIG_HOST, 2u, 0u, 1u, 1u, OD_ACTION_EFF_DISPLAY_PREV, 0u, 0u, 0u },
        { 10u, OD_TRIG_HOST, 3u, 0u, 1u, 1u, OD_ACTION_EFF_DISPLAY_SHUFFLE, 0u, 0u, 0u },
        { 10u, OD_TRIG_BUTTON_PRESS, 4u, 0u, 1u, 1u, OD_ACTION_EFF_DISPLAY_NEXT, 0u, 0u, 0u },
        { 10u, OD_TRIG_HOST, 4u, 0u, 1u, 1u, OD_EFF_DISPLAY_SLOT, 0u, 0u, 0u },
        { 10u, OD_TRIG_BOOT, 0u, 0u, 1u, 1u, OD_ACTION_EFF_DISPLAY_NEXT, 0u, 0u, 0u },
    };
    uint16_t n = 0u;

    memset(table_body, 0, sizeof table_body);
    for (size_t i = 0u; i < sizeof entries / sizeof entries[0]; i++) {
        memcpy(&table_body[n], entries[i], sizeof entries[i]);
        n = (uint16_t)(n + sizeof entries[i]);
    }
    if (minutes != 0u) {
        const uint8_t timer[] = { 10u, OD_TRIG_TIMER, (uint8_t)minutes, (uint8_t)(minutes >> 8), 1u,
                                  1u, OD_ACTION_EFF_DISPLAY_NEXT, 0u, 0u, 0u };
        memcpy(&table_body[n], timer, sizeof timer);
        n = (uint16_t)(n + sizeof timer);
    }
    if (temp) {
        const uint8_t window[] = { 10u, OD_TRIG_TEMP_ENTER, 30u, 40u, 1u, 1u, OD_EFF_LED, 2u, 4u, 0u };
        memcpy(&table_body[n], window, sizeof window);
        n = (uint16_t)(n + sizeof window);
    }
    table_entry = (od_cfg_entry_t){ .type = OD_PKT_ACTION_TABLE, .len = n };
    table_present = true;
    index_current = false;
    od_action_nordic_reload(false);
}

static void table(uint16_t minutes)
{
    table_with(minutes, false);
}

/* ---- the rest of the target --------------------------------------------------------------- */

static uint8_t drawn[FRAME];
static unsigned draws;
static unsigned refreshes;
static bool draw_fails;
static bool disconnect_on_read;
static bool xfer_busy;
static bool raw_open;
static bool claim_active;
static bool restarts_counted;
static bool legacy_pending;
static int legacy_slot = -1;
static unsigned legacy_arms;
static unsigned led_flashes;
static uint32_t rng_state = 1u;

void od_watchdog_app_service(void) {}
bool od_xfer_active(void) { return xfer_busy; }
uint32_t od_xfer_app_now_ms(void) { return od_hal_uptime_ms(); }
void od_xfer_app_set_displayed_etag(uint32_t etag) { (void)etag; }
uint16_t od_txq_depth(void) { return 0u; }
bool opendisplay_display_spi_raw_is_open(void) { return raw_open; }
bool od_claim_mode_active(void) { return claim_active; }
bool od_claim_mode_defer_boot_screen(void) { return restarts_counted; }
/* The advertisement's copy, refreshed only with the MSD: never, here. */
float opendisplay_ble_get_chip_temperature(void) { return -999.0f; }
static float die_c = 21.0f;
static unsigned die_reads;
float opendisplay_ble_read_chip_temperature(void)
{
    ++die_reads;
    return die_c;
}
int opendisplay_led_activate(uint8_t instance, const uint8_t *rest, uint16_t len)
{
    (void)instance;
    (void)rest;
    (void)len;
    ++led_flashes;
    return 0;
}
int opendisplay_led_stop(uint8_t instance, bool given)
{
    (void)instance;
    (void)given;
    return 0;
}

/* The legacy FLASH_DISPLAY queue, as opendisplay_display.c keeps it. */
bool od_display_from_slot_arm(uint8_t index)
{
    ++legacy_arms;
    if (legacy_pending) {
        od_action_slot_done(od_hal_uptime_ms());
    }
    od_store_display_drop();
    legacy_pending = true;
    legacy_slot = index;
    return true;
}
bool od_store_display_app_legacy_pending(void) { return legacy_pending; }
bool od_action_app_display_busy(void) { return legacy_pending || od_store_display_pending(); }
void od_action_app_invalidate(bool reset_slideshow)
{
    legacy_pending = false;
    od_store_display_drop();
    if (reset_slideshow) {
        od_slideshow_reset();
    }
}

/* SEC2 claimed, in a fixed period. */
enum od_sec2_state od_sec2_state(void) { return OD_SEC2_CLAIMED; }
bool od_sec2_owner_pending(void) { return false; }
uint32_t od_sec2_period(void) { return 0x10001u; }

/* Linked by od_sec2_kdf.c, which a sanitizer build keeps. No key is derived here, so it is never
 * called. */
enum od_hal_crypto_status od_hal_crypto_cmac(const uint8_t key[16], const uint8_t *msg,
                                             uint32_t len, uint8_t out[16])
{
    (void)key;
    (void)msg;
    (void)len;
    (void)out;
    CHECK(false);
    return OD_HAL_CRYPTO_ERROR;
}

/* Deterministic, so a shuffle's draws are repeatable. */
enum od_hal_crypto_status od_hal_crypto_random(uint8_t *out, uint16_t len)
{
    for (size_t i = 0u; i < len; i++) {
        rng_state = rng_state * 1103515245u + 12345u;
        out[i] = (uint8_t)(rng_state >> 16);
    }
    return OD_HAL_CRYPTO_OK;
}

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
        if (disconnect_on_read) {
            disconnect_on_read = false;
            od_store_display_identity_t glass;
            CHECK(!od_store_display_glass(&glass) && od_carrier_nor_lend());
            disconnected(NULL, 19u);
            CHECK(od_carrier_nor_lend());
        }
    }
    if (!od_store_nordic_staged_verified() || draw_fails) {
        return false;
    }
    ++refreshes;
    return true;
}

/* ---- helpers ------------------------------------------------------------------------------ */

static bool isolated(void)
{
    return v_cs_overlap == 0u && v_u5_unpowered == 0u && v_unadmitted == 0u &&
           v_drop_driven == 0u && mod_foreign_opens == 0u && fake_irq_depth == 0;
}

/* ADOPT through shared od_store_adopt(), as STORE INFO offers it. The new proof, or zero. */
static uint64_t adopt(uint8_t id)
{
    od_store_inventory_snapshot_t s;
    uint64_t fresh = 0u;
    bool uncertain;

    if (snap(id, &s) != 0u || (s.flags & OD_STORE_FLAG_ADOPT) == 0u ||
        od_store_adopt(binding(id), s.proof, true, true, &fresh, &uncertain) != 0u) {
        return 0u;
    }
    return snap(id, &s) == 0u && s.state == OD_STORE_STATE_AVAILABLE ? s.proof : 0u;
}

/* An image whose first byte is its seed, so a draw says which one the panel took. */
static void frame(uint8_t *buf, uint8_t seed)
{
    for (uint32_t i = 0u; i < FRAME; i++) {
        buf[i] = (uint8_t)(seed + i * 7u);
    }
}

static bool upload(uint8_t id, uint8_t slot, uint8_t seed)
{
    static uint8_t buf[FRAME];
    od_store_inventory_snapshot_t s;
    od_store_write_lease_t lease;
    bool ok;

    frame(buf, seed);
    if (snap(id, &s) != 0u || od_store_write_app_acquire(binding(id), s.proof, &lease) != 0u) {
        return false;
    }
    ok = od_store_write_app_open(slot, FRAME) == 0u;
    for (uint32_t off = 0u; ok && off < FRAME; off += 1000u) {
        ok = od_store_write_app_write(od_span_make(&buf[off], 1000u));
    }
    ok = ok && od_store_write_app_commit();
    od_store_write_app_release(true, false);
    return ok;
}

enum { M0 = 0x10u, M1 = 0x11u, U0 = 0x20u, U1 = 0x21u };

static void order(uint8_t first, uint8_t second, uint8_t count)
{
    const od_slideshow_preference_t p = { .mode = OD_SLIDESHOW_MODE_ORDERED, .count = count,
                                          .ids = { first, second } };
    CHECK(od_slideshow_sources_set(&p) == 0u);
}

/* Both stores adopted with two images each, ordered module then U5, the slideshow forgotten. */
static void setup(void)
{
    memset(rec_mem, 0xFF, sizeof rec_mem);
    memset(mod_mem, 0xFF, sizeof mod_mem);
    u5_ignore_program = false;
    mod_ignore_program = false;
    draw_fails = xfer_busy = raw_open = claim_active = legacy_pending = false;
    legacy_slot = -1;
    fresh_board(true);
    cfg.display_count = 1u;
    cfg.displays[0].pixel_width = 296u;
    cfg.displays[0].pixel_height = 152u;
    cfg.displays[0].color_scheme = 1u;
    v_cs_overlap = v_u5_unpowered = 0u;
    CHECK(adopt(OD_STORE_NORDIC_MODULE_ID) != 0u && adopt(OD_STORE_NORDIC_CARRIER_ID) != 0u);
    CHECK(upload(OD_STORE_NORDIC_MODULE_ID, 0u, M0) && upload(OD_STORE_NORDIC_MODULE_ID, 1u, M1));
    CHECK(upload(OD_STORE_NORDIC_CARRIER_ID, 0u, U0) && upload(OD_STORE_NORDIC_CARRIER_ID, 1u, U1));
    od_slideshow_reset();
    order(OD_STORE_NORDIC_MODULE_ID, OD_STORE_NORDIC_CARRIER_ID, 2u);
    table(0u);
    rng_state = 1u;
}

/* The loop: the runner, then the display service, then the runner again for the completion. */
static void loop_pass(void)
{
    od_carrier_nor_service();
    od_action_nordic_service();
    if (legacy_pending) {
        legacy_pending = false;
        od_action_slot_done(od_hal_uptime_ms());
    } else if (od_store_display_pending()) {
        (void)od_store_display_service();
    }
    od_action_nordic_service();
}

/* Fire a HOST entry and run the loop once. The seed drawn, or -1 when nothing was. */
static int fire(uint8_t arg)
{
    const unsigned before = refreshes;

    od_action_trigger(OD_TRIG_HOST, arg);
    loop_pass();
    return refreshes != before ? drawn[0] : -1;
}

static bool cursor_is(uint8_t id, uint8_t slot)
{
    od_slideshow_status_t st;

    return od_slideshow_sources_app_snapshot(&st) == 0u && st.cursor.proof != 0u &&
           st.cursor.ref.store_id == id && st.cursor.ref.slot == slot;
}

/* A reboot: RAM state gone, both parts mounted afresh, the carrier unread. */
static void reboot(void)
{
    od_store_nordic_reload(0u, 0u);
    CHECK(module_mount(IDENTITY, FRAME));
    od_slideshow_reset();
    table(0u);
    reset_counts();
}

/* ---- cases -------------------------------------------------------------------------------- */

static void next_and_prev_cross_stores(void)
{
    CASE("NEXT walks the module, then U5, in preference order, and wraps once");
    setup();
    CHECK(fire(1u) == M0 && cursor_is(OD_STORE_NORDIC_MODULE_ID, 0u));
    CHECK(fire(1u) == M1);
    CHECK(fire(1u) == U0 && cursor_is(OD_STORE_NORDIC_CARRIER_ID, 0u));
    CHECK(fire(1u) == U1);
    CHECK(fire(1u) == M0);
    CHECK(isolated());

    CASE("PREV follows accepted history back across the store boundary");
    CHECK(fire(1u) == M1 && fire(1u) == U0);
    CHECK(fire(2u) == M1 && cursor_is(OD_STORE_NORDIC_MODULE_ID, 1u));
    CHECK(fire(2u) == M0);

    CASE("the reversed preference starts on U5");
    setup();
    order(OD_STORE_NORDIC_CARRIER_ID, OD_STORE_NORDIC_MODULE_ID, 2u);
    CHECK(fire(1u) == U0 && fire(1u) == U1 && fire(1u) == M0);

    CASE("a list naming only the module never powers U5");
    setup();
    order(OD_STORE_NORDIC_MODULE_ID, 0u, 1u);
    reset_counts();
    CHECK(fire(1u) == M0 && fire(1u) == M1 && fire(1u) == M0);
    CHECK(rail_rises == 0u && u5_commands == 0u);

    CASE("a sole eligible image already on glass is not drawn again");
    setup();
    order(OD_STORE_NORDIC_CARRIER_ID, 0u, 1u);
    u5_slot(1u, 0xFFu, 0u, true);
    CHECK(fire(1u) == U0);
    CHECK(fire(1u) == -1 && cursor_is(OD_STORE_NORDIC_CARRIER_ID, 0u));
}

static void shuffle_covers_both_stores(void)
{
    int seen[4] = { 0 };
    int last = -1;

    CASE("SHUFFLE shows every image of both stores once per round, never the one on glass");
    setup();
    for (int i = 0; i < 4; i++) {
        const int s = fire(3u);
        CHECK(s != -1 && s != last);
        if (s == M0) seen[0]++;
        if (s == M1) seen[1]++;
        if (s == U0) seen[2]++;
        if (s == U1) seen[3]++;
        last = s;
    }
    CHECK(seen[0] == 1 && seen[1] == 1 && seen[2] == 1 && seen[3] == 1);
    CHECK(fire(3u) != last);
    CHECK(isolated());
}

static void priming(void)
{
    od_store_inventory_snapshot_t s;
    unsigned u5_before, rises;

    CASE("after boot nothing is cached, and a cached read outside a step touches no part");
    setup();
    reboot();
    u5_before = u5_commands;
    CHECK(od_store_inventory_app_cached_snapshot(binding(OD_STORE_NORDIC_CARRIER_ID), &s) == 0u &&
          s.proof == 0u && s.state == OD_STORE_STATE_UNKNOWN);
    CHECK(od_store_inventory_app_cached_snapshot(binding(OD_STORE_NORDIC_MODULE_ID), &s) == 0u &&
          s.proof == 0u);
    CHECK(u5_commands == u5_before && rail_rises == 0u);

    CASE("the first step qualifies both stores once, and plays from the module");
    CHECK(fire(1u) == M0);
    CHECK(od_store_inventory_app_cached_snapshot(binding(OD_STORE_NORDIC_CARRIER_ID), &s) == 0u &&
          s.state == OD_STORE_STATE_AVAILABLE && (s.flags & OD_STORE_FLAG_ADOPTED) != 0u);
    CHECK(od_store_inventory_app_cached_snapshot(binding(OD_STORE_NORDIC_MODULE_ID), &s) == 0u &&
          (s.flags & OD_STORE_FLAG_ADOPTED) != 0u &&
          od_slideshow_app_incarnation(binding(OD_STORE_NORDIC_MODULE_ID), s.proof) != 0u);
    CHECK(od_slideshow_app_incarnation(binding(OD_STORE_NORDIC_MODULE_ID), s.proof + 1u) == 0u);
    rises = rail_rises;
    CHECK(fire(1u) == M1 && fire(1u) == U0 && fire(1u) == U1);
    CHECK(rail_rises > rises && isolated());

    CASE("inside a step, a store with current evidence is not read again");
    {
        const unsigned reads = rec_reads, cmds = u5_commands;

        rises = rail_rises;
        od_store_nordic_step_window(true);
        CHECK(od_store_inventory_app_cached_snapshot(binding(OD_STORE_NORDIC_CARRIER_ID), &s) ==
                  0u && s.state == OD_STORE_STATE_AVAILABLE);
        CHECK(od_store_inventory_app_cached_snapshot(binding(OD_STORE_NORDIC_MODULE_ID), &s) ==
                  0u && s.state == OD_STORE_STATE_AVAILABLE);
        od_store_nordic_step_window(false);
        CHECK(rec_reads == reads && u5_commands == cmds && rail_rises == rises);
    }

    CASE("between a config write's unmount and remount the module proves nothing");
    {
        uint64_t proof;

        CHECK(od_store_inventory_app_cached_snapshot(binding(OD_STORE_NORDIC_MODULE_ID), &s) ==
                  0u && s.proof != 0u);
        proof = s.proof;
        module_unmount();
        CHECK(od_store_inventory_app_cached_snapshot(binding(OD_STORE_NORDIC_MODULE_ID), &s) ==
                  0u && s.proof == 0u && s.state == OD_STORE_STATE_UNKNOWN);
        CHECK(od_slideshow_app_incarnation(binding(OD_STORE_NORDIC_MODULE_ID), proof) == 0u);
        CHECK(module_mount(IDENTITY, FRAME));
    }

    CASE("one attempt per store per step: an unreadable carrier is opened once however often read");
    reboot();
    u5_mem[0] ^= 0xFFu; /* the layout prefix no longer decodes */
    od_store_nordic_step_window(true);
    CHECK(od_store_inventory_app_cached_snapshot(binding(OD_STORE_NORDIC_CARRIER_ID), &s) == 0u &&
          s.proof == 0u);
    CHECK(od_store_inventory_app_cached_snapshot(binding(OD_STORE_NORDIC_CARRIER_ID), &s) == 0u &&
          s.proof == 0u);
    od_store_nordic_step_window(false);
    CHECK(rail_rises == 1u && od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    u5_mem[0] ^= 0xFFu;

    CASE("a carrier that does not answer is skipped, once per step; the module keeps playing");
    reboot();
    u5_present = false;
    CHECK(fire(1u) == M0 && rail_rises == 1u);
    CHECK(fire(1u) == M1 && fire(1u) == M0);
    u5_present = true;
    CHECK(fire(1u) == M1 && fire(1u) == U0 && isolated());

    CASE("legacy mode never qualifies U5");
    setup();
    {
        const od_slideshow_preference_t legacy = { .mode = OD_SLIDESHOW_MODE_LEGACY };
        CHECK(od_slideshow_sources_set(&legacy) == 0u);
    }
    reboot();
    CHECK(fire(4u) == -1 && legacy_arms != 0u);
    CHECK(rail_rises == 0u && u5_commands == 0u);
}

bool od_store_initialize_authorized(const od_cmd_ctx_t *ctx)
{
    (void)ctx;
    return true;
}

/* Owner-confirmed initialization through shared od_store_initialize(), without SCRUB. */
static uint64_t initialize(uint8_t id)
{
    od_store_inventory_snapshot_t s;
    uint64_t fresh = 0u;
    bool uncertain;

    if (snap(id, &s) != 0u || (s.flags & OD_STORE_FLAG_INITIALIZE) == 0u ||
        od_store_initialize(NULL, binding(id), s.proof, true, true, false, true, true, &fresh,
                            &uncertain) != 0u) {
        return 0u;
    }
    return fresh;
}

static void initialized_carrier(void)
{
    od_store_inventory_snapshot_t s;
    uint64_t fresh;
    unsigned cmds;

    CASE("an initialized U5 is cached for navigation with its new incarnation, and empty");
    setup();
    memset(u5_mem, 0xFF, sizeof u5_mem);
    reboot();
    fresh = initialize(OD_STORE_NORDIC_CARRIER_ID);
    CHECK(fresh != 0u);
    cmds = u5_commands;
    CHECK(od_store_inventory_app_cached_snapshot(binding(OD_STORE_NORDIC_CARRIER_ID), &s) == 0u &&
          s.state == OD_STORE_STATE_AVAILABLE && s.proof == fresh &&
          od_slideshow_app_incarnation(binding(OD_STORE_NORDIC_CARRIER_ID), fresh) != 0u);
    CHECK(u5_commands == cmds);

    CASE("the slideshow skips the empty U5 and keeps playing the module");
    CHECK(fire(1u) == M0 && fire(1u) == M1 && fire(1u) == M0 && isolated());
}

static void module_remount(void)
{
    const uint8_t module = OD_STORE_NORDIC_MODULE_ID;
    const uint8_t carrier = OD_STORE_NORDIC_CARRIER_ID;
    od_store_inventory_snapshot_t s;

    CASE("module rediscovery preserves the carrier cursor and PREV history");
    setup();
    module_unmount();
    memset(mod_mem, 0xFF, sizeof mod_mem);
    CHECK(!module_mount(IDENTITY, FRAME));
    CHECK(fire(1u) == U0 && fire(1u) == U1);
    mod_fail_prefix_after_mark = true;
    CHECK(initialize(module) == 0u);
    mod_fail_prefix_after_mark = false;
    CHECK(snap(module, &s) == 0u && s.state == OD_STORE_STATE_AVAILABLE);
    CHECK(od_slideshow_app_incarnation(binding(module), s.proof) != 0u);
    CHECK(cursor_is(carrier, 1u) && fire(2u) == U0 && isolated());
}

static void contention(void)
{
    CASE("SPI_RAW open: the step queues nothing and navigation is unchanged");
    setup();
    CHECK(fire(1u) == M0);
    raw_open = true;
    CHECK(fire(1u) == -1 && cursor_is(OD_STORE_NORDIC_MODULE_ID, 0u));
    raw_open = false;
    CHECK(fire(1u) == M1);

    CASE("a transfer owning the panel: nothing queued, navigation unchanged");
    xfer_busy = true;
    CHECK(fire(1u) == -1 && cursor_is(OD_STORE_NORDIC_MODULE_ID, 1u));
    xfer_busy = false;

    CASE("a legacy upload in progress: the step queues nothing and navigation is unchanged");
    od_flash_store_wake();
    CHECK(od_imgstore_begin(5u, 296u, 152u, 1u, 1u, FRAME) && od_store_storing());
    CHECK(fire(1u) == -1 && cursor_is(OD_STORE_NORDIC_MODULE_ID, 1u));
    od_imgstore_abort();
    od_flash_store_sleep();
    CHECK(fire(1u) == U0 && isolated());

    CASE("a carrier session held elsewhere: the step stops with navigation unchanged");
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    CHECK(fire(1u) == -1 && cursor_is(OD_STORE_NORDIC_CARRIER_ID, 0u));
    CHECK(od_carrier_nor_close());
    CHECK(fire(1u) == U1 && isolated());

    CASE("a queued legacy draw holds the step");
    CHECK(od_display_from_slot_arm(0u));
    od_action_trigger(OD_TRIG_HOST, 1u);
    od_action_nordic_service();
    CHECK(!od_store_display_pending() && legacy_pending);
    loop_pass();
    CHECK(!legacy_pending && od_store_display_pending());
    CHECK(od_store_display_service() && drawn[0] == M0);
}

static void retained_navigation(void)
{
    od_store_inventory_snapshot_t m, c;
    uint64_t pm, pc;

    CASE("a config write with the same layout and carrier pins keeps both proofs and the cursor");
    setup();
    CHECK(fire(1u) == M0 && fire(1u) == M1 && fire(1u) == U0);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    pm = m.proof;
    pc = c.proof;
    CHECK(od_store_nordic_keep(IDENTITY, FRAME));
    table(0u);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.proof == pm);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.proof == pc);
    CHECK(fire(1u) == U1 && fire(1u) == M0);

    CASE("a remount, as at boot, keeps neither proof");
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.proof != pc);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.proof != pm);

    CASE("a changed layout keeps nothing");
    CHECK(!od_store_nordic_keep(IDENTITY + 1u, FRAME));
    CHECK(!od_store_nordic_keep(IDENTITY, FRAME + 1u));

    CASE("keep refuses while a write lease, an open session or a legacy upload holds a store");
    {
        od_store_write_lease_t lease;

        CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
        CHECK(od_store_write_app_acquire(binding(OD_STORE_NORDIC_MODULE_ID), m.proof, &lease) ==
              0u && !od_store_storing());
        CHECK(!od_store_nordic_keep(IDENTITY, FRAME));
        od_store_write_app_release(true, false);
        CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
        CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), m.proof) == 0u);
        CHECK(!od_store_nordic_keep(IDENTITY, FRAME));
        CHECK(od_store_inventory_app_close() == 0u);
        od_flash_store_wake();
        CHECK(od_imgstore_begin(5u, 296u, 152u, 1u, 1u, FRAME) && od_store_storing());
        CHECK(!od_store_nordic_keep(IDENTITY, FRAME));
        od_imgstore_abort();
        od_flash_store_sleep();
        CHECK(od_store_nordic_keep(IDENTITY, FRAME));
    }

    CASE("a config whose board no longer declares the carrier retires it, not the module");
    setup();
    CHECK(fire(1u) == M0);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    pm = m.proof;
    declare_en04(false);
    cfg.display_count = 1u;
    CHECK(od_store_nordic_keep(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.proof == pm);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_ABSENT);

    CASE("cursor, history and round survive an aborted U5 session and its rail cycle");
    setup();
    CHECK(fire(1u) == M0 && fire(1u) == M1 && fire(1u) == U0);
    od_carrier_nor_request_abort();
    od_carrier_nor_service();
    now_us += 5000000u;
    CHECK(fire(1u) == U1 && fire(2u) == U0);

    CASE("an erase of U5 slot 1 forgets only its entries");
    setup();
    CHECK(fire(1u) == M0 && fire(1u) == M1 && fire(1u) == U0);
    od_slideshow_invalidate_qualified(OD_STORE_NORDIC_CARRIER_ID, 0u, 1u, false);
    CHECK(cursor_is(OD_STORE_NORDIC_CARRIER_ID, 0u));
    CHECK(fire(2u) == M1);
}

static void failed_refresh(void)
{
    od_store_display_identity_t glass;

    CASE("a panel failure commits the cursor, leaves the glass unknown and makes no retry");
    setup();
    CHECK(fire(1u) == M0);
    draw_fails = true;
    CHECK(fire(1u) == -1 && draws != 0u);
    draw_fails = false;
    CHECK(cursor_is(OD_STORE_NORDIC_MODULE_ID, 1u) && !od_store_display_glass(&glass));
    CHECK(!od_store_display_pending() && !od_action_busy());
    CHECK(fire(1u) == U0);

    CASE("a U5 payload changed behind its header fails prepare: nothing drawn, cursor moves on");
    {
        const od_imgstore_info_t g = u5_geometry();
        const uint32_t at = od_imgstore_slot_address(&g, 1u) + 256u + 100u;
        const unsigned before = draws;

        u5_mem[at] ^= 0x01u;
        CHECK(fire(1u) == -1 && draws == before);
        CHECK(cursor_is(OD_STORE_NORDIC_CARRIER_ID, 1u));
        u5_mem[at] ^= 0x01u;
        CHECK(fire(1u) == M0);
    }

    CASE("a draw dropped for a transfer still completes the request");
    od_action_trigger(OD_TRIG_HOST, 1u);
    od_action_nordic_service();
    CHECK(od_store_display_pending());
    od_store_display_drop();
    CHECK(!od_action_busy());
    CHECK(fire(1u) == U0);
}

static void timers_and_buttons(void)
{
    uint32_t start;
    unsigned before;

    CASE("TIMER steps once per period, and restarts from each completed draw");
    setup();
    table(1u);
    start = od_hal_uptime_ms();
    before = refreshes;
    CHECK(od_action_nordic_idle_ms(1000u) == 1000u);
    now_us += 59000000u;
    CHECK(od_action_nordic_idle_ms(5000u) <= 1000u);
    loop_pass();
    CHECK(refreshes == before);
    now_us = (uint64_t)(start + 60000u) * 1000u;
    CHECK(od_action_nordic_idle_ms(5000u) == 1u);
    loop_pass();
    CHECK(refreshes == before + 1u && drawn[0] == M0);
    CHECK(od_action_nordic_idle_ms(120000u) > 50000u);
    now_us += 60000000u;
    loop_pass();
    CHECK(refreshes == before + 2u && drawn[0] == M1);

    CASE("a TIMER step SPI_RAW refuses draws nothing; the period restarts once");
    raw_open = true;
    now_us += 60000000u;
    loop_pass();
    loop_pass();
    CHECK(refreshes == before + 2u && od_action_nordic_idle_ms(120000u) > 50000u);
    raw_open = false;
    now_us += 60000000u;
    loop_pass();
    CHECK(refreshes == before + 3u && drawn[0] == U0);

    CASE("a press edge fires the entry whose pin mask contains the button, only that one");
    setup();
    before = refreshes;
    od_action_trigger(OD_TRIG_BUTTON_PRESS, 1u << 2);
    loop_pass();
    CHECK(refreshes == before + 1u && drawn[0] == M0);
    od_action_trigger(OD_TRIG_BUTTON_PRESS, 1u << 1);
    loop_pass();
    CHECK(refreshes == before + 1u);

    CASE("a reload at boot raises BOOT, which runs its entry; none while quick restarts are "
         "counted, and none after a picture drawn in that time");
    index_current = false;
    od_action_nordic_reload(true);
    CHECK(index_builds != 0u);
    loop_pass();
    CHECK(refreshes == before + 2u && drawn[0] == M1);
    restarts_counted = true;
    od_action_nordic_reload(true);
    loop_pass();
    CHECK(refreshes == before + 2u);
    restarts_counted = false;
    loop_pass();
    CHECK(refreshes == before + 3u);
    loop_pass();
    CHECK(refreshes == before + 3u);
    restarts_counted = true;
    od_action_nordic_reload(true);
    od_action_nordic_picture_drawn();
    restarts_counted = false;
    loop_pass();
    CHECK(refreshes == before + 3u);
    restarts_counted = true;
    od_action_nordic_reload(true);
    xfer_busy = legacy_pending = true;   /* an upload, while the count ends */
    restarts_counted = false;
    od_action_nordic_service();
    od_action_nordic_picture_drawn();
    xfer_busy = legacy_pending = false;
    loop_pass();
    CHECK(refreshes == before + 3u);

    CASE("a button press that waits when the count ends runs, and BOOT not before its picture");
    restarts_counted = true;
    od_action_nordic_reload(true);
    od_action_trigger(OD_TRIG_HOST, 4u);
    restarts_counted = false;
    od_action_nordic_service();
    CHECK(legacy_pending);
    od_action_nordic_service();
    od_action_nordic_picture_drawn();
    loop_pass();
    CHECK(refreshes == before + 3u);

    CASE("settings loaded while restarts are counted end the wait of BOOT; none in claim mode");
    restarts_counted = true;
    od_action_nordic_reload(true);
    od_action_nordic_reload(false);
    restarts_counted = false;
    loop_pass();
    CHECK(refreshes == before + 3u);
    claim_active = true;
    od_action_nordic_reload(true);
    loop_pass();
    CHECK(refreshes == before + 3u);
    od_action_set_claim_mode(true, od_hal_uptime_ms());
    od_action_trigger(OD_TRIG_HOST, 1u);
    CHECK(!od_action_busy());
    od_action_set_claim_mode(false, od_hal_uptime_ms());
    claim_active = false;
}

static void temperature(void)
{
    unsigned flashes, reads;

    CASE("each temperature poll samples the die; entering the window fires once");
    setup();
    die_c = 21.0f;
    table_with(0u, true);
    reads = die_reads;
    now_us += 3000000u;
    loop_pass();
    CHECK(die_reads > reads);
    flashes = led_flashes;
    die_c = 35.0f;
    now_us += 3000000u;
    loop_pass();
    CHECK(led_flashes == flashes + 1u);
    now_us += 3000000u;
    loop_pass();
    CHECK(led_flashes == flashes + 1u);

    CASE("an implausible die reading is no reading");
    die_c = -999.0f;
    CHECK(od_action_app_temperature_c() == INT8_MIN);
    die_c = 200.0f;
    CHECK(od_action_app_temperature_c() == INT8_MIN);
    die_c = -12.0f;
    CHECK(od_action_app_temperature_c() == -12);
    die_c = 21.0f;
    table(0u);
}

static void ble_interaction(void)
{
    od_slideshow_preference_t p = { .mode = OD_SLIDESHOW_MODE_ORDERED, .count = 2u,
                                    .ids = { OD_STORE_NORDIC_CARRIER_ID,
                                             OD_STORE_NORDIC_MODULE_ID } };

    CASE("a BLE disconnect between U5 reads preserves the draw and its glass identity");
    setup();
    order(OD_STORE_NORDIC_CARRIER_ID, 0u, 1u);
    disconnect_on_read = true;
    CHECK(fire(1u) == U0);
    CHECK(pipe_closes == 1u);
    od_store_display_identity_t glass;
    CHECK(od_store_display_glass(&glass) && glass.ref.store_id == OD_STORE_NORDIC_CARRIER_ID &&
          glass.ref.slot == 0u && glass.digest == od_imgstore_crc32(0u, drawn, FRAME));
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && isolated());

    CASE("a FIRE held while a draw is queued runs after it");
    setup();
    od_action_trigger(OD_TRIG_HOST, 1u);
    od_action_nordic_service();
    od_action_trigger(OD_TRIG_HOST, 1u);
    CHECK(od_action_busy() && od_slideshow_sources_app_busy());
    loop_pass();
    CHECK(drawn[0] == M0);
    loop_pass();
    CHECK(drawn[0] == M1 && !od_action_busy());

    CASE("re-setting an identical preference keeps navigation");
    order(OD_STORE_NORDIC_MODULE_ID, OD_STORE_NORDIC_CARRIER_ID, 2u);
    CHECK(cursor_is(OD_STORE_NORDIC_MODULE_ID, 1u));
    CHECK(fire(1u) == U0);

    CASE("a changed preference keeps the cursor on a store still listed");
    CHECK(od_slideshow_sources_set(&p) == 0u);
    CHECK(cursor_is(OD_STORE_NORDIC_CARRIER_ID, 0u));
    CHECK(fire(1u) == U1 && fire(1u) == M0);

    CASE("a config reload discards a held event");
    od_action_trigger(OD_TRIG_HOST, 1u);
    table(0u);
    CHECK(!od_action_busy());
    CHECK(fire(1u) == M1);

    CASE("the runner waits while a written config is not yet reloaded");
    index_current = false;
    CHECK(fire(1u) == -1);
    CHECK(od_action_nordic_idle_ms(1000u) == 1000u);
    od_action_nordic_reload(false);
    CHECK(fire(1u) == U0 && isolated());
}

int main(void)
{
    next_and_prev_cross_stores();
    shuffle_covers_both_stores();
    priming();
    initialized_carrier();
    module_remount();
    contention();
    retained_navigation();
    failed_refresh();
    timers_and_buttons();
    temperature();
    ble_interaction();
    return OD_CHECK_REPORT("nordic_slideshow");
}
