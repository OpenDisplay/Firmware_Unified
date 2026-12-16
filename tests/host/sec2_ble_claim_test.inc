/* Drive the normal dispatch, SEC2 and BLE claim pumps through the same HAL. */
#include "od_ble_claim_epd.h"
#include "od_ble_claim_panel.h"
#include "od_config_store.h"
#include "od_claim_crypto.h"

struct vector {
    const char *uid, *H, *D, *digits, *y, *w, *pA, *pB, *Ke, *AAD, *cA, *cB;
    const char *J, *owner, *kc, *kr, *U, *V;
    uint32_t T, remaining_ms;
    uint16_t draw_ms, S;
    uint8_t a;
};
#include "claim_vectors.inc"

static void decode(uint8_t *out, size_t n, const char *hex)
{
    CHECK(strlen(hex) == n * 2);
    for (size_t i = 0; i < n; ++i)
        CHECK(sscanf(hex + i * 2, "%2hhx", out + i) == 1);
}
static const struct od_bc_controller *reservation;
bool od_xfer_active(void) { return false; }
static unsigned scalar, code_count, rebases;
static uint8_t scratch[OD_CONFIG_STORE_MAX_RECORD];

bool claim_entropy(uint8_t *out, uint16_t len)
{
    if (!reservation) return false;
    if (len == 16) decode(out, len, vectors[0].D);
    else if (len == 3) memcpy(out, "\x00\x12\x79", 3);
    else if (len == 32 && scalar < 3) decode(out, len, vectors[scalar++].y);
    else return false;
    return true;
}

bool od_claim_app_update_hold(bool on) { (void)on; return true; }
bool od_claim_app_workspace_busy(void) { return scan_failure; }
bool od_claim_app_teardown_pending(void) { return false; }
uint8_t *od_claim_app_workspace(uint32_t *cap) { *cap = sizeof scratch; return scratch; }
void od_claim_app_reserve(const struct od_bc_controller *c) { reservation = c; }
bool od_claim_app_reserved(const struct od_bc_controller *c) { return reservation == c; }
void od_claim_app_rebase(uint32_t id, uint64_t released)
{
    CHECK(id == link_instance && released == storage_time);
    ++rebases;
}
void od_claim_app_panel_snapshot(struct od_bc_snapshot *s)
{
    s->configured = s->drawable = true;
    s->draw_max_ms = s->cleanup_ms = 60000;
}
bool od_claim_app_panel_start(uint64_t generation, enum od_bc_panel_job job, uint32_t code,
                              uint64_t deadline)
{
    (void)code;
    if (job == OD_BC_CODE) ++code_count;
    return reservation && generation == reservation->generation && storage_time < deadline;
}
bool od_claim_app_panel_poll(uint64_t gen, enum od_bc_panel_job job, bool *ok, uint64_t *completed)
{
    *ok = true;
    *completed = storage_time - (job == OD_BC_CODE ? 679 : 0);
    return reservation && reservation->generation == gen;
}
bool od_claim_app_panel_drain(uint64_t gen, enum od_bc_panel_job job, bool cancel)
{
    (void)job;
    (void)cancel;
    return reservation && reservation->generation == gen;
}

static void submit_claim(uint8_t kind, uint16_t id, const uint8_t *body, size_t n)
{
    uint8_t f[20] = {0, 0x59, kind, 0, 0x78, 0x56, 0x34, 0x12, id, id >> 8};
    unsigned index = 0;
    do {
        unsigned take = n > 10 ? 10 : n;
        f[3] = index++ | (n <= 10 ? 128 : 0);
        /* A Commit can cross both host waits before the last fragment,
         * with every gap below 5 s and the whole exchange below 15 s. */
        if (kind == 6 && index > 1) storage_time += 3500;
        memcpy(f + 10, body, take);
        CHECK(od_dispatch_frame(&BLE, od_span_make(f, 10 + take)) == OD_FRAME_AUTH_CONTROL);
        body += take;
        n -= take;
    } while (n);
}

static void pump_claim(unsigned n)
{
    while (n--) od_sec2_pump();
}

