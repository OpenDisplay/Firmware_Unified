/* claim_mode_test.c -- od_security_boot(), the boot history (claim gesture and the five-cycle
 * factory reset), the claim-mode session and the factory reset (pin machine, R1-R8, a power cut
 * at every storage mutation), over the real od_sec2, od_cfg_policy and od_config_store.
 *
 * The device is simulated boot by boot: storage (secrets + config record) and the retained 16 B
 * persist as the reset cause says they would; everything in RAM is forgotten. Time is uptime. */
#include "od_advert.h"
#include "od_cfg_policy.h"
#include "od_claim_app.h"
#include "od_claim_mode.h"
#include "od_config.h"
#include "od_config_store.h"
#include "od_config_tlv.h"
#include "od_factory_reset.h"
#include "od_hal_crypto.h"
#include "od_hal_nvs.h"
#include "od_hal_radio.h"
#include "od_hal_reset.h"
#include "od_hal_secret.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_sec2_wire.h"
#include "od_txq.h"
#if OD_STORE_FACTORY_RESET
#include "od_store_reset.h"
enum { LEGACY, EXCLUDED, MISSING, FOREIGN, EXTRA, STORE_COUNT };
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if OD_STORE_SLIDESHOW
#include "od_slideshow_sources.h"
#include "od_store_inventory_app.h"
#endif

