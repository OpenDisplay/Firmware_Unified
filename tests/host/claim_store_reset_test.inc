/* Real reset evidence over a fake device and image media. */
static od_store_evidence_t media[STORE_COUNT];
static uint8_t probe_result[STORE_COUNT], scrub_result[STORE_COUNT];
static unsigned scrubs[STORE_COUNT], probes, writes;
static int fail_write = -1;
static bool extra_implicit, foreign_implicit, locked, busy, inventory_failure, permanently_missing;
static bool adopt_at_acquire;

void od_store_inventory_invalidate_bindings(void) { }
static uint8_t owner_sid;

static od_store_record_report_t load_report(od_store_records_t *records)
{
    od_store_record_report_t report = {0};
    CHECK(od_store_records_load(records) == OD_STORE_RECORD_OK);
    CHECK(od_store_records_report(records, &report) == OD_STORE_RECORD_OK);
    return report;
}

static uint16_t check_outcome(uint8_t id, uint8_t outcome)
{
    od_store_records_t records = {0};
    const od_store_record_report_t report = load_report(&records);
    for (uint16_t i = 0; i < report.count; ++i) {
        od_store_record_item_t item = {0};
        CHECK(od_store_records_report_entry(&records, report.epoch, i, &item) == OD_STORE_RECORD_OK);
        if (item.id == id) {
            CHECK(item.outcome == outcome);
            return i;
        }
    }
    CHECK(false);
    return UINT16_MAX;
}

static void require_finished_store_report(void)
{
    if (!g_check_store_report || g_dead) return;
    od_store_records_t records = {0};
    const od_store_record_report_t report = load_report(&records);
    CHECK(report.epoch != 0u && (report.flags & OD_STORE_REPORT_IN_PROGRESS) == 0u);
}

int od_hal_nvs_store_size(uint32_t *len)
{
    *len = g_st.evidence_len;
    return *len ? OD_HAL_NVS_OK : OD_HAL_NVS_ENOENT;
}

