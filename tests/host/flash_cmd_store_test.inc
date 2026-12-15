/* CMD_STORE exchanges use the canonical wire vectors in opendisplay-protocol/tests/store_vectors.json. */
#include "od_hal_crypto.h"
#include "od_sec2_app.h"
#include "od_store_inventory_app.h"
#if OD_CAP_STORE_DISPLAY
#include "od_action.h"
#include "od_store_display.h"
#include "od_hal_i2c.h"
#include "opendisplay_sensor_npm1300.h"
#include "protocol_pending.h"
#endif
#if OD_CAP_STORE_RESET_RETRY || OD_CAP_STORE_RETIRE
#include "od_store_reset.h"
#endif

static const od_store_binding_t s_inventory_bindings[] = {
    { .id = 0xFEu, .kind = OD_STORE_KIND_INTERNAL },
    { .id = 7u, .kind = OD_STORE_KIND_SPI_NOR, .chip_select = 4u, .length = 983040u },
    { .id = 2u, .kind = OD_STORE_KIND_SD, .chip_select = 5u },
};
static od_store_registry_t s_inventory_registry;
static od_store_inventory_snapshot_t s_inventory_raw;
static bool s_inventory_claim_mode;
static uint8_t s_inventory_session_generation;
static uint32_t s_inventory_now_ms;
static uint8_t s_inventory_snapshot_error, s_inventory_open_error, s_inventory_close_error;
static uint8_t s_inventory_read_error_index;
static unsigned s_inventory_snapshots, s_inventory_opens, s_inventory_closes, s_inventory_reads;
static bool s_inventory_open;
#if OD_CAP_STORE_ADOPT
static od_store_inventory_snapshot_t s_inventory_sd = {
    .location = OD_STORE_LOCATION_REMOVABLE, .state = OD_STORE_STATE_ABSENT,
};
static bool s_inventory_sd_open;
/* A pre-existing card layout, its committed slot record and payload, and unrelated bytes. */
static uint8_t s_inventory_sd_image[3][512] = {
    { 'O', 'D', 1u },
    { OD_SLOT_VALID, 0x38u, 0xEFu, 0xA3u, 0x37u, 0xA5u, 0x27u },
    { [511] = 0xA5u },
};
#endif
#if OD_CAP_STORE_DISPLAY
#define DISPLAY_TEST_DIGEST UINT32_C(0x10203040)
enum { DISPLAY_TEST_SLOT = 5u, DISPLAY_TEST_REQUEST_SIZE = 21u };
static bool s_display_fixture;
static od_store_inventory_snapshot_t s_inventory_peer;
static uint8_t s_inventory_open_id;
static uint8_t s_display_detail_role, s_display_detail_availability;
static uint8_t s_display_detail_passes = 1u;
static uint32_t s_display_detail_fingerprint;
#endif
#if OD_CAP_STORE_ERASE
/* Store 7's slots while the erase fixture is active: state, role, H, D and K per index. */
enum { ERASE_TEST_SLOTS = 8u };
typedef struct {
    uint8_t state, role, head;
    uint32_t digest, fingerprint;
} erase_test_slot_t;
static erase_test_slot_t s_erase_slots[ERASE_TEST_SLOTS];
static bool s_erase_fixture, s_erase_held;

static bool erase_fixture_read(uint8_t index, od_store_slot_t *slot,
                               uint8_t detail[OD_STORE_INDEX_DETAIL_SIZE])
{
    CHECK((s_erase_held || s_inventory_open) && index < ERASE_TEST_SLOTS);
    const erase_test_slot_t *entry = &s_erase_slots[index];
    if (slot != NULL) {
        *slot = (od_store_slot_t){ .state = entry->state,
                                   .digest = entry->state == OD_SLOT_VALID ? entry->digest : 0u };
    }
    if (detail != NULL) {
        memset(detail, 0, OD_STORE_INDEX_DETAIL_SIZE);
        detail[0] = index;
        detail[1] = entry->state;
        detail[2] = entry->role;
        detail[3] = entry->head;
        for (unsigned i = 0u; i < 4u; ++i) {
            detail[8u + i] = (uint8_t)(entry->digest >> (8u * i));
            detail[12u + i] = (uint8_t)(entry->fingerprint >> (8u * i));
        }
        detail[5] = entry->state == OD_SLOT_VALID ? 1u : 0u; /* Passes, so a draw can start. */
        detail[16] = 0x7Fu;
        detail[17] = 0x7Fu;
    }
    return true;
}
#endif
#if OD_CAP_STORE_WRITE
/* The qualified upload fixture: a held write lease reads its own store model. */
static bool s_write_held;
static od_store_inventory_snapshot_t s_write_peer;
static bool write_fixture_slot(uint8_t index, od_store_slot_t *out);
static bool write_fixture_detail(uint8_t index, uint8_t out[OD_STORE_INDEX_DETAIL_SIZE]);
#endif
#if OD_CAP_STORE_RESET_REPORT
static unsigned s_inventory_reports;
static uint64_t s_inventory_epoch;
static uint16_t s_inventory_report_count;
#endif

const od_store_registry_t *od_store_inventory_app_registry(void)
{
    return &s_inventory_registry;
}

uint8_t od_store_inventory_app_snapshot(const od_store_binding_t *binding,
                                       od_store_inventory_snapshot_t *out)
{
    ++s_inventory_snapshots;
    CHECK(!s_inventory_open);
    if (s_inventory_snapshot_error != 0u) {
        return s_inventory_snapshot_error;
    }
#if OD_CAP_STORE_WRITE
    if (binding->id == 0xFEu && s_write_peer.proof != 0u) {
        *out = s_write_peer;
        return 0u;
    }
#endif
#if OD_CAP_STORE_DISPLAY
    if (s_display_fixture && binding->id == 0xFEu) {
        *out = s_inventory_peer;
        return 0u;
    }
#endif
    switch (binding->id) {
    case 7u:
        *out = s_inventory_raw;
        break;
    case 2u:
#if OD_CAP_STORE_ADOPT
        *out = s_inventory_sd;
#else
        *out = (od_store_inventory_snapshot_t){
            .location = OD_STORE_LOCATION_REMOVABLE, .state = OD_STORE_STATE_ABSENT,
        };
#endif
        break;
    default:
        *out = (od_store_inventory_snapshot_t){
            .location = OD_STORE_LOCATION_INTERNAL, .state = OD_STORE_STATE_UNKNOWN,
        };
        break;
    }
    return 0u;
}

uint8_t od_store_inventory_app_open(const od_store_binding_t *binding, uint64_t proof)
{
    ++s_inventory_opens;
#if OD_CAP_STORE_ADOPT
    if (binding->id == 2u) {
        CHECK(!s_inventory_open && proof == s_inventory_sd.proof);
        s_inventory_sd_open = s_inventory_open_error == 0u;
        s_inventory_open = s_inventory_sd_open;
        return s_inventory_open_error;
    }
#endif
#if OD_CAP_STORE_DISPLAY
    if (s_display_fixture) {
        CHECK(!s_inventory_open && (binding->id == 7u || binding->id == 0xFEu));
        CHECK(proof == (binding->id == 7u ? s_inventory_raw.proof : s_inventory_peer.proof));
        s_inventory_open_id = binding->id;
    } else
#endif
    {
        CHECK(!s_inventory_open && binding->id == 7u && proof == s_inventory_raw.proof);
    }
    s_inventory_open = s_inventory_open_error == 0u;
    return s_inventory_open_error;
}

uint8_t od_store_inventory_app_close(void)
{
    ++s_inventory_closes;
    CHECK(s_inventory_open);
    s_inventory_open = false;
#if OD_CAP_STORE_ADOPT
    s_inventory_sd_open = false;
#endif
    return s_inventory_close_error;
}

