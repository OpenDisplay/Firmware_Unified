/* Drive the normal dispatch, SEC2 and BLE claim pumps through the same HAL. */
#include "od_ble_claim_epd.h"
#include "od_ble_claim_panel.h"
#include "od_config_store.h"
#include "od_claim_crypto.h"

#include "claim_vectors.inc"

static void decode(uint8_t *out, size_t n, const char *hex)
{
    CHECK(strlen(hex) == n * 2);
    for (size_t i = 0; i < n; ++i)
        CHECK(sscanf(hex + i * 2, "%2hhx", out + i) == 1);
}
static const struct od_bc_controller *reservation;
bool od_xfer_active(void) { return false; }
static unsigned scalar, code_count, restore_count, rebases, closes;
static bool reset_pending, borrowed, fixed_key, hold_panel;
static const struct vector *v;

bool od_claim_app_released(uint32_t tag) { CHECK(tag == BLE.tag); return !borrowed; }
void od_sec2_app_close(uint32_t tag) { CHECK(tag == BLE.tag); ++closes; }

bool claim_device_key(uint8_t pub[64], uint8_t private_key[32])
{
    if (!fixed_key) return false;
    uint8_t reply[85];
    decode(reply, sizeof reply, v->hello_reply);
    memcpy(pub, reply + 5, 64);
    decode(private_key, 32, v->dd);
    return true;
}

static uint8_t scratch[OD_CONFIG_STORE_MAX_RECORD];

bool claim_entropy(uint8_t *out, uint16_t len)
{
    if (fixed_key && len == 16) { decode(out, len, v->Nd); return true; }
    if (!reservation) return false;
    if (len == 16) decode(out, len, vectors[0].D);
    else if (len == 3) memcpy(out, "\x00\x12\x79", 3);
    else if (len == 32 && scalar < 3) decode(out, len, vectors[scalar++].y);
    else return false;
    return true;
}

static bool update_held;
bool od_claim_app_update_hold(bool on) { update_held = on; return true; }
bool od_claim_app_workspace_busy(void) { return scan_failure; }
bool od_claim_app_teardown_pending(void) { return reset_pending; }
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
}
bool od_claim_app_panel_start(uint64_t generation, enum od_bc_panel_job job, uint32_t code,
                              uint64_t deadline)
{
    (void)code;
    if (job == OD_BC_CODE) ++code_count;
    if (job == OD_BC_RESTORE) ++restore_count;
    return reservation && generation == reservation->generation && storage_time < deadline;
}
bool od_claim_app_panel_poll(uint64_t gen, enum od_bc_panel_job job, bool *ok, uint64_t *completed)
{
    *ok = true;
    (void)job;
    *completed = storage_time;
    return reservation && reservation->generation == gen;
}
bool od_claim_app_panel_drain(uint64_t gen, enum od_bc_panel_job job, bool cancel)
{
    (void)job;
    (void)cancel;
    if (hold_panel) return false;
    return reservation && reservation->generation == gen;
}

static void pump_claim(unsigned n)
{
    while (n--) od_sec2_pump();
}

#if OD_CAP_DRIVE_WRITE
HOOK(od_cmd_app_drive_write_start, CMD_DRIVE_WRITE_START)
#endif
#if OD_CAP_READ_IDENT
HOOK(od_cmd_app_read_ident, CMD_READ_IDENT)
#endif

