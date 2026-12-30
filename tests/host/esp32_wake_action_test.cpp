#include "ble_transport.h"
#include "device_control.h"
#include "low_battery.h"
#include "nvs.h"
#include "od_action.h"
#include "od_action_app.h"
#include "od_claim_app.h"
#include "od_claim_mode.h"
#include "od_cfg_index.h"
#include "od_cmd_app.h"
#include "od_flash_app.h"
#include "od_hal_adc.h"
#include "od_hal_crypto.h"
#include "od_hal_gpio.h"
#include "od_hal_i2c.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_reply.h"
#include "od_sensor_bq27220.h"
#include "od_shuffle.h"
#include "od_slideshow.h"
#include "od_slideshow_esp.h"
#include "od_touch_app.h"
#include "rtc_pcf8563.h"
#include "structs.h"
#include "wake_action.h"
#include "od_xfer.h"

#include <cassert>
#include <cstring>
#include <initializer_list>

BleTransport ble;
struct od_config globalConfig;
ButtonState buttonStates[MAX_BUTTONS];
uint8_t buttonPressCounts[MAX_BUTTONS];
uint8_t dynamicreturndata[11];
uint8_t activeLedInstance;
static WakeActions wake;
static uint32_t now;
static bool claim;
static bool live;
static unsigned connected;
static unsigned countDisarms;
static int buttonIndex;
static unsigned buttonReports, ledWrites, chirps;
static uint8_t queued = OD_SLIDESHOW_NONE;
static bool refreshing;
static unsigned draws;
static bool lowBatteryRequested;
static bool lowVoltage;
static bool i2cWriteFails;
static uint8_t rtcRegisters[16];
static uint8_t savedCursor = OD_SLIDESHOW_NONE;
static uint8_t stagedCursor = OD_SLIDESHOW_NONE;
static bool cursorSaved, commitFails;
static bool latchConfigured = true;
static unsigned cursorReads, cursorCommits;

static uint8_t entries[80];
static od_cfg_entry_t table = { OD_PKT_ACTION_TABLE, 0, 0, 0, 0 };
static bool failEffectRead;

const od_cfg_entry_t *od_cfg_find(uint8_t type, uint8_t nth)
{
    return type == table.type && nth == 0u && table.len != 0u ? &table : nullptr;
}

uint32_t od_cfg_read(const od_cfg_entry_t *entry, uint16_t offset, uint8_t *out, uint16_t len)
{
    assert(entry == &table && offset + len <= table.len);
    if (len == 1u && failEffectRead) {
        failEffectRead = false;
        return 0u;
    }
    std::memcpy(out, entries + offset, len);
    return len;
}

static void appendAction(std::initializer_list<uint8_t> entry)
{
    assert(table.len + entry.size() <= sizeof entries);
    std::memcpy(entries + table.len, entry.begin(), entry.size());
    table.len += entry.size();
}

static void action(uint8_t trigger, uint8_t effect, uint16_t arg = 0)
{
    appendAction({10, trigger, static_cast<uint8_t>(arg),
                  static_cast<uint8_t>(arg >> 8), 1, 1, effect, 0, 0, 0});
}

static void timerSlides(uint8_t minutes)
{
    appendAction({14, OD_TRIG_TIMER, minutes, 0, 1, 2,
                  OD_ACTION_EFF_DISPLAY_NEXT, 0, 0, 0,
                  OD_ACTION_EFF_DISPLAY_NEXT, 0, 0, 0});
}

uint8_t BleTransport::connectedCount() const { return connected; }
bool BleTransport::instanceLive(uint16_t, uint16_t) const { return live; }
bool od_claim_mode_active() { return claim; }
bool od_claim_mode_before_sleep() { assert(!claim); ++countDisarms; return true; }
bool detectButtonWake(int cause) { return cause == ESP_SLEEP_WAKEUP_EXT0; }
int wakeButtonFindIndex() { return buttonIndex; }
void updatemsdata() { ++buttonReports; }
extern "C" void od_adv_app_boost() {}
void passiveBuzzerButtonPressAlert() { ++chirps; }

int od_hal_gpio_read(uint8_t) { return 0; }
void od_hal_gpio_write(uint8_t, bool) { ++ledWrites; }
uint32_t od_hal_uptime_ms() { return now; }
void od_hal_delay_ms(uint32_t ms) { now += ms; }
void od_hal_delay_us(uint32_t) {}
float od_hal_adc_die_temp_c() { return -999.0f; }
float readBatteryVoltageNow() { return lowVoltage ? 3.2f : 4.1f; }
void od_sensor_bq27220_poll(const struct od_config *, uint32_t) {}
uint8_t od_sensor_bq27220_soc() { return UINT8_MAX; }
int8_t od_sensor_bq27220_charging(const struct od_config *) { return 0; }

void enterDeepSleep(bool force, uint32_t)
{
    lowBatteryRequested = lowBatterySleepPending();
    assert(lowBatteryRequested && !force);
    assert(!wake.canSleep(force, lowBatteryRequested, true));
    assert(wake.canSleep(force, lowBatteryRequested, false));
    // Leave the window open to exercise a later pass after a deferred sleep.
}

