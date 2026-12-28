/* Included by sec2_test.c to exercise the serialized service with delayed I/O. */
#include "spake2_faults.inc"
#include "od_ble_claim_runtime.h"

static void check_curve_error(uint8_t request_kind)
{
    const uint8_t expected[] = {RESP_ACK, CMD_BLE_CLAIM_V2, OD_BLE_CLAIM_KIND_ERROR, 0x80,
                                request_kind, OD_BLE_CLAIM_ERROR_CRYPTO};
    pump_claim(8);
    CHECK(g_sent_n == 1 && g_sent[0].len == sizeof expected &&
          !memcmp(g_sent[0].data, expected, sizeof expected));
    CHECK(!reservation && !puts_count && !od_sec2_session_live(NULL));
    fail_share = fail_secret = false;
}

#if OD_CAP_UPDATE_WINDOW
static void test_claim_ends_update_window(void)
{
    CASE("a refused START leaves the update window open, an accepted one shuts it");
    select_device(0);
    pump_claim(4);
    CHECK(!reservation);
    reset_cause = OD_HAL_RESET_POWER_ON;
    g_now_ms = 0;
    od_security_boot(NULL, true, false, NULL);
    g_now_ms = OD_CM_T_CLEAR_MS;
    od_claim_mode_tick();
    od_claim_mode_tick();
    borrowed = true;
    limits.mtu = 23;
    request(v->start);
    (void)od_txq_process();
    CHECK(!reservation && od_claim_mode_update_open(OD_UPDATE_WINDOW_MIN));
    borrowed = false;
    limits.mtu = 104;
    request(v->start);
    CHECK(reservation && !od_claim_mode_update_open(OD_UPDATE_WINDOW_MIN));
    pump_claim(4);
    reset_cause = OD_HAL_RESET_OTHER;
}
#endif