static void discover(void)
{
    const uint8_t version[] = {0, CMD_FIRMWARE_VERSION};
    CHECK(send(&BLE, version, sizeof version) == 1 && n0 == 3 && !f0[0] && f0[1] == version[1]);
#if OD_CAP_READ_IDENT
    const uint8_t ident[] = {0, CMD_READ_IDENT};
    CHECK(send(&BLE, ident, sizeof ident) == 1 && n0 == 3 && !f0[0] && f0[1] == ident[1]);
#endif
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

    old[1] = CMD_BLE_CLAIM;
    CHECK(send(&BLE, old, sizeof old) == 1 && f0[1] == CMD_BLE_CLAIM && f0[3] == 0x11);
    uint8_t start[16];
    decode(start, sizeof start, vectors[0].start);
    const struct od_sec2_link narrow[] = {{103, 101, 97}, {104, 100, 97}, {104, 101, 96}};
    for (unsigned i = 0; i < 3; ++i) {
        limits = narrow[i];
        CHECK(send(&BLE, start, sizeof start) == 1 && n0 == 7 && f0[4] == 9);
    }
    CHECK(!reservation && !code_count);
    limits = (struct od_sec2_link){247, 244, 244};
#if OD_CAP_BLE_CLAIM_V2
    CASE("a config too large for claim repair is unusable before drawing");
    const uint8_t status[] = {0, CMD_SEC_STATUS};
    const uint32_t n = OD_CONFIG_ASM_MAX_TRANSFERABLE;
    uint8_t blob[OD_CONFIG_ASM_MAX_TRANSFERABLE] = {0, 0, 1, 0, 0xf0, (uint8_t)(n - 9), (n - 9) >> 8};
    CHECK(od_config_store_save(scratch, sizeof scratch, blob, n) == OD_CONFIG_STORE_OK);
    scan_failure = true;
    od_config_store_payload(scratch)[0] = 0xaa;
    CHECK(send(&BLE, status, sizeof status) == 1 && n0 == 19 && f0[18] == OD_BLE_CLAIM_REASON_BUSY);
    CHECK(send(&BLE, start, sizeof start) == 1 && n0 == 7 && f0[4] == OD_BLE_CLAIM_REASON_BUSY);
    CHECK(od_config_store_payload(scratch)[0] == 0xaa);
    scan_failure = false;
    CHECK(send(&BLE, status, sizeof status) == 1 && n0 == 19 && f0[18] == OD_BLE_CLAIM_REASON_UNUSABLE);
    CHECK(send(&BLE, start, sizeof start) == 1 && n0 == 7 && f0[4] == OD_BLE_CLAIM_REASON_UNUSABLE);
    CHECK(!reservation && !code_count && !update_held);
    CHECK(od_config_store_clear() == OD_CONFIG_STORE_OK);
#else
    _Static_assert(OD_SEC2_BODY_MAX == 82, "ordinary SEC2 body");
    CASE("storage recovery profile refuses START without disrupting saved owners");
    const uint8_t refused[] = {0, CMD_BLE_CLAIM_V2, OD_BLE_CLAIM_KIND_REFUSED, 0x80,
                               OD_BLE_CLAIM_REASON_UNSUPPORTED, 0, 0};
    CHECK(send(&BLE, start, sizeof start) == 1 && plain_is(refused, sizeof refused));
    put_os2k(OD_SEC2_ORIGIN_CLAIMED, 3, MASTER);
    put_os2s(3);
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    CHECK(sec2c_auth(&C, &BLE) == 0 && od_sec2_session_live(&BLE));
    CHECK(send(&BLE, start, sizeof start) == 1 && plain_is(refused, sizeof refused));
    CHECK(od_sec2_session_live(&BLE) && !reservation && !code_count);

    CASE("uncertain storage drops ordinary authentication until explicit recheck");
    io_failure = true;
    CHECK(od_sec2_boot(NULL) == OD_SEC2_LOCKED && od_sec2_boot_uncertain());
    discover();
    uint8_t hello[86];
    decode(hello, sizeof hello, vectors[0].hello);
    CHECK(send(&BLE, hello, sizeof hello) == 0);
    CHECK(send(&BLE, start, sizeof start) == 1 && plain_is(refused, sizeof refused));
    pump_claim(1);
    io_failure = false;
    pump_claim(1);
    CHECK(od_sec2_boot_uncertain());
    const uint8_t status[] = {0, CMD_SEC_STATUS};
    CHECK(send(&BLE, status, sizeof status) == 1 && n0 == 19 && f0[3] == OD_SEC2_STATE_LOCKED);
    CHECK(!(f0[4] & OD_SEC2_SFLAG_CLAIM_V2) && !f0[5] && !f0[6] && !f0[18]);
    pump_claim(1);
    CHECK(!od_sec2_boot_uncertain() && od_sec2_state() == OD_SEC2_CLAIMED);
    CHECK(sec2c_auth(&C, &BLE) == 0 && od_sec2_session_live(&BLE));
#endif
}

#if OD_CAP_BLE_CLAIM_V2
static void request(const char *hex)
{
    uint8_t f[101];
    size_t len = strlen(hex) / 2;
    CHECK(len <= sizeof f);
    decode(f, len, hex);
    clear_capture();
    od_frame_outcome_t result = od_dispatch_frame(&BLE, od_span_make(f, len));
    CHECK(result == (hex == v->ordinary_finish ? OD_FRAME_AUTH_ESTABLISHED : OD_FRAME_AUTH_CONTROL));
}

static void expect_value(const char *hex)
{
    uint8_t expected[101];
    size_t len = strlen(hex) / 2;
    decode(expected, len, hex);
    CHECK(g_sent_n == 1 && g_sent[0].len == len && !memcmp(g_sent[0].data, expected, len));
}

static void select_device(unsigned attempt)
{
    static uint8_t uid[8];
    idle = true;
    fixed_key = reset_pending = borrowed = false;
    setup(false);
    g_app_sec = NULL;
    limits = (struct od_sec2_link){104, 101, 97};
    ++link_instance;
    storage_time += 700000;
    scalar = code_count = closes = puts_count = revocations = rebases = 0;
    v = &vectors[attempt];
    decode(uid, 8, v->uid);
    current_uid = uid;
}

static void begin_claim(unsigned attempt)
{
    select_device(attempt);
    request(v->start);
    storage_time += 180000 - v->remaining_ms;
    pump_claim(4);
    CHECK(reservation && code_count == 1);
    expect_value(v->ready);
}

static void prove(unsigned attempt)
{
    begin_claim(attempt);
    for (unsigned i = 0; i < attempt; ++i) {
        request(vectors[i].wrong);
        pump_claim(2);
        expect_value(vectors[i].mismatch);
    }
    request(v->submit);
    pump_claim(2);
    expect_value(v->proof);
    fixed_key = true;
    request(v->hello);
    pump_claim(1);
    expect_value(v->hello_reply);
}
#endif
