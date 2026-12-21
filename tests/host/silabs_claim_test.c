/* Real BG22 pipe, radio and R13 installation over the fake SoC driver. */
#include "fake_silabs.h"
#include "od_ble_claim_epd.h"
#include "od_claim_app.h"
#include "od_config_read.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "opendisplay_config_storage.h"
#include "opendisplay_display.h"
#include "opendisplay_pipe.h"
#include "session_fake.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "claim_vectors.inc"

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "%d: %s\n", __LINE__, #cond); exit(1); } } while (0)

static const struct od_bc_controller *reservation;
static bool busy, installing, writing;
static const struct vector *v = &vectors[0];

static void decode(uint8_t *out, unsigned n, const char *hex)
{
    CHECK(strlen(hex) == 2 * n);
    for (unsigned i = 0; i < n; ++i) CHECK(sscanf(hex + 2 * i, "%2hhx", out + i) == 1);
}

bool claim_entropy(uint8_t *out, uint16_t len)
{
    if (len == 16) decode(out, len, installing ? v->Nd : v->D);
    else if (len == 3) memcpy(out, "\x00\x12\x79", 3);
    else if (len == 32) decode(out, len, v->y);
    else return false;
    return true;
}

bool claim_device_key(uint8_t pub[64], uint8_t private_key[32])
{
    uint8_t reply[85];
    decode(reply, sizeof reply, v->hello_reply);
    memcpy(pub, reply + 5, 64);
    decode(private_key, 32, v->dd);
    return true;
}

uint32_t od_sec2_app_now_ms(void) { return fake_silabs_now_ms; }
void od_sec2_app_uid(uint8_t uid[8]) { decode(uid, 8, v->uid); }
uint8_t od_sec2_app_dflags(void) { return 3; }
const struct SecurityConfig *od_sec2_app_security(void) { return NULL; }
bool od_hal_secret_idle(void) { return !writing; }
enum od_secret_status od_hal_secret_lookup(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
    return od_hal_secret_read(id, buf, len) ? OD_SECRET_OK : OD_SECRET_MISSING;
}
enum od_secret_status od_hal_secret_put(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
    return od_hal_secret_write(id, buf, len) ? OD_SECRET_OK : OD_SECRET_IO;
}

uint64_t od_claim_app_now_ms(void) { return fake_silabs_now_ms; }
uint32_t od_claim_app_link_id(bool verify) { (void)verify; return opendisplay_pipe_connection_tag(); }
bool od_claim_app_teardown_pending(void) { return false; }
bool od_claim_app_update_hold(bool acquire) { (void)acquire; return true; }
void od_claim_app_reserve(const struct od_bc_controller *c) { reservation = c; }
bool od_claim_app_reserved(const struct od_bc_controller *c) { return c == reservation; }
bool opendisplay_ble_claim_reserved(void) { return reservation != NULL; }
void od_claim_app_rebase(uint32_t id, uint64_t released) { (void)id; (void)released; }
void od_claim_app_panel_snapshot(struct od_bc_snapshot *s)
{
    s->busy = busy;
    s->configured = s->drawable = true;
}
bool od_claim_app_panel_start(uint64_t gen, enum od_bc_panel_job job, uint32_t code, uint64_t deadline)
{
    (void)job; (void)code;
    return gen == reservation->generation && fake_silabs_now_ms < deadline;
}
bool od_claim_app_panel_poll(uint64_t gen, enum od_bc_panel_job job, bool *ok, uint64_t *completed)
{
    (void)job;
    *ok = true;
    *completed = fake_silabs_now_ms;
    return gen == reservation->generation;
}
bool od_claim_app_panel_drain(uint64_t gen, enum od_bc_panel_job job, bool cancel)
{
    (void)job; (void)cancel;
    return gen == reservation->generation;
}

