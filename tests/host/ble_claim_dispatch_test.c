/* Included by sec2_test.c to use the real dispatcher, ownership and session. */
/* Independent compact framing over the unmodified transcript fixtures. */
static bool uneven_writes;

static void compact_request(const char *hex)
{
    uint8_t f[101], frame[101];
    unsigned chunk = limits.write - 4;
    unsigned len = strlen(hex) / 2;
    decode(f, len, hex);
    if (hex == v->start && limits.write < 101) f[len++] = limits.write;
    if (hex == v->hello) f[5] = limits.write;
    clear_capture();
    for (unsigned off = 4, index = 0; ; ++index) {
        unsigned n = len - off;
        unsigned room = uneven_writes ? 1 + (index * 7) % chunk : chunk;
        if (n > room) n = room;
        /* Exercise a split before the ceiling byte, and an empty LAST
         * after all FINISH bytes have arrived. */
        bool last = off + n == len && !(uneven_writes && n && hex == v->finish);
        memcpy(frame, f, 3);
        frame[3] = index | (last ? 0x80 : 0);
        memcpy(frame + 4, f + off, n);
        od_frame_outcome_t result = od_dispatch_frame(&BLE, od_span_make(frame, n + 4));
        CHECK(result == (last && hex == v->ordinary_finish ? OD_FRAME_AUTH_ESTABLISHED : OD_FRAME_AUTH_CONTROL));
        off += n;
        if (last) break;
        if (hex == v->start) {
            CHECK(!reservation);
            if (index == 0) storage_time += 6000;  /* loop blocked before admission */
        }
        CHECK(!od_txq_depth() && !g_sent_n);
        od_sec2_pump();
        CHECK(!g_sent_n);
    }
}

static void compact_reply(const char *hex, bool ordinary)
{
    uint8_t expected[101];
    unsigned chunk = limits.write - 4;
    unsigned len = strlen(hex) / 2;
    decode(expected, len, hex);
    if (ordinary && hex == v->hello_reply) expected[4] = 3;
    for (unsigned i = 0; i < 16 && g_sent_n < (len - 4 + chunk - 1) / chunk; ++i) {
        od_sec2_pump();
        (void)od_txq_process();
        ++storage_time;
    }
    CHECK(g_sent_n == (len - 4 + chunk - 1) / chunk);
    for (unsigned i = 0; i < g_sent_n && i * chunk + 4 < len; ++i) {
        unsigned n = len - 4 - i * chunk;
        bool last = n <= chunk;
        if (!last) n = chunk;
        CHECK(g_sent[i].len == n + 4 && !memcmp(g_sent[i].data, expected, 3));
        CHECK(g_sent[i].data[3] == (i | (last ? 0x80 : 0)));
        CHECK(!memcmp(g_sent[i].data + 4, expected + 4 + i * chunk, n));
    }
}

static void test_compact_claim(unsigned limit)
{
    CASE("negotiated fragmented claim, correction, installation and owner login");
    select_device(1);
    limits = (struct od_sec2_link){limit + 3, limit, limit};
    const uint8_t status[] = {0, CMD_SEC_STATUS};
    CHECK(send(&BLE, status, 2) == 1 && n0 == 19 && !(f0[17] & 0x20));
    compact_request(v->start);
    storage_time += 180000 - v->remaining_ms;
    pump_claim(4);
    compact_reply(v->ready, false);
    compact_request(vectors[0].wrong);
    compact_reply(vectors[0].mismatch, false);
    compact_request(v->submit);
    compact_reply(v->proof, false);
    fixed_key = true;
    compact_request(v->hello);
    compact_reply(v->hello_reply, false);
    compact_request(v->finish);
    idle = true;
    pump_claim(1);
    if (limit < 22) CHECK(!od_sec2_session_live(NULL));
    compact_reply(v->finish_reply, false);
    CHECK(puts_count == 1 && od_sec2_session_live(&BLE));
    pump_claim(3);
    od_sec2_disconnect();
    CHECK(send(&BLE, status, 2) == 1 && !(f0[17] & 0x20));
    compact_request(v->hello);
    compact_reply(v->hello_reply, true);
    compact_request(v->ordinary_finish);
    compact_reply(v->ordinary_reply, true);
    CHECK(od_sec2_session_live(&BLE));
    od_sec2_disconnect();
    limits = (struct od_sec2_link){247, 244, 244};
}

static void test_claim_dispatch(void)
{
    test_compact_claim(20);
    test_compact_claim(21);
    test_compact_claim(39);
    test_compact_claim(85);
    test_compact_claim(86);
    test_compact_claim(100);
    uneven_writes = true;
    test_compact_claim(20);
    test_compact_claim(39);
    test_compact_claim(85);
    test_compact_claim(100);
    test_compact_claim(101);
    uneven_writes = false;
    CASE("a duplicate SUBMIT fragment aborts without spending a guess");
    select_device(0);
    limits = (struct od_sec2_link){23, 20, 20};
    compact_request(v->start);
    storage_time += 180000 - v->remaining_ms;
    pump_claim(4);
    compact_reply(v->ready, false);
    clear_capture();
    uint8_t f[101];
    decode(f, sizeof f, v->submit);
    f[3] = 0;
    CHECK(od_dispatch_frame(&BLE, od_span_make(f, 20)) == OD_FRAME_AUTH_CONTROL);
    CHECK(reservation && !reservation->challenge.attempts && !g_sent_n);
    CHECK(od_dispatch_frame(&BLE, od_span_make(f, 20)) == OD_FRAME_AUTH_CONTROL);
    pump_claim(4);
    expect_value("005a9f801101");
    CHECK(!puts_count && !od_sec2_session_live(NULL));
    od_sec2_disconnect();
    limits = (struct od_sec2_link){247, 244, 244};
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