static void test_ble_claim(void)
{
    CASE("every legacy fragment is refused, including missing and unknown subcommands");
    setup(false);
    uint8_t old[] = {0, 0x55, 0, 0x83};
    for (unsigned i = 0; i < 7; ++i) {
        old[2] = i == 6 ? 0xee : i;
        CHECK(send(&BLE, old, i ? 4 : 2) == 1);
        CHECK(n0 == 4 && f0[0] == 0xff && f0[1] == 0x55 && f0[2] == old[2] && f0[3] == 0x11);
        CHECK(send(&TLS, old, i ? 4 : 2) == 1 && f0[3] == OD_SEC_ERR_WRONG_TRANSPORT);
    }
    CHECK(!reservation && !code_count);

    CASE("a boot read error has a correlated idle pass without a claim or reservation");
    const uint8_t discover[] = {1, 1};
    io_failure = true;
    CHECK(od_sec2_boot(NULL) == OD_SEC2_LOCKED && od_sec2_boot_uncertain());
    clear_capture();
    submit_claim(1, 0, discover, sizeof discover);
    pump_claim(3);
    CHECK(g_sent_n == 3 && g_sent[0].data[2] == 0x81 && g_sent[0].data[4] == 0x78);
    CHECK(g_sent[1].data[10] == 2 && g_sent[1].data[13] == 1);
    CHECK(g_sent[2].data[2] == 0x8c && g_sent[2].data[10] == 2 && g_sent[2].data[13] == 4);
    io_failure = false;
    pump_claim(2);
    CHECK(od_sec2_boot_uncertain() && !reservation);
    ++link_instance;
    clear_capture();
    submit_claim(1, 0, discover, sizeof discover);
    ++link_instance;  /* A reused handle cannot collect the other link's update. */
    pump_claim(3);
    CHECK(!g_sent_n && !od_sec2_boot_uncertain() && !reservation);

    CASE("reserved verification after losing the receipt, ordinary ring already full");
    setup(true);
    for (unsigned i = 0; i < OD_SEC2_RATE_EVENTS; ++i) CHECK(sec2c_auth(&C, &BLE) == 0);
    uint8_t release[] = {OD_SEC2_KEY_UNCLAIM, 0xa5, 0x5a};
    CHECK(send_sealed(CMD_SEC_KEY, release, sizeof release) == 1);
    CHECK(od_sec2_state() == OD_SEC2_UNCLAIMED && od_sec2_auth_busy());
    g_app_sec = NULL;
    uint8_t uid[8], key[16], body[65] = {1, 1};
    decode(uid, sizeof uid, vectors[0].uid);
    current_uid = uid;
    storage_time = 100000;
    decode(body + 2, 8, vectors[0].H);
    submit_claim(2, 0, body, 10);
    pump_claim(3);
    storage_time += 1000;
    pump_claim(3);
    CHECK(reservation && code_count == 1);
    for (unsigned i = 0; i < 3; ++i) {
        decode(body, 65, vectors[i].pA);
        submit_claim(3, vectors[i].S, body, 65);
        pump_claim(10);
        decode(body, 32, vectors[i].cA);
        if (i < 2) body[0] ^= 1;
        submit_claim(4, vectors[i].S, body, 32);
        pump_claim(4);
    }
    body[0] = 3;
    body[1] = 1;
    decode(body + 2, 32, vectors[2].U);
    submit_claim(6, vectors[2].S, body, 34);
    storage_time += 11000;
    pump_claim(2);
    CHECK(od_sec2_owner_pending());
    const uint8_t stale[] = {0, CMD_REBOOT};
    CHECK(od_dispatch_frame(&BLE, od_span_make(stale, sizeof stale)) == OD_FRAME_REJECTED_FRAME);
    clear_capture();
    idle = true;
    g_rest_syncs = 0;
    pump_claim(1);
    CHECK(!g_rest_syncs);
    CHECK(g_sent_n == 1 && g_sent[0].data[2] == 0x88);
    decode(key, 16, vectors[2].owner);
    CHECK(code_count == 1 && od_sec2_key_is(key));
    CHECK(reservation && reservation->challenge.verification == OD_BC_RESERVED);
    clear_capture();
    sec2c_init(&C, key, uid);
    CHECK(sec2c_auth(&C, &BLE) == 0);
    pump_claim(3);
    CHECK(g_rest_syncs == 1);
    CHECK(!reservation && rebases == 1 && od_sec2_session_live(&BLE));
    CHECK(send_sealed(CMD_REBOOT, body, 0) == 1 && g_hook_sealed);
    CHECK(sec2c_auth(&C, &BLE) == OD_SEC_ERR_RATE_LIMITED);
    current_uid = UID;
}
