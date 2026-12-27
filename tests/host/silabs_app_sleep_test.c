#include "drive_fixture.h"
#include "od_check.h"

#include "app.h"
#include "od_action.h"
#include "od_action_app.h"
#include "od_ble_claim_runtime.h"
#include "od_cfg_index.h"
#include "od_claim_mode.h"
#include "od_hal_time.h"
#include "od_slideshow.h"
#include "opendisplay_ble.h"
#include "opendisplay_display.h"
#include "sl_main_init.h"
#include "sl_power_manager.h"
#include "sl_sleeptimer.h"

#if OD_CAP_BLE_CLAIM
#include "em_device.h"
#include "nvm3_default.h"
#include "od_hal_secret.h"
#endif

#include <limits.h>

#define MAX_TIMER_MS 131071999u
#define MINUTE_MS 60000u

static uint32_t history_delay = UINT32_MAX;
static uint32_t now_ms;
static bool raw_open;
static bool slot_pending;
static unsigned draws;
static unsigned led_calls;

static struct {
    sl_sleeptimer_timer_handle_t *handle;
    sl_sleeptimer_timer_callback_t callback;
    void *data;
    uint32_t delay_ms;
    unsigned starts;
    bool fail_start;
} timer;

uint32_t od_hal_uptime_ms(void) { return now_ms; }
uint32_t sl_sleeptimer_get_max_ms32_conversion(void) { return MAX_TIMER_MS; }

sl_status_t sl_sleeptimer_start_timer_ms(sl_sleeptimer_timer_handle_t *handle, uint32_t ms,
                                         sl_sleeptimer_timer_callback_t callback, void *data,
                                         uint8_t priority, uint16_t option_flags)
{
    (void)priority;
    (void)option_flags;
    ++timer.starts;
    if (timer.fail_start || timer.handle != NULL || ms == 0u || ms > MAX_TIMER_MS) {
        return SL_STATUS_FAIL;
    }
    timer.handle = handle;
    timer.callback = callback;
    timer.data = data;
    timer.delay_ms = ms;
    return SL_STATUS_OK;
}

sl_status_t sl_sleeptimer_stop_timer(sl_sleeptimer_timer_handle_t *handle)
{
    if (timer.handle != handle) {
        return SL_STATUS_NOT_FOUND;
    }
    timer.handle = NULL;
    return SL_STATUS_OK;
}

static void expire_timer(void)
{
    sl_sleeptimer_timer_handle_t *handle = timer.handle;
    CHECK(handle != NULL && timer.callback != NULL);
    if (handle != NULL && timer.callback != NULL) {
        now_ms += timer.delay_ms;
        timer.handle = NULL;
        timer.callback(handle, timer.data);
    }
    CHECK(!app_is_ok_to_sleep());
    CHECK(app_sleep_on_isr_exit() == SL_POWER_MANAGER_WAKEUP);
}

void od_claim_mode_tick(void)
{
    if (history_delay == 0u) history_delay = UINT32_MAX;
}
uint32_t od_claim_mode_next_delay_ms(void) { return history_delay; }
#if OD_CAP_BLE_CLAIM
static bool reserved;
bool opendisplay_ble_claim_reserved(void) { return reserved; }
uint32_t od_bc_runtime_wait_ms(void) { return OD_BLE_CLAIM_DEADLINE_MS; }
#endif
void opendisplay_ble_process(void) {}
void opendisplay_ble_on_boot(uint8_t handle) { (void)handle; }
void opendisplay_ble_on_event(sl_bt_msg_t *evt) { (void)evt; }
sl_status_t sl_bt_advertiser_create_set(uint8_t *handle)
{
    *handle = 0u;
    return SL_STATUS_OK;
}

bool opendisplay_display_slot_pending(void) { return slot_pending; }
bool opendisplay_display_spi_raw_is_open(void) { return raw_open; }
void opendisplay_display_service(void)
{
    if (slot_pending && !raw_open) {
        slot_pending = false;
        ++draws;
        od_action_slot_done(now_ms);
    }
}

bool od_action_app_display_busy(void) { return slot_pending; }
bool od_action_app_display_slot(uint8_t slot)
{
    CHECK(slot == 3u);
    slot_pending = true;
    return true;
}
void od_action_app_invalidate(bool reset_slideshow)
{
    (void)reset_slideshow;
    slot_pending = false;
}
void od_action_app_led(uint8_t colour, uint8_t brightness)
{
    (void)colour;
    (void)brightness;
    ++led_calls;
}
void od_action_app_led_stop(void) {}
void od_action_app_buzzer(uint8_t melody) { (void)melody; }
bool od_action_app_has_buzzer(void) { return false; }
bool od_action_app_has_nfc_field(void) { return false; }
int8_t od_action_app_temperature_c(void) { return INT8_MIN; }
uint32_t od_action_app_lock(void) { return 0u; }
void od_action_app_unlock(uint32_t key) { (void)key; }
void od_slideshow_note_slot(uint8_t slot) { (void)slot; }
bool od_slideshow_step(uint8_t effect) { (void)effect; return false; }

