/* Factory reset of the image stores (protocol 13.4) through the real od_store_reset.c: every fixed
 * raw store in the registry is erased, format sector first, and a card is never touched. Each
 * store is STORE_SECTORS fake sectors of one byte each; 0xFF reads erased. */
static const od_store_binding_t s_reset_bindings[] = {
    {11u, OD_STORE_KIND_INTERNAL, 0u, 0u, OD_STORE_CS_NONE, 0u, STORE_SECTORS * OD_NOR_SECTOR_SIZE},
    {12u, OD_STORE_KIND_INTERNAL, 1u, 1u, OD_STORE_CS_NONE, 0u, STORE_SECTORS * OD_NOR_SECTOR_SIZE},
    {13u, OD_STORE_KIND_SD, 0u, 0u, OD_STORE_CS_NONE, 0u, 0u},
};
static od_store_registry_t s_reset_registry;
static bool locked, busy;
static int pinned = -1;
static bool open_fails[STORE_COUNT];
static int erase_fails_at[STORE_COUNT];     /* sector whose erase reports failure; -1 none */
static int verify_fails_at[STORE_COUNT];    /* sector left unerased though its erase succeeds */
static unsigned opens[STORE_COUNT];
static unsigned erase_log[64];              /* store * 16 + sector, in call order */
static unsigned erase_log_n;

void od_store_inventory_invalidate_bindings(void) { }

const od_store_registry_t *od_store_inventory_app_registry(void)
{
    if (s_reset_registry.count == 0u) {
        CHECK(od_store_registry_init(&s_reset_registry, s_reset_bindings,
                                     sizeof s_reset_bindings / sizeof s_reset_bindings[0], 11u));
    }
    return &s_reset_registry;
}

static void require_stores_erased(void)
{
    if (!g_check_stores || g_dead) return;
    for (unsigned s = 0; s < STORE_COUNT; ++s) {
        for (unsigned i = 0; i < STORE_SECTORS; ++i) {
            const bool fixed = s != CARD && !open_fails[s] && erase_fails_at[s] != (int)i &&
                               verify_fails_at[s] != (int)i;
            CHECK(fixed ? g_st.store_bytes[s][i] == 0xffu : g_st.store_bytes[s][i] == 0xa0u + s);
        }
    }
}

bool od_store_reset_app_acquire(void)
{
    CHECK(!locked && pinned < 0);
    if (busy || g_dead) return false;
    locked = true;
    return true;
}

void od_store_reset_app_release(void)
{
    CHECK(locked && pinned < 0);
    locked = false;
}

bool od_store_reset_app_open(const od_store_binding_t *binding, uint32_t *region_bytes)
{
    CHECK(locked && pinned < 0 && binding->kind != OD_STORE_KIND_SD);
    const int s = binding->id == 11u ? 0 : binding->id == 12u ? 1 : -1;
    CHECK(s >= 0);
    if (s < 0) return false;
    ++opens[s];
    if (open_fails[s] || g_dead) return false;
    pinned = s;
    *region_bytes = binding->length;
    return true;
}

bool od_store_reset_app_erase(uint32_t offset)
{
    CHECK(locked && pinned >= 0 && offset % OD_NOR_SECTOR_SIZE == 0u);
    const unsigned sector = offset / OD_NOR_SECTOR_SIZE;
    CHECK(sector < STORE_SECTORS);
    if (erase_log_n < sizeof erase_log / sizeof erase_log[0]) {
        erase_log[erase_log_n++] = (unsigned)pinned * 16u + sector;
    }
    if (!mutate()) return false;
    if (erase_fails_at[pinned] == (int)sector) return false;
    if (verify_fails_at[pinned] != (int)sector) g_st.store_bytes[pinned][sector] = 0xffu;
    return true;
}

bool od_store_reset_app_erased(uint32_t offset, uint32_t len)
{
    CHECK(locked && pinned >= 0 && len == OD_NOR_SECTOR_SIZE);
    return !g_dead && g_st.store_bytes[pinned][offset / OD_NOR_SECTOR_SIZE] == 0xffu;
}

void od_store_reset_app_close(void)
{
    CHECK(locked && pinned >= 0);
    pinned = -1;
}

static void setup_store_reset(void)
{
    wipe_device();
    g_check_stores = false;
    provision(true, true, OD_SECURITY_FLAG_RESET_PIN_ENABLED | OD_SECURITY_FLAG_RESET_PIN_POLARITY, 3u);
    g_st.images = g_st.bonds = true;
    locked = busy = false;
    pinned = -1;
    erase_log_n = 0u;
    for (unsigned s = 0; s < STORE_COUNT; ++s) {
        open_fails[s] = false;
        erase_fails_at[s] = verify_fails_at[s] = -1;
        opens[s] = 0u;
        memset(g_st.store_bytes[s], 0xa0u + s, sizeof g_st.store_bytes[s]);
    }
    g_mut = 0;
    g_check_stores = true;
}