void displayDropPendingSlot() { queued = OD_SLIDESHOW_NONE; }
bool od_action_app_display_busy() { return queued != OD_SLIDESHOW_NONE || refreshing; }
bool od_xfer_active() { return false; }
bool od_store_storing() { return false; }
void od_flash_store_wake() {}
void od_flash_store_sleep() {}

const od_store_info_t *od_store_status()
{
    static const od_store_info_t store = {true, 3, 0, 4096, 12288};
    return &store;
}

static void (*on_playable)();
static bool slotOneErased;

uint8_t od_store_playable(od_mut_span_t mask)
{
    if (on_playable != nullptr) on_playable();
    assert(mask.n == OD_SHUFFLE_BYTES(OD_STORE_SLOT_MAX));
    std::memset(mask.p, 0, mask.n);
    mask.p[0] = slotOneErased ? 0x05 : 0x07;
    return 3u;
}

bool od_store_slot(uint8_t slot, od_store_slot_t *out)
{
    assert(slot < 3u);
    out->state = OD_SLOT_VALID;
    out->digest = slot;
    return true;
}

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    std::memset(buf, 0, len);
    return OD_HAL_CRYPTO_OK;
}

bool od_display_from_slot_arm(uint8_t slot)
{
    assert(slot < 3u && !refreshing);
    if (!WakeActions::allowSlot()) return false;
    if (queued != OD_SLIDESHOW_NONE) od_action_slot_done(now);
    queued = slot;
    return true;
}

od_txq_status_t od_reply(od_tx_reservation_t *, const od_reply_t *,
                        const uint8_t *frame, uint16_t len)
{
    assert(len == 3u && frame[0] == RESP_ACK && frame[1] == CMD_FLASH_DISPLAY && frame[2] == queued);
    return OD_TXQ_OK;
}

bool powerLatchMosfetConfigured() { return true; }
bool powerLatchConfigured() { return latchConfigured; }
bool initOrRestoreWireForBus(uint8_t bus) { return bus == 0u; }

int od_hal_i2c_write(uint8_t bus, uint8_t addr, const uint8_t *data, uint16_t len)
{
    assert(bus == 0u && addr == 0x51 && len > 1u && data[0] + len - 1u <= sizeof rtcRegisters);
    if (i2cWriteFails) return -1;
    std::memcpy(rtcRegisters + data[0], data + 1, len - 1);
    return 0;
}

int od_hal_i2c_write_read(uint8_t bus, uint8_t addr, const uint8_t *tx, uint16_t txLen,
                          uint8_t *rx, uint16_t rxLen)
{
    assert(bus == 0u && addr == 0x51 && txLen == 1u && tx[0] + rxLen <= sizeof rtcRegisters);
    std::memcpy(rx, rtcRegisters + tx[0], rxLen);
    return 0;
}

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle)
{
    assert(std::strcmp(name, "od_slideshow") == 0);
    if (mode == NVS_READONLY) ++cursorReads;
    *handle = mode;
    return ESP_OK;
}

esp_err_t nvs_get_u8(nvs_handle_t handle, const char *key, uint8_t *value)
{
    assert(handle == NVS_READONLY && std::strcmp(key, "cursor") == 0);
    if (!cursorSaved) return ESP_ERR_NVS_NOT_FOUND;
    *value = savedCursor;
    return ESP_OK;
}

esp_err_t nvs_set_u8(nvs_handle_t handle, const char *key, uint8_t value)
{
    assert(handle == NVS_READWRITE && std::strcmp(key, "cursor") == 0);
    stagedCursor = value;
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    assert(handle == NVS_READWRITE);
    ++cursorCommits;
    if (commitFails) return ESP_FAIL;
    savedCursor = stagedCursor;
    cursorSaved = true;
    return ESP_OK;
}

void nvs_close(nvs_handle_t) {}
const char *esp_err_to_name(esp_err_t) { return "test NVS error"; }

static WakeCause boot(esp_sleep_wakeup_cause_t cause, esp_reset_reason_t reset,
                      bool rtcAlarm = false, int mappedButton = -1)
{
    now = 0u;
    wake = {};
    buttonIndex = mappedButton;
    queued = OD_SLIDESHOW_NONE;
    const WakeCause startup = selectWakeCause(nativeWakeCause(cause), rtcAlarm, reset);
    const bool retained = slideshowRetainedAtBoot(reset);
    od_action_reload_retained(now);
    slideshowRestoreCursorIfLost(retained);
    od_action_set_claim_mode(claim, now);
    deliverWakeButton(startup);
    wake.start(startup);
    return startup;
}

