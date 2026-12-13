/* CMD_STORE exchanges use the canonical wire vectors in opendisplay-protocol/tests/store_vectors.json. */
#include "od_hal_crypto.h"
#include "od_sec2_app.h"
#include "od_store_inventory_app.h"

static const od_store_binding_t s_inventory_bindings[] = {
    { .id = 0xFEu, .kind = OD_STORE_KIND_INTERNAL },
    { .id = 7u, .kind = OD_STORE_KIND_SPI_NOR, .chip_select = 4u, .length = 983040u },
    { .id = 2u, .kind = OD_STORE_KIND_SD, .chip_select = 5u },
};
static od_store_registry_t s_inventory_registry;
static od_store_inventory_snapshot_t s_inventory_raw;
static bool s_inventory_claim_mode;
static uint8_t s_inventory_session_generation;
static uint8_t s_inventory_snapshot_error, s_inventory_open_error, s_inventory_close_error;
static uint8_t s_inventory_read_error_index;
static unsigned s_inventory_snapshots, s_inventory_opens, s_inventory_closes, s_inventory_reads;
static bool s_inventory_open;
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
    switch (binding->id) {
    case 7u:
        *out = s_inventory_raw;
        break;
    case 2u:
        *out = (od_store_inventory_snapshot_t){
            .location = OD_STORE_LOCATION_REMOVABLE, .state = OD_STORE_STATE_ABSENT,
        };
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
    CHECK(!s_inventory_open && binding->id == 7u && proof == s_inventory_raw.proof);
    s_inventory_open = s_inventory_open_error == 0u;
    return s_inventory_open_error;
}

uint8_t od_store_inventory_app_close(void)
{
    ++s_inventory_closes;
    CHECK(s_inventory_open);
    s_inventory_open = false;
    return s_inventory_close_error;
}

bool od_store_inventory_app_slot(uint8_t index, od_store_slot_t *out)
{
    ++s_inventory_reads;
    CHECK(s_inventory_open);
    if (index == s_inventory_read_error_index) {
        return false;
    }
    *out = (od_store_slot_t){ .state = OD_SLOT_FREE };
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
    ++s_inventory_reads;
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
        *now_ms = 0u;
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

#if OD_CAP_STORE_RESET_REPORT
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

static void test_store_inventory(od_reply_t rp)
{
    const unsigned erases = s_erase_attempts, programs = s_program_attempts, saves = s_saves;
    const unsigned reloads = s_reloads, wakes = s_wakes;
    const od_span_t empty = od_span_make(NULL, 0u);

    CASE("canonical enumeration sorts configured IDs, with only the implemented report bit");
    CHECK(od_store_registry_init(&s_inventory_registry, s_inventory_bindings,
                                sizeof s_inventory_bindings / sizeof s_inventory_bindings[0], 2u));
    STORE_EXCHANGE("\x00\x58\x01\x00\x02", "\x00\x58\x01" STORE_TEST_CAPS "\x08\x02\x02\x07");
    STORE_EXCHANGE("\x00\x58\x01\x08\x02", "\x00\x58\x01" STORE_TEST_CAPS "\xFF\x01\xFE");
    STORE_EXCHANGE("\x00\x58\x01\xFF\x02", "\x00\x58\x01" STORE_TEST_CAPS "\xFF\x00");
    CHECK(s_inventory_snapshots == 0u && s_inventory_opens == 0u);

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
    s_sealed = true;
    STORE_EXCHANGE("\x00\x58\x05\x07\x11\x22\x33\x44\x55\x66\x77\x88",
                   "\xFF\x58\x02\x05");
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

    CASE("blank raw geometry is distinct from an absent SD socket");
    s_inventory_raw = (od_store_inventory_snapshot_t){
        .region_bytes = 983040u, .erase_bytes = 4096u, .flags = OD_STORE_FLAG_INITIALIZE,
        .location = OD_STORE_LOCATION_MODULE, .state = OD_STORE_STATE_BLANK,
    };
    STORE_EXCHANGE("\x00\x58\x02\x07",
        "\x00\x58\x02\x07\x01\x02\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
        "\x00\x00\x00\x0F\x00\x00\x10\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00");
    test_store_reset_report(rp);

    CASE("legacy unmounted INFO survives qualified discovery without NOR or config writes");
    EXPECT(od_cmd_app_flash_info, empty, OD_CMD_OK, 0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    CHECK(s_program_attempts == programs && s_erase_attempts == erases);
    CHECK(s_saves == saves && s_reloads == reloads && s_wakes == wakes);
    CHECK(!s_inventory_open && s_inventory_closes != 0u);
}

#undef STORE_TEST_CAPS
#undef STORE_EXCHANGE
#undef STORE_FRAME