int od_hal_nvs_store_read(uint32_t offset, void *buf, uint32_t len)
{
    if (g_st.evidence_len == 0u) return OD_HAL_NVS_ENOENT;
    if (offset > g_st.evidence_len || len > g_st.evidence_len - offset) return OD_HAL_NVS_E2BIG;
    memcpy(buf, g_st.evidence + offset, len);
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_store_write(const void *record, uint32_t len)
{
    const unsigned call = writes++;
    CHECK(len <= sizeof g_st.evidence);
    if (len > sizeof g_st.evidence || !mutate() ||
        (fail_write >= 0 && call == (unsigned)fail_write)) return OD_HAL_NVS_EIO;
    memcpy(g_st.evidence, record, len);
    g_st.evidence_len = len;
    return OD_HAL_NVS_OK;
}

bool od_store_reset_app_acquire(void)
{
    CHECK(!locked);
    if (busy || g_dead) return false;
    if (adopt_at_acquire) {
        od_store_records_t records = {0};
        adopt_at_acquire = false;
        CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
        CHECK(od_store_records_adopt(&records, &media[EXTRA], NULL) == OD_STORE_RECORD_OK);
    }
    locked = true;
    return true;
}

void od_store_reset_app_release(void)
{
    CHECK(locked);
    locked = false;
}

uint8_t od_store_reset_app_inventory(od_store_evidence_t out[OD_STORE_RECORD_ACTIVE_MAX], size_t *count)
{
    CHECK(locked);
    *count = 0u;
    if (inventory_failure) return OD_ERR_STORE_RECOVERY;
    if (!g_check_store_report) return 0u;
    out[0] = media[LEGACY];
    *count = 1u;
    if (extra_implicit || foreign_implicit) {
        out[1] = media[foreign_implicit ? FOREIGN : EXTRA];
        *count = 2u;
    }
    return 0u;
}

uint8_t od_store_reset_app_probe(size_t candidate, od_store_evidence_t *current)
{
    CHECK(locked);
    ++probes;
    if (candidate >= STORE_COUNT) return OD_STORE_RESET_SCAN_END;
    *current = media[candidate];
    return probe_result[candidate];
}

uint8_t od_store_reset_app_scrub(const od_store_evidence_t *current)
{
    CHECK(locked);
    unsigned route = 0;
    while (route < STORE_COUNT && media[route].id != current->id) ++route;
    CHECK(route < STORE_COUNT);
    if (route == STORE_COUNT) return OD_STORE_RESET_UNPROVEN;
    CHECK(memcmp(current->identity, media[route].identity, OD_STORE_RECORD_ID_SIZE) == 0);
    CHECK(probe_result[route] == OD_STORE_RESET_PENDING);
    od_store_records_t records = {0};
    CHECK(load_report(&records).epoch != 0u);
    ++scrubs[route];

    /* Each write models one separately erasable sector or managed file. */
    for (size_t i = 0; i < sizeof g_st.store_bytes[route]; ++i) {
        if (!mutate()) return OD_STORE_RESET_IO;
        if (scrub_result[route] == OD_STORE_RESET_VERIFIED || i != 1u) {
            g_st.store_bytes[route][i] = 0xffu;
        }
    }
    return scrub_result[route];
}

bool od_store_reset_app_irretrievably_missing(uint64_t epoch, uint16_t index,
                                             const od_store_record_item_t *entry)
{
    CHECK(locked && epoch != 0u && index < OD_STORE_RECORD_MAX && entry != NULL);
    return permanently_missing;
}

static void setup_store_reset(void)
{
    wipe_device();
    g_check_store_report = false;
    provision(true, true, OD_SECURITY_FLAG_RESET_PIN_ENABLED | OD_SECURITY_FLAG_RESET_PIN_POLARITY, 3u);
    g_st.images = g_st.bonds = true;
    probes = writes = owner_sid = 0u;
    fail_write = -1;
    extra_implicit = foreign_implicit = locked = busy = inventory_failure = false;
    adopt_at_acquire = permanently_missing = false;
    memset(scrubs, 0, sizeof scrubs);

    od_store_records_t records = {0};
    CHECK(od_store_records_load(&records) == OD_STORE_RECORD_OK);
    for (unsigned i = 0; i < STORE_COUNT; ++i) {
        media[i] = (od_store_evidence_t) {
            .id = (uint8_t)(11u + i), .backend = OD_STORE_BACKEND_RAW,
            .identity = {(uint8_t)(1u + i)}, .start = 4096u, .length = 8192u,
            .capacity = 16384u, .layout = 1u, .proven = true, .compatible = true
        };
        if (i == FOREIGN) {
            media[i].backend = OD_STORE_BACKEND_SD;
            media[i].start = media[i].length = 0u;
        }
        probe_result[i] = OD_STORE_RESET_PENDING;
        scrub_result[i] = OD_STORE_RESET_VERIFIED;
        memset(g_st.store_bytes[i], 0xa0u + i, sizeof g_st.store_bytes[i]);
        if (i == EXCLUDED || i == MISSING || i == FOREIGN) {
            CHECK(od_store_records_adopt(&records, &media[i], NULL) == OD_STORE_RECORD_OK);
        }
    }
    probe_result[MISSING] = OD_STORE_RESET_ABSENT;
    media[FOREIGN].identity[0] = 99u;
    writes = 0u;
    g_mut = 0;
    g_check_store_report = true;
}

static void check_bytes(unsigned route, uint8_t value)
{
    for (size_t i = 0; i < sizeof g_st.store_bytes[route]; ++i) {
        CHECK(g_st.store_bytes[route][i] == value);
    }
}

static void check_reset_complete(void)
{
    CHECK(!od_fr_pending(NULL));
    CHECK(!g_st.rec_present && !g_st.sec[OD_HAL_SECRET_KEY].present && !g_st.bonds);
    CHECK(g_st.images && g_image_calls == 0u && !locked);
}

static void test_store_reset_outcomes(void)
{
    CASE("physical reset includes excluded and removed stores and preserves replacements");
    setup_store_reset();
    g_pin_n = held(6000u);
    g_pin_i = 0u;
    g_pin_trace = g_trace;
    boot(OD_HAL_RESET_SLEEP_WAKE);
    g_pin_trace = NULL;
    CHECK(g_reboots == 1u);
    check_reset_complete();
    check_bytes(LEGACY, 0xffu);
    check_bytes(EXCLUDED, 0xffu);
    check_bytes(MISSING, 0xa0u + MISSING);
    check_bytes(FOREIGN, 0xa0u + FOREIGN);
    check_bytes(EXTRA, 0xa0u + EXTRA);
    check_outcome(media[LEGACY].id, OD_STORE_RESET_VERIFIED);
    check_outcome(media[EXCLUDED].id, OD_STORE_RESET_VERIFIED);
    check_outcome(media[MISSING].id, OD_STORE_RESET_ABSENT);
    check_outcome(media[FOREIGN].id, OD_STORE_RESET_UNPROVEN);

    od_store_records_t records = {0};
    const od_store_record_report_t report = load_report(&records);
    CHECK(report.count == 4u && report.flags == OD_STORE_REPORT_INCOMPLETE);
    od_store_evidence_t returned = media[FOREIGN];
    returned.id = 49u;
    returned.identity[0] = 1u + FOREIGN;
    CHECK(od_store_records_lookup(&records, &returned, NULL) == OD_STORE_RECORD_BLOCKED);
    CHECK(od_store_records_adopt(&records, &returned, NULL) == OD_STORE_RECORD_RECOVERY);
    CHECK(od_store_records_lookup(&records, &media[FOREIGN], NULL) == OD_STORE_RECORD_UNADOPTED);
    returned.proven = false;
    CHECK(od_store_records_lookup(&records, &returned, NULL) == OD_STORE_RECORD_BLOCKED);
}

static void test_store_reset_unrecorded_replacement(void)
{
    CASE("inventory refuses an unrecorded replacement for a still-owned location");
    setup_store_reset();
    foreign_implicit = true;
    const struct storage before = g_st;
    CHECK(od_fr_start() == OD_FR_NONE);
    CHECK(memcmp(&g_st, &before, sizeof before) == 0);
    CHECK(!od_fr_pending(NULL) && probes == 0u && writes == 0u && !locked);
    CHECK(scrubs[FOREIGN] == 0u && scrubs[LEGACY] == 0u);
    od_store_records_t records = {0};
    CHECK(load_report(&records).epoch == 0u);
    CHECK(od_store_records_lookup(&records, &media[FOREIGN], NULL) == OD_STORE_RECORD_UNADOPTED);
    od_store_evidence_t original = media[FOREIGN];
    original.identity[0] = 1u + FOREIGN;
    CHECK(od_store_records_lookup(&records, &original, NULL) == OD_STORE_RECORD_ADOPTED);
}

static void test_store_reset_failures(void)
{
    CASE("failed deletion and verification remain individual durable results");
    setup_store_reset();
    scrub_result[EXCLUDED] = OD_STORE_RESET_IO;
    scrub_result[LEGACY] = OD_STORE_RESET_METADATA;
    CHECK(od_fr_start() == OD_FR_REBOOT);
    check_reset_complete();
    check_outcome(media[EXCLUDED].id, OD_STORE_RESET_IO);
    check_outcome(media[LEGACY].id, OD_STORE_RESET_METADATA);
    check_outcome(media[MISSING].id, OD_STORE_RESET_ABSENT);
    CHECK(g_st.store_bytes[EXCLUDED][1] == 0xa0u + EXCLUDED);
    const unsigned publications = writes;

    CASE("every journal publication failure preserves credentials and config");
    for (unsigned index = 0u; index < publications; ++index) {
        setup_store_reset();
        fail_write = (int)index;
        (void)od_fr_start();
        CHECK(g_st.rec_present && g_st.sec[OD_HAL_SECRET_KEY].present && g_st.bonds && !locked);
        if (index == 0u) CHECK(scrubs[LEGACY] == 0u && scrubs[EXCLUDED] == 0u);
    }

    CASE("unprovable legacy inventory and capacity exhaustion preserve images and ownership");
    for (unsigned scenario = 0; scenario < 3u; ++scenario) {
        setup_store_reset();
        const struct storage before = g_st;
        inventory_failure = scenario == 0u;
        extra_implicit = scenario == 1u;
        busy = scenario == 2u;
        (void)od_fr_start();
        CHECK(memcmp(&before, &g_st, sizeof before) == 0);
        CHECK(!od_fr_pending(NULL) && !locked && probes == 0u && writes == 0u);
    }
}

static void reclaim_store_test_device(void)
{
    provision(true, false, 0u, 0xffu);
    od_claim_app_config_changed();
    od_claim_mode_test_reset();
    (void)od_sec2_boot(&g_parsed);
    CHECK(od_sec2_state() == OD_SEC2_CLAIMED);
    owner_sid = 1u;
    g_now = 0u;
}

static void retry_interrupted_store(void)
{
    const uint16_t index = check_outcome(media[EXCLUDED].id, OD_STORE_RESET_UNPROVEN);
    od_store_records_t records = {0};
    const uint64_t epoch = load_report(&records).epoch;
    reclaim_store_test_device();
    const od_cmd_ctx_t owner = {.rp = {OD_ORIGIN_BLE, 1u}, .was_protected = true};
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, index, true) ==
          OD_ERR_STORE_CONFIRMATION);
    CHECK(od_store_reset_confirm(OD_STORE_RESET_RETRY, &owner.rp, epoch, index));
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, index, true) == 0u);
    check_bytes(EXCLUDED, 0xffu);
    check_outcome(media[EXCLUDED].id, OD_STORE_RESET_VERIFIED_AFTER_INCOMPLETE);
}

