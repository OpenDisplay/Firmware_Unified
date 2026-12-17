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

int main(int argc, char **argv)
{
    uint8_t frame[256];
    char line[514];
    if (argc != 6) return 2;
    setup(!strcmp(argv[1], "legacy"));
    storage_time = 100000;
    if (!strcmp(argv[1], "locked")) {
        put_os2k(OD_SEC2_ORIGIN_CLAIMED, 2, MASTER);
        put_os2s(3);
        if (od_sec2_boot(NULL) != OD_SEC2_LOCKED) return 3;
    }
    if (!strcmp(argv[1], "resume")) {
        FILE *file = fopen(argv[2], "rb");
        if (!file || fread(g_secret, sizeof g_secret, 1, file) != 1 || fclose(file)) return 4;
        if (od_sec2_boot(NULL) != OD_SEC2_CLAIMED) return 5;
    }
    g_app_sec = NULL;
    g_secret_writes = 0;
#if OD_CAP_BLE_CLAIM_V2
    limits = (struct od_sec2_link){atoi(argv[3]), atoi(argv[4]), atoi(argv[5])};
#endif
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strcspn(line, "\n");
        if (n > 2 * sizeof frame || n % 2) return 6;
        line[n] = 0;
        decode(frame, n / 2, line);
        clear_capture();
        (void)od_dispatch_frame(&BLE, od_span_make(frame, n / 2));
        for (unsigned i = 0; i < 32; ++i) {
            idle = true;
            storage_time += 1;
#if !OD_CAP_BLE_CLAIM_V2
            /* The draft display fixture backdates completion by 679 ms. */
            if (i == 1 && n >= 6 && frame[1] == 0x59 && frame[2] == 2) storage_time += 1000;
#endif
            pump_claim(1);
            (void)od_txq_process();
        }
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