static unsigned g_checks, g_failures;
static const char *g_case = "";
#define CHECK(cond)                                                                          \
    do {                                                                                     \
        ++g_checks;                                                                          \
        if (!(cond)) {                                                                       \
            ++g_failures;                                                                    \
            printf("FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, g_case, #cond);               \
        }                                                                                    \
    } while (0)
#define CASE(name) (g_case = (name))

/* ---------------------------------------------------------------- persistent storage --- */

struct secret { bool present; uint16_t len; uint8_t data[32]; };
struct storage {
    struct secret sec[4];
    bool          rec_present;
    uint32_t      rec_len;
    uint8_t       rec[OD_CONFIG_STORE_MAX_RECORD];
    bool          images;
    bool          bonds;
#if OD_STORE_SLIDESHOW
    uint32_t      slideshow_len;
    uint8_t       slideshow[64];
#endif
#if OD_STORE_FACTORY_RESET
    uint32_t      evidence_len;
    uint8_t       evidence[OD_STORE_RECORD_BYTES];
    uint8_t       store_bytes[STORE_COUNT][4];
#endif
};
static struct storage g_st;
#if OD_STORE_SLIDESHOW
static bool g_slideshow_erase_fails;
#endif
#if OD_STORE_FACTORY_RESET
static bool g_check_store_report;
static void require_finished_store_report(void);
#endif

/* Power-cut injection: the mutation numbered g_cut_at (0-based) does not happen, and nothing
 * after it does either (the power is gone); g_cut_snap is the storage the next boot finds. */
static int g_mut;
static int g_cut_at = -1;
static bool g_dead;
static struct storage g_cut_snap;
static int g_erase_fail_key;       /* OS2K erases that fail */
static unsigned g_erase_fail_buttons;
static unsigned g_image_failures, g_config_failures, g_config_write_failures;
static unsigned g_image_calls, g_config_erase_calls, g_warning_draws;
static int g_marker_writes_before_fail = -1;
static unsigned g_os2s_writes;
static unsigned g_os2b_writes;     /* OS2B writes and erases */

static bool mutate(void)
{
    if (g_dead) {
        return false;
    }
    if (g_mut++ == g_cut_at) {
        g_cut_snap = g_st;
        g_dead = true;
        return false;
    }
    return true;
}

#if OD_STORE_SLIDESHOW
int od_hal_nvs_slideshow_read(void *record, uint32_t len)
{
    if (g_st.slideshow_len == 0u) {
        return OD_HAL_NVS_ENOENT;
    }
    if (g_st.slideshow_len != len) {
        return OD_HAL_NVS_E2BIG;
    }
    memcpy(record, g_st.slideshow, len);
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_slideshow_write(const void *record, uint32_t len)
{
    if (!mutate() || len > sizeof g_st.slideshow) {
        return OD_HAL_NVS_EIO;
    }
    memcpy(g_st.slideshow, record, len);
    g_st.slideshow_len = len;
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_slideshow_erase(void)
{
#if OD_STORE_FACTORY_RESET
    if (g_check_store_report && !g_dead && g_st.slideshow_len != 0u) {
        require_finished_store_report();
        CHECK(!g_st.sec[OD_HAL_SECRET_KEY].present && g_st.rec_present);
    }
#endif
    if (g_slideshow_erase_fails || !mutate()) {
        return OD_HAL_NVS_EIO;
    }
    g_st.slideshow_len = 0u;
    return OD_HAL_NVS_OK;
}

#if !OD_STORE_FACTORY_RESET
void od_store_inventory_invalidate_bindings(void) {}
#endif

void od_slideshow_sources_app_changed(const od_slideshow_preference_t *previous,
                                      const od_slideshow_preference_t *next)
{
    (void)previous;
    (void)next;
}
#endif

bool od_hal_secret_read(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
    if (!g_st.sec[id].present || g_st.sec[id].len != len) { return false; }
    memcpy(buf, g_st.sec[id].data, len);
    return true;
}
bool od_hal_secret_write(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
    if (!mutate()) { return false; }
    if (id == OD_HAL_SECRET_MARKER && g_marker_writes_before_fail >= 0 &&
        g_marker_writes_before_fail-- == 0) { return false; }
    memcpy(g_st.sec[id].data, buf, len);
    g_st.sec[id].len = len;
    g_st.sec[id].present = true;
    if (id == OD_HAL_SECRET_STATE) { ++g_os2s_writes; }
    if (id == OD_HAL_SECRET_BUTTONS) { ++g_os2b_writes; }
    return true;
}
bool od_hal_secret_erase(enum od_hal_secret_id id)
{
#if OD_STORE_FACTORY_RESET
    if (id == OD_HAL_SECRET_KEY) require_finished_store_report();
#endif
    if (id == OD_HAL_SECRET_KEY && g_erase_fail_key > 0) {
        --g_erase_fail_key;
        return false;
    }
    if (id == OD_HAL_SECRET_BUTTONS && g_erase_fail_buttons != 0u) {
        --g_erase_fail_buttons;
        return false;
    }
    if (!mutate()) { return false; }
    if (id == OD_HAL_SECRET_BUTTONS && g_st.sec[id].present) { ++g_os2b_writes; }
    memset(&g_st.sec[id], 0, sizeof g_st.sec[id]);
    return true;
}

int od_hal_nvs_init(void) { return OD_HAL_NVS_OK; }
int od_hal_nvs_size(uint32_t *len)
{
    if (!g_st.rec_present) { return OD_HAL_NVS_ENOENT; }
    *len = g_st.rec_len;
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_read(uint32_t off, void *buf, uint32_t len)
{
    if (!g_st.rec_present) { return OD_HAL_NVS_ENOENT; }
    if (off + len > g_st.rec_len) { return OD_HAL_NVS_E2BIG; }
    memcpy(buf, g_st.rec + off, len);
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_write(const void *rec, uint32_t len)
{
#if OD_STORE_FACTORY_RESET
    require_finished_store_report();
#endif
    if (!mutate()) { return OD_HAL_NVS_EIO; }
    if (g_config_write_failures != 0u) {
        --g_config_write_failures;
        return OD_HAL_NVS_EIO;
    }
    memcpy(g_st.rec, rec, len);
    g_st.rec_len = len;
    g_st.rec_present = true;
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_erase(void)
{
#if OD_STORE_FACTORY_RESET
    require_finished_store_report();
#endif
    if (!mutate()) { return OD_HAL_NVS_EIO; }
    ++g_config_erase_calls;
    if (g_config_failures != 0u) {
        --g_config_failures;
        return OD_HAL_NVS_EIO;
    }
    g_st.rec_present = false;
    g_st.rec_len = 0u;
    return OD_HAL_NVS_OK;
}

/* ------------------------------------------------------------ crypto (inert, keyed) --- */

enum od_hal_crypto_status od_hal_crypto_key_set(od_hal_crypto_slot_t s, const uint8_t k[16])
{ (void)s; (void)k; return OD_HAL_CRYPTO_OK; }
void od_hal_crypto_key_clear(od_hal_crypto_slot_t s) { (void)s; }
enum od_hal_crypto_status od_hal_crypto_ccm_encrypt(od_hal_crypto_slot_t s, const uint8_t *n,
        uint8_t nl, const uint8_t *a, uint8_t al, const uint8_t *p, uint16_t pl, uint8_t *c,
        uint16_t cc, uint16_t *cl)
{ (void)s; (void)n; (void)nl; (void)a; (void)al; (void)p; (void)pl; (void)c; (void)cc; (void)cl;
  return OD_HAL_CRYPTO_ERROR; }
enum od_hal_crypto_status od_hal_crypto_ccm_decrypt(od_hal_crypto_slot_t s, const uint8_t *n,
        uint8_t nl, const uint8_t *a, uint8_t al, const uint8_t *c, uint16_t cl, uint8_t *p,
        uint16_t pc, uint16_t *pl)
{ (void)s; (void)n; (void)nl; (void)a; (void)al; (void)c; (void)cl; (void)p; (void)pc; (void)pl;
  return OD_HAL_CRYPTO_ERROR; }
/* Not CMAC: a keyed mix, enough for "equal input, equal digest" and the KDF's plumbing. */
enum od_hal_crypto_status od_hal_crypto_cmac(const uint8_t key[16], const uint8_t *m, uint32_t n,
                                             uint8_t out[16])
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < 16u; ++i) { h = (h ^ key[i]) * 16777619u; }
    for (uint32_t i = 0; i < n; ++i) { h = (h ^ m[i]) * 16777619u; }
    for (uint32_t i = 0; i < 16u; ++i) { h = (h ^ i) * 16777619u; out[i] = (uint8_t)(h >> 24); }
    return OD_HAL_CRYPTO_OK;
}
enum od_hal_crypto_status od_hal_crypto_aes_ecb(const uint8_t k[16], const uint8_t in[16],
                                                uint8_t out[16])
{ return od_hal_crypto_cmac(k, in, 16u, out); }
enum od_hal_crypto_status od_hal_crypto_random(uint8_t *b, uint16_t n)
{ for (uint16_t i = 0; i < n; ++i) { b[i] = (uint8_t)(rand() & 0xFF); } return OD_HAL_CRYPTO_OK; }
enum od_hal_crypto_status od_hal_crypto_ecdh_keygen(uint8_t pub[64])
{ (void)pub; return OD_HAL_CRYPTO_ERROR; }
enum od_hal_crypto_status od_hal_crypto_ecdh_agree(const uint8_t peer[64], uint8_t z[32])
{ (void)peer; (void)z; return OD_HAL_CRYPTO_ERROR; }
void od_hal_crypto_ecdh_discard(void) { }

od_radio_result_t od_hal_radio_send(od_origin_t o, uint32_t t, const uint8_t *f, uint16_t n)
{ (void)o; (void)t; (void)f; (void)n; return OD_RADIO_SENT; }
bool od_hal_radio_tag_is_live(od_origin_t o, uint32_t t) { (void)o; (void)t; return true; }
void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{ (void)rp; (void)len; (void)why; }

/* ------------------------------------------------------------------ the target hooks --- */

static uint32_t g_now;               /* uptime, ms */
static uint32_t g_cause;
static uint8_t  g_retained[16];
static unsigned g_reboots;
static unsigned g_draws[4];
static uint32_t g_last_code;
static unsigned g_signals[16];
static uint8_t  g_last_count_arg;
static struct SecurityConfig g_parsed;
static bool g_parsed_present;

/* reset pin: a scripted trace, one value per 10 ms sample */
static const uint8_t *g_pin_trace;
static uint32_t g_pin_n, g_pin_i;

/* the config's buttons, their levels, and what the hold asks the target */
static struct od_hold_button g_btn[10];
static uint8_t g_btn_n;
static bool g_btn_level_set[256];
static uint8_t g_btn_level[256];
static uint32_t g_link;
static bool g_stack_closed;
static bool g_waiting;
static unsigned g_wait_pin_reads;
static bool g_blank;
static bool g_retained_fail;

uint32_t od_sec2_app_now_ms(void) { return g_now; }
void od_sec2_app_uid(uint8_t uid[8]) { memset(uid, 0x42, 8u); }
uint8_t od_sec2_app_dflags(void) { return 0u; }
const struct SecurityConfig *od_sec2_app_security(void) { return g_parsed_present ? &g_parsed : NULL; }
bool od_sec2_app_display_busy(void) { return false; }

uint32_t od_hal_reset_cause(void) { return g_cause; }
bool od_hal_retained_read(uint8_t b[16]) { memcpy(b, g_retained, 16u); return true; }
bool od_hal_retained_write(const uint8_t b[16])
{
    if (g_retained_fail) { return false; }
    memcpy(g_retained, b, 16u);
    return true;
}
void od_hal_retained_clear(void) { memset(g_retained, 0, 16u); }
void od_hal_reset_reboot(void) { ++g_reboots; }

bool od_claim_app_draw(enum od_setup_screen kind, uint32_t code)
{
    CHECK(!g_waiting);
    if (kind == OD_SETUP_SCREEN_RESET && code != 0u) {
        CHECK(g_st.rec_present);
        ++g_warning_draws;
        if (!mutate()) { return false; }
    }
    ++g_draws[kind];
    g_last_code = code;
    return true;
}
void od_claim_app_signal(enum od_claim_signal sig, uint8_t arg)
{
    if (g_dead) { return; }
    ++g_signals[sig];
    if (sig == OD_CLAIM_SIG_PATTERN_COUNT) { g_last_count_arg = arg; }
}
bool od_claim_app_pin_input(uint8_t pin, bool up, bool down) { (void)pin; (void)up; (void)down; return true; }
uint8_t od_claim_app_buttons(struct od_hold_button *out, uint8_t cap)
{
    uint8_t i;

    CHECK(!g_waiting);
    for (i = 0u; i < g_btn_n && i < cap; ++i) { out[i] = g_btn[i]; }
    return i;
}
bool od_claim_app_hold_blank(void) { CHECK(!g_waiting); return g_blank; }
uint32_t od_claim_app_link_id(bool verify)
{
    CHECK(!g_waiting);
    return verify && g_stack_closed ? 0u : g_link;
}
int od_claim_app_pin_read(uint8_t pin)
{
    if (g_waiting) { ++g_wait_pin_reads; }
    if (g_btn_level_set[pin]) { return g_btn_level[pin]; }
    if (g_pin_trace == NULL) { return 1; }
    return g_pin_i < g_pin_n ? g_pin_trace[g_pin_i++] : g_pin_trace[g_pin_n - 1u];
}
void od_claim_app_wait_ms(uint32_t ms) { g_now += ms; }
bool od_claim_app_erase_images(void)
{
    if (!mutate()) { return false; }
    ++g_image_calls;
    if (!g_st.images) { return true; }
    CHECK(g_st.rec_present);
    if (g_image_failures != 0u) {
        --g_image_failures;
        return false;
    }
    g_st.images = false;
    return true;
}
bool od_claim_app_erase_bonds(void)
{
    if (g_st.bonds && !mutate()) { return false; }
    g_st.bonds = false;
    return true;
}
bool od_claim_app_scrub_extras(void) { return true; }
static unsigned g_purges;
static bool g_purge_fails;
bool od_claim_app_storage_purge(void) { ++g_purges; return !g_purge_fails; }
static uint8_t s_ws[OD_CONFIG_STORE_MAX_RECORD];
uint8_t *od_claim_app_workspace(uint32_t *cap) { *cap = sizeof s_ws; return s_ws; }
bool od_claim_app_workspace_busy(void) { return false; }

static bool find27(void *ctx, uint8_t id, od_span_t body)
{
    (void)ctx;
    if (id == 0x27u && body.n >= sizeof g_parsed) {
        memcpy(&g_parsed, body.p, sizeof g_parsed);
        g_parsed_present = true;
    }
    return true;
}
void od_claim_app_config_changed(void)
{
    uint8_t b[OD_CONFIG_MAX_SIZE];
    uint32_t n = sizeof b;

    g_parsed_present = false;
    if (od_config_store_load(b, &n) == OD_CONFIG_STORE_OK) {
        (void)od_config_tlv_walk(od_span_make(b, n), find27, NULL, NULL, NULL);
    }
}

/* ------------------------------------------------------------------------ the device --- */

static struct od_security_boot_report g_rep;

/* One boot with `cause`; the retained RAM survives every reset that keeps the supply. */
static void boot(uint32_t cause)
{
    g_now = 5u;
    g_cause = cause;
    if ((cause & (OD_HAL_RESET_POWER_ON | OD_HAL_RESET_POWER_ON_OR_BROWNOUT |
                  OD_HAL_RESET_BROWNOUT)) != 0u) {
        memset(g_retained, 0xA5, sizeof g_retained);   /* garbage after power loss */
    }
    memset(g_draws, 0, sizeof g_draws);
    memset(g_signals, 0, sizeof g_signals);
    g_reboots = 0u;
    od_claim_mode_test_reset();
    od_claim_app_config_changed();
    od_security_boot(g_parsed_present ? &g_parsed : NULL, g_parsed_present, false, &g_rep);
}

/* Run the loop until `until` ms of uptime, ticking every 50 ms. Stops at a reboot. */
static void run_until(uint32_t until)
{
    while (g_now < until && g_reboots == 0u) {
        g_now += 50u;
        od_claim_mode_tick();
    }
}

static uint8_t short_boots(void)
{
    struct od_sec2_state_rec s;
    return (g_st.sec[1].present && od_sec2_os2s_decode(g_st.sec[1].data, &s)) ? s.short_boots : 0u;
}

static uint8_t os2s_flags(void)
{
    struct od_sec2_state_rec s;
    return (g_st.sec[1].present && od_sec2_os2s_decode(g_st.sec[1].data, &s)) ? s.flags : 0xFFu;
}

static void wipe_device(void)
{
    memset(&g_st, 0, sizeof g_st);
    memset(g_retained, 0, sizeof g_retained);
    g_cut_at = -1;
    g_dead = false;
    g_mut = 0;
#if OD_STORE_SLIDESHOW
    g_slideshow_erase_fails = false;
#endif
    g_erase_fail_key = 0;
    g_erase_fail_buttons = 0u;
    g_image_failures = g_config_failures = g_config_write_failures = 0u;
#if OD_STORE_FACTORY_RESET
    g_check_store_report = false;
#endif
    g_image_calls = g_config_erase_calls = g_warning_draws = 0u;
    g_marker_writes_before_fail = -1;
    memset(g_signals, 0, sizeof g_signals);
    memset(g_draws, 0, sizeof g_draws);
    g_pin_trace = NULL;
    g_btn_n = 0u;
    memset(g_btn_level_set, 0, sizeof g_btn_level_set);
    g_link = false;
    g_stack_closed = false;
    g_wait_pin_reads = 0u;
    g_blank = false;
    g_retained_fail = false;
}

static const uint8_t K1[16] = { 9,8,7,6,5,4,3,2,1,0,1,2,3,4,5,6 };

/* A configured device: config with a WiFi password (optional), 0x27 at rest when claimed. */
static void provision(bool claimed, bool secret, uint8_t pin_flags, uint8_t pin)
{
    uint8_t b[400];
    uint32_t n = 3u;
    uint16_t c;
    static uint8_t ws[OD_CONFIG_STORE_MAX_RECORD];

    memset(b, 0, sizeof b);
    b[2] = 1u;
    b[n++] = 0u; b[n++] = 0x26u; b[n] = 'N'; b[n + 32u] = secret ? 0x77u : 0u; n += 160u;
    b[n++] = 0u; b[n++] = 0x27u;
    if (claimed) {
        b[n] = 1u;
        memcpy(b + n + 1u, K1, 16u);
        b[n + 21u] = OD_SEC27_AT_REST_SEC2;
    }
    b[n + 19u] = pin_flags;
    b[n + 20u] = pin;
    n += 64u;
    c = od_config_tlv_crc16(od_span_make(b, n));
    b[n++] = (uint8_t)c;
    b[n++] = (uint8_t)(c >> 8);
    CHECK(od_config_store_save(ws, sizeof ws, b, n) == OD_CONFIG_STORE_OK);
    if (claimed) {
        struct od_sec2_key_rec k = { OD_SEC2_ORIGIN_LEGACY, 1u, {0} };
        struct od_sec2_state_rec s = { OD_SEC2_OS2S_MIGRATED, 0u, 1u };
        uint8_t r[OD_SEC2_OS2K_LEN], t[OD_SEC2_OS2S_LEN];
        memcpy(k.key, K1, 16u);
        od_sec2_os2k_encode(&k, r);
        od_sec2_os2s_encode(&s, t);
        CHECK(od_hal_secret_write(OD_HAL_SECRET_KEY, r, sizeof r));
        CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, t, sizeof t));
    } else {
        struct od_sec2_state_rec s = { OD_SEC2_OS2S_MIGRATED, 0u, 0u };
        uint8_t t[OD_SEC2_OS2S_LEN];
        od_sec2_os2s_encode(&s, t);
        CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, t, sizeof t));
    }
}

/* One quick power cycle: power on, live `on_ms`, power cut. */
static void cycle(uint32_t on_ms)
{
    boot(OD_HAL_RESET_POWER_ON);
    if (g_reboots == 0u) {
        run_until(on_ms);
    }
}

/* ---------------------------------------------------------------------------- tests --- */

static void test_causes(void)
{
    CASE("counted causes: power-on, the reset pin, nRF's power-on-or-brown-out; nothing else");
    CHECK(od_claim_cause_counted(OD_HAL_RESET_POWER_ON));
    CHECK(od_claim_cause_counted(OD_HAL_RESET_PIN));
    CHECK(od_claim_cause_counted(OD_HAL_RESET_POWER_ON_OR_BROWNOUT));
    CHECK(od_claim_cause_counted(OD_HAL_RESET_POWER_ON | OD_HAL_RESET_PIN));
    CHECK(!od_claim_cause_counted(0u));
    CHECK(!od_claim_cause_counted(OD_HAL_RESET_BROWNOUT));
    CHECK(!od_claim_cause_counted(OD_HAL_RESET_SOFTWARE));
    CHECK(!od_claim_cause_counted(OD_HAL_RESET_WATCHDOG));
    CHECK(!od_claim_cause_counted(OD_HAL_RESET_LOCKUP));
    CHECK(!od_claim_cause_counted(OD_HAL_RESET_SLEEP_WAKE));
    CHECK(!od_claim_cause_counted(OD_HAL_RESET_DEBUG));
    CHECK(!od_claim_cause_counted(OD_HAL_RESET_OTHER));
    CHECK(!od_claim_cause_counted(OD_HAL_RESET_PIN | OD_HAL_RESET_SLEEP_WAKE));
    CHECK(!od_claim_cause_counted(OD_HAL_RESET_POWER_ON | OD_HAL_RESET_WATCHDOG));
}

static void test_history_edges(void)
{
    static const uint32_t uncounted[] = {
        OD_HAL_RESET_BROWNOUT, OD_HAL_RESET_SOFTWARE, OD_HAL_RESET_WATCHDOG, OD_HAL_RESET_LOCKUP,
        OD_HAL_RESET_SLEEP_WAKE, OD_HAL_RESET_DEBUG, OD_HAL_RESET_OTHER };

    CASE("a counted boot arms at 2.0 s, not at 1.95 s, and clears at 10.0 s");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.kind == OD_CLAIM_KIND_NONE);
    run_until(1950u);
    CHECK(short_boots() == 0u);
    run_until(2000u);
    CHECK(short_boots() == 1u);
    CHECK(g_signals[OD_CLAIM_SIG_PATTERN_COUNT] == 1u && g_last_count_arg == 1u);
    run_until(9950u);
    CHECK(short_boots() == 1u);
    run_until(10000u);
    CHECK(short_boots() == 0u);

    CASE("the wait hook still arms at 2 s and clears at 10 s");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    boot(OD_HAL_RESET_POWER_ON);
    while (g_now < 10000u) {
        g_now += 5u;
        od_claim_mode_tick_wait();
        if (g_now == 2000u || g_now == 9950u) {
            CHECK(short_boots() == 1u);
        }
    }
    CHECK(g_draws[OD_SETUP_SCREEN_SETUP] == 0u && g_reboots == 0u);
    CHECK(short_boots() == 0u);

    CASE("wear: two OS2S writes for a boot that lives past 10 s, one if cut in 2-10 s, none < 2 s");
    g_os2s_writes = 0u;
    cycle(20000u);
    CHECK(g_os2s_writes == 2u);
    g_os2s_writes = 0u;
    cycle(5000u);
    CHECK(g_os2s_writes == 1u);
    boot(OD_HAL_RESET_SOFTWARE);    /* clear it again */
    g_os2s_writes = 0u;
    cycle(1900u);
    CHECK(g_os2s_writes == 0u);

    CASE("cut at 1.9 s does not count; cut at 9.9 s counts (unclaimed: GESTURE next)");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    cycle(1900u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.short_boots == 0u && g_rep.kind == OD_CLAIM_KIND_NONE);
    run_until(9900u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.short_boots == 1u && g_rep.kind == OD_CLAIM_KIND_GESTURE);

    for (size_t i = 0; i < sizeof uncounted / sizeof uncounted[0]; ++i) {
        CASE("every uncounted reset clears a pending count and opens nothing");
        wipe_device();
        provision(false, false, 0u, 0xFFu);
        cycle(5000u);
        CHECK(short_boots() == 1u);
        boot(uncounted[i]);
        CHECK(g_rep.kind == OD_CLAIM_KIND_NONE);
        CHECK(short_boots() == 0u);
        run_until(5000u);
        CHECK(short_boots() == 0u);              /* an uncounted boot never arms */
    }

    CASE("a reset-pin reset counts like a power-on");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    boot(OD_HAL_RESET_PIN);
    run_until(3000u);
    boot(OD_HAL_RESET_PIN);
    CHECK(g_rep.kind == OD_CLAIM_KIND_GESTURE);

    CASE("deep sleep / planned reboot inside the window disarm the count");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    boot(OD_HAL_RESET_POWER_ON);
    run_until(3000u);
    CHECK(short_boots() == 1u);
    CHECK(od_claim_mode_before_sleep());
    CHECK(short_boots() == 0u);
    boot(OD_HAL_RESET_POWER_ON);
    run_until(3000u);
    CHECK(od_claim_mode_before_reboot());
    CHECK(short_boots() == 0u);
}

static void test_gesture_claimed(void)
{
    CASE("claimed: the gesture opens nothing and draws nothing, but the count continues");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    cycle(3000u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.state == OD_SEC2_CLAIMED && g_rep.kind == OD_CLAIM_KIND_NONE);
    CHECK(g_rep.pattern == OD_PATTERN_CLAIM);
    CHECK(!od_claim_mode_active());
    CHECK(od_claim_mode_defer_boot_screen());
    run_until(3000u);
    CHECK(short_boots() == 2u);
    CHECK(g_draws[OD_SETUP_SCREEN_SETUP] == 0u);
    run_until(10000u);
    CHECK(!od_claim_mode_defer_boot_screen());
}

static void test_five_cycles(void)
{
    unsigned i;

    CASE("five quick power-cycles factory-reset a CLAIMED device; it comes back FRESH");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    for (i = 0; i < 4u; ++i) {
        cycle(3000u);
        CHECK(g_rep.pattern != OD_PATTERN_FACTORY_RESET);
    }
    CHECK(short_boots() == 4u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.pattern == OD_PATTERN_FACTORY_RESET);
    CHECK(g_reboots == 1u);
    CHECK(g_draws[OD_SETUP_SCREEN_RESET] == 1u);
    CHECK(!g_st.sec[OD_HAL_SECRET_KEY].present && !g_st.sec[OD_HAL_SECRET_MARKER].present);
    CHECK(!g_st.rec_present);
    CHECK((os2s_flags() & OD_SEC2_OS2S_FRESH) != 0u);
    CHECK((os2s_flags() & OD_SEC2_OS2S_PURGE) != 0u);   /* R6 asks the next boot to purge */
    CHECK(short_boots() == 0u);
    g_purges = 0u;
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.state == OD_SEC2_UNCLAIMED && g_rep.kind == OD_CLAIM_KIND_FRESH);
    CHECK(g_purges == 1u && g_rep.purged && (os2s_flags() & OD_SEC2_OS2S_PURGE) == 0u);
    CHECK((os2s_flags() & OD_SEC2_OS2S_FRESH) != 0u);  /* the purge keeps FRESH */
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_purges == 1u && !g_rep.purged);            /* once */

    CASE("a failed purge keeps the flag; the next boot retries");
    {
        struct od_sec2_state_rec st = { (uint8_t)(OD_SEC2_OS2S_MIGRATED | OD_SEC2_OS2S_PURGE), 0u, 2u };
        uint8_t t[OD_SEC2_OS2S_LEN];

        wipe_device();
        provision(false, false, 0u, 0xFFu);
        od_sec2_os2s_encode(&st, t);
        CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, t, sizeof t));
        g_purges = 0u;
        g_purge_fails = true;
        boot(OD_HAL_RESET_SOFTWARE);
        CHECK(g_purges == 1u && !g_rep.purged && (os2s_flags() & OD_SEC2_OS2S_PURGE) != 0u);
        CHECK(g_rep.state == OD_SEC2_UNCLAIMED && g_rep.kind == OD_CLAIM_KIND_NONE);
        g_purge_fails = false;
        boot(OD_HAL_RESET_SOFTWARE);
        CHECK(g_purges == 2u && g_rep.purged && (os2s_flags() & OD_SEC2_OS2S_PURGE) == 0u);
        CHECK((os2s_flags() & OD_SEC2_OS2S_MIGRATED) != 0u);
    }

    CASE("three quick cycles, then a long boot: no reset, the count is gone");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    for (i = 0; i < 3u; ++i) { cycle(3000u); }
    cycle(20000u);
    CHECK(g_rep.pattern != OD_PATTERN_FACTORY_RESET && short_boots() == 0u);
    cycle(3000u);
    CHECK(g_rep.pattern == OD_PATTERN_NONE && g_rep.state == OD_SEC2_CLAIMED);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.pattern == OD_PATTERN_CLAIM && g_st.sec[OD_HAL_SECRET_KEY].present);

    CASE("a brown-out or watchdog in the middle restarts the pattern");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    for (i = 0; i < 3u; ++i) { cycle(3000u); }
    boot(OD_HAL_RESET_BROWNOUT);
    for (i = 0; i < 2u; ++i) { cycle(3000u); }
    CHECK(g_rep.pattern != OD_PATTERN_FACTORY_RESET);
    CHECK(g_st.sec[OD_HAL_SECRET_KEY].present);

    CASE("unclaimed: claim mode does not swallow the count; SETUP waits out the pattern");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    cycle(3000u);
    cycle(3000u);                                 /* k=1: GESTURE, SETUP drawn (k < 2) */
    CHECK(g_rep.kind == OD_CLAIM_KIND_GESTURE && g_draws[OD_SETUP_SCREEN_SETUP] == 1u);
    cycle(3000u);                                 /* k=2: GESTURE, no SETUP before 10 s */
    CHECK(g_rep.kind == OD_CLAIM_KIND_GESTURE && g_draws[OD_SETUP_SCREEN_SETUP] == 0u);
    cycle(3000u);
    CHECK(g_draws[OD_SETUP_SCREEN_SETUP] == 0u);
    boot(OD_HAL_RESET_POWER_ON);                  /* k=4 */
    CHECK(g_rep.pattern == OD_PATTERN_FACTORY_RESET && g_reboots == 1u);

    CASE("k=2 in claim mode, then left on: SETUP is drawn at 10 s");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    cycle(3000u);
    cycle(3000u);
    boot(OD_HAL_RESET_POWER_ON);
    run_until(9950u);
    CHECK(g_draws[OD_SETUP_SCREEN_SETUP] == 0u);
    run_until(10100u);
    CHECK(g_draws[OD_SETUP_SCREEN_SETUP] == 1u);

    CASE("LOCKED (claim evidence, no key): five cycles reset it too");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    memset(&g_st.sec[OD_HAL_SECRET_KEY], 0, sizeof g_st.sec[0]);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.state == OD_SEC2_LOCKED);
    for (i = 0; i < 4u; ++i) { cycle(3000u); }
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.pattern == OD_PATTERN_FACTORY_RESET && g_reboots == 1u);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.state == OD_SEC2_UNCLAIMED && g_rep.kind == OD_CLAIM_KIND_FRESH);
}