static void test_store_reset_cuts(void)
{
    CASE("power cuts at each mutation leave no erasure authority for reboot");
    int total = 0;
    bool retried = false;
    for (int limit = -1; limit < total || limit < 0; ++limit) {
        setup_store_reset();
        g_cut_at = limit;
        (void)od_fr_start();
        if (limit < 0) {
            check_reset_complete();
            total = g_mut;
            CHECK(total >= 15);
            continue;
        }
        CHECK(g_dead);
        g_st = g_cut_snap;
        g_dead = false;
        g_cut_at = -1;
        locked = false;
        uint8_t before[sizeof g_st.store_bytes];
        memcpy(before, g_st.store_bytes, sizeof before);
        for (unsigned b = 0; b < 4u; ++b) {
            if (od_fr_resume() != OD_FR_REBOOT) break;
        }
        CHECK(memcmp(before, g_st.store_bytes, sizeof before) == 0);
        CHECK(g_image_calls == 0u && !locked);
        if (!g_st.rec_present || !g_st.sec[OD_HAL_SECRET_KEY].present) {
            require_finished_store_report();
        }
        check_bytes(FOREIGN, 0xa0u + FOREIGN);
        check_bytes(MISSING, 0xa0u + MISSING);
        if (!retried && g_st.store_bytes[EXCLUDED][0] == 0xffu &&
            g_st.store_bytes[EXCLUDED][1] != 0xffu) {
            retry_interrupted_store();
            retried = true;
        }
    }
    CHECK(retried);
}