static void expectStartup(esp_sleep_wakeup_cause_t cause, esp_reset_reason_t reset,
                          bool rtcAlarm, int mappedButton, uint8_t expect)
{
    boot(cause, reset, rtcAlarm, mappedButton);
    (void)od_action_service(now);
    if (expect == OD_ACTION_TRIG_WAKE) {
        assert(wake.pending() && od_action_stats()->fire_count == 0u);
        wake.postIfExpired(999u, 1000u, false);
        assert(wake.pending());
        wake.postIfExpired(1000u, 1000u, true);
        assert(wake.pending());
    }
    wake.postIfExpired(1000u, 1000u, false);
    (void)od_action_service(1000u);
    assert(od_action_stats()->last_trigger == expect);
    assert(od_action_stats()->fire_count == (expect == OD_TRIG_NONE ? 0u : 1u));
    wake.postIfExpired(1100u, 1000u, false);
    (void)od_action_service(1100u);
    assert(od_action_stats()->fire_count == (expect == OD_TRIG_NONE ? 0u : 1u));
}

static void testStartup()
{
    action(OD_TRIG_BOOT, OD_EFF_NONE);
    action(OD_TRIG_BUTTON_PRESS, OD_EFF_NONE, 1u << 3);
    action(OD_ACTION_TRIG_WAKE, OD_EFF_NONE);
    buttonStates[0].button_id = 3u;
    expectStartup(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP, false, -1, OD_ACTION_TRIG_WAKE);
    expectStartup(ESP_SLEEP_WAKEUP_EXT0, ESP_RST_DEEPSLEEP, true, 0, OD_TRIG_BUTTON_PRESS);
    assert(buttonReports == 2u);
    expectStartup(ESP_SLEEP_WAKEUP_EXT0, ESP_RST_DEEPSLEEP, false, -1, OD_TRIG_NONE);
    expectStartup(ESP_SLEEP_WAKEUP_UNDEFINED, ESP_RST_POWERON, true, -1, OD_ACTION_TRIG_WAKE);
    expectStartup(ESP_SLEEP_WAKEUP_UNDEFINED, ESP_RST_POWERON, false, -1, OD_TRIG_BOOT);
    for (const auto reset : {ESP_RST_BROWNOUT, ESP_RST_WDT, ESP_RST_SW}) {
        // The RTC flag of a timer that ran out while awake is still set after a restart.
        expectStartup(ESP_SLEEP_WAKEUP_UNDEFINED, reset, true, -1, OD_TRIG_BOOT);
        expectStartup(ESP_SLEEP_WAKEUP_UNDEFINED, reset, false, -1, OD_TRIG_BOOT);
    }
    // A usable index must not turn a non-button native wake into a synthetic click.
    expectStartup(ESP_SLEEP_WAKEUP_TOUCHPAD, ESP_RST_DEEPSLEEP, false, 0, OD_TRIG_NONE);
    assert(buttonReports == 2u);

    claim = true;
    expectStartup(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP, false, -1, OD_TRIG_NONE);
    expectStartup(ESP_SLEEP_WAKEUP_UNDEFINED, ESP_RST_POWERON, false, -1, OD_TRIG_NONE);
    expectStartup(ESP_SLEEP_WAKEUP_EXT0, ESP_RST_DEEPSLEEP, false, 0, OD_TRIG_NONE);
    assert(buttonReports == 4u && ledWrites == 0u && chirps == 0u && !wake.canSleep(true, false, false));

    table.len = 0;
    globalConfig.led_count = 1;
    globalConfig.leds[0].led_flags = OD_LED_FLAG_BUTTON_PRESS;
    expectStartup(ESP_SLEEP_WAKEUP_EXT0, ESP_RST_DEEPSLEEP, false, 0, OD_TRIG_NONE);
    assert(buttonReports == 6u && ledWrites == 0u && chirps == 0u);
    claim = false;
    expectStartup(ESP_SLEEP_WAKEUP_EXT0, ESP_RST_DEEPSLEEP, false, 0, OD_TRIG_NONE);
    assert(buttonReports == 8u && ledWrites != 0u && chirps == 1u);
    const unsigned reads = cursorReads;
    assert(boot(ESP_SLEEP_WAKEUP_UNDEFINED, ESP_RST_POWERON, true) == WakeCause::LatchTimer);
    assert(!wake.pending() && cursorReads == reads);
    for (const auto reset : {ESP_RST_SW, ESP_RST_PANIC, ESP_RST_TASK_WDT, ESP_RST_WDT, ESP_RST_BROWNOUT}) {
        assert(boot(ESP_SLEEP_WAKEUP_UNDEFINED, reset, true) == WakeCause::Reset);
    }
    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    assert(!wake.pending());
    assert(wake.windowPollDelay(975u, 1000u) == 50u);
    WakeActions::noteInput();
    assert(wake.notePolledActivity(false, true, false));
    assert(!wake.windowReadyForSleep(999u, 1000u, false));
    assert(wake.windowReadyForSleep(1000u, 1000u, false));
}

static void finishDraw(uint32_t at, bool input = false, const LinkId *admission = nullptr)
{
    assert(queued != OD_SLIDESHOW_NONE);
    const uint8_t slot = queued;
    queued = OD_SLIDESHOW_NONE;
    refreshing = true;
    if (admission != nullptr) assert(linkClaim(*admission));
    if (input) wake.noteActivity(true);
    assert(!wake.canSleep(false, false, false));
    refreshing = false;
    ++draws;
    od_slideshow_note_refresh(true, slot, slot);
    od_action_slot_done(at);
}