static void test_session(void)
{
    struct od_sec2_claim_mode cm;

    CASE("virgin (no OS2S, no config): FRESH, OS2S {FRESH, MIGRATED} written");
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.kind == OD_CLAIM_KIND_FRESH);
    CHECK(os2s_flags() == (OD_SEC2_OS2S_FRESH | OD_SEC2_OS2S_MIGRATED));
    od_claim_mode_status(&cm);
    CHECK(cm.active && cm.fresh && !cm.config_locked && cm.renders_left == 3u && cm.window_s == 600u);
    run_until(100u);
    CHECK(g_draws[OD_SETUP_SCREEN_SETUP] == 1u);

    CASE("a configured, never-claimed 2.x device is not virgin: normal mode");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    memset(&g_st.sec[OD_HAL_SECRET_STATE], 0, sizeof g_st.sec[0]);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.kind == OD_CLAIM_KIND_NONE);

    CASE("three code renders end the session (ATTEMPTS) and clear FRESH (Q15)");
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);
    od_claim_mode_event(OD_SEC2_EV_CODE, 123456u);
    run_until(1000u);
    CHECK(g_draws[OD_SETUP_SCREEN_CODE] == 1u && g_last_code == 123456u);
    od_claim_mode_status(&cm);
    CHECK(cm.config_locked && cm.renders_left == 2u);
    od_claim_mode_event(OD_SEC2_EV_DISCARDED, 1u);
    od_claim_mode_event(OD_SEC2_EV_CODE, 1u);
    od_claim_mode_event(OD_SEC2_EV_DISCARDED, 1u);
    od_claim_mode_event(OD_SEC2_EV_CODE, 2u);
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_NONE);
    od_claim_mode_event(OD_SEC2_EV_DISCARDED, 1u);
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_ATTEMPTS);
    CHECK(od_claim_mode_active());                /* until the reboot: ATTEMPTS_EXHAUSTED answers */
    CHECK((os2s_flags() & OD_SEC2_OS2S_FRESH) == 0u);
    run_until(g_now + 600u);
    CHECK(g_reboots == 1u);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.kind == OD_CLAIM_KIND_NONE && !g_rep.continued);

    CASE("the deadline: TIMEOUT after 600 s; a pending code extends it to its CONFIRM");
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);
    run_until(599000u);
    od_claim_mode_event(OD_SEC2_EV_CODE, 7u);
    run_until(700000u);
    CHECK(g_reboots == 0u);
    run_until(905000u);
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_TIMEOUT && g_reboots == 1u);

    CASE("EXIT before a claim: CANCEL; claimed then disconnect: CLAIMED");
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);
    od_claim_mode_event(OD_SEC2_EV_EXIT, 0u);
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_CANCEL);
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);
    od_claim_mode_event(OD_SEC2_EV_CODE, 7u);
    od_claim_mode_event(OD_SEC2_EV_CLAIMED, 0u);
    CHECK(g_signals[OD_CLAIM_SIG_CM_CLAIMED] == 1u);
    run_until(2000u);
    CHECK(g_draws[OD_SETUP_SCREEN_CODE] == 0u);   /* the claim landed first: no code redraw */
    CHECK(od_claim_mode_active() && od_claim_mode_end_reason() == OD_CLAIM_END_NONE);
    od_claim_mode_event(OD_SEC2_EV_DISCONNECTED, 0u);
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_CLAIMED);

    CASE("claim mode never deep-sleeps");
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(!od_claim_mode_before_sleep());

    CASE("a planned reboot CONTINUEs: renders and restarts carry, the 4th restart ends it");
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);
    od_claim_mode_event(OD_SEC2_EV_CODE, 7u);
    od_claim_mode_event(OD_SEC2_EV_DISCARDED, 1u);
    CHECK(od_claim_mode_before_reboot());
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.continued && g_rep.kind == OD_CLAIM_KIND_FRESH);
    CHECK(od_claim_mode_renders_used() == 1u && od_claim_mode_restarts_used() == 1u);
    od_claim_mode_status(&cm);
    CHECK(cm.config_locked && cm.renders_left == 2u);
    (void)od_claim_mode_before_reboot();
    boot(OD_HAL_RESET_SOFTWARE);
    (void)od_claim_mode_before_reboot();
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.continued && od_claim_mode_restarts_used() == 3u);
    (void)od_claim_mode_before_reboot();
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_RESTART_CAP);
    run_until(1000u);
    CHECK(g_draws[OD_SETUP_SCREEN_SETUP] == 0u && g_reboots == 1u);

    CASE("OS2C after a power loss is garbage: no CONTINUE (FRESH starts a new session)");
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);
    od_claim_mode_event(OD_SEC2_EV_CODE, 7u);
    (void)od_claim_mode_before_reboot();
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(!g_rep.continued && g_rep.kind == OD_CLAIM_KIND_FRESH && od_claim_mode_renders_used() == 0u);

    CASE("a valid OS2C with a non-software cause is not a CONTINUE");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    cycle(3000u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.kind == OD_CLAIM_KIND_GESTURE);
    (void)od_claim_mode_before_reboot();
    g_cause = OD_HAL_RESET_WATCHDOG;
    od_claim_mode_test_reset();
    od_security_boot(NULL, true, false, &g_rep);
    CHECK(!g_rep.continued && g_rep.kind == OD_CLAIM_KIND_NONE);

    CASE("claimed inside claim mode, then a planned reboot: END(CLAIMED), normal boot");
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);
    od_claim_mode_event(OD_SEC2_EV_CLAIMED, 0u);
    CHECK(od_claim_mode_before_reboot());
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_CLAIMED);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(!g_rep.continued && g_rep.kind == OD_CLAIM_KIND_NONE);
}

/* ------------------------------------------------------------------ factory reset --- */

static enum od_fr_pin_verdict pin_run(const uint8_t *trace, uint32_t n)
{
    struct od_fr_pin p;
    enum od_fr_pin_verdict v = OD_FR_PIN_RUNNING;
    uint32_t t = 0u;

    od_fr_pin_init(&p);
    for (uint32_t i = 0; v == OD_FR_PIN_RUNNING; ++i, t += OD_FR_SAMPLE_MS) {
        v = od_fr_pin_step(&p, (i < n ? trace[i] : trace[n - 1u]) != 0u, t);
    }
    return v;
}

static uint8_t g_trace[4000];

static uint32_t held(uint32_t ms)
{
    const uint32_t n = ms / OD_FR_SAMPLE_MS;
    memset(g_trace, 1, n);
    memset(g_trace + n, 0, 20u);
    return n + 20u;
}