bool __wrap_od_sec2_session_snapshot(const od_reply_t *rp, uint8_t sid[16],
                                    uint32_t *now_ms, uint32_t *remaining_ms)
{
    if (rp->origin != OD_ORIGIN_BLE || rp->tag != 1u || owner_sid == 0u) return false;
    memset(sid, owner_sid, 16u);
    *now_ms = g_now;
    *remaining_ms = 60000u;
    return true;
}

static void test_store_reset_retry(void)
{
    CASE("retry requires a fresh owner confirmation for this entry and live bounds");
    setup_store_reset();
    scrub_result[EXCLUDED] = OD_STORE_RESET_IO;
    CHECK(od_fr_start() == OD_FR_REBOOT);
    check_reset_complete();
    const uint16_t index = check_outcome(media[EXCLUDED].id, OD_STORE_RESET_IO);
    od_store_records_t records = {0};
    uint64_t epoch = load_report(&records).epoch;
    const od_cmd_ctx_t owner = {.rp = {OD_ORIGIN_BLE, 1u}, .was_protected = true};
    const unsigned before = probes;
    CHECK(!od_store_reset_confirm(OD_STORE_RESET_RETRY, &owner.rp, epoch, index));

    reclaim_store_test_device();
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, index, true) ==
          OD_ERR_STORE_CONFIRMATION);
    CHECK(od_store_reset_confirm(OD_STORE_RESET_RETRY, &owner.rp, epoch, index));
    ++owner_sid;
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, index, true) ==
          OD_ERR_STORE_CONFIRMATION);
    CHECK(od_store_reset_confirm(OD_STORE_RESET_RETRY, &owner.rp, epoch, index));
    g_now += OD_STORE_CONFIRM_WINDOW_S * 1000u + 1u;
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, index, true) ==
          OD_ERR_STORE_CONFIRMATION);
    CHECK(od_store_reset_confirm(OD_STORE_RESET_RETRY, &owner.rp, epoch, index));
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch - 1u, index, false) ==
          OD_ERR_STORE_STALE);
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, 100u, false) ==
          OD_ERR_STORE_CONFLICT);
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, index, false) ==
          OD_ERR_STORE_MTU);
    busy = true;
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, index, true) ==
          OD_ERR_STORE_BUSY);
    busy = false;
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, index, true) ==
          OD_ERR_STORE_CONFIRMATION);
    CHECK(probes == before);

    media[EXCLUDED].length -= 4096u;
    CHECK(od_store_reset_confirm(OD_STORE_RESET_RETRY, &owner.rp, epoch, index));
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, index, true) ==
          OD_ERR_STORE_RECOVERY);
    CHECK(scrubs[EXCLUDED] == 1u);
    epoch = load_report(&records).epoch;
    media[EXCLUDED].length += 4096u;
    media[EXCLUDED].id = 49u;
    scrub_result[EXCLUDED] = OD_STORE_RESET_VERIFIED;
    CHECK(od_store_reset_confirm(OD_STORE_RESET_RETRY, &owner.rp, epoch, index));
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, index, true) == 0u);
    check_bytes(EXCLUDED, 0xffu);
    check_outcome(11u + EXCLUDED, OD_STORE_RESET_VERIFIED_AFTER_INCOMPLETE);
    CHECK(load_report(&records).epoch != epoch);
    CHECK(scrubs[EXCLUDED] == 2u && scrubs[LEGACY] == 1u && !locked);
}