static void setup(const uint8_t *entries, size_t len)
{
    fx_cfg_t config;
    fx_cfg_begin(&config, 1u);
    fx_cfg_ext(&config, OD_PKT_ACTION_TABLE, entries, len);
    fx_cfg_finish(&config);
    fx_cfg_store(&config);
    CHECK(od_cfg_index_build() == 1);

    app_init_bt();
    now_ms = UINT32_MAX - 50u;
    memset(&timer, 0, sizeof timer);
    raw_open = false;
    draws = 0u;
    led_calls = 0u;
    od_action_reload(now_ms);
}

static void test_action_and_slot(void)
{
    static const uint8_t actions[] = {
        14u, OD_TRIG_HOST, 1u, 0u, 1u, 2u,
        OD_EFF_LED, 0x21u, 8u, 10u,
        OD_EFF_DISPLAY_SLOT, 3u, 0u, 0u,
        10u, OD_TRIG_HOST, 2u, 0u, 1u, 1u,
        OD_EFF_LED, 0x21u, 8u, 0u,
    };

    CASE("host-only action table leaves the superloop idle");
    setup(actions, sizeof actions);
    app_process_action();
    CHECK(app_is_ok_to_sleep());
    CHECK(timer.starts == 0u && led_calls == 0u);

    CASE("an active action arms its next step across uptime wrap");
    od_action_trigger(OD_TRIG_HOST, 1u);
    app_process_action();
    CHECK(app_is_ok_to_sleep());
    CHECK(timer.handle != NULL && timer.delay_ms == 100u && led_calls == 1u);
    now_ms += 40u;
    app_process_action();
    CHECK(app_is_ok_to_sleep());
    CHECK(timer.handle != NULL && timer.delay_ms == 60u && led_calls == 1u);
    expire_timer();

    CASE("a slot queued by the action requests an immediate follow-up pass");
    app_process_action();
    CHECK(slot_pending && draws == 0u);
    CHECK(!app_is_ok_to_sleep());
    CHECK(timer.handle == NULL && timer.starts == 2u);

    CASE("a raw session holds the queued slot and the next trigger without polling");
    raw_open = true;
    od_action_trigger(OD_TRIG_HOST, 2u);
    app_process_action();
    CHECK(slot_pending && draws == 0u && led_calls == 1u);
    CHECK(app_is_ok_to_sleep());
    CHECK(timer.handle == NULL && timer.starts == 2u);

    CASE("after raw closes, display service drains the slot before the held action");
    raw_open = false;
    app_process_action();
    CHECK(!slot_pending && draws == 1u && led_calls == 2u);
    CHECK(app_is_ok_to_sleep());
    CHECK(app_sleep_on_isr_exit() == SL_POWER_MANAGER_IGNORE);
    CHECK(timer.handle == NULL && timer.starts == 2u);

    CASE("boot history wakes an otherwise idle loop");
    history_delay = OD_CM_T_ARM_MS;
    app_process_action();
    CHECK(app_is_ok_to_sleep());
    CHECK(timer.handle && timer.delay_ms == history_delay);
    expire_timer();

    CASE("an idle BLE pass cannot leave an overdue history timer spinning");
    history_delay = 0u;
    app_process_action();
    CHECK(app_is_ok_to_sleep() && timer.handle == NULL && history_delay == UINT32_MAX);

#if OD_CAP_BLE_CLAIM
    CASE("waiting for SUBMIT wakes for the boot count clear and then the claim deadline");
    reserved = true;
    history_delay = OD_CM_T_CLEAR_MS - OD_CM_T_ARM_MS;
    app_process_action();
    CHECK(app_is_ok_to_sleep());
    CHECK(timer.handle && timer.delay_ms == history_delay);
    expire_timer();

    history_delay = 0u;
    app_process_action();
    CHECK(app_is_ok_to_sleep());
    CHECK(timer.handle && timer.delay_ms == OD_BLE_CLAIM_DEADLINE_MS);
    reserved = false;
#endif
}