static void check_reset_complete(void)
{
    CHECK(!od_fr_pending(NULL));
    CHECK(!g_st.rec_present && !g_st.sec[OD_HAL_SECRET_KEY].present && !g_st.bonds);
    CHECK(g_st.images && g_image_calls == 0u && !locked && pinned < 0);
}

/* Each store's first erase is its format sector, verified before the next sector. */
static void check_format_first(void)
{
    bool seen[STORE_COUNT] = { false };
    for (unsigned i = 0; i < erase_log_n; ++i) {
        const unsigned s = erase_log[i] / 16u;
        if (!seen[s]) CHECK(erase_log[i] % 16u == 0u);
        seen[s] = true;
    }
}

static void test_store_reset_fixed_only(void)
{
    CASE("a reset pin erases every fixed raw store, format sector first, and leaves the card");
    setup_store_reset();
    g_pin_n = held(6000u);
    g_pin_i = 0u;
    g_pin_trace = g_trace;
    boot(OD_HAL_RESET_SLEEP_WAKE);
    g_pin_trace = NULL;
    CHECK(g_reboots == 1u);
    check_reset_complete();
    require_stores_erased();
    CHECK(opens[0] == 1u && opens[1] == 1u && opens[CARD] == 0u);
    CHECK(erase_log_n == 2u * STORE_SECTORS);
    check_format_first();
}

static void test_store_reset_failures(void)
{
    CASE("a store that cannot be proven is left as it is and the reset finishes");
    setup_store_reset();
    open_fails[1] = true;
    CHECK(od_fr_start() == OD_FR_REBOOT);
    check_reset_complete();
    require_stores_erased();

    CASE("a failed sector erase leaves the rest of the store erased and the reset finishes");
    setup_store_reset();
    erase_fails_at[0] = 1;
    verify_fails_at[1] = 0;
    CHECK(od_fr_start() == OD_FR_REBOOT);
    check_reset_complete();
    require_stores_erased();
    CHECK(erase_log_n == 2u * STORE_SECTORS);
    check_format_first();

    CASE("busy store ownership skips the erase and the reset still finishes");
    setup_store_reset();
    busy = true;
    g_check_stores = false;
    CHECK(od_fr_start() == OD_FR_REBOOT);
    check_reset_complete();
    CHECK(opens[0] == 0u && opens[1] == 0u && erase_log_n == 0u);
    for (unsigned s = 0; s < STORE_COUNT; ++s) {
        CHECK(g_st.store_bytes[s][0] == 0xa0u + s);
    }
}

enum { INTACT, FLIPPED_BIT, TOO_SHORT, TOO_LONG, DAMAGES };

static void damage_settings(unsigned damage)
{
    if (damage == FLIPPED_BIT) {
        g_st.rec[OD_CONFIG_STORE_HEADER_SIZE + 40u] ^= 1u;
    } else if (damage == TOO_SHORT) {
        g_st.rec_len = OD_CONFIG_STORE_HEADER_SIZE - 1u;
    } else if (damage == TOO_LONG) {
        g_st.rec[13] = 0x20u;   /* its length field says 8 kB */
    }
    g_check_stores = damage == INTACT;     /* a damaged record goes before the stores */
}

static void test_store_reset_damaged_settings(void)
{
    CASE("five power cycles reset a claimed display whose settings record is damaged");
    for (unsigned damage = FLIPPED_BIT; damage < DAMAGES; ++damage) {
        setup_store_reset();
        damage_settings(damage);
        for (unsigned i = 0; i < 5u; ++i) cycle(3000u);
        CHECK(g_reboots == 1u);
        check_reset_complete();
        g_check_stores = true;
        require_stores_erased();
        boot(OD_HAL_RESET_SOFTWARE);
        CHECK(g_rep.state == OD_SEC2_UNCLAIMED);
    }

    CASE("a damaged record whose erase fails once stays, and the key with it, for the next boot");
    for (unsigned damage = FLIPPED_BIT; damage < DAMAGES; ++damage) {
        setup_store_reset();
        damage_settings(damage);
        g_config_failures = 1u;
        CHECK(od_fr_start() == OD_FR_LOCKED && od_fr_pending(NULL));
        CHECK(g_st.rec_present && g_st.sec[OD_HAL_SECRET_KEY].present && erase_log_n == 0u);
        CHECK(od_fr_resume() == OD_FR_REBOOT);
        check_reset_complete();
        g_check_stores = true;
        require_stores_erased();
    }

    CASE("a settings write that fails once keeps the record and the key for the next boot");
    setup_store_reset();
    g_config_write_failures = 1u;
    CHECK(od_fr_start() == OD_FR_LOCKED && od_fr_pending(NULL));
    CHECK(g_st.rec_present && g_st.sec[OD_HAL_SECRET_KEY].present && erase_log_n == 0u);
    CHECK(od_fr_resume() == OD_FR_REBOOT);
    check_reset_complete();
    require_stores_erased();
}

