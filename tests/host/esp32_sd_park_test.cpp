#include "driver/gpio.h"
#include "od_config.h"
#include "od_drive_app.h"
#include "od_epd_esp.h"
#include "od_hal_gpio.h"
#include "od_hal_time.h"
#include "od_watchdog_app.h"

#include <cstdio>
#include <cstdlib>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); \
} } while (0)

struct od_config globalConfig;
volatile uint8_t pwrmgmState;
uint32_t pwrmgmOffDeadlineMs;

bool displayUsesNativeDriver(void) { return false; }
bool od_epd_esp_open(const struct DisplayConfig *) { return true; }
bool od_watchdog_app_safe_mode(void) { return false; }
void od_watchdog_app_phase(uint8_t) {}
uint32_t od_hal_uptime_ms(void) { return 0u; }
void pwrmgm(bool) {}

void od_hal_gpio_config_output(uint8_t pin, bool high)
{
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, high);
}

static void check_park(uint16_t manufacturer, uint8_t board, bool parked)
{
    fake_esp32_reset();
    globalConfig.manufacturer_data.manufacturer_id = manufacturer;
    globalConfig.manufacturer_data.board_type = board;
    CHECK(od_drive_app_panel_up(&globalConfig.displays[0]));
    CHECK(fake_esp32_pin_level(8) == (parked ? 1 : -1));
    CHECK(fake_esp32_pin_level(10) == (parked ? 0 : -1));
}

int main()
{
    globalConfig.display_count = 1u;
    auto &panel = globalConfig.displays[0];
    panel.clk_pin = 13u;
    panel.data_pin = 14u;
    panel.cs_pin = 15u;

    check_park(OD_MANUFACTURER_WAVESHARE, 1u, false);
    check_park(OD_MANUFACTURER_SEEED, 1u, false);
    check_park(OD_MANUFACTURER_WAVESHARE, 9u, false);
    check_park(OD_MANUFACTURER_SEEED, 9u, true);
    panel.cs_pin = 7u;
    check_park(OD_MANUFACTURER_SEEED, 9u, true);
}