static void testWakeWindow()
{
    table.len = 0;
    action(OD_ACTION_TRIG_WAKE, OD_EFF_NONE, 7);
    action(OD_ACTION_TRIG_WAKE, OD_ACTION_EFF_DISPLAY_NEXT);
    action(OD_TRIG_TIMER, OD_ACTION_EFF_DISPLAY_NEXT, 1);
    od_slideshow_reset();
    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    assert(od_action_stats()->active == 3u);

    bool window = true;
    connected = 1u;
    assert(wake.finishOnConnection(window).who == OWNER_NONE && window && wake.pending());
    const LinkId owner = {OWNER_BLE, 1, linkNextEpoch()};
    assert(linkClaim(owner));
    wake.postIfExpired(1000u, 1000u, false);
    assert(!od_action_busy());
    live = true;
    assert(linkIdWord(wake.finishOnConnection(window)) == linkIdWord(owner));
    assert(!window && !wake.pending());
    live = false;
    connected = 0u;
    linkRelease(owner);
    wake.postIfExpired(1001u, 1000u, false);
    (void)od_action_service(59999u);
    assert(queued == OD_SLIDESHOW_NONE);
    (void)od_action_service(60000u);
    assert(queued == 0u && od_action_stats()->last_trigger == OD_TRIG_TIMER);
    finishDraw(61000u);
    (void)od_action_service(120999u);
    assert(queued == OD_SLIDESHOW_NONE);
    (void)od_action_service(121000u);
    assert(queued == 1u);
    finishDraw(122000u);

    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    window = true;
    assert(wake.windowPollDelay(975u, 1000u) == 25u);
    assert(!wake.windowReadyForSleep(1000u, 1000u, false));
    assert(!od_action_busy() && !wake.canSleep(false, false, false)); // Pending WAKE.
    wake.postIfExpired(1000u, 1000u, false);
    assert(!wake.canSleep(false, false, false)); // Held WAKE event.
    (void)od_action_service(1000u);
    assert(queued == 2u && od_action_stats()->last_trigger == OD_ACTION_TRIG_WAKE);
    assert(!wake.windowReadyForSleep(1000u, 1000u, false));
    assert(!wake.canSleep(false, false, false)); // Pending slot.
    finishDraw(2000u);
    // The refresh restarts advertising, so pollActivity can report zero idle time here.
    assert(wake.notePolledActivity(false, false, true));
    assert(draws == 3u && wake.windowReadyForSleep(0u, 1000u, false));
    assert(!wake.windowReadyForSleep(0u, 1000u, true));
    connected = 1u;
    assert(linkOwnerId().who == OWNER_NONE && !wake.canSleep(false, false, false));
    connected = 0u;
    assert(wake.canSleep(false, false, false));

    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    wake.postIfExpired(1000u, 1000u, false);
    (void)od_action_service(1000u);
    finishDraw(2000u, true);
    wake.noteActivity(false);
    assert(!wake.windowReadyForSleep(999u, 1000u, false));
    assert(wake.windowReadyForSleep(1000u, 1000u, false));

    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    window = true;
    assert(linkClaim(owner));
    assert(wake.finishOnConnection(window).who == OWNER_NONE && window && !wake.pending());
    linkRelease(owner);
    wake.postIfExpired(1000u, 1000u, false);
    (void)od_action_service(1000u);
    assert(queued == OD_SLIDESHOW_NONE);
}

static void testWakeInput()
{
    table.len = 0;
    action(OD_ACTION_TRIG_WAKE, OD_ACTION_EFF_DISPLAY_NEXT);
    const auto finishWakeDraw = [] {
        boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
        assert(!wake.notePolledActivity(false, false, false));
        wake.postIfExpired(1000u, 1000u, false);
        (void)od_action_service(1000u);
        now = 31000u;
        finishDraw(now);
        assert(wake.posted());
        assert(wake.windowReadyForSleep(0u, 1000u, false));
    };

    // This dynamic byte can be assigned to any of the three publishers.
    constexpr uint8_t index = 6u;
    enum class Source { Sensor, Button, Touch };
    for (const auto source : {Source::Sensor, Source::Button, Source::Touch}) {
        finishWakeDraw();

        std::memset(dynamicreturndata, 0, sizeof dynamicreturndata);
        const uint8_t previous[sizeof dynamicreturndata] = {};
        switch (source) {
        case Source::Sensor:
            dynamicreturndata[index] = 1u;
            break;
        case Source::Button:
            buttonStates[0].byte_index = index;
            buttonWakeDeliverSyntheticClick(0);
            break;
        case Source::Touch:
            od_touch_app_msd_write(index, 1u);
            od_touch_app_msd_publish();
            break;
        }
        const bool dynamicChanged = std::memcmp(previous, dynamicreturndata, sizeof previous) != 0;
        assert(dynamicChanged &&
               wake.notePolledActivity(false, dynamicChanged, false) == (source != Source::Sensor));
        (void)od_action_service(now);
        assert(wake.windowReadyForSleep(0u, 1000u, false) == (source == Source::Sensor));
        assert(wake.windowReadyForSleep(999u, 1000u, false) == (source == Source::Sensor));
        assert(wake.windowReadyForSleep(1000u, 1000u, false));
    }

    finishWakeDraw();
    assert(wake.notePolledActivity(true, false, false));
    assert(!wake.windowReadyForSleep(0u, 1000u, false));

    finishWakeDraw();
    WakeActions::noteInput();
    assert(!wake.notePolledActivity(false, false, false));
    assert(wake.windowReadyForSleep(0u, 1000u, false));
    assert(!wake.notePolledActivity(false, true, false));
    assert(wake.windowReadyForSleep(0u, 1000u, false));

    finishWakeDraw();
    WakeActions::noteInput();
    assert(wake.notePolledActivity(false, false, true));
    assert(!wake.windowReadyForSleep(0u, 1000u, false));
}