static void test_store_reset_retire(void)
{
    CASE("retirement preserves unresolved evidence through a failed publication");
    setup_store_reset();
    CHECK(od_fr_start() == OD_FR_REBOOT);
    reclaim_store_test_device();
    const od_cmd_ctx_t owner = {.rp = {OD_ORIGIN_BLE, 1u}, .was_protected = true};
    od_store_records_t records = {0};
    const uint64_t epoch = load_report(&records).epoch;
    const uint16_t index = check_outcome(media[MISSING].id, OD_STORE_RESET_ABSENT);
    CHECK(od_store_reset_confirm(OD_STORE_RETIRE, &owner.rp, epoch, index));
    CHECK(od_store_reset_recover_entry(OD_STORE_RETIRE, &owner, epoch, index, true) ==
          OD_ERR_STORE_RECOVERY);
    permanently_missing = true;
    probe_result[MISSING] = OD_STORE_RESET_PENDING;
    CHECK(od_store_reset_confirm(OD_STORE_RETIRE, &owner.rp, epoch, index));
    CHECK(od_store_reset_recover_entry(OD_STORE_RETIRE, &owner, epoch, index, true) ==
          OD_ERR_STORE_CONFLICT);
    media[MISSING].length -= 4096u;
    CHECK(od_store_reset_confirm(OD_STORE_RETIRE, &owner.rp, epoch, index));
    CHECK(od_store_reset_recover_entry(OD_STORE_RETIRE, &owner, epoch, index, true) ==
          OD_ERR_STORE_CONFLICT);
    media[MISSING].length += 4096u;
    probe_result[MISSING] = OD_STORE_RESET_ABSENT;
    CHECK(od_store_reset_confirm(OD_STORE_RETIRE, &owner.rp, epoch, index));
    g_cut_at = g_mut;
    CHECK(od_store_reset_recover_entry(OD_STORE_RETIRE, &owner, epoch, index, true) ==
          OD_ERR_STORE_IO);
    CHECK(g_dead);
    g_st = g_cut_snap;
    g_dead = false;
    g_cut_at = -1;
    ++owner_sid;
    CHECK(od_store_reset_recover_entry(OD_STORE_RETIRE, &owner, epoch, index, true) ==
          OD_ERR_STORE_CONFIRMATION);
    check_outcome(media[MISSING].id, OD_STORE_RESET_ABSENT);
    CHECK(od_store_reset_confirm(OD_STORE_RETIRE, &owner.rp, epoch, index));
    CHECK(od_store_reset_recover_entry(OD_STORE_RETIRE, &owner, epoch, index, true) == 0u);
    check_outcome(media[MISSING].id, OD_STORE_RESET_RETIRED_UNSANITIZED);
    CHECK(load_report(&records).flags == OD_STORE_REPORT_INCOMPLETE);
    CHECK(od_store_records_lookup(&records, &media[MISSING], NULL) == OD_STORE_RECORD_BLOCKED);
    check_bytes(MISSING, 0xa0u + MISSING);
    CHECK(scrubs[MISSING] == 0u);
}