static void test_store_reset_cuts(unsigned damage)
{
    CASE("a cut anywhere resumes until every fixed store is erased and the reset finishes");
    int total = 0;
    bool repeated = false, key_without_record = false;
    for (int limit = -1; limit < total || limit < 0; ++limit) {
        setup_store_reset();
        damage_settings(damage);
        g_cut_at = limit;
        (void)od_fr_start();
        if (limit < 0) {
            check_reset_complete();
            total = g_mut;
            CHECK(total >= (int)(2u * STORE_SECTORS));
            continue;
        }
        CHECK(g_dead);
        g_st = g_cut_snap;
        g_dead = false;
        g_cut_at = -1;
        locked = false;
        pinned = -1;
        const bool pending = od_fr_pending(NULL);
        const unsigned before = opens[0];
        key_without_record |= !g_st.rec_present && g_st.sec[OD_HAL_SECRET_KEY].present;
        for (unsigned b = 0; b < 4u; ++b) {
            if (od_fr_resume() != OD_FR_REBOOT || !od_fr_pending(NULL)) break;
        }
        if (!pending) continue;
        check_reset_complete();
        g_check_stores = true;
        require_stores_erased();
        repeated |= before != 0u && opens[0] > before;
    }
    CHECK(repeated && key_without_record == (damage != INTACT));
}

static void test_owner_publication_cuts(void)
{
    CASE("the claimed key survives cuts before state repair and config sync");
    for (int cut = 0; cut <= 3; ++cut) {
        struct od_sec2_records records = {0};
        uint8_t encoded[OD_SEC2_OS2K_LEN];
        struct od_sec2_key_rec key;

        wipe_device();
        provision(false, false, 0u, 0xffu);
        boot(OD_HAL_RESET_SOFTWARE);
        od_config_store_claim_hold(true);
        CHECK(od_sec2_owner_begin(7, K1, encoded));
        CHECK(od_sec2_os2k_decode(encoded, &key));
        CHECK(key.gen == 1 && key.origin == OD_SEC2_ORIGIN_CLAIMED);
        CHECK(!od_sec2_owner_begin(8, K1, encoded));
        CHECK(od_fr_start() == OD_FR_NONE && !od_fr_pending(NULL));
        CHECK(!od_sec2_os2s_put(0, 1));
        od_sec2_disconnect();
        CHECK(od_sec2_owner_pending());
        g_mut = 0;
        g_cut_at = cut;
        (void)od_hal_secret_write(OD_HAL_SECRET_KEY, encoded, sizeof encoded);
        memset(encoded, 0, sizeof encoded);
        records.key_status = OD_SECRET_IO;
        CHECK(!od_sec2_owner_settle(7, &records, NULL, false).known);
        CHECK(od_sec2_owner_pending());
        records.key_status = od_hal_secret_read(OD_HAL_SECRET_KEY, records.key, sizeof records.key)
                             ? OD_SECRET_OK : OD_SECRET_MISSING;
        CHECK(od_hal_secret_read(OD_HAL_SECRET_STATE, records.state, sizeof records.state));
        CHECK(!od_sec2_owner_settle(8, &records, NULL, false).known);
        CHECK(od_sec2_owner_pending());
        struct od_sec2_evidence result = od_sec2_owner_settle(7, &records, NULL, false);
        CHECK(result.known && result.durable == (cut != 0));
        CHECK(!od_sec2_owner_pending() && od_sec2_key_is(K1) == (cut != 0));
        CHECK(!od_sec2_owner_settle(7, &records, NULL, false).known);
        CHECK(g_mut == 1);
        od_sec2_owner_repair();
        CHECK(g_dead == (cut < 3));
        if (!g_dead) {
            CHECK(g_parsed.reserved[0] == OD_SEC27_AT_REST_SEC2);
            od_config_store_hold_writes(true);
            CHECK(od_config_store_save_rest(s_ws, sizeof s_ws, encoded, sizeof encoded) == OD_CONFIG_STORE_BUSY);
            od_config_store_hold_writes(false);
            CHECK(od_config_store_save(s_ws, sizeof s_ws, encoded, sizeof encoded) == OD_CONFIG_STORE_BUSY);
        }
        od_config_store_claim_hold(false);
        if (g_dead) g_st = g_cut_snap;
        g_dead = false;
        g_cut_at = -1;
        boot(OD_HAL_RESET_POWER_ON);
        CHECK(!od_sec2_owner_pending());
        CHECK(od_sec2_state() == (cut ? OD_SEC2_CLAIMED : OD_SEC2_UNCLAIMED));
        CHECK(od_sec2_key_is(K1) == (cut != 0));
        if (cut) {
            CHECK(g_parsed.reserved[0] == OD_SEC27_AT_REST_SEC2);
            CHECK(!od_sec2_owner_begin(8, K1, encoded));
        }
    }
}

static void run_store_reset_tests(void)
{
    test_store_reset_fixed_only();
    test_store_reset_failures();
    test_store_reset_damaged_settings();
    for (unsigned damage = INTACT; damage < DAMAGES; ++damage) test_store_reset_cuts(damage);
    test_owner_publication_cuts();
    printf("claim_store_reset: %u checks, %u failures\n", g_checks, g_failures);
}