static void test_claim_service(void)
{
    CASE("initial share failure reports START");
    select_device(0);
    fail_share = true;
    request(v->start);
    check_curve_error(OD_BLE_CLAIM_KIND_START);

    for (unsigned retry = 0; retry < 2; ++retry) {
        /* Only the first two submissions can request a fresh B. */
        for (unsigned attempt = 0; attempt < (retry ? 2u : 3u); ++attempt) {
            CASE("curve failure reports the triggering SUBMIT");
            begin_claim(attempt);
            for (unsigned i = 0; i < attempt; ++i) {
                request(vectors[i].wrong);
                pump_claim(2);
                expect_value(vectors[i].mismatch);
            }
            fail_share = retry;
            fail_secret = !retry;
            request(retry ? v->wrong : v->submit);
            check_curve_error(OD_BLE_CLAIM_KIND_SUBMIT_1 + attempt);
        }
    }

    CASE("advisory status follows its origin and ignores queued status replies");
    select_device(0);
    const uint8_t status[] = {0, CMD_SEC_STATUS};
    link_instance = 0;
    CHECK(send(&LAN, status, sizeof status) == 1 && n0 == 19 && f0[18] == OD_BLE_CLAIM_REASON_ELIGIBLE);
    ++link_instance;
    clear_capture();
    CHECK(od_dispatch_frame(&LAN, od_span_make(status, sizeof status)) == OD_FRAME_DISCOVERY);
    CHECK(od_dispatch_frame(&BLE, od_span_make(status, sizeof status)) == OD_FRAME_DISCOVERY);
    (void)od_txq_process();
    CHECK(g_sent_n == 2 && g_sent[1].data[18] == OD_BLE_CLAIM_REASON_ELIGIBLE);
    CHECK(od_dispatch_frame(&BLE, od_span_make(status, sizeof status)) == OD_FRAME_DISCOVERY);
    g_radio_budget = 0;
    (void)od_txq_process();
    g_radio_budget = 1000;
    request(v->start);
    CHECK(!reservation && !g_sent_n);
    (void)od_txq_process();
    CHECK(g_sent_n == 2 && g_sent[0].data[1] == CMD_SEC_STATUS &&
          g_sent[1].data[4] == OD_BLE_CLAIM_REASON_BUSY);
    begin_claim(0);
    storage_time += v->remaining_ms;
    pump_claim(3);
    CHECK(!reservation);
    CHECK(send(&BLE, status, sizeof status) == 1 && f0[18] == OD_BLE_CLAIM_REASON_BUSY);
    CHECK(send(&TLS, status, sizeof status) == 1 && f0[18] == OD_BLE_CLAIM_REASON_ELIGIBLE);

    for (unsigned i = 0; i < 3; ++i) {
        CASE("handoff versus claim expiry");
        prove(0);
        request(v->finish);
        CHECK(puts_count == 1 && reservation);
        if (!reservation) return;
        storage_time = reservation->challenge.admitted + 179999 + i;
        idle = true;
        borrowed = true;
        pump_claim(1);
        CHECK(od_sec2_session_live(NULL) == (i == 0));
        if (i == 0) expect_value(v->finish_reply);
        else CHECK(!g_sent_n && closes == 1);
        storage_time += 100;
        borrowed = false;
        pump_claim(3);
        CHECK(!reservation && od_sec2_session_live(NULL) == (i == 0));
        CHECK(od_sec2_state() == OD_SEC2_CLAIMED);
    }
    CASE("reset wins after rejected enqueue");
    prove(0);
    request(v->finish);
    idle = true;
    g_radio_budget = 0;
    pump_claim(1);
    reset_pending = true;
    g_radio_budget = 10;
    pump_claim(3);
    CHECK(!reservation && !g_sent_n && !od_sec2_session_live(NULL) && closes == 1);

    CASE("the loop may sleep only while the claim waits for SUBMIT");
    CHECK(!od_bc_runtime_wait_ms());
    begin_claim(0);
    CHECK(od_bc_runtime_wait_ms() == v->remaining_ms);
    request(vectors[0].wrong);
    CHECK(!od_bc_runtime_wait_ms());
    pump_claim(2);
    expect_value(vectors[0].mismatch);
    CHECK(od_bc_runtime_wait_ms() == v->remaining_ms);
    storage_time += v->remaining_ms;
    CHECK(!od_bc_runtime_wait_ms());
    pump_claim(3);
    CHECK(!reservation && !od_bc_runtime_wait_ms());

    CASE("three wrong confirmations");
    begin_claim(0);
    for (unsigned i = 0; i < 3; ++i) {
        request(vectors[i].wrong);
        pump_claim(2);
        if (i < 2) expect_value(vectors[i].mismatch);
        else expect_value("005ab380000000");
    }
    pump_claim(3);
    CHECK(!reservation && scalar == 3 && !puts_count);

    CASE("accepted write settles independently after link loss");
    prove(0);
    request(v->finish);
    ++link_instance;
    pump_claim(4);
    CHECK(!reservation && od_sec2_owner_pending() && !g_sent_n);
    idle = true;
    pump_claim(3);
    CHECK(od_sec2_state() == OD_SEC2_CLAIMED && !od_sec2_session_live(NULL));
    CHECK(!g_sent_n && puts_count == 1);

    CASE("indeterminate handoff cannot be retried");
    prove(0);
    request(v->finish);
    idle = true;
    indeterminate = true;
    pump_claim(1);
    indeterminate = false;
    pump_claim(4);
    CHECK(!g_sent_n && closes == 1 && !reservation && !od_sec2_session_live(NULL));

    CASE("pending expiry before acceptance");
    prove(0);
    live_advance(30001);
    pump_claim(3);
    CHECK(!reservation && !puts_count && closes == 1);

    CASE("pending clock cannot expire an accepted writer");
    prove(0);
    request(v->finish);
    live_advance(30001);
    idle = true;
    pump_claim(4);
    expect_value(v->finish_reply);

    CASE("READY resamples only after a rejected borrow has drained");
    select_device(0);
    request(v->start);
    hold_panel = true;
    pump_claim(4);
    CHECK(!scalar && !g_sent_n);
    hold_panel = false;
    g_radio_budget = 0;
    borrowed = true;
    pump_claim(4);
    CHECK(scalar == 1 && !g_sent_n);
    g_radio_budget = 100;
    storage_time += 180000 - v->remaining_ms;
    pump_claim(1);
    CHECK(!g_sent_n);
    borrowed = false;
    pump_claim(1);
    expect_value(v->ready);
    request(v->submit);
    pump_claim(2);
    expect_value(v->proof);
    storage_time += v->remaining_ms;
    pump_claim(3);
    CHECK(closes == 1 && !reservation && !puts_count);

    CASE("failed required read fences access until explicit status");
    prove(0);
    request(v->finish);
    idle = true;
    state_io = true;
    pump_claim(5);
    CHECK(!reservation && !g_sent_n && od_sec2_owner_pending());
    discover();
    const uint8_t reboot[] = {0, CMD_REBOOT};
    CHECK(send(&BLE, reboot, sizeof reboot) == 0 && !g_hook_calls);
    pump_claim(1);
    state_io = false;
    pump_claim(5);
    CHECK(od_sec2_owner_pending());
    CHECK(send(&BLE, status, sizeof status) == 1 && n0 == 19 && f0[3] == 3 && f0[18] == 1);
    pump_claim(2);
    CHECK(!od_sec2_owner_pending() && od_sec2_state() == OD_SEC2_CLAIMED);
    CHECK(send(&BLE, status, sizeof status) == 1 && f0[3] == 2 && f0[18] == 3);

    CASE("START entropy failure spends one admission and releases holds after restore");
    select_device(0);
    g_force_status = OD_HAL_CRYPTO_ERROR;
    g_force_once = true;
    request(v->start);
    CHECK(reservation && update_held && g_force_status == OD_HAL_CRYPTO_OK);
    if (!reservation) return;
    const struct od_bc_budget *budget = &reservation->budget;
    CHECK(budget->count == 1 && budget->history[0].outcome == OD_BC_PENDING);
    hold_panel = true;
    pump_claim(3);
    expect_value("005a9f80100a");
    CHECK(reservation && update_held && !code_count && !puts_count);
    CHECK(od_config_store_save(scratch, sizeof scratch, UID, sizeof UID) == OD_CONFIG_STORE_BUSY);
    hold_panel = false;
    pump_claim(1);
    CHECK(!reservation && !update_held && !code_count && !puts_count && g_sent_n == 1);
    CHECK(budget->count == 1 && budget->history[0].outcome == OD_BC_FAILED);
    CHECK(od_config_store_save(scratch, sizeof scratch, UID, sizeof UID) == OD_CONFIG_STORE_OK);

    CASE("power loss while waiting for SUBMIT after ten seconds breaks the reset pattern");
    select_device(0);
    config_length = 0;
    struct od_security_boot_report report;
    reset_cause = OD_HAL_RESET_POWER_ON;
    for (unsigned i = 0; i < 4; ++i) {
        g_now_ms = 0;
        od_security_boot(NULL, false, false, &report);
        CHECK(report.short_boots == i);
        g_now_ms = OD_CM_T_ARM_MS;
        od_claim_mode_tick();
    }
    request(v->start);
    storage_time += 180000 - v->remaining_ms;
    pump_claim(4);
    expect_value(v->ready);
    uint32_t wait = od_claim_mode_next_delay_ms();
    CHECK(wait == OD_CM_T_CLEAR_MS - OD_CM_T_ARM_MS && wait < od_bc_runtime_wait_ms());
    g_now_ms += wait;
    storage_time += wait;
    od_claim_mode_tick();
    CHECK(reservation && od_bc_runtime_wait_ms() > 0u);
    g_now_ms = 0;
    od_security_boot(NULL, false, false, &report);
    CHECK(report.pattern == OD_PATTERN_NONE && !report.short_boots);
#if OD_CAP_UPDATE_WINDOW
    test_claim_ends_update_window();
#endif
}
