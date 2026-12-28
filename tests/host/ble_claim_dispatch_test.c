/* Included by sec2_test.c to use the real dispatcher, ownership and session. */
static void test_claim_dispatch(void)
{
    for (unsigned i = 0; i < 3; ++i) {
        CASE("canonical success and ordinary recovery");
        prove(i);
        request(v->hello);
        pump_claim(1);
        expect_value("ff56010c");
        request(v->finish);
        CHECK(puts_count == 1 && revocations == 1 && !g_sent_n && !od_sec2_session_live(NULL));
        idle = true;
        pump_claim(1);
        expect_value(v->finish_reply);
        CHECK(od_sec2_session_live(&BLE));
        decode(C.k_h2d, sizeof C.k_h2d, v->h2d);
        decode(C.k_d2h, sizeof C.k_d2h, v->d2h);
        C.live = true;
        const uint8_t busy[] = {RESP_NACK, CMD_REBOOT, OD_SEC_ERR_BUSY};
        CHECK(send_sealed(CMD_REBOOT, NULL, 0) == 1 && reply_is(busy, sizeof busy));
        CHECK(!g_hook_calls);
        pump_claim(3);
        CHECK(send_sealed(CMD_REBOOT, NULL, 0) == 1 && g_hook_sealed && g_hook_calls == 1);
        CHECK(!reservation && rebases == 1);
        od_sec2_disconnect();
        request(v->hello);
        (void)od_txq_process();
        CHECK(g_sent_n == 1 && g_sent[0].data[4] == 3);
        request(v->ordinary_finish);
        (void)od_txq_process();
        expect_value(v->ordinary_reply);
    }
    for (unsigned failed_send = 0; failed_send < 2; ++failed_send) {
        CASE("lost FINISH notification, host reconnects before panel drain");
        prove(0);
        request(v->finish);
        idle = hold_panel = true;
        indeterminate = failed_send;
        pump_claim(4);
        indeterminate = false;
        if (failed_send) CHECK(!g_sent_n && closes == 1);
        else expect_value(v->finish_reply);
        ++link_instance;
        od_sec2_disconnect();
        discover();
        const uint8_t status[] = {0, CMD_SEC_STATUS};
        CHECK(send(&BLE, status, sizeof status) == 1 && n0 == 19 && f0[3] == OD_SEC2_STATE_CLAIMED);
        CHECK(reservation && !od_sec2_session_live(NULL));
        for (unsigned i = 0; i < OD_SEC2_RATE_EVENTS; ++i) {
            request(v->hello);
            (void)od_txq_process();
            expect_value("ff56010c");
        }
        request(v->hello);
        (void)od_txq_process();
        expect_value("ff560103");
        hold_panel = false;
        live_advance(OD_SEC2_RATE_WINDOW_MS);
        CHECK(!reservation);
        request(v->hello);
        (void)od_txq_process();
        request(v->ordinary_finish);
        (void)od_txq_process();
        expect_value(v->ordinary_reply);
    }

    CASE("SUBMIT precedes FINISH");
    prove(0);
    request(v->submit);
    pump_claim(3);
    expect_value("005a9f801102");
    CHECK(!puts_count && !reservation && !od_sec2_session_live(NULL));

    CASE("SUBMIT follows accepted FINISH");
    prove(0);
    request(v->finish);
    request(v->submit);
    (void)od_txq_process();
    expect_value("005a9f801102");
    CHECK(puts_count == 1 && od_sec2_owner_pending());
    clear_capture();
    idle = true;
    pump_claim(1);
    expect_value(v->finish_reply);
    pump_claim(3);

    CASE("outstanding READY borrow closes on interleaving without touching its bytes");
    select_device(0);
    borrowed = true;
    request(v->start);
    pump_claim(4);
    CHECK(reservation && !closes);
    uint8_t submit[101];
    decode(submit, sizeof submit, v->submit);
    CHECK(od_dispatch_frame(&BLE, od_span_make(submit, sizeof submit)) == OD_FRAME_REJECTED_FRAME);
    CHECK(closes == 1 && !puts_count && reservation);
    borrowed = false;
    pump_claim(3);
    CHECK(!reservation);

    CASE("an ordinal cannot skip a correction");
    begin_claim(0);
    request(vectors[1].submit);
    pump_claim(3);
    expect_value("005a9f801202");
    CHECK(!reservation && !puts_count && scalar == 1);

    CASE("full ordinary ring does not charge or prevent the provisional login");
    select_device(0);
    (void)od_sec2_boot(&g_sec);
    sec2c_init(&C, MASTER, current_uid);
    for (unsigned i = 0; i < OD_SEC2_RATE_EVENTS; ++i) CHECK(sec2c_auth(&C, &BLE) == 0);
    const uint8_t release[] = {OD_SEC2_KEY_UNCLAIM, 0xa5, 0x5a};
    CHECK(send_sealed(CMD_SEC_KEY, release, sizeof release) == 1);
    request(v->start);
    storage_time += 180000 - v->remaining_ms;
    pump_claim(4);
    expect_value(v->ready);
    CASE("upload during code entry is refused without consuming the challenge");
    const uint8_t starts[] = {CMD_DIRECT_WRITE_START, CMD_PARTIAL_WRITE_START,
                              CMD_PIPE_WRITE_START, CMD_DRIVE_WRITE_START};
    for (unsigned i = 0; i < sizeof starts; ++i) {
        const uint8_t start[] = {0, starts[i]};
        const uint8_t refused[] = {RESP_NACK, starts[i], OD_GATE_CLAIM_MODE};
        CHECK(send(&BLE, start, sizeof start) == 1 && plain_is(refused, sizeof refused));
        CHECK(!g_hook_calls);
    }
    request(v->submit);
    pump_claim(2);
    expect_value(v->proof);
    fixed_key = true;
    request(v->hello);
    pump_claim(1);
    expect_value(v->hello_reply);
    request(v->finish);
    idle = true;
    pump_claim(4);
    expect_value(v->finish_reply);
    fixed_key = false;
    clear_capture();
    CHECK(sec2c_auth(&C, &BLE) == OD_SEC_ERR_RATE_LIMITED);
}