static void write_value(const char *hex, uint8_t opcode)
{
    sl_bt_msg_t evt = {.header = sl_bt_evt_gatt_server_attribute_value_id};
    sl_bt_evt_gatt_server_attribute_value_t *e = &evt.data.evt_gatt_server_attribute_value;
    e->attribute = opendisplay_pipe_characteristic();
    e->att_opcode = opcode;
    e->value.len = strlen(hex) / 2;
    decode(e->value.data, e->value.len, hex);
    fake_silabs_sent_n = fake_silabs_delivered_n = 0;
    opendisplay_pipe_handle_gatt_event(&evt);
}

static void expect_attempt(const char *hex)
{
    uint8_t expected[101];
    size_t n = strlen(hex) / 2;
    decode(expected, n, hex);
    CHECK(fake_silabs_sent_n);
    struct fake_silabs_sent_frame *f = &fake_silabs_sent[fake_silabs_sent_n - 1];
    CHECK(f->len == n && !memcmp(f->data, expected, n));
}

static void expect_value(const char *hex)
{
    CHECK(fake_silabs_delivered_n == 1);
    expect_attempt(hex);
}

extern od_reply_t od_test_flash_cleared;

static void test_claim_transport(void)
{
    static uint8_t blob[512];
    od_tx_reservation_t r;
    uint8_t value[] = { 1u, 2u, 3u };

    const od_reply_t rp = { OD_ORIGIN_BLE, opendisplay_pipe_connection_tag() };
    fake_silabs_notify_status = SL_STATUS_NO_MORE_RESOURCE;
    CHECK(od_hal_radio_send(rp.origin, rp.tag, value, sizeof value) == OD_RADIO_RETRY);
    CHECK(od_claim_app_released(rp.tag));
    CHECK(fake_silabs_delivered_n == 0u);
    fake_silabs_notify_status = SL_STATUS_OK;
    CHECK(od_hal_radio_send(rp.origin, rp.tag, value, sizeof value) == OD_RADIO_SENT);
    CHECK(od_claim_app_released(rp.tag));
    CHECK(fake_silabs_delivered_n == 1u);

    CHECK(od_txq_reserve(1u, &r) == OD_TXQ_OK);
    CHECK(od_config_read_start(&rp, &r, blob, sizeof blob) == OD_TXQ_OK);
    CHECK(od_config_read_active() && od_txq_depth() != 0u);
    opendisplay_config_assembler()->active = true;
    CHECK(opendisplay_display_spi_raw_open(false) == 0);
    od_test_flash_cleared = (od_reply_t){0};
    od_claim_app_revoke();
    CHECK(!od_config_read_active() && od_txq_depth() == 0u);
    CHECK(!opendisplay_config_assembler()->active);
    CHECK(!opendisplay_display_spi_raw_is_open());
    CHECK(od_test_flash_cleared.origin == rp.origin && od_test_flash_cleared.tag == rp.tag);
}

static void connect_pipe(uint16_t mtu, bool subscribe)
{
    sl_bt_msg_t evt = {.header = sl_bt_evt_connection_opened_id};
    opendisplay_pipe_handle_gatt_event(&evt);
    evt.header = sl_bt_evt_gatt_mtu_exchanged_id;
    evt.data.evt_gatt_mtu_exchanged.mtu = mtu;
    opendisplay_pipe_handle_gatt_event(&evt);
    if (!subscribe) return;
    evt.header = sl_bt_evt_gatt_server_characteristic_status_id;
    evt.data.evt_gatt_server_characteristic_status = (sl_bt_evt_gatt_server_characteristic_status_t){
        1, sl_bt_gatt_server_client_config, sl_bt_gatt_server_notification};
    opendisplay_pipe_handle_gatt_event(&evt);
}