bool od_store_inventory_app_slot(uint8_t index, od_store_slot_t *out)
{
#if OD_CAP_STORE_WRITE
    if (s_write_held) {
        return write_fixture_slot(index, out);
    }
#endif
    ++s_inventory_reads;
#if OD_CAP_STORE_ERASE
    if (s_erase_fixture) {
        return erase_fixture_read(index, out, NULL);
    }
#endif
    CHECK(s_inventory_open);
    if (index == s_inventory_read_error_index) {
        return false;
    }
    *out = (od_store_slot_t){ .state = OD_SLOT_FREE };
#if OD_CAP_STORE_ADOPT
    if (s_inventory_sd_open) {
        CHECK(index == 0u);
        const uint8_t *record = s_inventory_sd_image[1];
        out->state = record[0];
        out->digest = (uint32_t)record[1] | (uint32_t)record[2] << 8u |
                      (uint32_t)record[3] << 16u | (uint32_t)record[4] << 24u;
        return true;
    }
#endif
#if OD_CAP_STORE_DISPLAY
    if (s_display_fixture && index == DISPLAY_TEST_SLOT) {
        *out = (od_store_slot_t){
            .state = OD_SLOT_VALID, .digest = DISPLAY_TEST_DIGEST,
            .width = 8u, .height = 2u, .colour_scheme = OD_COLOR_SCHEME_MONO, .payload_len = 2u,
        };
        return true;
    }
#endif
    if (index == 238u) {
        out->state = OD_SLOT_VALID;
        out->digest = UINT32_C(0x10203040);
    } else if (index == 239u) {
        out->state = 0xF8u;
    }
    return true;
}

bool od_store_inventory_app_detail(uint8_t index, uint8_t out[OD_STORE_INDEX_DETAIL_SIZE])
{
    static const uint8_t detail[] = {
        0xEFu, 0xF8u, 2u, 0xEEu, 1u, 2u, 0x0Au, 0u, 0x40u, 0x30u, 0x20u, 0x10u,
        0xA0u, 0x90u, 0x70u, 0x50u, 0x14u, 0x1Du,
    };
#if OD_CAP_STORE_WRITE
    if (s_write_held) {
        return write_fixture_detail(index, out);
    }
#endif
    ++s_inventory_reads;
#if OD_CAP_STORE_ERASE
    if (s_erase_fixture) {
        return erase_fixture_read(index, NULL, out);
    }
#endif
#if OD_CAP_STORE_DISPLAY
    if (s_display_fixture) {
        const uint8_t image_detail[] = {
            index, OD_SLOT_VALID, s_display_detail_role, index,
            s_display_detail_role == OD_STORE_DISPLAY_HEAD ? 1u : 0u,
            s_display_detail_passes, OD_COLOR_SCHEME_MONO, s_display_detail_availability,
            0x40u, 0x30u, 0x20u, 0x10u,
            (uint8_t)s_display_detail_fingerprint, (uint8_t)(s_display_detail_fingerprint >> 8u),
            (uint8_t)(s_display_detail_fingerprint >> 16u),
            (uint8_t)(s_display_detail_fingerprint >> 24u), 0x7Fu, 0x7Fu,
        };
        CHECK(s_inventory_open && s_inventory_open_id == 0xFEu && index == DISPLAY_TEST_SLOT);
        memcpy(out, image_detail, sizeof image_detail);
        return true;
    }
#endif
    CHECK(s_inventory_open && index == detail[0]);
    memcpy(out, detail, sizeof detail);
    return true;
}

uint16_t od_store_inventory_app_att_mtu(const od_reply_t *rp)
{
    CHECK(rp->origin == OD_ORIGIN_BLE);
    return s_mtu;
}

#if OD_CAP_STORE_RESET_REPORT
uint8_t od_store_inventory_app_reset_report(uint16_t start, uint8_t capacity,
                                           od_store_reset_page_t *out)
{
    static const uint8_t records[][3] = {
        { 2u, OD_STORE_BACKEND_SD, OD_STORE_RESET_ABSENT },
        { 7u, OD_STORE_BACKEND_RAW, OD_STORE_RESET_VERIFIED },
        { 0xFEu, OD_STORE_BACKEND_RAW, OD_STORE_RESET_ABSENT },
    };
    ++s_inventory_reports;
    out->epoch = s_inventory_epoch;
    out->count = s_inventory_report_count;
    out->flags = s_inventory_epoch == 0u ? 0u : OD_STORE_REPORT_INCOMPLETE;
    for (uint8_t i = 0u; i < capacity && start + i < out->count; ++i) {
        out->records[i].id = records[start + i][0];
        out->records[i].backend = records[start + i][1];
        out->records[i].outcome = records[start + i][2];
    }
    return 0u;
}

#endif

#if OD_CAP_STORE_RESET_RETRY || OD_CAP_STORE_RETIRE
static unsigned s_recovery_calls;
static uint8_t s_recovery_error;

uint8_t od_store_reset_recover_entry(uint8_t sub, const od_cmd_ctx_t *ctx, uint64_t epoch,
                                     uint16_t index, bool reply_fits)
{
    ++s_recovery_calls;
    CHECK(ctx->was_protected && ctx->rp.origin == OD_ORIGIN_BLE);
    const bool retry = sub == OD_STORE_RESET_RETRY;
    CHECK(retry ? OD_CAP_STORE_RESET_RETRY : OD_CAP_STORE_RETIRE && sub == OD_STORE_RETIRE);
    if (epoch != (retry ? UINT64_C(0x0102030405060708) : UINT64_C(0x0102030405060709))) {
        return OD_ERR_STORE_STALE;
    }
    if (index != (retry ? 0u : 2u)) {
        return OD_ERR_STORE_CONFLICT;
    }
    return reply_fits ? s_recovery_error : OD_ERR_STORE_MTU;
}
#endif

void od_sec2_app_claim_mode(struct od_sec2_claim_mode *out)
{
    *out = (struct od_sec2_claim_mode){ .active = s_inventory_claim_mode };
}

bool od_sec2_session_snapshot(const od_reply_t *rp, uint8_t sid[16],
                              uint32_t *now_ms, uint32_t *remaining_ms)
{
    if (rp->origin != OD_ORIGIN_BLE || !s_sealed) {
        return false;
    }
    memset(sid, s_inventory_session_generation, 16u);
    if (now_ms != NULL) {
        *now_ms = s_inventory_now_ms;
    }
    if (remaining_ms != NULL) {
        *remaining_ms = 1000u;
    }
    return true;
}

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    const uint8_t seed[] = { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u };

    CHECK(len == sizeof seed);
    if (len != sizeof seed) {
        return OD_HAL_CRYPTO_ERROR;
    }
    memcpy(buf, seed, len);
    return OD_HAL_CRYPTO_OK;
}

static od_cmd_result_t send_store(const od_reply_t *rp, bool protected, od_span_t request)
{
    od_tx_reservation_t reservation;
    CHECK(request.n >= 2u && request.p[0] == 0x00u && request.p[1] == 0x58u);
    s_reply_calls = 0u;
    CHECK(od_txq_reserve(1u, &reservation) == OD_TXQ_OK);
    const uint16_t wire_len = (uint16_t)(request.n + (protected ? OD_SEC2_H2D_MIN : 0u));
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(*rp, &reservation, wire_len, protected);
    const od_cmd_result_t result = od_cmd_store(&ctx, od_span_drop(request, 2u));
    od_txq_release(&reservation);
    (void)od_txq_process();
    return result;
}