static void test_store_reset_secret_failures(void)
{
    CASE("a failed config scrub retains the key until the secrets can be cleared");
    setup_store_reset();
    g_config_write_failures = OD_FR_MAX_ERASE_FAILS;
    CHECK(od_fr_start() == OD_FR_LOCKED);
    for (unsigned attempt = 1u; attempt < OD_FR_MAX_ERASE_FAILS; ++attempt) {
        boot(OD_HAL_RESET_SOFTWARE);
        CHECK(g_rep.reset_locked && g_rep.state == OD_SEC2_LOCKED && g_reboots == 0u);
        CHECK(g_st.sec[OD_HAL_SECRET_KEY].present && g_st.rec_present && !stored_secret_free());
    }
    struct od_fr_marker pending;
    CHECK(g_config_write_failures == 0u && g_config_erase_calls == 0u);
    CHECK(od_fr_pending(&pending) && pending.stage == OD_FR_STAGE_SCRUB && !pending.legacy);
    CHECK(scrubs[EXCLUDED] == 1u && scrubs[LEGACY] == 1u);
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_reboots == 1u);
    check_reset_complete();
    CHECK(scrubs[EXCLUDED] == 1u && scrubs[LEGACY] == 1u);

    CASE("a persistent config deletion failure locks with durable store outcomes");
    setup_store_reset();
    g_config_failures = OD_FR_MAX_ERASE_FAILS;
    CHECK(od_fr_start() == OD_FR_REBOOT);
    CHECK(od_fr_resume() == OD_FR_REBOOT);
    CHECK(od_fr_resume() == OD_FR_LOCKED);
    CHECK(!g_st.sec[OD_HAL_SECRET_KEY].present && g_st.rec_present && stored_secret_free());
    CHECK(g_config_erase_calls == OD_FR_MAX_ERASE_FAILS && od_fr_pending(NULL));
    CHECK(scrubs[EXCLUDED] == 1u && scrubs[LEGACY] == 1u);
    require_finished_store_report();
    CHECK(od_fr_resume() == OD_FR_REBOOT);
    check_reset_complete();
    CHECK(scrubs[EXCLUDED] == 1u && scrubs[LEGACY] == 1u);
}

static void test_store_reset_orphan(void)
{
    CASE("boot finalizes an orphaned inventory after an idle or aborted reset pin");
    for (unsigned attempt = 0; attempt < 2u; ++attempt) {
        setup_store_reset();
        CHECK(od_store_reset_begin() == OD_STORE_RECORD_OK);
        if (attempt == 1u) {
            g_pin_n = held(1000u);
            g_pin_i = 0u;
            g_pin_trace = g_trace;
        } else {
            static const uint8_t released[] = {0u};
            g_pin_n = 1u;
            g_pin_i = 0u;
            g_pin_trace = released;
        }
        boot(OD_HAL_RESET_SOFTWARE);
        g_pin_trace = NULL;
        CHECK(g_reboots == 0u && g_rep.state == OD_SEC2_CLAIMED);
        CHECK(g_st.rec_present && g_st.sec[OD_HAL_SECRET_KEY].present && !od_fr_pending(NULL));
        CHECK(probes == 0u);
        check_outcome(media[EXCLUDED].id, OD_STORE_RESET_UNPROVEN);
        check_bytes(EXCLUDED, 0xa0u + EXCLUDED);
        od_store_records_t records = {0};
        CHECK(load_report(&records).flags == OD_STORE_REPORT_INCOMPLETE);
        CHECK(od_store_records_lookup(&records, &media[EXCLUDED], NULL) == OD_STORE_RECORD_BLOCKED);
    }
}

