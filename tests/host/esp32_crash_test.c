/* esp32_crash_test.c -- an ESP32 whose firmware crashes at every start ends in safe mode, through the
 * target's own reset cause and retained byte and the shared watchdog policy. */
#include "od_watchdog.h"

#include "esp_system.h"

#include <stddef.h>
#include <stdio.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static esp_reset_reason_t last_reset;
esp_reset_reason_t esp_reset_reason(void) { return last_reset; }

/* One start after that reset, up to a panel refresh. */
static struct od_watchdog_boot_report start(esp_reset_reason_t reset)
{
    struct od_watchdog wdt;
    struct od_watchdog_boot_report boot;

    last_reset = reset;
    od_watchdog_boot_init(&wdt, 0u, &boot);
    od_watchdog_breadcrumb(&wdt, (uint8_t)OD_WDT_PHASE_REFRESH_WAIT);
    return boot;
}

static void three_crashes_or_hangs_in_a_row_end_in_safe_mode(void)
{
    static const esp_reset_reason_t series[][3] = {
        { ESP_RST_PANIC, ESP_RST_PANIC, ESP_RST_PANIC },
        { ESP_RST_TASK_WDT, ESP_RST_PANIC, ESP_RST_INT_WDT },
        { ESP_RST_PANIC, ESP_RST_WDT, ESP_RST_CPU_LOCKUP },
    };

    for (size_t i = 0u; i < sizeof series / sizeof series[0]; i++) {
        (void)start(ESP_RST_POWERON);
        for (unsigned n = 0u; n < 3u; n++) {
            const struct od_watchdog_boot_report boot = start(series[i][n]);

            CHECK(boot.strikes == n + 1u);
            CHECK(boot.safe_mode == (n == 2u));
            CHECK(boot.breadcrumb_valid);
            CHECK(boot.prev_phase == (uint8_t)OD_WDT_PHASE_REFRESH_WAIT);
        }
    }
}

static void any_other_reset_ends_the_series(void)
{
    static const esp_reset_reason_t others[] = {
        ESP_RST_POWERON, ESP_RST_EXT, ESP_RST_SW, ESP_RST_DEEPSLEEP, ESP_RST_BROWNOUT,
    };

    for (size_t i = 0u; i < sizeof others / sizeof others[0]; i++) {
        (void)start(ESP_RST_POWERON);
        (void)start(ESP_RST_PANIC);
        CHECK(start(ESP_RST_PANIC).strikes == 2u);
        CHECK(start(others[i]).strikes == 0u);
    }
}

int main(void)
{
    three_crashes_or_hangs_in_a_row_end_in_safe_mode();
    any_other_reset_ends_the_series();
    return failures != 0;
}