static void test_auth_boundary(uint8_t opcode)
{
    sl_bt_msg_t evt = {.header = sl_bt_evt_gatt_server_attribute_value_id};
    sl_bt_evt_gatt_server_attribute_value_t *e = &evt.data.evt_gatt_server_attribute_value;
    e->attribute = opendisplay_pipe_characteristic();
    e->value.len = 86;
    decode(e->value.data, e->value.len, v->hello);
    fake_silabs_sent_n = fake_silabs_delivered_n = 0;
    e->att_opcode = 0x16; /* raw Prepare Write */
    opendisplay_pipe_handle_gatt_event(&evt);
    e->att_opcode = opcode;
    e->offset = 1;
    opendisplay_pipe_handle_gatt_event(&evt);
    e->offset = 0;
    ++e->attribute;
    opendisplay_pipe_handle_gatt_event(&evt);
    CHECK(!fake_silabs_sent_n && !fake_silabs_close_calls);

    --e->attribute;
    --e->value.len;
    opendisplay_pipe_handle_gatt_event(&evt);
    expect_value("ff560101");
    write_value(v->hello + 2 * 85, opcode);
    CHECK(!fake_silabs_sent_n && !od_sec2_session_live(NULL));
    e->value.len = 86;
    e->value.data[3] = 0;
    opendisplay_pipe_handle_gatt_event(&evt);
    /* The complete body without LAST still waits for a final write.
     * A skipped index must invalidate the partial request. */
    CHECK(!fake_silabs_sent_n && !od_sec2_session_live(NULL));
    write_value("00560182", opcode);
    expect_value("ff560101");
}

static void owner_login(uint8_t hello, uint8_t finish)
{
    write_value(v->hello, hello);
    CHECK(fake_silabs_delivered_n == 1 && fake_silabs_sent[0].len == 85);
    CHECK(fake_silabs_sent[0].data[4] == 3); /* INSTALL clear */
    write_value(v->ordinary_finish, finish);
    expect_value(v->ordinary_reply);
    CHECK(od_sec2_session_live(NULL));
    opendisplay_pipe_on_connection_closed();
}

