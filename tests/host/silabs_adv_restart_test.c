/* The BG22 advertising restarts while a host connects. The radio accepts a link on its own and holds
 * the only connection slot for it; the application hears of it with a later event. */
#include "od_check.h"

#include "od_adv_app.h"
#include "od_diag.h"
#include "od_hal_time.h"
#include "od_health.h"
#include "opendisplay_ble.h"
#include "opendisplay_pipe.h"

#define SET 0u

static uint32_t now_ms;
static bool advertising, link_held;
static sl_status_t radio_error;
static unsigned bootloader_entries, loop_wakes;

uint32_t od_hal_uptime_ms(void) { return now_ms; }
void opendisplay_pipe_handle_gatt_event(sl_bt_msg_t *evt) { (void)evt; }
void app_proceed(void) { ++loop_wakes; }

static sl_status_t sl_bt_advertiser_set_timing(uint8_t set, uint32_t min, uint32_t max,
                                               uint16_t duration, uint8_t events)
{
    (void)set;
    (void)min;
    (void)max;
    (void)duration;
    (void)events;
    return SL_STATUS_OK;
}

static sl_status_t sl_bt_advertiser_stop(uint8_t set)
{
    (void)set;
    advertising = false;
    return SL_STATUS_OK;
}

/* The vendor rule: connectable advertising is refused while no connection slot is left for it. */
static sl_status_t sl_bt_legacy_advertiser_start(uint8_t set, uint8_t mode)
{
    (void)set;
    CHECK(mode == sl_bt_legacy_advertiser_connectable);
    if (link_held) return SL_STATUS_BT_CTRL_CONNECTION_LIMIT_EXCEEDED;
    advertising = radio_error == SL_STATUS_OK;
    return radio_error;
}

/* What the functions under test use of the rest of opendisplay_ble.c. */
static uint8_t g_connection = 0xFFu, s_adv_handle = SET, reboot_flag;
static uint16_t g_od_pipe_char;
static char s_dev_name[16];
static uint32_t s_adv_boost_until_ms, s_connection_open_ms;
static bool s_adv_paused, s_adv_timing_boosted, s_connection_timeout_close_requested;
static volatile bool s_button_msd_dirty;
static struct od_health od_bg22_health;

static void od_enter_gecko_bootloader(void) { ++bootloader_entries; }
static sl_status_t build_and_apply_adv(uint8_t set, const char *name, bool quick)
{
    (void)set;
    (void)name;
    (void)quick;
    return SL_STATUS_OK;
}
static bool health_is_gatt_event(uint32_t id) { return id == 0u; }
static void health_retain_exhausted(uint32_t heap, uint32_t other) { (void)heap; (void)other; }
static void health_enter_update(void) { CHECK(false); }
static sl_status_t od_apply_advertising_timing(uint8_t adv_handle, uint32_t now_ms);

#include "silabs_adv_restart.inc"

static void press(void)
{
    s_button_msd_dirty = true;
    od_publish_button_msd(s_adv_handle, now_ms);
}

static void fast_advertising_ends(void)
{
    now_ms += OD_ADV_BOOST_MS;
    od_advertising_interval_tick(s_adv_handle, now_ms);
}

static void claim_screen(void)
{
    opendisplay_ble_set_connectable(false);
    now_ms += 20000u;
    opendisplay_ble_set_connectable(true);
}

static void event(uint32_t id)
{
    sl_bt_msg_t evt = { .header = id };
    if (id == sl_bt_evt_connection_opened_id) evt.data.evt_connection_opened.connection = 1u;
    opendisplay_ble_on_event(&evt);
}

/* A button press a moment ago: advertising at the fast interval, no host. */
static void setup(void)
{
    advertising = link_held = false;
    radio_error = SL_STATUS_OK;
    bootloader_entries = 0u;
    press();
    CHECK(advertising && g_connection == 0xFFu && !bootloader_entries);
}

int main(void)
{
    void (*const restarts[])(void) = { press, fast_advertising_ends, claim_screen };

    for (unsigned i = 0u; i < sizeof restarts / sizeof restarts[0]; ++i) {
        CASE("no host: advertising runs again");
        setup();
        restarts[i]();
        CHECK(advertising && !bootloader_entries);

        CASE("a host connected just before the restart is served, and advertising resumes after it");
        setup();
        link_held = true;
        advertising = false;
        restarts[i]();
        CHECK(!advertising && !bootloader_entries);
        event(sl_bt_evt_connection_opened_id);
        CHECK(g_connection == 1u);
        link_held = false;
        event(sl_bt_evt_connection_closed_id);
        CHECK(advertising && g_connection == 0xFFu && !bootloader_entries);

        CASE("any other refusal is a failed radio and enters the bootloader");
        setup();
        radio_error = SL_STATUS_FAIL;
        restarts[i]();
        CHECK(!advertising && bootloader_entries == 1u);
    }

    CASE("advertising paused for a draw: the loop runs again, with no radio event to wake it");
    setup();
    loop_wakes = 0u;
    opendisplay_ble_set_connectable(false);
    CHECK(!advertising && loop_wakes == 1u);
    return OD_CHECK_REPORT("silabs_adv_restart");
}