static void testLateWakeAdmission()
{
    action(OD_ACTION_TRIG_WAKE, OD_ACTION_EFF_DISPLAY_NEXT);
    action(OD_TRIG_TIMER, OD_ACTION_EFF_DISPLAY_NEXT, 1u);
    const LinkId owner = {OWNER_BLE, 1, linkNextEpoch()};
    const auto postWake = [] {
        boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
        wake.postIfExpired(1000u, 1000u, false);
        assert(od_action_busy());
    };

    postWake();
    assert(linkClaim(owner));
    // Admission can arrive before the connect event is consumed or the window closes.
    WakeActions::cancelOnAdmission();
    (void)od_action_service(1000u);
    assert(!od_action_busy() && od_action_stats()->fire_count == 0u);
    linkRelease(owner);

    postWake();
    (void)od_action_service(1000u);
    assert(queued != OD_SLIDESHOW_NONE);
    // A physical connection without the owner token cannot cancel the draw.
    connected = 1u;
    WakeActions::cancelOnAdmission();
    assert(queued != OD_SLIDESHOW_NONE);
    assert(linkClaim(owner));
    WakeActions::cancelOnAdmission();
    assert(!od_action_busy() && queued == OD_SLIDESHOW_NONE);
    (void)od_action_service(60000u);
    assert(queued != OD_SLIDESHOW_NONE && od_action_stats()->last_trigger == OD_TRIG_TIMER);
    WakeActions::cancelOnAdmission();
    assert(queued != OD_SLIDESHOW_NONE);
    finishDraw(61000u);
    linkRelease(owner);

    postWake();
    (void)od_action_service(1000u);
    assert(queued != OD_SLIDESHOW_NONE && linkClaim(owner));
    // A host replacement ends the old request. Its slot must survive cancellation.
    const od_cmd_ctx_t ctx = {};
    const uint8_t slot = 1u;
    assert(od_cmd_app_flash_display(&ctx, od_span_make(&slot, 1u)) == OD_CMD_OK);
    WakeActions::cancelOnAdmission();
    assert(queued == slot);
    finishDraw(2000u);
    linkRelease(owner);

    table.len = 0u;
    appendAction({14, OD_ACTION_TRIG_WAKE, 0, 0, 1, 2, OD_EFF_NONE, 0, 0, 100,
                  OD_ACTION_EFF_DISPLAY_NEXT, 0, 0, 0});
    action(OD_TRIG_BUTTON_PRESS, OD_EFF_DISPLAY_SLOT);
    postWake();
    (void)od_action_service(1000u);
    assert(queued == OD_SLIDESHOW_NONE && od_action_busy());
    assert(linkClaim(owner));
    live = true;
    bool window = true;
    od_action_trigger(OD_TRIG_BUTTON_PRESS, 1u);
    assert(linkIsOwner(wake.finishOnConnection(window)) && !window);
    (void)od_action_service(2000u);
    assert(queued == 0u && od_action_stats()->last_trigger == OD_TRIG_BUTTON_PRESS);
    finishDraw(3000u);
    (void)od_action_service(4000u);
    assert(!od_action_busy());
    linkRelease(owner);

    table.len = 0u;
    appendAction({14, OD_ACTION_TRIG_WAKE, 0, 0, 1, 2, OD_EFF_DISPLAY_SLOT, 1, 0, 100,
                  OD_EFF_DISPLAY_SLOT, 2, 0, 0});
    postWake();
    (void)od_action_service(1000u);
    assert(queued == 1u);
    const unsigned drawsBefore = draws;
    finishDraw(2000u, false, &owner);
    WakeActions::cancelOnAdmission();
    (void)od_action_service(2000u);
    assert(draws == drawsBefore + 1u && od_slideshow_panel_slot() == 1u && !od_action_busy());
    linkRelease(owner);
}