static void test_pin(void)
{
    CASE("pin: not asserted at the first read is NORMAL at once");
    g_trace[0] = 0u;
    CHECK(pin_run(g_trace, 1u) == OD_FR_PIN_NORMAL);
    CASE("pin: released at 4.99 s is NORMAL, at 5.00 s COMMIT, at 29.99 s COMMIT");
    CHECK(pin_run(g_trace, held(4990u)) == OD_FR_PIN_NORMAL);
    CHECK(pin_run(g_trace, held(5000u)) == OD_FR_PIN_COMMIT);
    CHECK(pin_run(g_trace, held(29990u)) == OD_FR_PIN_COMMIT);
    CASE("pin: still held at 30 s is STUCK");
    memset(g_trace, 1, 3100u);
    CHECK(pin_run(g_trace, 3100u) == OD_FR_PIN_STUCK);
    CASE("pin: a 40 ms glitch at boot is NORMAL; a 40 ms bounce during the hold is ignored");
    memset(g_trace, 0, 50u);
    memset(g_trace, 1, 4u);
    CHECK(pin_run(g_trace, 50u) == OD_FR_PIN_NORMAL);
    held(6000u);
    memset(g_trace + 200u, 0, 4u);
    CHECK(pin_run(g_trace, 620u) == OD_FR_PIN_COMMIT);
    CASE("pin: a release 50 ms long inside the first 5 s ends the hold (NORMAL)");
    held(6000u);
    memset(g_trace + 200u, 0, 5u);
    CHECK(pin_run(g_trace, 620u) == OD_FR_PIN_NORMAL);

    CASE("the reset pin, held 6 s on a CLAIMED device: factory reset, RESET drawn once");
    wipe_device();
    provision(true, true, OD_SECURITY_FLAG_RESET_PIN_ENABLED, 3u);   /* low = asserted */
    {
        static uint8_t lv[700];
        memset(lv, 0, 600u);
        memset(lv + 600u, 1, 100u);
        g_pin_trace = lv; g_pin_n = 700u; g_pin_i = 0u;
        boot(OD_HAL_RESET_SLEEP_WAKE);          /* a button wake: the user keeps holding */
        g_pin_trace = NULL;
    }
    CHECK(g_reboots == 1u && g_draws[OD_SETUP_SCREEN_RESET] == 1u);
    CHECK(g_signals[OD_CLAIM_SIG_FR_HOLDING] == 1u && g_signals[OD_CLAIM_SIG_FR_RELEASE_NOW] == 1u);
    CHECK(!g_st.sec[OD_HAL_SECRET_KEY].present && !g_st.rec_present);

    CASE("pin disabled in 0x27: never sampled");
    wipe_device();
    provision(true, true, 0u, 3u);
    {
        static const uint8_t low[1] = { 0u };
        g_pin_trace = low; g_pin_n = 1u; g_pin_i = 0u;
        boot(OD_HAL_RESET_POWER_ON);
        CHECK(g_pin_i == 0u && g_reboots == 0u);
        g_pin_trace = NULL;
    }
}

static bool stored_secret_free(void)
{
    return !od_cfg_policy_stored_has_secrets();
}

/* Run boots (software resets) until one returns without a reboot; at most 8. */
static void settle(uint32_t first_cause)
{
    boot(first_cause);
    for (int i = 0; i < 8 && g_reboots != 0u; ++i) {
        boot(OD_HAL_RESET_SOFTWARE);
    }
}

/* 0x27 flags bit 6, NO_RESET_PATTERN (SECURITY_V2 7.10, FACTORY_RESET.md 3.4). */
static void test_reset_pattern_flag(void)
{
    const uint8_t off = (uint8_t)OD_SECURITY_FLAG_NO_RESET_PATTERN;
    unsigned i;

    CASE("pattern off, CLAIMED: five and more quick cycles reset nothing and count nothing");
    wipe_device();
    provision(true, true, off, 0xFFu);
    g_os2s_writes = 0u;
    for (i = 0; i < 6u; ++i) {
        cycle(3000u);
        CHECK(g_rep.pattern == OD_PATTERN_NONE && g_rep.state == OD_SEC2_CLAIMED && g_reboots == 0u);
    }
    CHECK(short_boots() == 0u && g_os2s_writes == 0u);   /* no history: no wear either */
    CHECK(g_st.sec[OD_HAL_SECRET_KEY].present && g_st.rec_present);

    CASE("pattern off, CLAIMED: the reset pin still resets");
    wipe_device();
    provision(true, true, (uint8_t)(off | OD_SECURITY_FLAG_RESET_PIN_ENABLED), 3u);
    {
        static uint8_t lv[700];
        memset(lv, 0, 600u);
        memset(lv + 600u, 1, 100u);
        g_pin_trace = lv; g_pin_n = 700u; g_pin_i = 0u;
        boot(OD_HAL_RESET_POWER_ON);
        g_pin_trace = NULL;
    }
    CHECK(g_reboots == 1u && !g_st.sec[OD_HAL_SECRET_KEY].present && !g_st.rec_present);

    CASE("pattern off, UNCLAIMED: the claim gesture still works; k >= 4 stays claim mode");
    wipe_device();
    provision(false, false, off, 0xFFu);
    cycle(3000u);
    cycle(3000u);
    CHECK(g_rep.kind == OD_CLAIM_KIND_GESTURE);
    for (i = 0; i < 3u; ++i) { cycle(3000u); }
    CHECK(short_boots() >= 4u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.pattern == OD_PATTERN_CLAIM && g_reboots == 0u && g_rep.kind == OD_CLAIM_KIND_GESTURE);
    CHECK(g_st.rec_present);

    CASE("pattern off, LOCKED: the stored flag is ignored, five cycles reset it");
    wipe_device();
    provision(true, true, off, 0xFFu);
    memset(&g_st.sec[OD_HAL_SECRET_KEY], 0, sizeof g_st.sec[0]);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.state == OD_SEC2_LOCKED);
    for (i = 0; i < 4u; ++i) {
        cycle(3000u);
        CHECK(g_reboots == 0u);
    }
    CHECK(short_boots() == 4u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.pattern == OD_PATTERN_FACTORY_RESET && g_reboots == 1u);
    CHECK(!g_st.rec_present && !g_st.sec[OD_HAL_SECRET_MARKER].present);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.state == OD_SEC2_UNCLAIMED && g_rep.kind == OD_CLAIM_KIND_FRESH);

    CASE("pattern on again: a config without bit 6 restores the default");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    for (i = 0; i < 4u; ++i) { cycle(3000u); }
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.pattern == OD_PATTERN_FACTORY_RESET && g_reboots == 1u);
}

#if OD_STORE_SLIDESHOW
static void save_slideshow_preference(void)
{
    const od_slideshow_preference_t ordered = {
        .mode = OD_SLIDESHOW_MODE_ORDERED, .count = 2u, .ids = { 7u, 2u },
    };

    CHECK(od_sec2_boot(&g_parsed) == OD_SEC2_CLAIMED);
    CHECK(od_slideshow_sources_set(&ordered) == 0u);
    CHECK(g_st.slideshow_len != 0u);
}
#endif

static void test_power_cut_everywhere(void)
{
    int cut;
    int total;

    CASE("factory reset by the pattern: how many mutations a clean run takes");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    for (int i = 0; i < 4; ++i) { cycle(3000u); }
#if OD_STORE_SLIDESHOW
    save_slideshow_preference();
#endif
    g_mut = 0;
    boot(OD_HAL_RESET_POWER_ON);
    total = g_mut;
    CHECK(total >= 6);
#if OD_STORE_SLIDESHOW
    CHECK(g_st.slideshow_len == 0u);
#endif

    for (cut = 0; cut <= total; ++cut) {
        struct storage lost;

        CASE("A4: a power cut at every mutation; the marker lost there too");
        wipe_device();
        provision(true, true, 0u, 0xFFu);
        for (int i = 0; i < 4; ++i) { cycle(3000u); }
#if OD_STORE_SLIDESHOW
        save_slideshow_preference();
#endif
        g_mut = 0;
        g_cut_at = cut;
        g_dead = false;
        boot(OD_HAL_RESET_POWER_ON);
        if (!g_dead) {
            continue;
        }
        g_st = g_cut_snap;
        g_cut_at = -1;
        g_dead = false;

        /* (1) the marker lost at the cut: the boot decision must not see an open device with
         * a secret. */
        lost = g_st;
        memset(&g_st.sec[OD_HAL_SECRET_MARKER], 0, sizeof g_st.sec[0]);
        boot(OD_HAL_RESET_SOFTWARE);
        CHECK(g_rep.state != OD_SEC2_UNCLAIMED || stored_secret_free());

        /* (2) the marker kept: the reset finishes, the device comes back FRESH and secret-free. */
        g_st = lost;
        settle(OD_HAL_RESET_POWER_ON);
        CHECK(g_reboots == 0u);
        if (g_st.sec[OD_HAL_SECRET_KEY].present) {
            /* only before R1 landed: no reset began, the device is untouched and claimed */
            CHECK(g_rep.state == OD_SEC2_CLAIMED);
#if OD_STORE_SLIDESHOW
            CHECK(g_st.slideshow_len != 0u);
#endif
        } else {
            CHECK(g_rep.state == OD_SEC2_UNCLAIMED && g_rep.kind == OD_CLAIM_KIND_FRESH);
            CHECK(stored_secret_free());
            CHECK(!g_st.sec[OD_HAL_SECRET_MARKER].present);
#if OD_STORE_SLIDESHOW
            const od_slideshow_preference_t legacy = { .mode = OD_SLIDESHOW_MODE_LEGACY };
            od_slideshow_preference_t current;
            CHECK(g_st.slideshow_len == 0u);
            CHECK(od_slideshow_sources_get(&current) == 0u && current.mode == legacy.mode &&
                  current.count == legacy.count);
#endif
        }
    }

    CASE("R2: the key erase fails twice, then succeeds: two reboots, then done");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    for (int i = 0; i < 4; ++i) { cycle(3000u); }
    g_erase_fail_key = 2;
    settle(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.state == OD_SEC2_UNCLAIMED && g_rep.kind == OD_CLAIM_KIND_FRESH);
    CHECK(!g_st.sec[OD_HAL_SECRET_KEY].present);

    CASE("R2: three key-erase failures: stage 4, LOCKED, no boot loop, secrets already gone");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    for (int i = 0; i < 4; ++i) { cycle(3000u); }
    g_erase_fail_key = 100;
    settle(OD_HAL_RESET_POWER_ON);
    CHECK(g_reboots == 0u && g_rep.reset_locked && g_rep.state == OD_SEC2_LOCKED);
    CHECK(stored_secret_free());
    CHECK(g_signals[OD_CLAIM_SIG_FR_LOCKED] == 1u);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.reset_locked && g_reboots == 0u);
    g_erase_fail_key = 0;

    CASE("R3: the draw counts its attempt first; after two the RESET screen is skipped");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    for (int i = 0; i < 4; ++i) { cycle(3000u); }
    {
        struct od_fr_marker m = { .stage = OD_FR_STAGE_DRAW, .draw_attempts = 2u };
        uint8_t r[OD_FR_OS2R_LEN];
#if OD_STORE_FACTORY_RESET
        bool incomplete;
        CHECK(od_store_reset_begin() == OD_STORE_RECORD_OK);
        CHECK(od_store_reset_finish(false, true, &incomplete) == OD_STORE_RECORD_OK);
        CHECK(!incomplete);
#endif
        od_fr_marker_encode(&m, r);
        CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, r, sizeof r));
    }
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_draws[OD_SETUP_SCREEN_RESET] == 0u && g_reboots == 1u);
}

static unsigned finish_reset(enum od_fr_result result)
{
    unsigned reboots = 0;

    while (result == OD_FR_REBOOT && !g_dead && od_fr_pending(NULL) && reboots < 12u) {
        ++reboots;
        result = od_fr_resume();
    }
    if (!g_dead) {
        CHECK(result == OD_FR_REBOOT && !od_fr_pending(NULL));
        CHECK(!g_st.sec[OD_HAL_SECRET_KEY].present && !g_st.rec_present && !g_st.bonds);
        CHECK(g_st.sec[OD_HAL_SECRET_STATE].present && (os2s_flags() & OD_SEC2_OS2S_FRESH) != 0u);
        CHECK(g_signals[OD_CLAIM_SIG_FR_DONE] == 1u && !g_signals[OD_CLAIM_SIG_FR_LOCKED]);
    }
    return reboots;
}

#if OD_STORE_SLIDESHOW
static void test_reset_slideshow_erase_failure(void)
{
    CASE("a persistent preference erase failure leaves the config retry budget intact");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    save_slideshow_preference();
    g_slideshow_erase_fails = true;
    g_config_failures = OD_FR_MAX_ERASE_FAILS - 1u;
    CHECK(finish_reset(od_fr_start()) == OD_FR_MAX_ERASE_FAILS - 1u);
    CHECK(g_config_erase_calls == OD_FR_MAX_ERASE_FAILS && g_image_calls == (OD_STORE_FACTORY_RESET ? 0u : 1u));
    CHECK(g_st.slideshow_len != 0u);

    CASE("a reset with surviving preference bytes enters FRESH and a new claim reads LEGACY");
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.state == OD_SEC2_UNCLAIMED && g_rep.kind == OD_CLAIM_KIND_FRESH);
    od_slideshow_preference_t current;
    CHECK(od_slideshow_sources_get(&current) == 0u);
    CHECK(current.mode == OD_SLIDESHOW_MODE_LEGACY && current.count == 0u);

    struct od_sec2_state_rec state;
    CHECK(od_sec2_os2s_decode(g_st.sec[OD_HAL_SECRET_STATE].data, &state));
    const struct od_sec2_key_rec new_claim = {
        .origin = OD_SEC2_ORIGIN_CLAIMED, .gen = (uint16_t)(state.key_gen + 1u), .key = { 0xA5u },
    };
    uint8_t key_record[OD_SEC2_OS2K_LEN];
    od_sec2_os2k_encode(&new_claim, key_record);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_KEY, key_record, sizeof key_record));
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    CHECK(g_st.slideshow_len != 0u);
    CHECK(od_slideshow_sources_get(&current) == 0u);
    CHECK(current.mode == OD_SLIDESHOW_MODE_LEGACY && current.count == 0u);

    CASE("the preference erase recovers on a config retry even if the next checkpoint fails");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    save_slideshow_preference();
    g_slideshow_erase_fails = true;
    g_config_failures = 2u;
    CHECK(od_fr_start() == OD_FR_REBOOT);
    CHECK(!g_st.sec[OD_HAL_SECRET_KEY].present && g_st.rec_present && g_st.slideshow_len != 0u);
    struct od_fr_marker mark;
    CHECK(od_fr_pending(&mark) && mark.erase_attempts == 1u);

    g_slideshow_erase_fails = false;
    g_marker_writes_before_fail = 0;
    CHECK(od_fr_resume() == OD_FR_REBOOT);
    CHECK(g_st.rec_present && g_st.slideshow_len == 0u);
    CHECK(od_fr_pending(&mark) && mark.erase_attempts == 1u);
    CHECK(finish_reset(od_fr_resume()) == 0u);
    CHECK(g_config_erase_calls == 3u && g_image_calls == (OD_STORE_FACTORY_RESET ? 0u : 1u));
}
#endif

