/* om66_wake_pins_test.c -- a config change moves the pins that wake the chip along with the
 * buttons, and lets go of the LED's pins (targets/onmicro-om6626/src/od_om66_cmd.c,
 * od_om66_button.c, od_om66_led.c, od_om66_sleep.c). */
#include "od_om66_sdk.h"

#include "od_om66_ble.h"
#include "od_om66_target.h"

#include "od_cfg_index.h"
#include "od_check.h"
#include "od_claim_app.h"
#include "od_config.h"
#include "od_config_asm.h"
#include "od_config_store.h"
#include "od_hal_time.h"
#include "od_led.h"

#include "evt_timer.h"
#include "pm.h"

#include <string.h>

fake_dwt_t fake_dwt;
fake_core_debug_t fake_core_debug;

/* Of the stored config. */
static uint8_t button_pin, led_pin = OD_PIN_UNUSED, buzzer_enable_pin = OD_PIN_UNUSED;
static uint32_t wake_pins;
static bool level[32];

void drv_pmu_wakeup_pin_set(uint32_t pin_mask, pmu_pin_wakeup_type_t trigger_type)
{
    if (trigger_type == PMU_PIN_WAKEUP_DISABLE) {
        wake_pins &= ~pin_mask;
    } else {
        wake_pins |= pin_mask;
    }
}

enum od_config_tlv_result od_config_parse(struct od_config *cfg, od_span_t blob,
                                          struct od_config_report *report)
{
    (void)blob;
    (void)report;
    cfg->binary_input_count = 1u;
    cfg->binary_inputs[0].input_type = 1u;
    cfg->binary_inputs[0].pins_used = 1u;
    cfg->binary_inputs[0].input_pin_1 = button_pin;
    cfg->led_count = led_pin != OD_PIN_UNUSED ? 1u : 0u;
    cfg->leds[0] = (struct LedConfig){ .led_1_r = led_pin, .led_2_g = OD_PIN_UNUSED,
                                       .led_3_b = OD_PIN_UNUSED, .led_4 = OD_PIN_UNUSED,
                                       .led_flags = 0x01u /* active low */ };
    return OD_CFG_TLV_OK;
}

int main(void)
{
    const uint8_t blink[OD_LED_PATTERN_LEN] = { 0xF1u, 0xE0u, 0x12u, 0x01u };

    button_pin = 11u;
    CHECK(od_om66_config_load());
    od_om66_button_init();
    od_om66_sleep_init();
    CHECK(wake_pins == 1u << 11);

    CASE("the button moves");
    button_pin = 12u;
    od_om66_config_reload();
    CHECK(wake_pins == 1u << 12);

    CASE("the button goes");
    button_pin = OD_PIN_UNUSED;
    od_om66_config_reload();
    CHECK(wake_pins == 0u);

    CASE("the pin of a blinking LED becomes the buzzer's enable");
    led_pin = 24u;
    od_om66_config_reload();
    CHECK(od_om66_led_activate(0u, blink, sizeof blink) == 0);
    led_pin = OD_PIN_UNUSED;
    buzzer_enable_pin = 24u;
    od_om66_config_reload();
    CHECK(!level[24]);
    return OD_CHECK_REPORT("om66_wake_pins");
}

enum od_config_store_result od_config_store_init(void) { return OD_CONFIG_STORE_OK; }
enum od_config_store_result od_config_store_load(uint8_t *data, uint32_t *len)
{
    (void)data;
    (void)len;
    return OD_CONFIG_STORE_OK;
}
void od_config_reset(struct od_config *cfg) { memset(cfg, 0, sizeof *cfg); }
void od_config_asm_reset(struct od_config_asm *a) { (void)a; }
int od_cfg_index_build(void) { return 0; }
int od_claim_app_pin_read(uint8_t pin) { (void)pin; return 1; }
bool od_claim_app_pin_input(uint8_t pin, bool pull_up, bool pull_down)
{
    (void)pin;
    (void)pull_up;
    (void)pull_down;
    return true;
}
void od_om66_display_init(void) {}
void od_om66_buzzer_init(void) { od_om66_pin_output(buzzer_enable_pin, false); }
void od_om66_pin_output(uint8_t pin, bool high) { od_om66_pin_level(pin, high); }
void od_om66_pin_level(uint8_t pin, bool high)
{
    if (pin < sizeof level) {
        level[pin] = high;
    }
}
uint32_t od_hal_uptime_ms(void) { return 0u; }
void od_hal_delay_us(uint32_t us) { (void)us; }
void od_om66_imgstore_mount(void) {}
void od_om66_action_reload(bool boot) { (void)boot; }
void od_om66_display_request_boot(void) {}
void od_om66_ble_flag_reboot(void) {}
void pm_sleep_enable(bool enable) { (void)enable; }
bool evt_timer_set(evt_timer_t *timer, uint32_t delay, evt_timer_mode_t mode,
                   evt_timer_callback_t callback, void *param)
{
    (void)timer;
    (void)delay;
    (void)mode;
    (void)callback;
    (void)param;
    return true;
}
void evt_timer_del(evt_timer_t *timer) { (void)timer; }