static void expect_store(const od_reply_t *rp, bool protected, od_span_t request,
                         od_span_t expected)
{
    CHECK(send_store(rp, protected, request) == (expected.p[0] == 0x00u ? OD_CMD_OK : OD_CMD_NACK));
    const uint16_t overhead = rp->origin == OD_ORIGIN_BLE && s_sealed ? OD_SEC2_D2H_OVERHEAD : 0u;
    CHECK(s_reply_calls == 1u && s_reply_len == expected.n + overhead &&
          memcmp(s_reply + overhead, expected.p, expected.n) == 0);
}

#if OD_STORE_ORDERED_NAV && OD_CAP_STORE_RESET_RETRY && OD_CAP_STORE_RETIRE
#define STORE_TEST_CAPS "\x0F\x00"
#elif OD_CAP_STORE_RESET_RETRY && OD_CAP_STORE_RETIRE
#define STORE_TEST_CAPS "\x07\x00"
#elif OD_CAP_STORE_RESET_RETRY
#define STORE_TEST_CAPS "\x03\x00"
#elif OD_CAP_STORE_RETIRE
#define STORE_TEST_CAPS "\x05\x00"
#elif OD_CAP_STORE_RESET_REPORT
#define STORE_TEST_CAPS "\x01\x00"
#else
#define STORE_TEST_CAPS "\x00\x00"
#endif
#define STORE_FRAME(bytes) od_span_make((const uint8_t *)(bytes), sizeof(bytes) - 1u)
#define STORE_EXCHANGE(request, reply) \
    expect_store(&rp, s_sealed, STORE_FRAME(request), STORE_FRAME(reply))

static void test_store_slot_pages(od_reply_t rp)
{
    const char slots[] = "\x00\x58\x03\x07\x11\x22\x33\x44\x55\x66\x77\x88\xEE\x02";
    const char detail[] = "\x00\x58\x04\x07\x11\x22\x33\x44\x55\x66\x77\x88\xEF";

    CASE("qualified slot frames preserve canonical list and detail bytes");
    STORE_EXCHANGE(slots,
        "\x00\x58\x03\x07\x11\x22\x33\x44\x55\x66\x77\x88\xEE\x02"
        "\xEE\xFC\x40\x30\x20\x10\xEF\xF8\x00\x00\x00\x00");
    STORE_EXCHANGE("\x00\x58\x03\x07\x11\x22\x33\x44\x55\x66\x77\x88\xF0\x02",
        "\x00\x58\x03\x07\x11\x22\x33\x44\x55\x66\x77\x88\xF0\x00");
    STORE_EXCHANGE(detail,
        "\x00\x58\x04\x07\x11\x22\x33\x44\x55\x66\x77\x88\xEF\xF8\x02\xEE\x01"
        "\x02\x0A\x00\x40\x30\x20\x10\xA0\x90\x70\x50\x14\x1D");

    CASE("small ATT budget trims a page and protects the detail boundary");
    s_mtu = 23u;
    STORE_EXCHANGE(slots,
        "\x00\x58\x03\x07\x11\x22\x33\x44\x55\x66\x77\x88\xEE\x01"
        "\xEE\xFC\x40\x30\x20\x10");
    --s_mtu;
    STORE_EXCHANGE(slots, "\xFF\x58\x0D\x03");
    s_mtu = 32u;
    STORE_EXCHANGE(detail, "\xFF\x58\x0D\x04");
    s_mtu = 247u;

    CASE("slot page IO refuses the whole page even after one successful row");
    s_inventory_read_error_index = 239u;
    STORE_EXCHANGE(slots, "\xFF\x58\x0A\x03");
    s_inventory_read_error_index = UINT8_MAX;

    CASE("live contention prevents access and stale takes precedence over busy");
    s_inventory_open_error = OD_ERR_STORE_BUSY;
    const unsigned reads = s_inventory_reads;
    STORE_EXCHANGE(slots, "\xFF\x58\x07\x03");
    const unsigned opens = s_inventory_opens;
    STORE_EXCHANGE("\x00\x58\x03\x07\x01\x22\x33\x44\x55\x66\x77\x88\xEE\x02",
                   "\xFF\x58\x05\x03");
    CHECK(s_inventory_reads == reads && s_inventory_opens == opens);
    s_inventory_open_error = 0u;

    CASE("valid canonical detail index outside the current slot geometry");
    s_inventory_raw.slot_count = 1u;
    STORE_EXCHANGE(detail, "\xFF\x58\x08\x04");
    s_inventory_raw.slot_count = 240u;

    CASE("loss of continuity at close refuses otherwise complete reads");
    s_inventory_close_error = OD_ERR_STORE_STALE;
    STORE_EXCHANGE(slots, "\xFF\x58\x05\x03");
    s_inventory_close_error = 0u;
    const unsigned opens_after_stale = s_inventory_opens;
    STORE_EXCHANGE(slots, "\xFF\x58\x05\x03");
    CHECK(s_inventory_opens == opens_after_stale && !s_inventory_open);
}

static void read_store_binding(const od_reply_t *rp, char binding[OD_STORE_BINDING_SIZE])
{
    const unsigned overhead = s_sealed ? OD_SEC2_D2H_OVERHEAD : 0u;
    const char unavailable[OD_STORE_BINDING_SIZE] = {0};

    CHECK(send_store(rp, s_sealed, STORE_FRAME("\x00\x58\x02\x07")) == OD_CMD_OK);
    CHECK(s_reply_calls == 1u && s_reply_len == 34u + overhead);
    memcpy(binding, s_reply + overhead + 26u, OD_STORE_BINDING_SIZE);
    CHECK(memcmp(binding, unavailable, OD_STORE_BINDING_SIZE) != 0);
}

static void test_store_binding_lifetime(od_reply_t rp)
{
    char slot_request[] = "\x00\x58\x03\x07\x00\x00\x00\x00\x00\x00\x00\x00\xF0\x01";
    char fresh_binding[OD_STORE_BINDING_SIZE];

    CASE("a current binding distinguishes recovery, transient unavailability, and unsupported reads");
    read_store_binding(&rp, &slot_request[4]);
    const unsigned opens = s_inventory_opens;
    s_inventory_raw.state = OD_STORE_STATE_QUARANTINED;
    STORE_EXCHANGE(slot_request, "\xFF\x58\x0B\x03");
    s_inventory_raw.state = OD_STORE_STATE_READ_ONLY;
    s_inventory_snapshot_error = OD_ERR_STORE_UNAVAILABLE;
    STORE_EXCHANGE(slot_request, "\xFF\x58\x04\x03");
    s_inventory_snapshot_error = 0u;
    const uint16_t flags = s_inventory_raw.flags;
    s_inventory_raw.flags &= (uint16_t)~OD_STORE_FLAG_SLOT_LIST;
    STORE_EXCHANGE(slot_request, "\xFF\x58\x02\x03");
    s_inventory_raw.flags = flags;
    CHECK(s_inventory_opens == opens);

    CASE("media replacement makes the previous binding stale and INFO gives a fresh one");
    ++s_inventory_raw.proof;
    STORE_EXCHANGE(slot_request, "\xFF\x58\x05\x03");
    read_store_binding(&rp, fresh_binding);
    CHECK(memcmp(&slot_request[4], fresh_binding, sizeof fresh_binding) != 0);
    STORE_EXCHANGE(slot_request, "\xFF\x58\x05\x03");
    memcpy(&slot_request[4], fresh_binding, sizeof fresh_binding);
    CHECK(send_store(&rp, false, STORE_FRAME(slot_request)) == OD_CMD_OK);

    CASE("reconnecting with the same BLE tag discards the old binding");
    od_store_inventory_invalidate_bindings();
    STORE_EXCHANGE(slot_request, "\xFF\x58\x05\x03");
    read_store_binding(&rp, fresh_binding);
    CHECK(memcmp(&slot_request[4], fresh_binding, sizeof fresh_binding) != 0);

    CASE("changing the sealed session on the same BLE tag discards the old binding");
    s_sealed = true;
    read_store_binding(&rp, &slot_request[4]);
    const unsigned sealed_opens = s_inventory_opens;
    ++s_inventory_session_generation;
    STORE_EXCHANGE(slot_request, "\xFF\x58\x05\x03");
    CHECK(s_inventory_opens == sealed_opens);
    read_store_binding(&rp, fresh_binding);
    CHECK(memcmp(&slot_request[4], fresh_binding, sizeof fresh_binding) != 0);
    s_sealed = false;
}