#if !OD_STORE_FACTORY_RESET
static void test_image_retries(void)
{
    CASE("no store or card: images erased with no retry or warning");
    wipe_device();
    CHECK(finish_reset(od_fr_start()) == 0u);
    CHECK(g_image_calls == 1u && g_warning_draws == 0u);

    CASE("successful image erase is not repeated on a config retry");
    wipe_device();
    provision(true, true, 0u, 0xffu);
    g_st.images = true;
    g_config_failures = 1u;
    CHECK(finish_reset(od_fr_start()) == 1u);
    CHECK(!g_st.images && g_image_calls == 1u && g_config_erase_calls == 2u);

    CASE("image erase succeeds on retry");
    wipe_device();
    provision(true, true, 0u, 0xffu);
    g_st.images = g_st.bonds = true;
    g_image_failures = 1u;
    CHECK(od_fr_start() == OD_FR_REBOOT);
    CHECK(g_st.rec_present && g_st.bonds && g_st.images && g_image_calls == 1u);
    CHECK(finish_reset(od_fr_resume()) == 0u);
    CHECK(!g_st.images && g_image_calls == 2u && g_warning_draws == 0u);

    CASE("key, image and config attempts have independent limits");
    wipe_device();
    provision(true, true, 0u, 0xffu);
    g_st.images = g_st.bonds = true;
    g_erase_fail_key = 2;
    g_image_failures = 10u;
    g_config_failures = 2u;
    CHECK(finish_reset(od_fr_start()) == 6u);
    CHECK(g_image_calls == 3u && g_config_erase_calls == 3u);
    CHECK(g_st.images && g_warning_draws == 1u && g_draws[OD_SETUP_SCREEN_RESET] == 2u);

    CASE("a failed checkpoint write leaves the config for the next boot");
    for (unsigned image_step = 0; image_step < 3u; ++image_step) {
        struct od_fr_marker m = { .stage = OD_FR_STAGE_ERASE_REST };
        uint8_t r[OD_FR_OS2R_LEN];
        wipe_device();
        provision(false, false, 0u, 0xffu);
        if (image_step == 2u) m.image_progress = OD_FR_MAX_ERASE_FAILS - 1u;
        od_fr_marker_encode(&m, r);
        CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, r, sizeof r));
        g_st.images = g_st.bonds = true;
        g_image_failures = image_step == 2u ? 10u : 0u;
        g_marker_writes_before_fail = image_step == 0u ? 0 : 1;
        CHECK(od_fr_resume() == OD_FR_REBOOT);
        CHECK(g_st.rec_present && g_st.bonds && g_warning_draws == 0u);
        CHECK(g_image_calls == (image_step == 0u ? 0u : 1u));
        finish_reset(od_fr_resume());
        CHECK(g_warning_draws == (image_step == 2u ? 1u : 0u));
    }

    CASE("power loss at every write through image retries, warning and config retries");
    int total = 0;
    for (int cut = -1; cut < total || cut < 0; ++cut) {
        wipe_device();
        provision(true, true, 0u, 0xffu);
        g_st.images = g_st.bonds = true;
        g_image_failures = 10u;
        g_config_failures = 2u;
        g_mut = 0;
        g_cut_at = cut;
        finish_reset(od_fr_start());
        if (cut < 0) {
            total = g_mut;
        } else {
            CHECK(g_dead);
            g_st = g_cut_snap;
            g_cut_at = -1;
            g_dead = false;
            if (od_fr_pending(NULL)) {
                finish_reset(od_fr_resume());
            } else {
                CHECK(cut == 0 && g_st.sec[OD_HAL_SECRET_KEY].present);
            }
        }
        CHECK(g_image_calls <= OD_FR_MAX_ERASE_FAILS && g_warning_draws <= 1u);
    }
}

static void test_marker_codec(void)
{
    struct od_fr_marker m = { .stage = OD_FR_STAGE_DRAW, .draw_attempts = 1u }, o;
    uint8_t r[OD_FR_OS2R_LEN];

    CASE("OS2R: round trip; any flipped bit, a bad stage or version is rejected");
    od_fr_marker_encode(&m, r);
    CHECK(memcmp(r, "OS2R\x02\x02\x01\x00", 8u) == 0);
    CHECK(od_fr_marker_decode(r, &o) && o.stage == 2u && o.draw_attempts == 1u);
    for (unsigned i = 0; i < sizeof r * 8u; ++i) {
        r[i / 8u] ^= (uint8_t)(1u << (i % 8u));
        CHECK(!od_fr_marker_decode(r, &o));
        r[i / 8u] ^= (uint8_t)(1u << (i % 8u));
    }
    CASE("legacy decoder refuses a checksum-valid qualified marker after downgrade");
    r[4] = 3u;
    const uint32_t crc = od_config_store_crc32(r, 8u);
    for (unsigned i = 0; i < 4u; ++i) {
        r[8u + i] = (uint8_t)(crc >> (8u * i));
    }
    CHECK(!od_fr_marker_decode(r, &o));
    m.stage = 5u;
    od_fr_marker_encode(&m, r);
    CHECK(!od_fr_marker_decode(r, &o));
    m.stage = 0u;
    od_fr_marker_encode(&m, r);
    CHECK(!od_fr_marker_decode(r, &o));
    m.stage = OD_FR_STAGE_ERASE_REST;
    m.draw_attempts = 250u;
    m.erase_attempts = 2u;
    od_fr_marker_encode(&m, r);
    CHECK(od_fr_marker_decode(r, &o) && o.draw_attempts == 250u &&
          o.erase_attempts == 2u && o.image_progress == 0u);
    m.image_progress = 1u;
    od_fr_marker_encode(&m, r);
    CHECK(r[4] == 2u && r[5] == OD_FR_STAGE_ERASE_REST && r[6] == 6u && r[7] == 0xffu);
    CHECK(od_fr_marker_decode(r, &o) && o.stage == m.stage &&
          o.erase_attempts == 2u && o.image_progress == 1u);
    m.image_progress = 6u;
    od_fr_marker_encode(&m, r);
    CHECK(!od_fr_marker_decode(r, &o));
    m.image_progress = m.draw_attempts = 0u;
    m.erase_attempts = 0xffu;
    od_fr_marker_encode(&m, r);
    CHECK(!od_fr_marker_decode(r, &o));
}


#endif

/* ------------------------------------------------------------- MSD in every state --- */

static const uint8_t DD[OD_ADVERT_DYNAMIC_LEN] = { 1,2,3,4,5,6,7,8,9,10,11 };

/* The 16 MSD bytes a target publishes now: its own inputs (dynamic DD, counter 0, no reboot),
 * then the shared device state, exactly as all three targets compose them. */
static void msd_now(uint8_t out[OD_ADVERT_MSD_LEN])
{
    struct od_advert_inputs in;
    struct od_advert_device_state st;

    memset(&in, 0, sizeof in);
    in.dynamic = DD;
    in.chip_temperature_c = 20.0f;
    in.battery_10mv = 300u;
    od_advert_device_state_now(&st);
    od_advert_apply_device_state(&in, &st);
    od_advert_build(&in, out);
}

/* The config the APP_IDENT seam reports: one display whenever a config record exists, with drive
 * data unless g_no_drive_data (od_cfg_has_drive_data is the APP_EPD index, not linked here). */
static bool g_no_drive_data;
static struct od_config g_ident_cfg;

const struct od_config *od_ident_app_config(void)
{
    memset(&g_ident_cfg, 0, sizeof g_ident_cfg);
    g_ident_cfg.loaded = g_st.rec_present;
    g_ident_cfg.display_count = g_st.rec_present ? 1u : 0u;
    return &g_ident_cfg;
}

bool od_cfg_has_drive_data(uint8_t instance, uint8_t color_scheme)
{
    (void)instance;
    (void)color_scheme;
    return !g_no_drive_data;
}

static const uint8_t FF11[OD_ADVERT_DYNAMIC_LEN] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};

static void check_msd_dyn(uint8_t bits23, const uint8_t *dyn)
{
    uint8_t m[OD_ADVERT_MSD_LEN];

    msd_now(m);
    CHECK(memcmp(&m[2], dyn, OD_ADVERT_DYNAMIC_LEN) == 0);
    CHECK(m[0] == 0x46u && m[1] == 0x24u);
    CHECK(m[13] == 120u && m[14] == (uint8_t)300u && (m[15] & 0x01u) == 1u);
    CHECK((m[15] & 0x0Cu) == bits23);
    CHECK((m[15] & 0xF2u) == 0u);
}

static void check_msd(uint8_t bits23) { check_msd_dyn(bits23, DD); }

/* A 2.x config with a v1 key in force and nothing of 3.0: boot row 4 migrates it. */
static void provision_v1_key(void)
{
    uint8_t b[200];
    uint32_t n = 3u;
    uint16_t c;
    static uint8_t ws[OD_CONFIG_STORE_MAX_RECORD];

    memset(b, 0, sizeof b);
    b[2] = 1u;
    b[n++] = 0u; b[n++] = 0x27u;
    b[n] = 1u;
    memcpy(b + n + 1u, K1, 16u);
    n += 64u;
    c = od_config_tlv_crc16(od_span_make(b, n));
    b[n++] = (uint8_t)c;
    b[n++] = (uint8_t)(c >> 8);
    CHECK(od_config_store_save(ws, sizeof ws, b, n) == OD_CONFIG_STORE_OK);
}

static void test_msd_states(void)
{
    CASE("MSD: virgin device = FRESH claim mode, bit2 set, bit3 clear");
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(od_claim_mode_active() && g_rep.kind == OD_CLAIM_KIND_FRESH);
    check_msd_dyn(OD_MSD_STATUS_CLAIM_MODE, FF11);   /* claim mode AND unconfigured */

    CASE("MSD: unclaimed, normal mode: bits 2 and 3 clear");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(!od_claim_mode_active() && g_rep.state == OD_SEC2_UNCLAIMED);
    check_msd(0u);
    g_no_drive_data = true;        /* a display packet without drive packets: not drivable */
    check_msd_dyn(0u, FF11);
    g_no_drive_data = false;

    CASE("MSD: gesture claim mode: bit2 set, bit3 clear");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    cycle(3000u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(od_claim_mode_active() && g_rep.kind == OD_CLAIM_KIND_GESTURE);
    check_msd(OD_MSD_STATUS_CLAIM_MODE);

    CASE("MSD: claimed: bit3 set, bit2 clear (also after the gesture)");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.state == OD_SEC2_CLAIMED);
    check_msd(OD_MSD_STATUS_SESSION_REQUIRED);
    cycle(3000u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(!od_claim_mode_active());
    check_msd(OD_MSD_STATUS_SESSION_REQUIRED);

    CASE("MSD: LOCKED (claim marker, key record gone): bit3 set, bit2 clear");
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    g_st.sec[0].present = false;
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.state == OD_SEC2_LOCKED);
    check_msd(OD_MSD_STATUS_SESSION_REQUIRED);
    g_no_drive_data = true;
    check_msd_dyn(OD_MSD_STATUS_SESSION_REQUIRED, FF11);
    g_no_drive_data = false;

    CASE("MSD: a 2.x v1 key migrated at the first 3.0 boot: bit3 set, FF x 11 until migrated");
    wipe_device();
    provision_v1_key();
    g_no_drive_data = true;
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.state == OD_SEC2_CLAIMED);
    check_msd_dyn(OD_MSD_STATUS_SESSION_REQUIRED, FF11);
    g_no_drive_data = false;
    check_msd(OD_MSD_STATUS_SESSION_REQUIRED);

    CASE("MSD: claim mode after the factory reset: bit2 set, FF x 11 (config erased)");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    cycle(3000u); cycle(3000u); cycle(3000u); cycle(3000u);
    boot(OD_HAL_RESET_POWER_ON);
    for (int k = 0; k < 4 && g_reboots != 0u; k++) {
        boot(OD_HAL_RESET_SOFTWARE);
    }
    CHECK(od_claim_mode_active() && g_rep.kind == OD_CLAIM_KIND_FRESH && !g_st.rec_present);
    check_msd_dyn(OD_MSD_STATUS_CLAIM_MODE, FF11);
}

/* ------------------------------------------------- the claim-mode advertising boost --- */

static unsigned g_boosts;
static uint32_t g_boost_first, g_boost_last;

void od_adv_app_boost(void)
{
    if (g_boosts++ == 0u) {
        g_boost_first = g_now;
    }
    g_boost_last = g_now;
}

static void boost_reset(void) { g_boosts = 0u; g_boost_first = g_boost_last = 0u; }