static void testBriefWakeAdmission()
{
    table.len = 0u;
    action(OD_ACTION_TRIG_WAKE, OD_ACTION_EFF_DISPLAY_NEXT);
    action(OD_TRIG_BUTTON_PRESS, OD_EFF_DISPLAY_SLOT);
    const auto postWake = [] {
        boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
        od_slideshow_restore(0u);
        wake.postIfExpired(1000u, 1000u, false);
        assert(wake.posted());
    };

    const uint8_t transports[] = {OWNER_BLE, OWNER_LAN};
    for (const uint8_t kind : transports) {
        const LinkId owner = {kind, 1u, linkNextEpoch()};
        boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
        od_slideshow_restore(0u);
        assert(wake.pending() && linkClaim(owner));
        linkRelease(owner);
        wake.postIfExpired(1000u, 1000u, false);
        assert(!wake.pending() && !wake.posted());
        WakeActions::serviceActions(1000u);
        assert(queued == OD_SLIDESHOW_NONE && od_action_stats()->fire_count == 0u);
        assert(od_slideshow_cursor() == 0u);

        postWake();
        assert(linkClaim(owner));
        linkRelease(owner);
        (void)WakeActions::cancelOnAdmission();
        WakeActions::serviceActions(1000u);
        assert(queued == OD_SLIDESHOW_NONE && od_action_stats()->fire_count == 0u);
        assert(od_slideshow_cursor() == 0u);

        postWake();
        WakeActions::serviceActions(1000u);
        assert(queued == 1u && linkClaim(owner));
        linkRelease(owner);
        assert(WakeActions::cancelOnAdmission());
        assert(queued == OD_SLIDESHOW_NONE && od_slideshow_cursor() == 1u);
        assert(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);

        postWake();
        WakeActions::serviceActions(1000u);
        assert(queued == 1u && linkClaim(owner));
        const uint8_t other = kind == OWNER_BLE ? OWNER_LAN : OWNER_BLE;
        const LinkId contender = {other, 2u, linkNextEpoch()};
        assert(!linkClaim(contender));
        const od_cmd_ctx_t ctx = {};
        const uint8_t slot = 2u;
        assert(od_cmd_app_flash_display(&ctx, od_span_make(&slot, 1u)) == OD_CMD_OK);
        linkRelease(owner);
        assert(!WakeActions::cancelOnAdmission() && queued == slot);
        finishDraw(2000u);
        assert(od_slideshow_panel_slot() == slot);

        postWake();
        od_action_trigger(OD_TRIG_BUTTON_PRESS, 1u);
        assert(linkClaim(owner));
        linkRelease(owner);
        (void)WakeActions::cancelOnAdmission();
        WakeActions::serviceActions(1000u);
        assert(queued == 0u && od_action_stats()->last_trigger == OD_TRIG_BUTTON_PRESS);
        finishDraw(2000u);

        postWake();
        WakeActions::serviceActions(1000u);
        assert(queued == 1u);
        finishDraw(2000u);
        assert(od_slideshow_panel_slot() == 1u);
    }

    postWake();
    on_playable = [] {
        const LinkId owner = {OWNER_BLE, 1u, linkNextEpoch()};
        assert(linkClaim(owner));
        linkRelease(owner);
    };
    WakeActions::serviceActions(1000u);
    on_playable = nullptr;
    assert(queued == OD_SLIDESHOW_NONE && od_slideshow_cursor() == 0u);
}

static void testCanceledSlideshow()
{
    const LinkId owner = {OWNER_LAN, 0u, linkNextEpoch()};
    for (const auto effect : {OD_ACTION_EFF_DISPLAY_NEXT, OD_ACTION_EFF_DISPLAY_SHUFFLE,
                              OD_ACTION_EFF_DISPLAY_PREV}) {
        table.len = 0u;
        action(OD_ACTION_TRIG_WAKE, effect);
        boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
        od_slideshow_reset();
        od_slideshow_note_slot(0u);
        od_slideshow_note_slot(1u);
        od_slideshow_note_slot(2u);
        od_slideshow_note_refresh(true, 2u, 2u);

        wake.postIfExpired(1000u, 1000u, false);
        (void)od_action_service(1000u);
        const uint8_t accepted = effect == OD_ACTION_EFF_DISPLAY_PREV ? 1u : 0u;
        assert(queued == accepted && linkClaim(owner));
        assert(WakeActions::cancelOnAdmission());
        assert(queued == OD_SLIDESHOW_NONE && od_slideshow_cursor() == accepted);
        assert(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
        linkRelease(owner);

        if (effect == OD_ACTION_EFF_DISPLAY_SHUFFLE) {
            assert(od_slideshow_step(effect) && queued == 1u);
            finishDraw(2000u);
        }
        const uint8_t previous = effect == OD_ACTION_EFF_DISPLAY_NEXT ? 2u : 0u;
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV) && queued == previous);
        assert(od_slideshow_cursor() == previous);
        finishDraw(3000u);
    }
}