static void test_shallow_sleep_timer(void)
{
    enum { period_minutes = 4096 };
    static const uint8_t actions[] = {
        10u, OD_TRIG_TIMER, period_minutes & 0xffu, period_minutes >> 8, 1u, 1u,
        OD_EFF_LED, 0x21u, 8u, 0u,
    };
    const uint32_t period_ms = period_minutes * MINUTE_MS;

    CASE("timer arm failure requests another pass");
    setup(actions, sizeof actions);
    timer.fail_start = true;
    app_process_action();
    CHECK(timer.starts == 1u && timer.handle == NULL);
    CHECK(!app_is_ok_to_sleep());

    CASE("a long timer allows shallow sleep and rearms toward its deadline");
    timer.fail_start = false;
    app_process_action();
    CHECK(app_is_ok_to_sleep());
    CHECK(timer.handle != NULL && timer.delay_ms == MAX_TIMER_MS);
    expire_timer();
    app_process_action();
    CHECK(app_is_ok_to_sleep());
    CHECK(timer.handle != NULL && timer.delay_ms == period_ms - MAX_TIMER_MS);
    CHECK(led_calls == 0u);

    /* A separate radio wake near the deadline replaces the stale timer. */
    now_ms += period_ms - MAX_TIMER_MS - 9u;
    app_process_action();
    CHECK(app_is_ok_to_sleep());
    CHECK(timer.handle != NULL && timer.delay_ms == 9u && led_calls == 0u);
    expire_timer();
    app_process_action();
    CHECK(led_calls == 1u);
    CHECK(app_is_ok_to_sleep());
    CHECK(timer.handle != NULL && timer.delay_ms == MAX_TIMER_MS);
}

#if OD_CAP_BLE_CLAIM
static void test_secret_reopen(void)
{
    CASE("a closed shared instance recovers without another secret request");
    static const uint8_t actions[] = {
        10u, OD_TRIG_HOST, 2u, 0u, 1u, 1u,
        OD_EFF_LED, 0x21u, 8u, 0u,
    };
    setup(actions, sizeof actions);
    nvm3_fake_reset();
    uint8_t data[28] = { 1 };
    nvm3_fake_after_write = MSC_STATUS_PENDING;
    CHECK(od_hal_secret_put(OD_HAL_SECRET_KEY, data, sizeof data) == OD_SECRET_UNCERTAIN);
    CHECK(!nvm3_defaultHandle->hasBeenOpened);
    app_process_action();
    CHECK(timer.handle && timer.delay_ms == 1000);
    nvm3_fake_after_write = nvm3_fake_msc = 0;
    nvm3_fake_open_status = SL_STATUS_FAIL;
    expire_timer();
    app_process_action();
    CHECK(!nvm3_defaultHandle->hasBeenOpened && timer.delay_ms == 1000);
    nvm3_fake_open_status = SL_STATUS_OK;
    now_ms += 100;
    app_process_action();
    CHECK(!nvm3_defaultHandle->hasBeenOpened && timer.delay_ms == 900);
    expire_timer();
    app_process_action();
    CHECK(nvm3_defaultHandle->hasBeenOpened && !timer.handle);
    CHECK(nvm3_defaultHandle->halHandle == &nvm3_halFlashHandle);
    CHECK(nvm3_defaultInit->halHandle == &nvm3_halFlashHandle);
    CHECK(nvm3_writeData(nvm3_defaultHandle, 0x40000u, data, 8) == SL_STATUS_OK);

    CASE("a long drain stops scheduling wakes and recovers at the next normal wake");
    nvm3_fake_after_write = MSC_STATUS_BUSY;
    CHECK(od_hal_secret_put(OD_HAL_SECRET_KEY, data, sizeof data) == OD_SECRET_UNCERTAIN);
    app_process_action();
    expire_timer();
    app_process_action();
    expire_timer();
    app_process_action();
    CHECK(!timer.handle && app_is_ok_to_sleep());
    nvm3_fake_after_write = nvm3_fake_msc = 0;
    app_process_action();
    CHECK(nvm3_defaultHandle->hasBeenOpened && !timer.handle);

    CASE("persistent open failure stops scheduling retries and allows normal sleep");
    nvm3_fake_open_status = nvm3_fake_write_status = SL_STATUS_FAIL;
    CHECK(od_hal_secret_put(OD_HAL_SECRET_KEY, data, sizeof data) == OD_SECRET_UNCERTAIN);
    app_process_action();
    expire_timer();
    app_process_action();
    expire_timer();
    app_process_action();
    CHECK(!timer.handle && app_is_ok_to_sleep());
    nvm3_fake_open_status = SL_STATUS_OK;
    now_ms += 1000;
    app_process_action();
    CHECK(!nvm3_defaultHandle->hasBeenOpened && !timer.handle);
    nvm3_fake_write_status = SL_STATUS_OK;
    CHECK(od_hal_secret_put(OD_HAL_SECRET_KEY, data, sizeof data) == OD_SECRET_OK);
    CHECK(nvm3_defaultHandle->hasBeenOpened);
}
#endif

int main(void)
{
    test_action_and_slot();
    test_shallow_sleep_timer();
#if OD_CAP_BLE_CLAIM
    test_secret_reopen();
#endif
    return OD_CHECK_REPORT("silabs_app_sleep");
}