static void test_boost(void)
{
    CASE("boost: FRESH claim mode re-arms the 3 s window every second for 60 s, then never");
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(od_claim_mode_active());
    boost_reset();
    run_until(120000u);
    CHECK(g_boosts >= 59u && g_boosts <= 61u);
    CHECK(g_boost_first <= 100u);
    CHECK(g_boost_last < 5u + OD_CM_BOOST_MS);
    CHECK(g_boost_last + 3000u >= 5u + OD_CM_BOOST_MS - OD_CM_BOOST_REARM_MS);  /* no gap */

    CASE("boost: none before the first loop tick (the radio is not up during the boot)");
    wipe_device();
    boost_reset();
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_boosts == 0u);

    CASE("boost: GESTURE claim mode boosts too");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    cycle(3000u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.kind == OD_CLAIM_KIND_GESTURE);
    boost_reset();
    run_until(90000u);
    CHECK(g_boosts >= 59u && g_boosts <= 61u && g_boost_last < 5u + OD_CM_BOOST_MS);

    CASE("boost: a CONTINUE boot (planned reboot) gets its own 60 s");
    (void)od_claim_mode_before_reboot();
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(od_claim_mode_active() && g_rep.continued);
    boost_reset();
    run_until(70000u);
    CHECK(g_boosts >= 59u && g_boosts <= 61u);

    CASE("boost: normal mode (unclaimed or claimed) never boosts");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    boot(OD_HAL_RESET_POWER_ON);
    boost_reset();
    run_until(70000u);
    CHECK(!od_claim_mode_active() && g_boosts == 0u);
    wipe_device();
    provision(true, true, 0u, 0xFFu);
    boot(OD_HAL_RESET_POWER_ON);
    boost_reset();
    run_until(70000u);
    CHECK(g_boosts == 0u);
}

/* --------------------------------------------------------------- the button hold --- */

static uint32_t g_ht;                /* the pure machine's clock */

/* Feed `ms` of one level, a sample every 10 ms. Returns the last verdict; *done counts DONEs. */
static enum od_hold_verdict feed(struct od_hold_pin *p, bool down, bool blank, uint32_t ms,
                                 unsigned *done)
{
    enum od_hold_verdict v = OD_HOLD_RUNNING;
    uint32_t i;

    for (i = 0u; i < ms; i += 10u) {
        v = od_hold_pin_step(p, down, blank, g_ht);
        g_ht += 10u;
        if (v == OD_HOLD_DONE && done != NULL) { ++*done; }
    }
    return v;
}

/* released `pre`, held `hold`, released `post`: how many times the pattern completed */
static unsigned pattern(struct od_hold_pin *p, uint32_t pre, uint32_t hold, uint32_t post)
{
    unsigned done = 0u;

    (void)feed(p, false, false, pre, &done);
    (void)feed(p, true, false, hold, &done);
    (void)feed(p, false, false, post, &done);
    return done;
}

static void test_hold_pin(void)
{
    struct od_hold_pin p;
    unsigned done;

    CASE("hold pin: released 1 s, held 3-8 s, released 0.5 s completes once");
    od_hold_pin_init(&p, false);
    CHECK(pattern(&p, 1100u, 3200u, 700u) == 1u);
    od_hold_pin_init(&p, false);
    CHECK(pattern(&p, 1100u, 7800u, 700u) == 1u);

    CASE("hold pin: completes only once the release has lasted 0.5 s");
    od_hold_pin_init(&p, false);
    CHECK(pattern(&p, 1100u, 3200u, 400u) == 0u);
    done = 0u;
    (void)feed(&p, false, false, 200u, &done);
    CHECK(done == 1u);

    CASE("hold pin: not released for 1 s first -> nothing");
    od_hold_pin_init(&p, false);
    CHECK(pattern(&p, 900u, 3200u, 700u) == 0u);
    od_hold_pin_init(&p, false);
    CHECK(pattern(&p, 0u, 5000u, 700u) == 0u);

    CASE("hold pin: held under 3 s -> nothing, and the next full pattern counts");
    od_hold_pin_init(&p, false);
    CHECK(pattern(&p, 1100u, 2800u, 700u) == 0u);
    CHECK(pattern(&p, 500u, 3200u, 700u) == 1u);     /* 700 + 500 ms released */

    CASE("hold pin: held 8 s -> STUCK, out until the next init");
    od_hold_pin_init(&p, false);
    (void)feed(&p, false, false, 1100u, NULL);
    CHECK(feed(&p, true, false, 7900u, NULL) == OD_HOLD_RUNNING);
    CHECK(feed(&p, true, false, 300u, NULL) == OD_HOLD_STUCK);
    CHECK(feed(&p, false, false, 2000u, NULL) == OD_HOLD_STUCK);
    CHECK(pattern(&p, 1100u, 3200u, 700u) == 0u);
    od_hold_pin_init(&p, false);
    CHECK(pattern(&p, 1100u, 3200u, 700u) == 1u);

    CASE("hold pin: debounce -- a 30 ms bounce inside the hold does not end it");
    od_hold_pin_init(&p, false);
    done = 0u;
    (void)feed(&p, false, false, 1100u, &done);
    (void)feed(&p, true, false, 1500u, &done);
    (void)feed(&p, false, false, 30u, &done);
    (void)feed(&p, true, false, 1700u, &done);
    (void)feed(&p, false, false, 700u, &done);
    CHECK(done == 1u);

    CASE("hold pin: a 30 ms press is a glitch, and a press in the first second starts it over");
    od_hold_pin_init(&p, false);
    done = 0u;
    (void)feed(&p, false, false, 1100u, &done);
    (void)feed(&p, true, false, 30u, &done);
    (void)feed(&p, false, false, 500u, &done);
    (void)feed(&p, true, false, 3200u, &done);       /* only 500 ms released before it */
    (void)feed(&p, false, false, 700u, &done);
    CHECK(done == 0u);

    CASE("hold pin: pressed again within the 0.5 s -> nothing");
    od_hold_pin_init(&p, false);
    done = 0u;
    (void)feed(&p, false, false, 1100u, &done);
    (void)feed(&p, true, false, 3200u, &done);
    (void)feed(&p, false, false, 300u, &done);
    (void)feed(&p, true, false, 200u, &done);
    (void)feed(&p, false, false, 700u, &done);
    CHECK(done == 0u);

    CASE("hold pin: a blanked sample starts the pattern over");
    od_hold_pin_init(&p, false);
    done = 0u;
    (void)feed(&p, false, false, 1100u, &done);
    (void)feed(&p, true, false, 2000u, &done);
    (void)feed(&p, true, true, 10u, &done);
    (void)feed(&p, true, false, 3000u, &done);
    (void)feed(&p, false, false, 700u, &done);
    CHECK(done == 0u);
    CHECK(pattern(&p, 400u, 3200u, 700u) == 1u);
    od_hold_pin_init(&p, false);
    done = 0u;
    (void)feed(&p, false, false, 1100u, &done);
    (void)feed(&p, true, false, 3200u, &done);
    (void)feed(&p, false, false, 200u, &done);
    (void)feed(&p, false, true, 10u, &done);         /* blanked during the release */
    (void)feed(&p, false, false, 700u, &done);
    CHECK(done == 0u);

    CASE("hold pin: held_now skips the released-first second, once");
    od_hold_pin_init(&p, true);
    CHECK(pattern(&p, 0u, 3200u, 700u) == 1u);
    CHECK(pattern(&p, 0u, 3200u, 700u) == 0u);       /* only 700 ms released before it */
}

#define BTN 7u

static void press(bool down)
{
    g_btn_level_set[BTN] = true;
    g_btn_level[BTN] = down ? 0u : 1u;      /* active low */
}

/* The loop for `ms`, a tick every 10 ms. Stops at a reboot. */
static void run_ms(uint32_t ms)
{
    const uint32_t until = g_now + ms;

    while (g_now < until && g_reboots == 0u) {
        g_now += 10u;
        od_claim_mode_tick();
    }
}

static void do_hold(uint32_t pre, uint32_t hold, uint32_t post)
{
    press(false);
    run_ms(pre);
    press(true);
    run_ms(hold);
    press(false);
    run_ms(post);
}

/* An unclaimed, configured device with one active-low button, booted from power-on and past
 * the boot-history window. */
static void hold_device(void)
{
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    g_btn_n = 1u;
    g_btn[0].pin = BTN;
    g_btn[0].flags = OD_HOLD_BTN_ACTIVE_LOW | OD_HOLD_BTN_PULL_UP;
    press(false);
    boot(OD_HAL_RESET_POWER_ON);
    run_until(11000u);
}

static bool retained_is(uint8_t kind)
{
    return memcmp(g_retained, "OS2C", 4u) == 0 && g_retained[5] == kind;
}

static void wait_ms(uint32_t ms)
{
    const uint32_t end = g_now + ms;
    uint8_t retained[sizeof g_retained];

    memcpy(retained, g_retained, sizeof retained);
    g_waiting = true;
    while (g_now < end && g_reboots == 0u) {
        g_now += 10u;
        od_claim_mode_tick_wait();
    }
    g_waiting = false;
    CHECK(g_reboots == 0u && memcmp(retained, g_retained, sizeof retained) == 0);
}

static void refresh_press(uint32_t held, uint32_t refresh)
{
    hold_device();
    g_link = 1u;
    run_ms(1100u);
    press(true);
    if (held < refresh) {
        wait_ms(held);
        press(false);
        wait_ms(refresh - held);
    } else {
        wait_ms(refresh);
        run_ms(held - refresh);
        press(false);
    }
}

static void test_hold_refresh(void)
{
    static const uint32_t refreshes[] = { 5000u, 10000u, 25000u };
    uint32_t held;
    unsigned i;

    CASE("entry: samples require a connection seen by the loop");
    hold_device();
    wait_ms(2000u);
    CHECK(g_wait_pin_reads == 0u);
    g_link = 1u;
    run_ms(10u);
    press(true);
    wait_ms(4000u);
    press(false);
    wait_ms(1000u);
    od_claim_mode_tick();
    CHECK(g_reboots == 0u);

    CASE("entry: a refresh samples 4 s and 7 s holds, with the reset outside the wait");
    for (held = 4000u; held <= 7000u; held += 3000u) {
        for (i = 0u; i < sizeof refreshes / sizeof refreshes[0]; ++i) {
            refresh_press(held, refreshes[i]);
            CHECK(g_wait_pin_reads != 0u);
            od_claim_mode_tick();
            if (held + 600u < refreshes[i]) {
                CHECK(g_reboots == 1u);
            }
            run_ms(700u);
            CHECK(g_reboots == 1u && retained_is((uint8_t)OD_CLAIM_KIND_HOLD));
        }
    }

    CASE("entry: even the initial released second can be sampled during a wait");
    hold_device();
    g_link = 1u;
    run_ms(10u);
    wait_ms(1100u);
    press(true);
    wait_ms(4000u);
    press(false);
    wait_ms(600u);
    od_claim_mode_tick();
    CHECK(g_reboots == 1u);

    CASE("entry: a too-long hold stays stuck during the wait and until reconnect");
    refresh_press(8500u, 10000u);
    do_hold(1100u, 4000u, 700u);
    CHECK(g_reboots == 0u);
    g_link = 2u;
    do_hold(1100u, 4000u, 700u);
    CHECK(g_reboots == 1u);

    CASE("entry: disconnect during the wait discards an apparent completion");
    hold_device();
    g_link = 1u;
    run_ms(1100u);
    press(true);
    wait_ms(2000u);
    g_link = 0u;
    wait_ms(2000u);
    press(false);
    wait_ms(1000u);
    od_claim_mode_tick();
    CHECK(g_reboots == 0u);

    CASE("entry: a completed hold is lost with its connection, even after reconnect");
    for (i = 0u; i < 2u; ++i) {
        refresh_press(4000u, 10000u);
        g_link = i == 0u ? 0u : 2u;
        od_claim_mode_tick();
        CHECK(g_reboots == 0u);
    }

    CASE("entry: a queued close leaves a cached link that fails stack verification");
    refresh_press(4000u, 10000u);
    g_stack_closed = true;
    od_claim_mode_tick();
    CHECK(g_reboots == 0u);

    CASE("entry: a config commit that removes the button discards the completion");
    refresh_press(4000u, 10000u);
    g_btn_n = 0u;
    od_claim_mode_tick();
    CHECK(g_reboots == 0u);

    CASE("entry: becoming claimed discards the completion");
    refresh_press(4000u, 10000u);
    provision(true, false, 0u, 0xFFu);
    CHECK(od_sec2_boot_ex(NULL, false) == OD_SEC2_CLAIMED);
    od_claim_mode_tick();
    CHECK(g_reboots == 0u);

    CASE("entry: reboot or sleep takes precedence over the remembered hold");
    refresh_press(4000u, 10000u);
    CHECK(od_claim_mode_before_reboot());
    od_claim_mode_tick();
    CHECK(g_reboots == 0u);
    refresh_press(4000u, 10000u);
    CHECK(od_claim_mode_before_sleep());
    od_claim_mode_tick();
    CHECK(g_reboots == 0u);

    CASE("entry: a boot gesture takes precedence over the remembered hold");
    refresh_press(4000u, 10000u);
    CHECK(od_sec2_os2s_put(os2s_flags(), 1u));
    boot(OD_HAL_RESET_POWER_ON);
    od_claim_mode_tick();
    CHECK(g_reboots == 0u && od_claim_mode_kind() == OD_CLAIM_KIND_GESTURE);
}