static void test_store_reset_report(od_reply_t rp)
{
    const char report[] = "\x00\x58\x0C\x00\x00\x02";

#if OD_CAP_STORE_RESET_REPORT
    CASE("reset report verifies owner before examining the request or report");
    STORE_EXCHANGE(report, "\xFF\x58\x06\x0C");
    STORE_EXCHANGE("\x00\x58\x0C", "\xFF\x58\x06\x0C");
    CHECK(s_inventory_reports == 0u);

    s_sealed = true;
    expect_store(&rp, false, STORE_FRAME(report), STORE_FRAME("\xFF\x58\x06\x0C"));
    s_inventory_claim_mode = true;
    STORE_EXCHANGE(report, "\xFF\x58\x06\x0C");
    s_inventory_claim_mode = false;
    const od_reply_t lan = { OD_ORIGIN_LAN_TLS, 1u };
    expect_store(&lan, true, STORE_FRAME(report), STORE_FRAME("\xFF\x58\x06\x0C"));
    CHECK(s_inventory_reports == 0u);

    CASE("the live sealed owner gets canonical empty, first, and tail report pages");
    STORE_EXCHANGE(report, "\x00\x58\x0C\x00\x00\x00\x00\x00\x00\x00\x00\x00\xFF\xFF\x00");
    STORE_EXCHANGE("\x00\x58\x0C\x02\x00\x02\x00", "\xFF\x58\x01\x0C");
    STORE_EXCHANGE("\x00\x58\x0C\xFF\xFF\x02", "\xFF\x58\x01\x0C");
    s_inventory_epoch = UINT64_C(0x0102030405060708);
    s_inventory_report_count = 3u;
    STORE_EXCHANGE(report,
        "\x00\x58\x0C\x08\x07\x06\x05\x04\x03\x02\x01\x01\x02\x00\x02"
        "\x02\x02\x02\x07\x01\x00");
    STORE_EXCHANGE("\x00\x58\x0C\x02\x00\x02",
        "\x00\x58\x0C\x08\x07\x06\x05\x04\x03\x02\x01\x01\xFF\xFF\x01"
        "\xFE\x01\x02");

    CASE("sealed report obeys the same single-frame page budget");
    s_mtu = 38u;
    STORE_EXCHANGE(report,
        "\x00\x58\x0C\x08\x07\x06\x05\x04\x03\x02\x01\x01\x01\x00\x01\x02\x02\x02");
    --s_mtu;
    STORE_EXCHANGE(report, "\xFF\x58\x0D\x0C");
    s_mtu = 247u;

    CASE("report stays available to the current owner after reclaim");
    s_sealed = false;
    STORE_EXCHANGE(report, "\xFF\x58\x06\x0C");
    ++s_inventory_session_generation;
    s_sealed = true;
    STORE_EXCHANGE("\x00\x58\x0C\x02\x00\x02",
        "\x00\x58\x0C\x08\x07\x06\x05\x04\x03\x02\x01\x01\xFF\xFF\x01"
        "\xFE\x01\x02");
#else
    CASE("the sealed owner cannot read a report on a build without reporting");
    s_sealed = true;
    STORE_EXCHANGE(report, "\xFF\x58\x02\x0C");
    STORE_EXCHANGE("\x00\x58\x0C", "\xFF\x58\x01\x0C");
#endif
    s_sealed = false;
}

static void test_store_recovery(od_reply_t rp)
{
    const char retry[] = "\x00\x58\x0D\x08\x07\x06\x05\x04\x03\x02\x01\x00\x00";
    const char retire[] = "\x00\x58\x0E\x09\x07\x06\x05\x04\x03\x02\x01\x02\x00";

    CASE("recovery verifies the sealed BLE owner before parsing");
    STORE_EXCHANGE("\x00\x58\x0D", "\xFF\x58\x06\x0D");
    STORE_EXCHANGE(retire, "\xFF\x58\x06\x0E");
    const od_reply_t lan = { OD_ORIGIN_LAN_TLS, 1u };
    s_sealed = true;
    expect_store(&lan, true, STORE_FRAME(retry), STORE_FRAME("\xFF\x58\x06\x0D"));
    s_inventory_claim_mode = true;
    STORE_EXCHANGE(retire, "\xFF\x58\x06\x0E");
    s_inventory_claim_mode = false;

    CASE("recovery requires an exact epoch and entry frame");
    STORE_EXCHANGE("\x00\x58\x0D\x08\x07\x06\x05\x04\x03\x02\x01\x00",
                   "\xFF\x58\x01\x0D");
    STORE_EXCHANGE("\x00\x58\x0E\x09\x07\x06\x05\x04\x03\x02\x01\x02\x00\x00",
                   "\xFF\x58\x01\x0E");
    STORE_EXCHANGE("\x00\x58\x0D\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00",
                   "\xFF\x58\x01\x0D");
    STORE_EXCHANGE("\x00\x58\x0E\x09\x07\x06\x05\x04\x03\x02\x01\xFF\xFF",
                   "\xFF\x58\x01\x0E");
#if OD_CAP_STORE_RESET_RETRY || OD_CAP_STORE_RETIRE
    CHECK(s_recovery_calls == 0u);
#endif

#if OD_CAP_STORE_RESET_RETRY
    CASE("retry validates the report entry before requiring room for the sealed ACK");
    s_mtu = 13u + 3u + OD_SEC2_D2H_OVERHEAD - 1u;
    STORE_EXCHANGE("\x00\x58\x0D\x07\x07\x06\x05\x04\x03\x02\x01\x00\x00",
                   "\xFF\x58\x05\x0D");
    STORE_EXCHANGE("\x00\x58\x0D\x08\x07\x06\x05\x04\x03\x02\x01\x01\x00",
                   "\xFF\x58\x08\x0D");
    STORE_EXCHANGE(retry, "\xFF\x58\x0D\x0D");
    ++s_mtu;
    STORE_EXCHANGE(retry, retry);
    CHECK(s_recovery_calls == 4u);
    s_mtu = 247u;
#else
    STORE_EXCHANGE(retry, "\xFF\x58\x02\x0D");
#endif

#if OD_CAP_STORE_RETIRE
    CASE("retirement validates the report entry before requiring room for the sealed ACK");
    const unsigned calls = s_recovery_calls;
    s_mtu = 13u + 3u + OD_SEC2_D2H_OVERHEAD - 1u;
    STORE_EXCHANGE("\x00\x58\x0E\x08\x07\x06\x05\x04\x03\x02\x01\x02\x00",
                   "\xFF\x58\x05\x0E");
    STORE_EXCHANGE("\x00\x58\x0E\x09\x07\x06\x05\x04\x03\x02\x01\x03\x00",
                   "\xFF\x58\x08\x0E");
    STORE_EXCHANGE(retire, "\xFF\x58\x0D\x0E");
    ++s_mtu;

    CASE("retirement forwards action errors and echoes only a successful result");
    s_recovery_error = OD_ERR_STORE_CONFIRMATION;
    STORE_EXCHANGE(retire, "\xFF\x58\x0C\x0E");
    s_recovery_error = 0u;
    STORE_EXCHANGE(retire, retire);
    CHECK(s_recovery_calls == calls + 5u);
    s_mtu = 247u;
#else
    STORE_EXCHANGE(retire, "\xFF\x58\x02\x0E");
#endif
    s_sealed = false;
}