static void testLowBattery()
{
    table.len = 0;
    action(OD_ACTION_TRIG_WAKE, OD_EFF_NONE);
    timerSlides(4);
    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    lowVoltage = true;
    globalConfig.power_option.power_mode = OD_POWER_MODE_BATTERY;
    globalConfig.power_option.capacity_estimator = OD_CAPACITY_EST_LI_ION;
    for (unsigned i = 0; i < 2; ++i) {
        now += 60000u;
        lowBatteryTick(false);
    }
    now = 240000u;
    (void)od_action_service(now);
    assert(queued != OD_SLIDESHOW_NONE && !od_action_waiting_for_slide(now));
    WakeActions idle;
    assert(!idle.canSleep(false, true, false));
    lowBatteryTick(false);
    assert(!lowBatteryRequested && wake.pending());

    finishDraw(++now);
    assert(od_action_waiting_for_slide(now) && !idle.canSleep(false, false, false));
    assert(!idle.windowReadyForSleep(1000u, 1000u, false));
    assert(od_display_from_slot_arm(0u));
    assert(!od_action_waiting_for_slide(now) && !idle.canSleep(false, true, false));
    lowBatteryTick(false);
    assert(!lowBatteryRequested);
    finishDraw(++now);
    connected = 1u;
    assert(!idle.canSleep(false, true, false));
    connected = 0u;
    lowBatteryTick(false);
    assert(lowBatteryRequested && !wake.pending());
    wake.postIfExpired(now, now, false);
    (void)od_action_service(++now);
    assert(queued == OD_SLIDESHOW_NONE && od_action_stats()->fire_count == 1u);
}

static void testTimerSlideReadFailure()
{
    table.len = 0;
    timerSlides(1);
    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    failEffectRead = true;
    (void)od_action_service(60000u);
    assert(!failEffectRead && queued != OD_SLIDESHOW_NONE);
    finishDraw(60001u);
    assert(!od_action_busy() && od_action_next_delay(60001u) == 60000u);
    (void)od_action_service(60002u);
    assert(queued == OD_SLIDESHOW_NONE && od_action_stats()->fire_count == 1u);
}

extern "C" void fake_slideshow_corrupt(unsigned field);

static void testFlashAfterFailedConfigInit()
{
    // A boot with no config load can still accept FLASH_DISPLAY after startup validation.
    od_slideshow_restore(2u);
    fake_slideshow_corrupt(0);
    assert(!slideshowRetainedAtBoot(ESP_RST_DEEPSLEEP));
    assert(od_slideshow_cursor() == OD_SLIDESHOW_NONE);
    const od_cmd_ctx_t ctx = {};
    const uint8_t slot = 1u;
    assert(od_cmd_app_flash_display(&ctx, od_span_make(&slot, 1u)) == OD_CMD_OK);
    assert(queued == slot && od_slideshow_cursor() == slot);
    assert(slideshowRetainedAtBoot(ESP_RST_DEEPSLEEP));
}

static void testRetainedState()
{
    table.len = 0;
    action(OD_ACTION_TRIG_WAKE, OD_ACTION_EFF_DISPLAY_SHUFFLE);
    for (unsigned i = 0; i < 6; ++i) {
        od_slideshow_reset();
        od_slideshow_note_slot(0u);
        od_slideshow_note_slot(1u);
        od_slideshow_note_refresh(true, 1u, 1u);
        fake_slideshow_corrupt(i);
        boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
        assert(od_slideshow_cursor() == OD_SLIDESHOW_NONE);
        wake.postIfExpired(1000u, 1000u, false);
        (void)od_action_service(1000u);
        assert(queued < 3u);
        finishDraw(2000u);
    }
    od_slideshow_restore(1u);
    assert(slideshowSaveCursor() && slideshowSaveCursor() && cursorCommits == 1u);
    for (const auto reset : {ESP_RST_POWERON, ESP_RST_EXT, ESP_RST_SW, ESP_RST_PANIC,
                            ESP_RST_INT_WDT, ESP_RST_TASK_WDT, ESP_RST_WDT, ESP_RST_BROWNOUT}) {
        od_slideshow_reset(); // Initialized RTC data is reloaded on these resets.
        boot(ESP_SLEEP_WAKEUP_UNDEFINED, reset);
        assert(od_slideshow_cursor() == 1u);
    }
    const unsigned reads = cursorReads;
    od_slideshow_note_slot(2u);
    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    assert(od_slideshow_cursor() == 2u && cursorReads == reads);
    od_slideshow_reset();
    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    assert(od_slideshow_cursor() == OD_SLIDESHOW_NONE && cursorReads == reads);
    od_slideshow_restore(2u);
    fake_slideshow_corrupt(0);
    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    assert(od_slideshow_cursor() == 1u && cursorReads == reads + 1u);

    latchConfigured = false;
    od_slideshow_reset();
    boot(ESP_SLEEP_WAKEUP_UNDEFINED, ESP_RST_SW);
    assert(od_slideshow_cursor() == OD_SLIDESHOW_NONE && cursorReads == reads + 1u);
    latchConfigured = true;

    commitFails = true;
    od_slideshow_note_slot(2u);
    assert(!slideshowSaveCursor());
    od_slideshow_reset();
    boot(ESP_SLEEP_WAKEUP_UNDEFINED, ESP_RST_SW);
    assert(od_slideshow_cursor() == 1u);
    commitFails = false;
    od_slideshow_reset();
    assert(slideshowSaveCursor());
    boot(ESP_SLEEP_WAKEUP_UNDEFINED, ESP_RST_POWERON);
    assert(od_slideshow_cursor() == OD_SLIDESHOW_NONE);

    cursorSaved = false;
    od_slideshow_restore(2u);
    fake_slideshow_corrupt(0);
    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    assert(od_slideshow_cursor() == OD_SLIDESHOW_NONE);
}