static void test_hold_entry(void)
{
    struct od_sec2_claim_mode cm;

    CASE("HOLD entry: armed is reported, and nothing is sampled without a link");
    hold_device();
    od_claim_mode_status(&cm);
    CHECK(!cm.active && cm.hold && !cm.quarantined);
    CHECK(!od_claim_mode_hold_wanted());
    do_hold(1100u, 3200u, 700u);
    CHECK(g_reboots == 0u);

    CASE("HOLD entry: the pattern on an open link writes OS2C{HOLD} and resets");
    g_link = true;
    CHECK(od_claim_mode_hold_wanted());
    do_hold(1100u, 3200u, 700u);
    CHECK(g_reboots == 1u && retained_is((uint8_t)OD_CLAIM_KIND_HOLD));
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.kind == OD_CLAIM_KIND_HOLD && g_rep.continued);
    CHECK(od_claim_mode_restarts_used() == 0u);          /* the entry is not a restart */
    od_claim_mode_status(&cm);
    CHECK(cm.active && cm.hold && !cm.fresh && cm.config_locked && cm.renders_left == 3u);
    CHECK(cm.window_s == 600u);
    run_until(100u);
    CHECK(g_draws[OD_SETUP_SCREEN_SETUP] == 0u);         /* the first refresh is the code */

    CASE("HOLD: a planned reboot after the entry is restart 1; the caps are the usual ones");
    CHECK(od_claim_mode_before_reboot());
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.kind == OD_CLAIM_KIND_HOLD && od_claim_mode_restarts_used() == 1u);
    CHECK(od_claim_mode_before_reboot());
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(od_claim_mode_before_reboot());
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(od_claim_mode_restarts_used() == 3u && od_claim_mode_end_reason() == OD_CLAIM_END_NONE);
    CHECK(od_claim_mode_before_reboot());
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_RESTART_CAP);

    CASE("HOLD: after a code was drawn, a restart draws SETUP over the stale code");
    hold_device();
    g_link = true;
    do_hold(1100u, 3200u, 700u);
    boot(OD_HAL_RESET_SOFTWARE);
    run_until(100u);
    CHECK(g_rep.kind == OD_CLAIM_KIND_HOLD && g_draws[OD_SETUP_SCREEN_SETUP] == 0u);
    od_claim_mode_event(OD_SEC2_EV_CODE, 424242u);
    run_until(OD_CM_CODE_FLUSH_MS + 200u);
    CHECK(g_draws[OD_SETUP_SCREEN_CODE] == 1u && g_last_code == 424242u);
    CHECK(od_claim_mode_before_reboot());
    boot(OD_HAL_RESET_SOFTWARE);
    run_until(100u);
    CHECK(g_rep.kind == OD_CLAIM_KIND_HOLD && g_draws[OD_SETUP_SCREEN_SETUP] == 1u);

    CASE("HOLD: no entry while claim mode is already active, and a power cut ends the session");
    hold_device();
    g_link = true;
    do_hold(1100u, 3200u, 700u);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.kind == OD_CLAIM_KIND_HOLD);
    CHECK(!od_claim_mode_hold_wanted());
    do_hold(1100u, 3200u, 700u);
    CHECK(g_reboots == 0u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.kind == OD_CLAIM_KIND_NONE);

    CASE("HOLD entry: the whole pattern must happen on the link");
    hold_device();
    press(false);
    run_ms(1100u);
    press(true);
    run_ms(1000u);
    g_link = true;                           /* connects one second into the hold */
    run_ms(2500u);
    press(false);
    run_ms(700u);
    CHECK(g_reboots == 0u);
    do_hold(600u, 3200u, 700u);              /* 700 + 600 ms released on the link: counts */
    CHECK(g_reboots == 1u);

    CASE("HOLD entry: the link closes during the hold -> nothing");
    hold_device();
    g_link = true;
    press(false);
    run_ms(1100u);
    press(true);
    run_ms(2000u);
    g_link = false;
    run_ms(1500u);
    press(false);
    run_ms(700u);
    CHECK(g_reboots == 0u);

    CASE("HOLD entry: held 8 s is stuck for the rest of this link, usable on the next");
    hold_device();
    g_link = true;
    do_hold(1100u, 8500u, 1200u);
    do_hold(0u, 3200u, 700u);
    CHECK(g_reboots == 0u);
    g_link = false;
    run_ms(50u);
    g_link = true;
    do_hold(1100u, 3200u, 700u);
    CHECK(g_reboots == 1u);

    CASE("HOLD entry: too short, and released too late");
    hold_device();
    g_link = true;
    do_hold(1100u, 2700u, 1200u);
    CHECK(g_reboots == 0u);

    CASE("HOLD entry: activity does not blank the entry samples");
    hold_device();
    g_link = true;
    g_blank = true;
    do_hold(1100u, 3200u, 700u);
    CHECK(g_reboots == 1u);

    CASE("HOLD entry: no reset when the retained record cannot be written");
    hold_device();
    g_link = true;
    g_retained_fail = true;
    do_hold(1100u, 3200u, 700u);
    CHECK(g_reboots == 0u && !od_claim_mode_active());

    CASE("HOLD entry: never on a claimed device");
    wipe_device();
    provision(true, false, 0u, 0xFFu);
    g_btn_n = 1u;
    g_btn[0].pin = BTN;
    g_btn[0].flags = OD_HOLD_BTN_ACTIVE_LOW;
    press(false);
    boot(OD_HAL_RESET_POWER_ON);
    run_until(11000u);
    g_link = true;
    od_claim_mode_status(&cm);
    CHECK(!cm.hold && !od_claim_mode_hold_wanted());
    do_hold(1100u, 3200u, 700u);
    CHECK(g_reboots == 0u);

    CASE("HOLD entry: no buttons, nothing armed");
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    boot(OD_HAL_RESET_POWER_ON);
    g_link = true;
    od_claim_mode_status(&cm);
    CHECK(!cm.hold && !od_claim_mode_hold_wanted());
}

static void test_hold_wake(void)
{
    CASE("wake: the button that woke the device is held from the first sample, link or not");
    hold_device();
    press(true);
    boot(OD_HAL_RESET_SLEEP_WAKE);
    CHECK(od_claim_mode_hold_wanted());      /* no link yet */
    run_ms(1500u);
    g_link = true;                           /* the client connects during the hold */
    run_ms(1700u);
    press(false);
    run_ms(700u);
    CHECK(g_reboots == 1u && retained_is((uint8_t)OD_CLAIM_KIND_HOLD));

    CASE("wake: losing the link restarts the carried hold");
    hold_device();
    press(true);
    boot(OD_HAL_RESET_SLEEP_WAKE);
    run_ms(1000u);
    g_link = 1u;
    run_ms(1000u);
    g_link = 0u;
    run_ms(10u);
    CHECK(!od_claim_mode_hold_wanted());
    g_link = 2u;
    run_ms(1700u);
    press(false);
    run_ms(700u);
    CHECK(g_reboots == 0u);
    do_hold(500u, 4000u, 700u);
    CHECK(g_reboots == 1u && retained_is((uint8_t)OD_CLAIM_KIND_HOLD));

    CASE("wake: without a link at the end, nothing");
    hold_device();
    press(true);
    boot(OD_HAL_RESET_SLEEP_WAKE);
    run_ms(3200u);
    press(false);
    run_ms(700u);
    CHECK(g_reboots == 0u);
    run_ms(10000u);
    CHECK(!od_claim_mode_hold_wanted());     /* the carry is over: no sampling without a link */

    CASE("wake: a timer wake with no button down carries nothing");
    hold_device();
    press(false);
    boot(OD_HAL_RESET_SLEEP_WAKE);
    CHECK(!od_claim_mode_hold_wanted());

    CASE("a button held through any other reset is not a wake: released first");
    hold_device();
    press(true);
    boot(OD_HAL_RESET_WATCHDOG);
    CHECK(!od_claim_mode_hold_wanted());
    g_link = true;
    run_ms(3200u);
    press(false);
    run_ms(700u);
    CHECK(g_reboots == 0u);
}

static void test_hold_snapshot(void)
{
    CASE("snapshot: written at a counted boot, and only when the buttons changed");
    hold_device();
    CHECK(g_st.sec[OD_HAL_SECRET_BUTTONS].present && g_st.sec[OD_HAL_SECRET_BUTTONS].len == 26u);
    g_os2b_writes = 0u;
    boot(OD_HAL_RESET_POWER_ON);
    boot(OD_HAL_RESET_PIN);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_os2b_writes == 0u);

    CASE("snapshot: a button added over the radio is not usable until a counted boot");
    g_btn_n = 2u;
    g_btn[1].pin = 9u;
    g_btn[1].flags = OD_HOLD_BTN_ACTIVE_LOW;
    g_btn_level_set[9] = true;
    g_btn_level[9] = 1u;
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_os2b_writes == 0u);
    g_link = true;
    run_ms(1100u);
    g_btn_level[9] = 0u;
    run_ms(3200u);
    g_btn_level[9] = 1u;
    run_ms(700u);
    CHECK(g_reboots == 0u);
    boot(OD_HAL_RESET_WATCHDOG);
    run_ms(1100u);
    g_btn_level[9] = 0u;
    run_ms(3200u);
    g_btn_level[9] = 1u;
    run_ms(700u);
    CHECK(g_reboots == 0u);
    do_hold(1100u, 3200u, 700u);             /* the snapshot's own button still works */
    CHECK(g_reboots == 1u);
    g_link = false;
    boot(OD_HAL_RESET_POWER_ON);             /* someone at the device */
    CHECK(g_os2b_writes == 1u);
    run_until(11000u);
    g_link = true;
    run_ms(1100u);
    g_btn_level[9] = 0u;
    run_ms(3200u);
    g_btn_level[9] = 1u;
    run_ms(700u);
    CHECK(g_reboots == 1u);

    CASE("snapshot: a button removed from the config is out at once, without a boot");
    hold_device();
    g_btn_n = 0u;
    g_link = true;
    do_hold(1100u, 3200u, 700u);
    CHECK(g_reboots == 0u);

    CASE("snapshot: the same pin with another polarity is another button");
    hold_device();
    g_btn[0].flags = OD_HOLD_BTN_PULL_DOWN;
    boot(OD_HAL_RESET_SOFTWARE);
    g_link = true;
    do_hold(1100u, 3200u, 700u);
    CHECK(g_reboots == 0u);

    CASE("snapshot: no buttons left at a counted boot erases the record");
    hold_device();
    g_btn_n = 0u;
    g_os2b_writes = 0u;
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(!g_st.sec[OD_HAL_SECRET_BUTTONS].present && g_os2b_writes == 1u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_os2b_writes == 1u);

    CASE("snapshot: a corrupt record is no buttons");
    hold_device();
    g_st.sec[OD_HAL_SECRET_BUTTONS].data[7] ^= 1u;
    boot(OD_HAL_RESET_SOFTWARE);
    g_link = true;
    CHECK(!od_claim_mode_hold_wanted());
}

static void test_reset_button_record(void)
{
    CASE("factory reset erases the stored button snapshot");
    hold_device();
    CHECK(g_st.sec[OD_HAL_SECRET_BUTTONS].present);
    g_mut = 0;
    CHECK(finish_reset(od_fr_start()) == 0u);
    CHECK(!g_st.sec[OD_HAL_SECRET_BUTTONS].present);
    const int total = g_mut;

    CASE("factory reset resumes the button snapshot erase across power cuts");
    for (int cut = 1; cut < total; ++cut) {
        hold_device();
        CHECK(g_st.sec[OD_HAL_SECRET_BUTTONS].present);
        g_mut = 0;
        g_cut_at = cut;
        const enum od_fr_result result = od_fr_start();
        CHECK(g_dead);
#if !OD_STORE_FACTORY_RESET
        CHECK(result == OD_FR_REBOOT);
#else
        (void)result;
#endif
        g_st = g_cut_snap;
        g_cut_at = -1;
        g_dead = false;
#if OD_STORE_FACTORY_RESET
        if (!od_fr_pending(NULL)) {
            CHECK(od_fr_resume() == OD_FR_NONE);
            CHECK(g_st.sec[OD_HAL_SECRET_BUTTONS].present);
            continue;
        }
#else
        CHECK(od_fr_pending(NULL));
#endif
        CHECK(finish_reset(od_fr_resume()) == 0u);
        CHECK(!g_st.sec[OD_HAL_SECRET_BUTTONS].present);
    }

    CASE("button snapshot erase failure does not retry or block factory reset");
    hold_device();
    CHECK(g_st.sec[OD_HAL_SECRET_BUTTONS].present);
    g_erase_fail_buttons = 1u;
    CHECK(finish_reset(od_fr_start()) == 0u);
    CHECK(g_erase_fail_buttons == 0u && g_st.sec[OD_HAL_SECRET_BUTTONS].present);
}

/* A HOLD session with a verified claim waiting for the accept hold. */
static void accept_device(void)
{
    hold_device();
    g_link = true;
    do_hold(1100u, 3200u, 700u);
    boot(OD_HAL_RESET_SOFTWARE);
    run_ms(200u);
    od_claim_mode_event(OD_SEC2_EV_CODE, 123456u);
    run_ms(1000u);
    memset(g_signals, 0, sizeof g_signals);
    od_claim_mode_event(OD_SEC2_EV_ACCEPT, 0u);
}

