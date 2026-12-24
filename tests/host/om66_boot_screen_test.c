/* om66_boot_screen_test.c -- a picture takes the place of a boot screen that is still due
 * (targets/onmicro-om6626/src/od_om66_display.c). The pins and the panel are stand-ins. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

/* What od_om66_display.c takes from the SDK. */
#define OD_OM66_SDK_H
typedef enum { PMU_PIN_MODE_PP, PMU_PIN_MODE_FLOAT, PMU_PIN_MODE_PU, PMU_PIN_MODE_PD } pmu_pin_mode_t;
typedef struct { uint8_t pin; struct { int func; } mux; pmu_pin_mode_t mode; int current; } pin_config_t;
#define PINMUX_GPIO_MODE_CFG 0
#define PMU_PIN_DRIVER_CURRENT_NORMAL 0
void drv_pin_init(const pin_config_t *cfg, uint32_t n);
static struct { volatile uint32_t MASK_0_7[0x400], DATA, OUTENSET, OUTENCLR; } gpio;
#define OM_GPIO0 (&gpio)

#include "../../targets/onmicro-om6626/src/od_om66_display.c"

#include "od_check.h"

static const uint8_t frame[2] = { 0xA5u, 0x27u };
static struct od_config cfg;
static bool held_back, transfer, panel_up;
static enum { COUNTING, CLEARED_BEFORE_POWER, CLEARED_BEFORE_REFRESH } restart_count;
static unsigned boot_actions_dropped;
static bool died, marked;
static unsigned boot_screens, pictures, slept, slots_done;

static void power_on(void)
{
    s_boot_applied = s_boot_pending = s_boot_deferred = false;
    boot_screens = pictures = 0u;
    held_back = true;
    od_om66_display_request_boot();
    od_om66_display_service();
    CHECK(boot_screens == 0u);
}

/* The boot screen falls due while the upload runs. */
static void upload(bool finish)
{
    const struct DisplayConfig *d = &cfg.displays[0];
    od_color_geometry_t g;
    bool shown = false;

    CHECK(od_color_display_geometry(d, d->color_scheme, &g) == OD_COLOR_OK);
    transfer = true;
    CHECK(od_xfer_app_begin_full(&g));
    held_back = false;
    od_om66_display_service();
    CHECK(boot_screens == 0u && panel_up);
    if (finish) {
        CHECK(od_xfer_app_write(0u, od_span_make(frame, sizeof frame)) == sizeof frame);
        CHECK(od_xfer_app_refresh(0u, &shown) && shown);
    } else {
        od_xfer_app_abort(OD_XFER_ABORT_STREAM_FAILED);
    }
    transfer = false;
}

int main(void)
{
    cfg.display_count = 1u;
    cfg.displays[0].pixel_width = 8u;
    cfg.displays[0].pixel_height = 2u;

    CASE("the boot screen does not cover a picture uploaded in the meantime");
    power_on();
    upload(true);
    od_om66_display_service();
    CHECK(boot_screens == 0u && pictures == 1u);

    CASE("nor a stored picture");
    power_on();
    CHECK(od_display_from_slot_arm(0u));
    od_om66_display_service();
    held_back = false;
    od_om66_display_service();
    CHECK(boot_screens == 0u && pictures == 1u);

    CASE("an upload that shows nothing leaves it due");
    power_on();
    upload(false);
    od_om66_display_service();
    CHECK(boot_screens == 1u);

    CASE("a changed key is shown over a new picture");
    od_sec2_app_key_screen_changed();
    boot_screens = 0u;
    upload(true);
    od_om66_display_service();
    CHECK(boot_screens == 1u);

    CASE("after a render that reset the chip: no boot screen, the panel put to sleep");
    died = true;
    power_on();
    held_back = false;
    slept = 0u;
    od_om66_display_service();
    CHECK(boot_screens == 0u && slept == 1u && !panel_up && marked);
    CHECK(od_display_from_slot_arm(0u));
    od_om66_display_service();
    CHECK(pictures == 1u && !marked);
    died = false;

    CASE("a boot screen that is switched off still puts the panel to sleep");
    cfg.displays[0].transmission_modes = OD_TRANSMISSION_MODE_CLEAR_ON_BOOT;
    power_on();
    held_back = false;
    od_om66_display_service();
    CHECK(boot_screens == 0u && slept == 2u && !panel_up);
    cfg.displays[0].transmission_modes = 0u;

    CASE("an upload and a stored picture clear the restart count before the panel has power and "
         "replace the start action, the boot screen does neither");
    boot_actions_dropped = 0u;
    power_on();
    restart_count = COUNTING;
    upload(true);
    CHECK(restart_count == CLEARED_BEFORE_POWER && boot_actions_dropped == 1u);
    CHECK(od_display_from_slot_arm(0u));
    restart_count = COUNTING;
    od_om66_display_service();
    CHECK(restart_count == CLEARED_BEFORE_POWER && boot_actions_dropped == 2u);
    od_sec2_app_key_screen_changed();
    restart_count = COUNTING;
    od_om66_display_service();
    CHECK(boot_screens == 1u && restart_count == COUNTING && boot_actions_dropped == 2u);

    CASE("an upload that displaces a queued slot tells the action runner");
    CHECK(od_display_from_slot_arm(0u));
    slots_done = 0u;
    od_xfer_app_prepare_start();
    od_xfer_app_prepare_start();
    CHECK(slots_done == 1u);
    return OD_CHECK_REPORT("om66_boot_screen");
}