static void test_store_reset_writer_race(void)
{
    CASE("an intervening durable writer invalidates a confirmed retry before any erase");
    setup_store_reset();
    scrub_result[EXCLUDED] = OD_STORE_RESET_IO;
    CHECK(od_fr_start() == OD_FR_REBOOT);
    reclaim_store_test_device();
    od_store_records_t records = {0};
    const uint64_t epoch = load_report(&records).epoch;
    const uint16_t index = check_outcome(media[EXCLUDED].id, OD_STORE_RESET_IO);
    const od_cmd_ctx_t owner = {.rp = {OD_ORIGIN_BLE, 1u}, .was_protected = true};
    CHECK(od_store_reset_confirm(OD_STORE_RESET_RETRY, &owner.rp, epoch, index));
    const unsigned before = probes;
    adopt_at_acquire = true;
    CHECK(od_store_reset_recover_entry(OD_STORE_RESET_RETRY, &owner, epoch, index, true) ==
          OD_ERR_STORE_STALE);
    CHECK(!locked && probes == before && scrubs[EXCLUDED] == 1u);
    CHECK(load_report(&records).epoch != epoch);
    CHECK(od_store_records_lookup(&records, &media[EXTRA], NULL) == OD_STORE_RECORD_ADOPTED);
}


static void test_store_reset_legacy_marker(void)
{
    CASE("an interrupted legacy reset waits for fresh physical consent after upgrade");
    setup_store_reset();
    g_check_store_report = false;
    provision(true, true, OD_SECURITY_FLAG_RESET_PIN_ENABLED | OD_SECURITY_FLAG_RESET_PIN_POLARITY |
              OD_SECURITY_FLAG_NO_RESET_PATTERN, 3u);
    g_check_store_report = true;
    const struct od_fr_marker old = {.stage = OD_FR_STAGE_SCRUB, .legacy = true};
    uint8_t marker[OD_FR_OS2R_LEN];
    od_fr_marker_encode(&old, marker);
    CHECK(marker[4] == 2u && marker[5] == OD_FR_STAGE_SCRUB);
    struct od_fr_marker decoded = {0};
    CHECK(od_fr_marker_decode(marker, &decoded) && decoded.legacy);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, marker, sizeof marker));
    const struct storage before = g_st;
    static const uint8_t released[] = {0u};
    g_pin_n = 1u;
    g_pin_i = 0u;
    g_pin_trace = released;
    boot(OD_HAL_RESET_SOFTWARE);
    CHECK(g_rep.reset_locked && g_rep.state == OD_SEC2_LOCKED && g_reboots == 0u);
    CHECK(memcmp(&g_st, &before, sizeof before) == 0);
    CHECK(probes == 0u && writes == 0u);

    CASE("a counted boot cannot reuse legacy power-cycle history as fresh consent");
    const struct od_sec2_state_rec history = {OD_SEC2_OS2S_MIGRATED, OD_FR_PATTERN_SHORT_BOOTS, 1u};
    uint8_t encoded_history[OD_SEC2_OS2S_LEN];
    od_sec2_os2s_encode(&history, encoded_history);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, encoded_history, sizeof encoded_history));
    const struct storage counted_before = g_st;
    g_pin_i = 0u;
    boot(OD_HAL_RESET_POWER_ON);
    CHECK(od_claim_cause_counted(g_rep.cause) && g_rep.short_boots == OD_FR_PATTERN_SHORT_BOOTS);
    CHECK(g_rep.reset_locked && g_rep.state == OD_SEC2_LOCKED && g_reboots == 0u);
    CHECK(memcmp(&g_st, &counted_before, sizeof counted_before) == 0);
    CHECK(probes == 0u && writes == 0u);

    CASE("a fresh reset pin supersedes the legacy marker after inventory is durable");
    g_pin_n = held(6000u);
    g_pin_i = 0u;
    g_pin_trace = g_trace;
    boot(OD_HAL_RESET_SLEEP_WAKE);
    g_pin_trace = NULL;
    CHECK(g_reboots == 1u);
    check_reset_complete();
    check_outcome(media[LEGACY].id, OD_STORE_RESET_VERIFIED);
    CHECK(g_image_calls == 0u);

    const struct od_fr_marker qualified = {.stage = OD_FR_STAGE_SCRUB};
    od_fr_marker_encode(&qualified, marker);
    CHECK(marker[4] == 3u && od_fr_marker_decode(marker, &decoded) && !decoded.legacy);
}