static void test_hold_accept(void)
{
    struct od_sec2_claim_mode cm;

    CASE("accept: the window opens, the indicator stops, the hold closes it");
    accept_device();
    CHECK(od_claim_mode_hold_wanted());
    CHECK(g_signals[OD_CLAIM_SIG_NONE] == 1u);
    do_hold(2100u, 3200u, 700u);
    CHECK(!od_claim_mode_hold_wanted());     /* od_sec2_claim_accept() was called */
    CHECK(g_reboots == 0u && od_claim_mode_end_reason() == OD_CLAIM_END_NONE);

    CASE("accept: a long wait never samples or completes the hold");
    accept_device();
    run_ms(2100u);
    g_wait_pin_reads = 0u;
    press(true);
    wait_ms(4000u);
    press(false);
    wait_ms(600u);
    CHECK(g_wait_pin_reads == 0u);
    od_claim_mode_tick();
    CHECK(od_claim_mode_hold_wanted());
    do_hold(2100u, 3200u, 700u);
    CHECK(!od_claim_mode_hold_wanted());

    CASE("accept: the first second after CONFIRM does not count");
    accept_device();
    do_hold(600u, 3200u, 700u);              /* 600 ms released + 1 s blank: not released 1 s */
    CHECK(od_claim_mode_hold_wanted());
    do_hold(600u, 3200u, 700u);
    CHECK(!od_claim_mode_hold_wanted());

    CASE("accept: samples during activity, and for 1 s after, start the hold over");
    accept_device();
    press(false);
    run_ms(2100u);
    press(true);
    run_ms(1500u);
    g_blank = true;
    run_ms(20u);
    g_blank = false;
    run_ms(2500u);
    press(false);
    run_ms(700u);
    CHECK(od_claim_mode_hold_wanted());
    g_blank = true;
    do_hold(1100u, 3200u, 700u);
    CHECK(od_claim_mode_hold_wanted());
    g_blank = false;
    do_hold(900u, 3200u, 700u);              /* under 1 s released + the 1 s tail */
    CHECK(od_claim_mode_hold_wanted());
    do_hold(600u, 3200u, 700u);
    CHECK(!od_claim_mode_hold_wanted());

    CASE("accept: a loop that stalls is activity");
    accept_device();
    press(false);
    run_ms(2100u);
    press(true);
    run_ms(1500u);
    g_now += 400u;                           /* no samples for 400 ms */
    run_ms(2500u);
    press(false);
    run_ms(700u);
    CHECK(od_claim_mode_hold_wanted());

    CASE("accept: the window closes after OD_CM_ACCEPT_MS; a discarded claim closes it too");
    accept_device();
    run_ms(OD_CM_ACCEPT_MS - 100u);
    CHECK(od_claim_mode_hold_wanted());
    run_ms(200u);
    CHECK(!od_claim_mode_hold_wanted());
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_NONE);
    accept_device();
    od_claim_mode_event(OD_SEC2_EV_DISCARDED, 1u);
    CHECK(!od_claim_mode_hold_wanted());
    do_hold(1100u, 3200u, 700u);
    CHECK(g_reboots == 0u);

    CASE("accept: the window keeps the session alive past its 10 minutes");
    hold_device();
    g_link = true;
    do_hold(1100u, 3200u, 700u);
    boot(OD_HAL_RESET_SOFTWARE);
    run_until(599000u);
    od_claim_mode_event(OD_SEC2_EV_CODE, 1u);
    run_ms(20000u);
    od_claim_mode_event(OD_SEC2_EV_ACCEPT, 0u);
    run_ms(OD_CM_ACCEPT_MS - 1000u);
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_NONE && od_claim_mode_hold_wanted());

    CASE("accept: a session of another kind never opens the hold on its own");
    wipe_device();
    boot(OD_HAL_RESET_POWER_ON);             /* FRESH */
    od_claim_mode_status(&cm);
    CHECK(cm.active && !cm.hold && !od_claim_mode_hold_wanted());
}

static bool quarantined(void)
{
    struct od_sec2_claim_mode cm;

    od_claim_mode_status(&cm);
    return cm.quarantined;
}

/* An unclaimed device in a GESTURE session. */
static void gesture_session(void)
{
    wipe_device();
    provision(false, false, 0u, 0xFFu);
    cycle(5000u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(g_rep.kind == OD_CLAIM_KIND_GESTURE);
    run_until(11000u);
}

static void test_quarantine(void)
{
    CASE("quarantine: EXIT without a claim -> 10 minutes, from the reboot that ends the session");
    gesture_session();
    CHECK(!quarantined());
    od_claim_mode_event(OD_SEC2_EV_EXIT, 0u);
    run_ms(600u);
    CHECK(g_reboots == 1u && retained_is(0xF0u));
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.kind == OD_CLAIM_KIND_NONE && quarantined());
    run_until(599000u);
    CHECK(quarantined());
    run_until(601000u);
    CHECK(!quarantined() && !retained_is(0xF0u));

    CASE("quarantine: survives a watchdog reset and a sleep wake");
    gesture_session();
    od_claim_mode_event(OD_SEC2_EV_EXIT, 0u);
    run_ms(600u);
    boot(OD_HAL_RESET_WATCHDOG);
    CHECK(quarantined());
    boot(OD_HAL_RESET_SLEEP_WAKE);
    CHECK(quarantined());

    CASE("quarantine: a planned reboot and a sleep keep the time already served");
    boot(OD_HAL_RESET_SOFTWARE);
    run_until(240000u);
    CHECK(od_claim_mode_before_reboot());
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(quarantined());
    run_until(300000u);
    CHECK(od_claim_mode_before_sleep());
    boot(OD_HAL_RESET_SLEEP_WAKE);
    run_until(59000u);
    CHECK(quarantined());
    run_until(62000u);
    CHECK(!quarantined());

    CASE("quarantine: a power cycle and the reset pin clear it");
    gesture_session();
    od_claim_mode_event(OD_SEC2_EV_EXIT, 0u);
    run_ms(600u);
    boot(OD_HAL_RESET_PIN);                  /* the RAM is intact, the cause is a person */
    CHECK(!quarantined() && !retained_is(0xF0u));
    gesture_session();
    od_claim_mode_event(OD_SEC2_EV_EXIT, 0u);
    run_ms(600u);
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(!quarantined());

    CASE("quarantine: after TIMEOUT, ATTEMPTS and the restart cap; not after a claim");
    gesture_session();
    run_until(601000u);
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_TIMEOUT);
    run_ms(600u);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(quarantined());
    gesture_session();
    od_claim_mode_event(OD_SEC2_EV_EXHAUSTED, 0u);
    run_ms(600u);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(quarantined());
    gesture_session();
    for (int i = 0; i < 4; ++i) {
        CHECK(od_claim_mode_before_reboot());
        boot(OD_HAL_RESET_SOFTWARE);
    }
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_RESTART_CAP);
    run_ms(600u);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.kind == OD_CLAIM_KIND_NONE && quarantined());
    gesture_session();
    od_claim_mode_event(OD_SEC2_EV_CLAIMED, 0u);
    od_claim_mode_event(OD_SEC2_EV_EXIT, 0u);
    run_ms(600u);
    CHECK(od_claim_mode_end_reason() == OD_CLAIM_END_CLAIMED && !retained_is(0xF0u));

    CASE("quarantine: a new button hold enters claim mode again, and that session is not quarantined");
    hold_device();
    g_link = true;
    do_hold(1100u, 3200u, 700u);
    boot(OD_HAL_RESET_SOFTWARE);
    od_claim_mode_event(OD_SEC2_EV_EXIT, 0u);
    run_ms(600u);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(quarantined());
    do_hold(1100u, 3200u, 700u);
    CHECK(g_reboots == 1u && retained_is((uint8_t)OD_CLAIM_KIND_HOLD));
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.kind == OD_CLAIM_KIND_HOLD && !quarantined());

    CASE("quarantine: a forged or oversized remaining time is capped at 10 minutes");
    gesture_session();
    od_claim_mode_event(OD_SEC2_EV_EXIT, 0u);
    run_ms(600u);
    {
        const uint32_t crc_at = 12u;
        uint32_t crc;

        g_retained[10] = 0xFFu;
        g_retained[11] = 0xFFu;
        crc = od_config_store_crc32(g_retained, crc_at);
        g_retained[12] = (uint8_t)crc;
        g_retained[13] = (uint8_t)(crc >> 8);
        g_retained[14] = (uint8_t)(crc >> 16);
        g_retained[15] = (uint8_t)(crc >> 24);
    }
    boot(OD_HAL_RESET_SOFTWARE);
    run_until(601000u);
    CHECK(!quarantined());
}

#if OD_STORE_FACTORY_RESET
#include "claim_store_reset_test.inc"

static void test_qualified_reset_marker_codec(void)
{
    CASE("qualified decoder validates marker stage, version and checksum");
    const struct {
        uint8_t stage;
        uint8_t version;
        bool bad_crc;
        bool valid;
    } vectors[] = {
        { 5u, 3u, false, true },
        { 5u, 2u, false, false },
        { 6u, 3u, false, false },
        { 1u, 4u, false, false },
        { 1u, 3u, true, false },
    };
    for (size_t i = 0; i < sizeof vectors / sizeof vectors[0]; ++i) {
        const struct od_fr_marker marker = {.stage = vectors[i].stage};
        struct od_fr_marker decoded = {0};
        uint8_t bytes[OD_FR_OS2R_LEN];
        od_fr_marker_encode(&marker, bytes);
        bytes[4] = vectors[i].version;
        uint32_t crc = od_config_store_crc32(bytes, 8u);
        if (vectors[i].bad_crc) crc ^= 1u;
        for (unsigned byte = 0; byte < 4u; ++byte) {
            bytes[8u + byte] = (uint8_t)(crc >> (8u * byte));
        }
        CHECK(od_fr_marker_decode(bytes, &decoded) == vectors[i].valid);
        if (vectors[i].valid) CHECK(decoded.stage == marker.stage && !decoded.legacy);
    }
}

static void test_legacy_reset_marker_with_pattern_enabled(void)
{
    CASE("legacy pending marker suppresses a counted reset with the pattern enabled");
    setup_store_reset();
    const struct od_fr_marker marker = {.stage = OD_FR_STAGE_SCRUB, .legacy = true};
    uint8_t marker_bytes[OD_FR_OS2R_LEN];
    od_fr_marker_encode(&marker, marker_bytes);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, marker_bytes, sizeof marker_bytes));
    const struct od_sec2_state_rec history = {OD_SEC2_OS2S_MIGRATED, OD_FR_PATTERN_SHORT_BOOTS, 1u};
    uint8_t history_bytes[OD_SEC2_OS2S_LEN];
    od_sec2_os2s_encode(&history, history_bytes);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, history_bytes, sizeof history_bytes));
    const struct storage before = g_st;
    static const uint8_t released[] = {0u};
    g_pin_trace = released;
    g_pin_n = 1u;
    g_pin_i = 0u;
    boot(OD_HAL_RESET_POWER_ON);
    g_pin_trace = NULL;
    CHECK(g_parsed_present && (g_parsed.flags & OD_SECURITY_FLAG_NO_RESET_PATTERN) == 0u);
    CHECK(od_claim_cause_counted(g_rep.cause) && g_rep.short_boots == OD_FR_PATTERN_SHORT_BOOTS);
    CHECK(g_rep.pattern == OD_PATTERN_NONE && g_rep.reset_locked && g_reboots == 0u);
    CHECK(memcmp(&g_st, &before, sizeof before) == 0);
    CHECK(probes == 0u && writes == 0u);
}
#endif

#if OD_STORE_FACTORY_RESET && OD_STORE_SLIDESHOW
static void test_store_reset_slideshow(void)
{
    CASE("refused store inventory preserves the owner and playback preference");
    setup_store_reset();
    od_claim_app_config_changed();
    save_slideshow_preference();
    inventory_failure = true;
    const struct storage before = g_st;
    CHECK(od_fr_start() == OD_FR_NONE);
    CHECK(memcmp(&before, &g_st, sizeof before) == 0);
    CHECK(!od_fr_pending(NULL) && probes == 0u && writes == 0u);

    CASE("reset cuts preserve playback preference until store outcomes and key deletion are durable");
    int total = 0;
    bool cut_before_config_clear = false;
    bool cut_during_store_reset = false;
    for (int cut = -1; cut < total; ++cut) {
        setup_store_reset();
        od_claim_app_config_changed();
        save_slideshow_preference();
        g_mut = 0;
        g_cut_at = cut;
        (void)od_fr_start();
        if (cut < 0) {
            total = g_mut;
            CHECK(total > 0);
            check_reset_complete();
            CHECK(g_st.slideshow_len == 0u);
            continue;
        }
        CHECK(g_dead);
        g_st = g_cut_snap;
        g_dead = false;
        g_cut_at = -1;
        locked = false;

        od_store_records_t records = {0};
        const od_store_record_report_t report = load_report(&records);
        if ((report.flags & OD_STORE_REPORT_IN_PROGRESS) != 0u) {
            CHECK(g_st.slideshow_len != 0u && g_st.rec_present);
            CHECK(g_st.sec[OD_HAL_SECRET_KEY].present);
            cut_during_store_reset = true;
        }
        if (g_st.slideshow_len == 0u) {
            require_finished_store_report();
            CHECK(!g_st.sec[OD_HAL_SECRET_KEY].present);
            cut_before_config_clear |= g_st.rec_present;
        }

        (void)od_fr_resume();
        if (g_st.sec[OD_HAL_SECRET_KEY].present) {
            CHECK(g_st.rec_present && g_st.slideshow_len != 0u);
        } else {
            check_reset_complete();
            CHECK(g_st.slideshow_len == 0u);
        }
    }
    CHECK(cut_during_store_reset && cut_before_config_clear);
}
#endif

int main(void)
{
    test_hold_pin();
    test_hold_entry();
    test_hold_refresh();
    test_hold_wake();
    test_hold_snapshot();
    test_hold_accept();
    test_quarantine();
    test_boost();
    test_msd_states();
    test_causes();
    test_history_edges();
    test_gesture_claimed();
    test_five_cycles();
    test_reset_pattern_flag();
    test_session();
    test_pin();
    test_power_cut_everywhere();
#if OD_STORE_SLIDESHOW
    test_reset_slideshow_erase_failure();
#endif
    test_reset_button_record();
#if OD_STORE_FACTORY_RESET
    run_store_reset_tests();
    test_qualified_reset_marker_codec();
    test_legacy_reset_marker_with_pattern_enabled();
#if OD_STORE_SLIDESHOW
    test_store_reset_slideshow();
#endif
#else
    test_marker_codec();
    test_image_retries();
#endif
    printf("claim_mode: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
