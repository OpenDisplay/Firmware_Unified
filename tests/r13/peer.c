/* Each process is a cold boot. Exchange complete driver values over stdio. */
#include <stdlib.h>
#define main fixture_main
#include "sec2_test.c"
#undef main
/* Observe the actual admission budget even when no draw is requested. */
#include "od_ble_claim_runtime.c"

static void hex(const uint8_t *data, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) printf("%02x", data[i]);
}

#if OD_CAP_BLE_CLAIM_V2
/* Lose the link with the restore job still held by the panel driver. */
static void detach(void)
{
    ++link_instance;
    hold_panel = true;
    pump_claim(4);
    CHECK(service.panel == OD_BC_RESTORE && service.panel_done && reservation && update_held);
    hold_panel = false;
    pump_claim(1);
    CHECK(restore_count == code_count);
    CHECK(!service.controller.active && !reservation && !update_held && !rebases);
}

static void prior_failures(od_span_t start)
{
    for (unsigned i = 0; i < 2; ++i) {
        storage_time = i * 200000;
        clear_capture();
        (void)od_dispatch_frame(&BLE, start);
        pump_claim(8);
        CHECK(g_sent_n == 1 && g_sent[0].len == 97);
        CHECK(service.controller.budget.history[i].outcome == OD_BC_PENDING);
        storage_time += 60000;
        detach();
        CHECK(service.controller.budget.history[i].outcome == OD_BC_FAILED);
    }
    storage_time = 590000;
}

static void settle(unsigned when)
{
    struct od_bc_controller *c = &service.controller;
    CHECK(!idle && c->writer && od_sec2_owner_pending());
    detach();
    CHECK(c->writer && c->budget.history[2].outcome == OD_BC_PENDING);
    storage_time = when;
    idle = true;
    pump_claim(8);
    CHECK(!c->writer && !c->active && !reservation && !update_held && !rebases);
    CHECK(!g_sent_n && !od_sec2_owner_pending() && !od_sec2_session_live(NULL));
    CHECK(restore_count == 3 && c->budget.history[2].outcome == OD_BC_FAILED);
    CHECK(c->budget.cooldown_until == (when == 595000 ? 1195000 : 0));
    CHECK(od_bc_wait(&c->budget, 1194999).seconds == (when == 595000 ? 1 : 0));
    CHECK(!od_bc_wait(&c->budget, 1195000).seconds);
}
#endif

int main(int argc, char **argv)
{
    uint8_t frame[256];
    char line[514];
    if (argc != 6) return 2;
    setup(!strcmp(argv[1], "legacy"));
    storage_time = 100000;
    if (!strcmp(argv[1], "legacy")) {
        struct od_sec2_key_rec key;
        struct od_sec2_state_rec state;
        CHECK(od_sec2_os2k_decode(g_secret[0].data, &key) && key.origin == OD_SEC2_ORIGIN_LEGACY);
        CHECK(od_sec2_os2s_decode(g_secret[1].data, &state) && state.key_gen == key.gen);
        CHECK(state.flags & OD_SEC2_OS2S_MIGRATED);
    }
    bool locked = !strcmp(argv[1], "locked");
    if (locked || !strcmp(argv[1], "resume")) {
        FILE *file = fopen(argv[2], "rb");
        if (!file || fread(g_secret, sizeof g_secret, 1, file) != 1 || fclose(file)) return 4;
        if (locked) put_os2s(3);  /* Raise the floor above the migrated owner. */
        if (od_sec2_boot(NULL) != (locked ? OD_SEC2_LOCKED : OD_SEC2_CLAIMED)) return 5;
    }
    g_app_sec = NULL;
    g_secret_writes = 0;
#if OD_CAP_BLE_CLAIM_V2
    unsigned when = !strcmp(argv[1], "early") ? 595000 : !strcmp(argv[1], "late") ? 620000 : 0;
    const unsigned probes[] = {601000, 620000, 1194999, 1195000};
    unsigned probe = when == 595000 ? 0 : 1;
    bool read_error = !strcmp(argv[1], "read-error");
    bool repair_error = !strcmp(argv[1], "repair-error");
    if (when) g_secret_fail_after = 0;
    if (repair_error) g_secret_fail_after = 1;
    limits = (struct od_sec2_link){atoi(argv[3]), atoi(argv[4]), atoi(argv[5])};
#endif
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strcspn(line, "\n");
        if (n > 2 * sizeof frame || n % 2) return 6;
        line[n] = 0;
        decode(frame, n / 2, line);
        od_span_t value = od_span_make(frame, n / 2);
#if OD_CAP_BLE_CLAIM_V2
        if (when && !code_count) prior_failures(value);
        if (when && puts_count) {
            if (probe >= sizeof probes / sizeof probes[0]) return 11;
            storage_time = probes[probe++];
        }
        if (read_error && puts_count) ++link_instance;
#endif
        clear_capture();
        (void)od_dispatch_frame(&BLE, value);
#if OD_CAP_BLE_CLAIM_V2
        if (when && service.controller.writer) settle(when);
        if (read_error && puts_count) state_io = true;
#endif
        for (unsigned i = 0; i < 32; ++i) {
            idle = true;
#if OD_CAP_BLE_CLAIM_V2
            if (!when) storage_time += 1;
#else
            storage_time += 1;
            /* The draft display fixture backdates completion by 679 ms. */
            if (i == 1 && n >= 6 && frame[1] == 0x59 && frame[2] == 2) storage_time += 1000;
#endif
            pump_claim(1);
            (void)od_txq_process();
        }
#if OD_CAP_BLE_CLAIM_V2
        if (puts_count && read_error) {
            CHECK(service.controller.unresolved && od_sec2_owner_pending());
            CHECK(restore_count == 1 && !rebases);
            CHECK(!reservation && !update_held && !od_sec2_session_live(NULL));
            CHECK(service.controller.budget.history[0].outcome == OD_BC_PENDING);
        }
        if (puts_count && repair_error) {
            CHECK(!g_secret[1].present && g_rest_syncs == 1 && rebases == 1 && restore_count == 1);
            CHECK(od_sec2_session_live(&BLE) && !od_sec2_owner_pending());
            CHECK(service.controller.budget.history[0].outcome == OD_BC_DURABLE);
        }
#endif
        if (g_sent_n > SENT_MAX || g_failures) return 7;
        if (service.controller.budget.count != code_count) return 9;
        if (!strcmp(argv[1], "fresh") && !puts_count && g_secret_writes) return 10;
        FILE *file = fopen(argv[2], "wb");
        if (!file || fwrite(g_secret, sizeof g_secret, 1, file) != 1 || fclose(file)) return 8;
        printf("%u %u %u %u", code_count, puts_count, g_hook_calls, g_hook_sealed);
        for (unsigned i = 0; i < g_sent_n; ++i) {
            putchar(' ');
            hex(g_sent[i].data, g_sent[i].len);
        }
        puts("");
        fflush(stdout);
    }
    return 0;
}