static void test_store_reset_legacy_marker_publication_failure(void)
{
    CASE("a failed qualified marker write over a legacy marker leaves an incomplete report");
    setup_store_reset();
    const struct od_fr_marker old = {.stage = OD_FR_STAGE_SCRUB, .legacy = true};
    uint8_t marker[OD_FR_OS2R_LEN];
    od_fr_marker_encode(&old, marker);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, marker, sizeof marker));
    g_marker_writes_before_fail = 0;
    g_pin_n = held(6000u);
    g_pin_i = 0u;
    g_pin_trace = g_trace;
    boot(OD_HAL_RESET_SLEEP_WAKE);
    g_pin_trace = NULL;
    struct od_fr_marker pending;
    CHECK(od_fr_pending(&pending) && pending.legacy);
    CHECK(g_rep.reset_locked && g_rep.state == OD_SEC2_LOCKED && g_reboots == 0u);
    CHECK(g_st.sec[OD_HAL_SECRET_KEY].present && g_st.rec_present && !stored_secret_free());
    CHECK(probes == 0u && g_image_calls == 0u);
    check_bytes(LEGACY, 0xa0u + LEGACY);
    check_outcome(media[LEGACY].id, OD_STORE_RESET_UNPROVEN);
    od_store_records_t records = {0};
    CHECK(load_report(&records).flags == OD_STORE_REPORT_INCOMPLETE);
}

static void test_store_reset_second_gesture(void)
{
    CASE("a second generic reset preserves the exact-entry retry requirement");
    setup_store_reset();
    scrub_result[EXCLUDED] = OD_STORE_RESET_IO;
    CHECK(od_fr_start() == OD_FR_REBOOT);
    check_outcome(media[EXCLUDED].id, OD_STORE_RESET_IO);
    reclaim_store_test_device();
    scrub_result[EXCLUDED] = OD_STORE_RESET_VERIFIED;
    CHECK(od_fr_start() == OD_FR_REBOOT);
    check_outcome(media[EXCLUDED].id, OD_STORE_RESET_IO);
    CHECK(scrubs[EXCLUDED] == 1u);
    CHECK(g_st.store_bytes[EXCLUDED][1] == 0xa0u + EXCLUDED);
    check_reset_complete();
}

static void test_store_reset_invalid_journal(void)
{
    CASE("a corrupt or unknown journal refuses reset and preserves ownership");
    for (unsigned scenario = 0u; scenario < 2u; ++scenario) {
        setup_store_reset();
        if (scenario == 0u) {
            g_st.evidence[g_st.evidence_len - 1u] ^= 1u;
        } else {
            enum { VERSION_OFFSET = 4, CRC_OFFSET = 16, HEADER_SIZE = 20 };
            ++g_st.evidence[VERSION_OFFSET];
            const uint32_t prefix = od_config_store_crc32(g_st.evidence, CRC_OFFSET);
            const uint32_t crc = od_config_store_crc32_update(prefix, g_st.evidence + HEADER_SIZE,
                                                             g_st.evidence_len - HEADER_SIZE);
            for (unsigned i = 0; i < 4u; ++i) {
                g_st.evidence[CRC_OFFSET + i] = (uint8_t)(crc >> (8u * i));
            }
        }
        const struct storage before = g_st;
        CHECK(od_fr_start() == OD_FR_NONE);
        CHECK(memcmp(&g_st, &before, sizeof before) == 0);
        CHECK(!od_fr_pending(NULL) && probes == 0u && writes == 0u);
    }
}

static void run_store_reset_tests(void)
{
    test_store_reset_outcomes();
    test_store_reset_unrecorded_replacement();
    test_store_reset_failures();
    test_store_reset_cuts();
    test_store_reset_retry();
    test_store_reset_retire();
    test_store_reset_secret_failures();
    test_store_reset_orphan();
    test_store_reset_writer_race();
    test_store_reset_legacy_marker();
    test_store_reset_legacy_marker_publication_failure();
    test_store_reset_second_gesture();
    test_store_reset_invalid_journal();
    printf("claim_store_reset: %u checks, %u failures\n", g_checks, g_failures);
}