static void test_store_inventory(od_reply_t rp)
{
    const unsigned erases = s_erase_attempts, programs = s_program_attempts, saves = s_saves;
    const unsigned reloads = s_reloads, wakes = s_wakes;
    const od_span_t empty = od_span_make(NULL, 0u);

    CASE("canonical enumeration sorts configured IDs and advertises the enabled reset operations");
    CHECK(od_store_registry_init(&s_inventory_registry, s_inventory_bindings,
                                sizeof s_inventory_bindings / sizeof s_inventory_bindings[0], 2u));
    STORE_EXCHANGE("\x00\x58\x01\x00\x02", "\x00\x58\x01" STORE_TEST_CAPS "\x08\x02\x02\x07");
    STORE_EXCHANGE("\x00\x58\x01\x08\x02", "\x00\x58\x01" STORE_TEST_CAPS "\xFF\x01\xFE");
    STORE_EXCHANGE("\x00\x58\x01\xFF\x02", "\x00\x58\x01" STORE_TEST_CAPS "\xFF\x00");
    CHECK(s_inventory_snapshots == 0u && s_inventory_opens == 0u);

    CASE("LIST advertises SLIDESHOW only on a build with ordered navigation");
    CHECK(((s_reply[3] & OD_STORE_CAP_SLIDESHOW) != 0u) == (OD_STORE_ORDERED_NAV != 0));

    CASE("sealed enumeration uses the available ATT reply budget");
    s_sealed = true;
    s_mtu = 28u;
    STORE_EXCHANGE("\x00\x58\x01\x00\x02", "\x00\x58\x01" STORE_TEST_CAPS "\x03\x01\x02");
    --s_mtu;
    STORE_EXCHANGE("\x00\x58\x01\x00\x02", "\xFF\x58\x0D\x01");
    s_mtu = 247u;
    s_sealed = false;

    CASE("canonical malformed and unsupported requests do not consult media");
    STORE_EXCHANGE("\x00\x58", "\xFF\x58\x01\x00");
    STORE_EXCHANGE("\x00\x58\x80", "\xFF\x58\x02\x80");
    STORE_EXCHANGE("\x00\x58\x02\x07\x00", "\xFF\x58\x01\x02");
    STORE_EXCHANGE("\x00\x58\x01\x00\x00", "\xFF\x58\x01\x01");
    STORE_EXCHANGE("\x00\x58\x01\x00\x21", "\xFF\x58\x01\x01");
    STORE_EXCHANGE("\x00\x58\x02\xFF", "\xFF\x58\x01\x02");
    STORE_EXCHANGE("\x00\x58\x02\x03", "\xFF\x58\x03\x02");
    STORE_EXCHANGE("\x00\x58\x05", "\xFF\x58\x06\x05");
    STORE_EXCHANGE("\x00\x58\x07", "\xFF\x58\x02\x07");
    s_sealed = true;
#if !OD_CAP_STORE_ADOPT
    STORE_EXCHANGE("\x00\x58\x05\x07\x11\x22\x33\x44\x55\x66\x77\x88",
                   "\xFF\x58\x02\x05");
#endif
#if !OD_CAP_STORE_INITIALIZE
    STORE_EXCHANGE("\x00\x58\x06\x07\x11\x22\x33\x44\x55\x66\x77\x88\x01",
                   "\xFF\x58\x02\x06");
    STORE_EXCHANGE("\x00\x58\x06\x07\x11\x22\x33\x44\x55\x66\x77\x88", "\xFF\x58\x02\x06");
    STORE_EXCHANGE("\x00\x58\x07\x07\x11\x22\x33\x44\x55\x66\x77\x88"
                   "\x0D\x1C\x2B\x3A\x49\x58\x67\x76", "\xFF\x58\x02\x07");
#endif
#if !OD_CAP_STORE_ERASE
    STORE_EXCHANGE("\x00\x58\x0A\x07\x11\x22\x33\x44\x55\x66\x77\x88\xEE"
                   "\xFC\x40\x30\x20\x10\xA0\x90\x70\x50", "\xFF\x58\x02\x0A");
    STORE_EXCHANGE("\x00\x58\x0B\x07\x11\x22\x33\x44\x55\x66\x77\x88", "\xFF\x58\x02\x0B");
#endif
#if !OD_CAP_STORE_DISPLAY
    STORE_EXCHANGE("\x00\x58\x09\x07\x11\x22\x33\x44\x55\x66\x77\x88\x05"
                   "\x40\x30\x20\x10\x00\x00\x00\x00", "\xFF\x58\x02\x09");
#endif
    s_sealed = false;
    STORE_EXCHANGE("\x00\x58\x04\x07\x00\x00\x00\x00\x00\x00\x00\x00\xEF",
                   "\xFF\x58\x01\x04");
    CHECK(s_inventory_snapshots == 0u && s_inventory_opens == 0u);

    CASE("an absent SD legacy location still appears and does not redirect to raw");
    STORE_EXCHANGE("\x00\x58\x02\x02",
        "\x00\x58\x02\x02\x02\x04\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00"
        "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00");
    CHECK(s_inventory_opens == 0u);

    CASE("canonical read-only raw INFO masks unimplemented adoption and writes");
    s_inventory_raw = (od_store_inventory_snapshot_t){
        .proof = 9u,
        .frame_bytes = 4032u, .stride_bytes = 4096u, .region_bytes = 983040u, .erase_bytes = 4096u,
        .flags = OD_STORE_FLAG_SLOT_LIST | OD_STORE_FLAG_SLOT_DETAIL | OD_STORE_FLAG_ADOPT |
                 OD_STORE_FLAG_WRITE_DIRECT | OD_STORE_FLAG_DISPLAY,
        .location = OD_STORE_LOCATION_MODULE, .state = OD_STORE_STATE_READ_ONLY, .slot_count = 240u,
    };
    STORE_EXCHANGE("\x00\x58\x02\x07",
        "\x00\x58\x02\x07\x01\x02\x05\x06\x00\xF0\xC0\x0F\x00\x00\x00\x10\x00"
        "\x00\x00\x00\x0F\x00\x00\x10\x00\x00\x11\x22\x33\x44\x55\x66\x77\x88");
    s_inventory_read_error_index = UINT8_MAX;
    test_store_slot_pages(rp);
    test_store_binding_lifetime(rp);

    CASE("an UNKNOWN layout on a part of verified capacity still reports that region");
    s_inventory_raw = (od_store_inventory_snapshot_t){
        .region_bytes = 983040u, .erase_bytes = 4096u,
        .location = OD_STORE_LOCATION_MODULE, .state = OD_STORE_STATE_UNKNOWN,
    };
    STORE_EXCHANGE("\x00\x58\x02\x07",
        "\x00\x58\x02\x07\x01\x02\x07\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
        "\x00\x00\x00\x0F\x00\x00\x10\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00");

    CASE("an ABSENT raw location reports no geometry");
    s_inventory_raw.state = OD_STORE_STATE_ABSENT;
    STORE_EXCHANGE("\x00\x58\x02\x07",
        "\x00\x58\x02\x07\x01\x02\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
        "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00");

    CASE("blank raw geometry is distinct from an absent SD socket");
    s_inventory_raw = (od_store_inventory_snapshot_t){
        .region_bytes = 983040u, .erase_bytes = 4096u, .flags = OD_STORE_FLAG_INITIALIZE,
        .location = OD_STORE_LOCATION_MODULE, .state = OD_STORE_STATE_BLANK,
    };
    STORE_EXCHANGE("\x00\x58\x02\x07",
        "\x00\x58\x02\x07\x01\x02\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
        "\x00\x00\x00\x0F\x00\x00\x10\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00");
    test_store_reset_report(rp);
    test_store_recovery(rp);

    CASE("legacy unmounted INFO survives qualified discovery without NOR or config writes");
    EXPECT(od_cmd_app_flash_info, empty, OD_CMD_OK, 0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    CHECK(s_program_attempts == programs && s_erase_attempts == erases);
    CHECK(s_saves == saves && s_reloads == reloads && s_wakes == wakes);
    CHECK(!s_inventory_open && s_inventory_closes != 0u);
}

#if OD_CAP_STORE_DISPLAY
static bool s_display_busy, s_display_prepare_fail;
static bool s_display_invalidate_in_prepare, s_display_invalidate_in_draw;
static unsigned s_display_checks, s_display_prepares, s_display_passes, s_display_finishes;
static unsigned s_display_fail_pass, s_display_next_pass, s_display_completions;
static uint32_t s_display_completion_ms, s_display_pass_ms, s_display_finish_ms;
static uint8_t s_display_staged_store, s_display_last_draw;

void od_action_slot_done(uint32_t now_ms)
{
    CHECK(now_ms == od_hal_uptime_ms() && !s_inventory_open);
    s_display_completion_ms = now_ms;
    ++s_display_completions;
}

bool od_store_display_app_busy(void)
{
    return s_display_busy;
}

uint8_t od_store_display_app_check(const od_store_display_identity_t *image)
{
    ++s_display_checks;
    CHECK(s_inventory_open && s_inventory_open_id == image->ref.store_id);
    CHECK(image->ref.slot == DISPLAY_TEST_SLOT);
    return 0u;
}

bool od_store_display_app_prepare(const od_store_display_identity_t *image)
{
    ++s_display_prepares;
    CHECK(s_inventory_open && s_inventory_open_id == image->ref.store_id);
    CHECK(s_display_staged_store == 0u && !s_raw_spi_active);
    s_display_staged_store = s_inventory_open_id;
    s_display_next_pass = 0u;
    if (s_display_invalidate_in_prepare) {
        od_store_display_invalidate(image->ref.store_id, image->proof);
    }
    return !s_display_prepare_fail;
}

bool od_store_display_app_draw_pass(const od_store_display_identity_t *image, uint8_t pass)
{
    od_store_display_identity_t glass;

    ++s_display_passes;
    CHECK(s_inventory_open && s_inventory_open_id == image->ref.store_id && !s_raw_spi_active);
    CHECK(s_display_staged_store == image->ref.store_id && pass == s_display_next_pass);
    ++s_display_next_pass;
    CHECK(!od_store_display_glass(&glass));
    s_display_last_draw = s_display_staged_store;
    s_now_ms += s_display_pass_ms;
    if (s_display_invalidate_in_draw) {
        od_store_display_invalidate(image->ref.store_id, image->proof);
    }
    return pass + 1u != s_display_fail_pass;
}

void od_store_display_app_finish(void)
{
    ++s_display_finishes;
    CHECK(s_display_staged_store != 0u && s_inventory_open_id == s_display_staged_store &&
          s_inventory_open);
    s_display_staged_store = 0u;
    s_now_ms += s_display_finish_ms;
}

static void read_display_binding(const od_reply_t *rp, uint8_t id,
                                 uint8_t token[OD_STORE_BINDING_SIZE], bool display)
{
    const uint8_t info[] = { 0u, 0x58u, 0x02u, id };
    CHECK(send_store(rp, true, od_span_make(info, sizeof info)) == OD_CMD_OK);
    CHECK(s_reply_calls == 1u && s_reply_len == 34u + OD_SEC2_D2H_OVERHEAD);
    const uint8_t *reply = s_reply + OD_SEC2_D2H_OVERHEAD;
    CHECK(reply[3] == id && ((reply[8] & (OD_STORE_FLAG_DISPLAY >> 8u)) != 0u) == display);
    memcpy(token, reply + 26u, OD_STORE_BINDING_SIZE);
}

static void expect_display(const od_reply_t *rp, const uint8_t request[DISPLAY_TEST_REQUEST_SIZE],
                           uint8_t error)
{
    uint8_t reply[13] = { 0u, 0x58u, 0x09u };

    memcpy(reply + 3u, request + 3u, 10u);
    if (error != 0u) {
        reply[0] = 0xFFu;
        reply[2] = error;
        reply[3] = 0x09u;
    }
    expect_store(rp, s_sealed, od_span_make(request, DISPLAY_TEST_REQUEST_SIZE),
                 od_span_make(reply, error == 0u ? sizeof reply : 4u));
}

static void expect_glass(uint8_t id, uint8_t role, uint32_t fingerprint)
{
    od_store_display_identity_t glass = { 0 };

    CHECK(od_store_display_glass(&glass));
    CHECK(glass.ref.store_id == id && glass.ref.slot == DISPLAY_TEST_SLOT);
    CHECK(glass.proof == (id == 7u ? s_inventory_raw.proof : s_inventory_peer.proof));
    CHECK(glass.digest == DISPLAY_TEST_DIGEST && glass.role == role &&
          glass.fingerprint == fingerprint);
}

static unsigned s_hibernate_writes;

void k_msleep(int32_t ms)
{
    CHECK(ms == 1);
}

int od_hal_i2c_write(uint8_t bus_id, uint8_t addr7, const uint8_t *data, uint16_t len)
{
    CHECK(bus_id == 1u && addr7 == 0x6Bu && len >= 3u);
    ++s_hibernate_writes;
    if (data[0] == 0x0Bu) {
        CHECK(s_hibernate_writes == 3u && data[1] == 0u && data[2] == 1u);
        CHECK(!od_store_display_pending());
    } else {
        CHECK(s_hibernate_writes < 3u && data[0] == 0x07u);
        CHECK(od_store_display_pending());
    }
    return OD_HAL_I2C_OK;
}

#if !OD_STORE_ORDERED_NAV
static void test_store_display(od_reply_t rp)
{
    uint8_t raw[DISPLAY_TEST_REQUEST_SIZE] = {
        0u, 0x58u, 0x09u, 7u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        DISPLAY_TEST_SLOT, 0x40u, 0x30u, 0x20u, 0x10u,
    };
    uint8_t peer[DISPLAY_TEST_REQUEST_SIZE];
    const unsigned programs = s_program_attempts, erases = s_erase_attempts;
    const unsigned legacy_refreshes = s_refreshes;
    od_store_display_identity_t glass;

    s_display_fixture = true;
    CHECK(od_store_registry_init(&s_inventory_registry, s_inventory_bindings,
                                 sizeof s_inventory_bindings / sizeof s_inventory_bindings[0], 7u));
    od_slideshow_reset();
    s_inventory_raw = (od_store_inventory_snapshot_t){
        .proof = 42u, .flags = OD_STORE_FLAG_DISPLAY | OD_STORE_FLAG_SLOT_LIST,
        .slot_count = 8u, .state = OD_STORE_STATE_READ_ONLY,
    };
    s_inventory_peer = s_inventory_raw;
    s_inventory_peer.flags |= OD_STORE_FLAG_SLOT_DETAIL | OD_STORE_FLAG_ADOPTED;

    CASE("qualified DISPLAY requires the sealed owner and adoption");
    const unsigned snapshots = s_inventory_snapshots;
    const unsigned opens = s_inventory_opens;
    STORE_EXCHANGE("\x00\x58\x09", "\xFF\x58\x06\x09");
    CHECK(s_inventory_snapshots == snapshots && s_inventory_opens == opens);
    s_sealed = true;
    STORE_EXCHANGE("\x00\x58\x09", "\xFF\x58\x01\x09");
    read_display_binding(&rp, raw[3], &raw[4], false);
    expect_display(&rp, raw, OD_ERR_STORE_FORBIDDEN);
    CHECK(s_inventory_opens == opens && !od_store_display_pending());

    s_inventory_raw.flags |= OD_STORE_FLAG_ADOPTED;
    read_display_binding(&rp, raw[3], &raw[4], true);
    memcpy(peer, raw, sizeof peer);
    peer[3] = 0xFEu;
    read_display_binding(&rp, peer[3], &peer[4], true);

    CASE("qualified DISPLAY queues while its ACK is backpressured");
    s_radio_retry = true;
    CHECK(send_store(&rp, true, od_span_make(raw, sizeof raw)) == OD_CMD_OK);
    CHECK(s_reply_calls == 0u && od_txq_depth() == 1u && od_store_display_pending());
    CHECK(s_display_completions == 0u && opendisplay_display_config_busy());
    CHECK(od_slideshow_cursor() == DISPLAY_TEST_SLOT && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    opendisplay_display_service();
    CHECK(od_store_display_pending() && s_display_prepares == 0u);
    s_radio_retry = false;
    CHECK(od_txq_process() == 1u);
    CHECK(s_reply_len == 13u + OD_SEC2_D2H_OVERHEAD &&
          memcmp(s_reply + OD_SEC2_D2H_OVERHEAD, raw, 13u) == 0);

    CASE("raw SPI defers the pending draw and a refused DISPLAY preserves it");
    CHECK(opendisplay_display_spi_raw_open(false) == 0 && s_raw_spi_active);
    const unsigned opens_during_raw = s_inventory_opens;
    expect_display(&rp, peer, OD_ERR_STORE_BUSY);
    CHECK(s_inventory_opens == opens_during_raw && od_store_display_pending());
    opendisplay_display_service();
    CHECK(od_store_display_pending() && s_display_prepares == 0u);
    opendisplay_display_spi_raw_close();
    CHECK(!s_raw_spi_active && !s_inventory_open);

    s_display_busy = true;
    expect_display(&rp, peer, OD_ERR_STORE_BUSY);
    CHECK(!od_store_display_service() && od_store_display_pending());
    s_display_busy = false;
    peer[13] ^= 1u;
    expect_display(&rp, peer, OD_ERR_STORE_CONFLICT);
    peer[13] ^= 1u;
    opendisplay_display_service();
    CHECK(!od_store_display_pending() && !opendisplay_display_config_busy());
    CHECK(s_display_last_draw == 7u && s_display_passes == 1u && s_display_finishes == 1u &&
          s_display_completions == 1u);
    CHECK(od_slideshow_panel_slot() == DISPLAY_TEST_SLOT);
    expect_glass(7u, OD_STORE_DISPLAY_ORDINARY, 0u);

    CASE("the same slot and digest on a legacy-map store changes glass identity");
    s_display_detail_availability = 8u;
    expect_display(&rp, peer, 0u);
    expect_glass(7u, OD_STORE_DISPLAY_ORDINARY, 0u);
    CHECK(od_store_display_service() && s_display_last_draw == 0xFEu && s_display_passes == 2u);
    CHECK(od_slideshow_cursor() == DISPLAY_TEST_SLOT && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    expect_glass(0xFEu, OD_STORE_DISPLAY_ORDINARY, 0u);

    CASE("media replacement after ACK drops the draw before storage access and panel work");
    expect_display(&rp, raw, 0u);
    ++s_inventory_raw.proof;
    const unsigned opens_after_ack = s_inventory_opens;
    const unsigned prepares_after_ack = s_display_prepares;
    CHECK(od_store_display_service() && !od_store_display_pending());
    CHECK(s_inventory_opens == opens_after_ack && s_display_prepares == prepares_after_ack);
    expect_glass(0xFEu, OD_STORE_DISPLAY_ORDINARY, 0u);
    expect_display(&rp, raw, OD_ERR_STORE_STALE);
    read_display_binding(&rp, raw[3], &raw[4], true);

    CASE("failed staging preserves glass and releases storage and staging ownership");
    expect_display(&rp, raw, 0u);
    s_display_prepare_fail = true;
    const unsigned finishes_before_fail = s_display_finishes;
    CHECK(od_store_display_service() && !od_store_display_pending());
    CHECK(s_display_passes == 2u && s_display_finishes == finishes_before_fail + 1u &&
          s_display_staged_store == 0u && !s_inventory_open);
    expect_glass(0xFEu, OD_STORE_DISPLAY_ORDINARY, 0u);
    s_display_prepare_fail = false;

    CASE("DISPLAY checks named-head availability and the fingerprint before queueing");
    s_display_detail_role = OD_STORE_DISPLAY_HEAD;
    s_display_detail_passes = 3u;
    s_display_detail_fingerprint = UINT32_C(0x78563412);
    expect_display(&rp, peer, OD_ERR_STORE_CONFLICT);
    peer[17] = 0x12u;
    peer[18] = 0x34u;
    peer[19] = 0x56u;
    peer[20] = 0x78u;
    s_display_detail_availability = 4u;
    expect_display(&rp, peer, OD_ERR_STORE_UNAVAILABLE);
    s_display_detail_availability = 0u;

    CASE("a queued named image rechecks the fingerprint before staging");
    expect_display(&rp, peer, 0u);
    ++s_display_detail_fingerprint;
    const unsigned prepares_before_change = s_display_prepares;
    CHECK(od_store_display_service() && !od_store_display_pending());
    CHECK(s_display_prepares == prepares_before_change);
    --s_display_detail_fingerprint;

    CASE("a failed last pass leaves glass unknown and releases staging");
    expect_display(&rp, peer, 0u);
    s_display_fail_pass = 3u;
    CHECK(od_store_display_service() && !od_store_display_pending());
    CHECK(s_display_passes == 5u && !od_store_display_glass(&glass));
    CHECK(s_display_staged_store == 0u && !s_inventory_open);

    CASE("multipass glass identity is published only after all passes complete");
    s_display_fail_pass = 0u;
    expect_display(&rp, peer, 0u);
    CHECK(od_store_display_service() && !od_store_display_pending());
    CHECK(s_display_passes == 8u && s_display_finishes == s_display_prepares);
    expect_glass(0xFEu, OD_STORE_DISPLAY_HEAD, s_display_detail_fingerprint);

    CASE("Nordic raw SPI ownership clears previously confirmed glass identity");
    CHECK(opendisplay_display_spi_raw_open(false) == 0 && s_raw_spi_active);
    CHECK(!od_store_display_glass(&glass));
    opendisplay_display_spi_raw_close();
    CHECK(!s_raw_spi_active && !od_store_display_glass(&glass));

    CASE("an ordinary DISPLAY outside store geometry conflicts, while F0 is malformed");
    raw[12] = 0xEFu;
    expect_display(&rp, raw, OD_ERR_STORE_CONFLICT);
    raw[12] = 0xF0u;
    expect_display(&rp, raw, OD_ERR_STORE_MALFORMED);
    raw[12] = DISPLAY_TEST_SLOT;

    CASE("reply budget and ACK queue failures preserve an accepted draw");
    expect_display(&rp, raw, 0u);
    const unsigned completions_before_refusal = s_display_completions;
    s_mtu = 32u;
    expect_display(&rp, peer, OD_ERR_STORE_MTU);
    s_mtu = 247u;
    od_tx_reservation_t spent = {0};
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(rp, &spent, sizeof peer + OD_SEC2_H2D_MIN, true);
    CHECK(od_cmd_store(&ctx, od_span_make(peer + 2u, sizeof peer - 2u)) == OD_CMD_NACK);
    CHECK(od_txq_depth() == 0u && od_store_display_pending());
    CHECK(s_display_completions == completions_before_refusal);
    opendisplay_display_service();
    expect_glass(7u, OD_STORE_DISPLAY_ORDINARY, 0u);

    CASE("replacing a qualified queue entry completes both requests and draws only the replacement");
    const unsigned completions_before_replace = s_display_completions;
    const unsigned passes_before_replace = s_display_passes;
    s_now_ms = 1000u;
    s_display_pass_ms = 250u;
    s_display_finish_ms = 125u;
    expect_display(&rp, raw, 0u);
    expect_display(&rp, peer, 0u);
    CHECK(s_display_completions == completions_before_replace + 1u &&
          s_display_completion_ms == 1000u);
    opendisplay_display_service();
    CHECK(s_display_completions == completions_before_replace + 2u &&
          s_display_completion_ms == 1875u);
    CHECK(s_display_passes == passes_before_replace + 3u && s_display_last_draw == 0xFEu);
    s_display_pass_ms = 0u;
    s_display_finish_ms = 0u;
    expect_glass(0xFEu, OD_STORE_DISPLAY_HEAD, s_display_detail_fingerprint);

    CASE("discovering changed media invalidates its queued draw and glass");
    expect_display(&rp, peer, 0u);
    const unsigned completions_before_info = s_display_completions;
    ++s_inventory_peer.proof;
    read_display_binding(&rp, peer[3], &peer[4], true);
    CHECK(s_display_completions == completions_before_info + 1u);
    CHECK(!od_store_display_pending() && !od_store_display_glass(&glass));

    CASE("invalidation during preparation prevents the first display pass");
    expect_display(&rp, raw, 0u);
    s_display_invalidate_in_prepare = true;
    const unsigned passes_before_invalidate = s_display_passes;
    opendisplay_display_service();
    CHECK(s_display_passes == passes_before_invalidate && !od_store_display_glass(&glass));
    CHECK(s_display_staged_store == 0u && !s_inventory_open);
    s_display_invalidate_in_prepare = false;

    CASE("invalidation during the first pass prevents remaining passes and glass publication");
    expect_display(&rp, peer, 0u);
    s_display_invalidate_in_draw = true;
    opendisplay_display_service();
    CHECK(s_display_passes == passes_before_invalidate + 1u && !od_store_display_glass(&glass));
    CHECK(s_display_staged_store == 0u && !s_inventory_open);
    s_display_invalidate_in_draw = false;

    CASE("IO and lost continuity at close prevent publishing a completed draw");
    const uint8_t close_errors[] = { OD_ERR_STORE_IO, OD_ERR_STORE_STALE };
    for (size_t i = 0u; i < sizeof close_errors; ++i) {
        expect_display(&rp, raw, 0u);
        s_inventory_close_error = close_errors[i];
        const unsigned completed_passes = s_display_passes;
        opendisplay_display_service();
        CHECK(s_display_passes == completed_passes + 1u && !od_store_display_glass(&glass));
        CHECK(!s_inventory_open && s_display_staged_store == 0u);
        s_inventory_close_error = 0u;
    }

    CHECK(s_display_checks != 0u && s_refreshes == legacy_refreshes &&
          s_program_attempts == programs && s_erase_attempts == erases);

    CASE("a Nordic legacy redraw supersedes queued qualified work and clears qualified glass");
    ++s_inventory_raw.proof;
    read_display_binding(&rp, raw[3], &raw[4], true);
    expect_display(&rp, raw, 0u);
    opendisplay_display_service();
    expect_glass(7u, OD_STORE_DISPLAY_ORDINARY, 0u);
    expect_display(&rp, peer, 0u);
    s_sealed = false;
    od_flash_store_mount();
    od_flash_store_wake();
    CHECK(od_store_begin(DISPLAY_TEST_SLOT, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof s_frame));
    CHECK(od_store_write(s_frame, sizeof s_frame) && od_store_finish(NULL));
    od_flash_store_sleep();
    const uint8_t legacy_slot = DISPLAY_TEST_SLOT;
    EXPECT(od_cmd_app_flash_display, od_span_make(&legacy_slot, 1u),
           OD_CMD_OK, 0u, 0x4Bu, DISPLAY_TEST_SLOT);
    CHECK(!od_store_display_pending() && opendisplay_display_config_busy());
    expect_glass(7u, OD_STORE_DISPLAY_ORDINARY, 0u);
    s_sealed = true;
    const unsigned opens_with_legacy_pending = s_inventory_opens;
    expect_display(&rp, peer, OD_ERR_STORE_BUSY);
    CHECK(s_inventory_opens == opens_with_legacy_pending && !od_store_display_pending());
    opendisplay_display_service();
    CHECK(s_refreshes == legacy_refreshes + 1u && !od_store_display_glass(&glass));

    CASE("legacy slideshow refresh reporting clears qualified glass evidence");
    expect_display(&rp, raw, 0u);
    opendisplay_display_service();
    expect_glass(7u, OD_STORE_DISPLAY_ORDINARY, 0u);
    od_slideshow_note_refresh(true, DISPLAY_TEST_SLOT, DISPLAY_TEST_DIGEST);
    CHECK(od_slideshow_panel_slot() == DISPLAY_TEST_SLOT && !od_store_display_glass(&glass));

    CASE("Nordic explicit hibernate cancels pending work only when a PMIC can be addressed");
    expect_display(&rp, raw, 0u);
    const unsigned completions_before_hibernate = s_display_completions;
    const unsigned passes_before_hibernate = s_display_passes;
    opendisplay_sensor_npm1300_enter_hibernate();
    CHECK(s_hibernate_writes == 0u && od_store_display_pending());
    s_cfg.sensor_count = 1u;
    s_cfg.sensors[0] = (struct SensorData){ .sensor_type = OD_SENSOR_TYPE_NPM1300,
                                           .bus_id = 0xFFu };
    opendisplay_sensor_npm1300_enter_hibernate();
    CHECK(s_hibernate_writes == 0u && od_store_display_pending());
    s_cfg.sensors[0].bus_id = 1u;
    opendisplay_sensor_npm1300_enter_hibernate();
    s_cfg.sensor_count = 0u;
    CHECK(s_hibernate_writes == 3u && !od_store_display_pending());
    CHECK(s_display_completions == completions_before_hibernate + 1u);
    opendisplay_display_service();
    CHECK(s_display_passes == passes_before_hibernate);
    s_display_fixture = false;
    s_sealed = false;
}
#endif
#endif

#include "flash_cmd_slideshow_test.inc"
#if OD_CAP_STORE_ADOPT
#include "flash_cmd_adopt_test.inc"
#endif
#if OD_CAP_STORE_INITIALIZE
#include "flash_cmd_initialize_test.inc"
#endif
#if OD_CAP_STORE_ERASE
#include "flash_cmd_erase_test.inc"
#endif
#if OD_CAP_STORE_WRITE
#include "flash_cmd_write_test.inc"
#endif

#undef STORE_TEST_CAPS
#undef STORE_EXCHANGE
#undef STORE_FRAME