static void testRailCutHistory()
{
    table.len = 0;
    action(OD_ACTION_TRIG_WAKE, OD_ACTION_EFF_DISPLAY_NEXT);
    for (bool refillBeforeNext : {false, true}) {
        od_slideshow_reset();
        od_slideshow_note_slot(1u);
        od_slideshow_slot_erased(1u);
        slotOneErased = true;
        assert(slideshowSaveCursor());
        od_slideshow_reset();
        boot(ESP_SLEEP_WAKEUP_UNDEFINED, ESP_RST_POWERON);
        assert(od_slideshow_cursor() == 1u);

        slotOneErased = !refillBeforeNext;
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && queued == 2u);
        finishDraw(1000u);
        slotOneErased = false;
        assert(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV));
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && queued == 0u);
        finishDraw(2000u);
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV) && queued == 2u);
        finishDraw(3000u);
    }
}

static void testRtc()
{
    globalConfig.sensor_count = 1u;
    globalConfig.sensors[0].sensor_type = OD_SENSOR_TYPE_PCF8563;
    for (uint8_t flags : {0x0a, 0x05}) {
        rtcRegisters[1] = flags;
        i2cWriteFails = true;
        assert(!rtcConsumeWake() && !rtcConsumeWake() && rtcRegisters[1] == flags);
        i2cWriteFails = false;
        assert(rtcConsumeWake() && rtcRegisters[1] == 0u && !rtcConsumeWake());
    }
    for (uint8_t flags : {0x08, 0x04, 0x09, 0x06}) {
        rtcRegisters[1] = flags; // Neither asserted flag has its own interrupt enabled.
        assert(selectWakeCause(WakeCause::Reset, rtcConsumeWake(), ESP_RST_POWERON) == WakeCause::Reset);
        assert(rtcRegisters[1] == 0u);
    }
    // Armed for the time awake, then cancelled without counting as a wake.
    assert(rtcArmWake(RTC_AWAKE_BACKSTOP_S));
    assert(rtcRegisters[1] == 0x01 && rtcRegisters[14] == 0x83 && rtcRegisters[15] == 10u);
    assert(!rtcConsumeWake() && rtcRegisters[1] == 0u && rtcRegisters[14] == 0x03);
    // A cancel says whether the RTC took it, and one that failed leaves the timer armed.
    assert(rtcArmWake(RTC_AWAKE_BACKSTOP_S));
    i2cWriteFails = true;
    assert(!rtcCancelWake() && rtcRegisters[1] == 0x01 && rtcRegisters[14] == 0x83);
    i2cWriteFails = false;
    assert(rtcCancelWake() && rtcRegisters[1] == 0u && rtcRegisters[14] == 0x03);
    globalConfig.sensor_count = 0u;
    assert(rtcCancelWake());
    globalConfig.sensor_count = 1u;
}

static void testCommit(bool sleepFirst)
{
    action(OD_ACTION_TRIG_WAKE, OD_ACTION_EFF_DISPLAY_NEXT);
    boot(ESP_SLEEP_WAKEUP_TIMER, ESP_RST_DEEPSLEEP);
    wake.postIfExpired(1000u, 1000u, false);
    (void)od_action_service(1000u);
    finishDraw(2000u);
    assert(wake.windowReadyForSleep(0u, 1000u, false));
    const LinkId client = {OWNER_BLE, 1, linkNextEpoch()};
    LinkId displaced = {};
    // Both contenders passed their preliminary gates before either CAS.
    assert(wake.canSleep(false, false, false));
    if (sleepFirst) {
        assert(wake.commitSleep(false, displaced) && displaced.who == OWNER_NONE);
        assert(!linkClaim(client) && linkOwnerId().who == OWNER_TERMINAL && countDisarms == 1u);
    } else {
        assert(linkClaim(client));
        assert(!wake.commitSleep(false, displaced) && linkIsOwner(client) && countDisarms == 0u);
        bool window = true;
        live = true;
        assert(linkIsOwner(wake.finishOnConnection(window)) && !window && !wake.posted());
    }
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        if (std::strcmp(argv[1], "late_admission") == 0) {
            testLateWakeAdmission();
            testBriefWakeAdmission();
            testCanceledSlideshow();
        } else {
            testCommit(std::strcmp(argv[1], "sleep") == 0);
        }
        return 0;
    }
    testFlashAfterFailedConfigInit();
    testStartup();
    testWakeWindow();
    testWakeInput();
    testLowBattery();
    testTimerSlideReadFailure();
    testRetainedState();
    testRailCutHistory();
    testRtc();
}