int main(int argc, char **argv)
{
    const char *writes = argc > 1 ? argv[1] : "rr";
    CHECK(strlen(writes) == 2);
    const uint8_t hello = writes[0] == 'c' ? sl_bt_gatt_write_command : sl_bt_gatt_write_request;
    const uint8_t finish = writes[1] == 'c' ? sl_bt_gatt_write_command : sl_bt_gatt_write_request;
    fake_reset();
    fake_silabs_reset();
    fake_silabs_bgapi_reset();
    CHECK(od_sec2_boot(NULL) == OD_SEC2_UNCLAIMED);
    opendisplay_pipe_set_characteristic(1);
    connect_pipe(103, true);
    write_value(v->start, hello);
    expect_value("005a9180090000");
    CHECK(!reservation);
    opendisplay_pipe_on_connection_closed();
    connect_pipe(104, true);
    fake_silabs_sent_n = fake_silabs_delivered_n = 0;
    test_claim_transport();

#if OD_CAP_BLE_CLAIM_V2
    /* Retry the refusal even when the panel becomes available. */
    busy = true;
    fake_silabs_notify_status = SL_STATUS_NO_MORE_RESOURCE;
    write_value(v->start, hello);
    CHECK(od_txq_depth() == 1 && !reservation);
    busy = false;
    fake_silabs_notify_status = SL_STATUS_OK;
    opendisplay_pipe_process();
    expect_value("005a9180050000");

    write_value(v->start, hello);
    fake_silabs_now_ms += 180000 - v->remaining_ms;
    for (unsigned i = 0; i < 4; ++i) opendisplay_pipe_process();
    expect_value(v->ready);
    write_value(v->submit, finish);
    opendisplay_pipe_process();
    opendisplay_pipe_process();
    expect_value(v->proof);
    installing = true;
    fake_silabs_notify_status = SL_STATUS_NO_MORE_RESOURCE;
    write_value(v->hello, hello);
    opendisplay_pipe_process();
    CHECK(fake_silabs_sent_n && !fake_silabs_delivered_n);
    fake_silabs_notify_status = SL_STATUS_OK;
    opendisplay_pipe_process();
    expect_value(v->hello_reply);
    od_test_flash_cleared = (od_reply_t){0};
    write_value(v->finish, finish);
    CHECK(od_test_flash_cleared.tag == opendisplay_pipe_connection_tag());
    CHECK(od_sec2_owner_pending() && reservation && reservation->challenge.accepted);

    writing = true;
    fake_silabs_notify_status = SL_STATUS_NO_MORE_RESOURCE;
    write_value("005a1080", hello);
    CHECK(od_txq_depth() == 1 && od_sec2_owner_pending());
    fake_silabs_notify_status = SL_STATUS_OK;
    opendisplay_pipe_process();
    expect_value("005a9f801001");

    /* A stalled SEC_STATUS must not erase the pending FINISH proof. */
    fake_silabs_notify_status = SL_STATUS_NO_MORE_RESOURCE;
    write_value("0054", hello);
    opendisplay_pipe_process();
    CHECK(od_txq_depth() == 1 && !od_sec2_session_live(NULL));
    fake_silabs_now_ms += 2000;
    opendisplay_pipe_process();
    CHECK(!od_txq_depth() && !fake_silabs_delivered_n);
    CHECK(od_sec2_owner_pending() && !fake_silabs_close_calls);
    const bool lost = argc > 2 && !strcmp(argv[2], "lost");
    writing = false;
    fake_silabs_sent_n = 0;
    if (!lost) fake_silabs_notify_status = SL_STATUS_OK;
    opendisplay_pipe_process();
    CHECK(reservation && reservation->challenge.durable && od_sec2_state() == OD_SEC2_CLAIMED);
    if (lost) {
        expect_attempt(v->finish_reply);
        CHECK(!fake_silabs_delivered_n && !od_sec2_session_live(NULL));
    } else {
        expect_value(v->finish_reply);
        CHECK(od_sec2_session_live(NULL) && fake_slot_loaded(0) && fake_slot_loaded(1));
    }
    opendisplay_pipe_on_connection_closed();
    CHECK(!od_sec2_session_live(NULL));

    for (unsigned i = 0; i < 4; ++i) opendisplay_pipe_process();
    CHECK(!reservation);
    if (lost) {
        CHECK(!fake_silabs_delivered_n);
        fake_silabs_notify_status = SL_STATUS_OK;
        connect_pipe(89, true);
        owner_login(hello, finish);
        return 0;
    }
#else
    write_value(v->start, hello);
    expect_value("005a9180090000");
    opendisplay_pipe_on_connection_closed();
    struct od_sec2_key_rec key = {.origin = OD_SEC2_ORIGIN_CLAIMED, .gen = 1};
    struct od_sec2_state_rec state = {.key_gen = 1};
    uint8_t record[OD_SEC2_OS2K_LEN];
    decode(key.key, sizeof key.key, v->owner);
    od_sec2_os2k_encode(&key, record);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_KEY, record, OD_SEC2_OS2K_LEN));
    od_sec2_os2s_encode(&state, record);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, record, OD_SEC2_OS2S_LEN));
    CHECK(od_sec2_boot(NULL) == OD_SEC2_CLAIMED);
    installing = true;
#endif
    /* Recovery uses the ordinary AUTH minimum and must leave INSTALL clear. */
    connect_pipe(88, true);
    write_value(v->hello, hello);
    expect_value("ff560111");
    opendisplay_pipe_on_connection_closed();
    connect_pipe(89, true);
    test_auth_boundary(hello);
    write_value(v->hello, hello);
    CHECK(fake_silabs_delivered_n == 1 && fake_silabs_sent[0].len == 85);
    CHECK(fake_silabs_sent[0].data[4] == 3);
    opendisplay_pipe_on_connection_closed();
    connect_pipe(89, true);
    write_value(v->ordinary_finish, finish);
    expect_value("ff560202");
    CHECK(!od_sec2_session_live(NULL));

    owner_login(hello, finish);

    connect_pipe(89, false);
    write_value(v->hello, hello);
    CHECK(fake_silabs_close_calls == 1 && !fake_silabs_sent_n);
    return 0;
}