bool od_claim_mode_defer_boot_screen(void) { return held_back; }
bool od_claim_mode_active(void) { return false; }
bool od_xfer_active(void) { return transfer; }
uint16_t od_txq_depth(void) { return 0u; }
uint32_t od_hal_uptime_ms(void) { return 0u; }
bool od_om66_config_loaded(void) { return true; }
const struct od_config *od_om66_config(void) { return &cfg; }
bool od_om66_render_died(void) { return died; }
void od_om66_render_mark(bool rendering) { marked = rendering; }
void od_om66_ble_refresh_tick(void) { abort(); }
void od_om66_ble_refresh_done(void) { abort(); }
void od_om66_button_poll(void) { abort(); }
bool od_epd_busy_timed_out(void) { return false; }
uint8_t od_epd_cfg_busy_idle_level(void) { return 1u; }
void od_epd_busy_timeout_clear(void) { abort(); }
void od_om66_feed_watchdog(void) {}
void od_action_slot_done(uint32_t now_ms) { (void)now_ms; ++slots_done; }
void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest)
{
    (void)from_slot;
    (void)slot;
    (void)digest;
}
uint32_t od_config_store_generation(void) { return 1u; }

bool od_display_needs_migration(void) { return false; }
bool od_display_active(void) { return panel_up; }
od_display_rc_t od_display_begin_full(const od_color_geometry_t *geometry)
{
    CHECK(!panel_up && geometry->total_bytes == sizeof frame);
    panel_up = true;
    return OD_DISPLAY_OK;
}
bool od_display_write(uint32_t stream_offset, const uint8_t *data, size_t len)
{
    CHECK(panel_up && stream_offset == 0u && len == sizeof frame && data[0] == frame[0]);
    return true;
}
bool od_display_refresh(uint8_t refresh_mode)
{
    (void)refresh_mode;
    panel_up = false;
    ++pictures;
    return true;
}
void od_display_abort(void)
{
    slept += panel_up;
    panel_up = false;
}
od_display_rc_t od_display_boot(const struct od_config *c, const struct od_boot_bufs *bufs)
{
    CHECK(c == &cfg && bufs != NULL && !panel_up);
    ++boot_screens;
    return OD_DISPLAY_OK;
}

/* The panel bus behind od_display. Nothing here reaches it, but its table keeps it linked. */
void drv_pin_init(const pin_config_t *c, uint32_t n) { (void)c; (void)n; abort(); }
void evt_schedule(void) { abort(); }
void od_claim_mode_tick_count(void) { abort(); }
void od_om66_action_picture_drawn(void) { ++boot_actions_dropped; }
void od_claim_mode_before_picture(void)
{
    if (restart_count == COUNTING) {
        restart_count = panel_up ? CLEARED_BEFORE_REFRESH : CLEARED_BEFORE_POWER;
    }
}
void od_hal_delay_us(uint32_t us) { (void)us; abort(); }
void od_om66_buzzer_service(void) { abort(); }
void od_om66_led_service(void) { abort(); }
void od_om66_sleep_wait_ms(uint32_t ms) { (void)ms; abort(); }

void od_flash_store_wake(void) {}
void od_flash_store_sleep(void) {}
bool od_store_slot(uint8_t index, od_store_slot_t *out)
{
    *out = (od_store_slot_t){ .state = OD_SLOT_VALID, .width = 8u, .height = 2u,
                              .payload_len = sizeof frame };
    return index == 0u;
}
bool od_store_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len)
{
    CHECK(index == 0u && offset == 0u && len == sizeof frame);
    memcpy(dst, frame, sizeof frame);
    return true;
}
bool od_store_write(const uint8_t *data, uint32_t len) { (void)data; (void)len; abort(); }
bool od_store_finish(uint32_t *digest_out) { (void)digest_out; abort(); }
void od_store_abort(void) { abort(); }
void od_xfer_note_refresh_stored(void) { abort(); }
void od_xfer_app_note_start_error(uint8_t err) { (void)err; abort(); }
