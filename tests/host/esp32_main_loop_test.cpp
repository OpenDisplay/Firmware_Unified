#include "ble_transport.h"
#include "boot_screen.h"
#include "buzzer_control.h"
#include "communication.h"
#include "config_parser.h"
#include "device_control.h"
#include "display_service.h"
#include "encryption.h"
#include "esp_heap_caps.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "light_sleep.h"
#include "link_owner.h"
#include "od_action.h"
#include "od_action_app.h"
#include "od_ble.h"
#include "od_ble_claim.h"
#include "od_ble_security.h"
#include "od_rxq.h"
#include "od_cfg_index.h"
#include "od_check.h"
#include "od_claim_app.h"
#include "od_claim_mode.h"
#include "od_config_read.h"
#include "od_display_esp.h"
#include "od_hal_gpio.h"
#include "od_hal_radio.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_health_app.h"
#include "od_log.h"
#include "od_sd_esp.h"
#include "od_sec2.h"
#include "od_sensor_bq27220.h"
#include "od_smp.h"
#include "od_wake_info.h"
#include "od_watchdog_app.h"
#include "power_latch.h"
#include "rtc_pcf8563.h"
#include "session_guard.h"
#include "touch_input.h"
#include "usb_power.h"
#include "wake_action.h"
#include "wake_button.h"
#include "wifi_service.h"

#include <cstdlib>
#include <cstring>

void setup();
void loop();
void enterDeepSleep(bool force, uint32_t overrideSleepSeconds);
extern bool woke_from_deep_sleep;
extern bool advertising_timeout_active;
extern volatile bool buttonEventPending;
extern struct od_config globalConfig;
extern uint8_t dynamicreturndata[11];

namespace {

esp_reset_reason_t resetReasonOverride;
esp_sleep_wakeup_cause_t wakeupCauseOverride;
bool wakeupCauseSet;   // ESP_SLEEP_WAKEUP_UNDEFINED == 0, so a bare override cannot be told apart from unset
constexpr uint32_t batteryPollMs = 60000u;
constexpr uint16_t wakeWindowMs = batteryPollMs;
// Let the first loop take a periodic sample after the boot sample. The next
// periodic sample is then due on the same pass that expires the WAKE window.
constexpr uint32_t setupMs = batteryPollMs;
constexpr uint32_t expiryMs = setupMs + wakeWindowMs;
constexpr uint32_t regularSleepSeconds = 300u;
constexpr uint32_t refreshMs = 16000u;

const uint8_t wakeAction[] = {
    14, OD_ACTION_TRIG_WAKE, 0, 0, 1, 2,
    OD_EFF_DISPLAY_SLOT, 1, 0, 0,
    OD_EFF_DISPLAY_SLOT, 2, 0, 0,
};
// A one-minute TIMER slideshow of two slots, the same size as wakeAction.
const uint8_t timerSlides[] = {
    14, OD_TRIG_TIMER, 1, 0, 1, 2,
    OD_EFF_DISPLAY_SLOT, 1, 0, 0,
    OD_EFF_DISPLAY_SLOT, 2, 0, 0,
};
static_assert(sizeof timerSlides == sizeof wakeAction, "one table entry serves both");
const od_cfg_entry_t actionTable = {OD_PKT_ACTION_TABLE, 0, 0, 0, sizeof wakeAction};

enum class Admission { None, AfterWakePosted, DuringRefresh };
Admission admission = Admission::None;
LinkId client = {};
bool connectEvent;
uint32_t now = setupMs;
uint8_t powerMode = OD_POWER_MODE_BATTERY;
bool lowVoltage;
unsigned batterySamples;
int pendingSlot = -1;
unsigned refreshes;
unsigned pressInRefresh;
unsigned pressesServed;
unsigned lowBatteryScreens;
unsigned fullSetupLinks;
uint64_t wakeTimerUs;
bool lanServiced, timingFlushed;
bool sdTransactionActive;
bool sdReleaseFailed;
bool touchServed;
bool failSdAfterLowBatteryDraw;
unsigned sdQuiesceAttempts;
unsigned advertisingStops;
unsigned advertisingSteps;  // stack calls a new payload still needs
bool advertising = true;
unsigned sessionAborts;
bool bootScreenSkipped;
bool claimDecided;
unsigned tlsReservations;
uint32_t sleepTimeoutMs = wakeWindowMs;
bool noActions;
bool useTimerSlides;
bool wakeInfo;
constexpr uint8_t wakeSlot = 4u;
// An SHT40-style sensor in dynamic[0] whose reading changes every time it is polled, at most once
// per 30 s (the driver's refresh period).
bool sensorChurn;
uint32_t lastSensorPollMs;
unsigned sensorReadings, cachedPublishes;
// The wake-info block as last built, and as the radio last took it from the advertising pump.
uint8_t msdBuilt[OD_WAKE_INFO_LEN], msdAired[OD_WAKE_INFO_LEN];
bool msdQueued;
uint8_t airedSleepInAtDraw, airedSleepInAtSleep;
od_ble_adv_pace_t pace;
bool restartDue, uploadHeld;
bool bootCountDisarmed;
unsigned restarts;
// false until od_health_app_boot(): mirrors the s_ready gate in od_health_app.cpp
bool healthSleepAllowed = true;
unsigned healthSleepAsks;
bool healthReady;


struct DeepSleep {};

void admitClient()
{
    CHECK(client.who == OWNER_NONE);
    client = {OWNER_BLE, 7u, linkNextEpoch()};
    const bool admitted = linkClaim(client);
    CHECK(admitted);
    connectEvent = true;
}

void startTimerWake()
{
    setup();
    CHECK(woke_from_deep_sleep && advertising_timeout_active);
    CHECK(bootScreenSkipped);
    CHECK(batterySamples == 1u);
    loop();
    CHECK(refreshes == 0u && batterySamples == 2u);
}

void expireWindow()
{
    now = expiryMs - 1u;
    loop();
    CHECK(now == expiryMs && refreshes == 0u);
}

void expectSleep(uint32_t seconds)
{
    bool slept = false;
    try {
        loop();
    } catch (const DeepSleep &) {
        slept = true;
    }
    CHECK(slept);
    CHECK(wakeTimerUs == seconds * 1000000ull);
    CHECK(linkOwnerId().who == OWNER_TERMINAL);
}

void testWakeRefresh()
{
    startTimerWake();
    expireWindow();
    loop();
    CHECK(refreshes == 1u && advertising_timeout_active);
    expectSleep(regularSleepSeconds);
    CHECK(refreshes == 2u && pendingSlot == -1 && lowBatteryScreens == 0u);
}

// A display with a solar cell sleeps like one on battery, after a wake and after a client.
void testSolarSleep(bool afterClient)
{
    powerMode = OD_POWER_MODE_SOLAR;
    setup();
    loop();
    if (afterClient) {
        admitClient();
        loop();
        linkRelease(client);
        client = {};
        loop();
        now += wakeWindowMs;
    } else {
        expireWindow();
        loop();
    }
    expectSleep(regularSleepSeconds);
}

void testUsbStaysAwake()
{
    powerMode = OD_POWER_MODE_USB;
    setup();
    loop();
    expireWindow();
    for (unsigned i = 0u; i < 5u; ++i) {
        loop();
        now += wakeWindowMs;
    }
    enterDeepSleep(true, 0u);
    CHECK(wakeTimerUs == 0u && advertisingStops == 0u);
}

void testPressInLastRefresh()
{
    startTimerWake();
    expireWindow();
    loop();
    pressInRefresh = 2u;
    loop();
    CHECK(refreshes == 2u && pressesServed == 1u && wakeTimerUs == 0u);
    expectSleep(regularSleepSeconds);
}

void testLowBatteryAtExpiry()
{
    lowVoltage = true;
    startTimerWake();
    expireWindow();
    expectSleep(1800u);
    CHECK(batterySamples == 3u && lowBatteryScreens == 1u);
    CHECK(refreshes == 0u && od_action_stats()->fire_count == 0u && pendingSlot == -1);
}

// A low battery on the first boot after an OTA update must not deep-sleep an
// image the bootloader would roll back: the hold runs before the panel and the
// radio, and the sleep keeps the image.
void testUnconfirmedImageBoot()
{
    resetReasonOverride = ESP_RST_SW;   // an OTA reboot: not a deep-sleep wake
    wakeupCauseOverride = ESP_SLEEP_WAKEUP_UNDEFINED;
    wakeupCauseSet = true;
    lowVoltage = true;
    healthSleepAllowed = false;
    try {
        setup();
    } catch (const DeepSleep &) {
        CHECK(false);   // PENDING_VERIFY and low voltage: no sleep yet
        return;
    }
    CHECK(healthSleepAsks == 1u);   // the hold engaged inside enterDeepSleep, before any sleep
    CHECK(batterySamples == 3u && lowBatteryScreens == 0u);
    lowVoltage = false;
    healthSleepAllowed = true;
    resetReasonOverride = ESP_RST_DEEPSLEEP;
    wakeupCauseOverride = ESP_SLEEP_WAKEUP_TIMER;
    wakeupCauseSet = false;
}

void testSdSleep()
{
    startTimerWake();
    expireWindow();
    loop();
    CHECK(refreshes == 1u && advertising_timeout_active);

    sdReleaseFailed = true;
    loop();
    CHECK(refreshes == 2u && sdQuiesceAttempts == 1u);
    CHECK(advertising_timeout_active && linkOwnerId().who == OWNER_NONE);
    CHECK(wakeTimerUs == 0u && advertisingStops == 0u && sessionAborts == 0u);
    loop();
    CHECK(sdQuiesceAttempts == 1u);

    sdReleaseFailed = false;
    admitClient();
    loop();
    CHECK(linkIsOwner(client) && fullSetupLinks == 1u);
    sdTransactionActive = true;
    enterDeepSleep(true, 0u);
    CHECK(sdQuiesceAttempts == 1u && sdTransactionActive);
    CHECK(linkIsOwner(client) && wakeTimerUs == 0u && sessionAborts == 0u);
    CHECK(advertisingStops == 0u);
}

void testLowBatterySdFault()
{
    lowVoltage = true;
    startTimerWake();
    expireWindow();
    failSdAfterLowBatteryDraw = true;
    loop();
    CHECK(batterySamples == 3u && lowBatteryScreens == 1u && sdQuiesceAttempts == 2u);
    CHECK(advertising_timeout_active && linkOwnerId().who == OWNER_NONE);
    CHECK(wakeTimerUs == 0u && advertisingStops == 0u && sessionAborts == 0u);

    sdReleaseFailed = false;
    now += batteryPollMs;
    expectSleep(1800u);
    CHECK(lowBatteryScreens == 1u && sdQuiesceAttempts == 4u);
}

unsigned sdPolls, inventoryPolls, claimFrames, historyTicks;
bool cardSlot;

void testAdvertiseBeforeDraw()
{
    startTimerWake();
    expireWindow();
    advertisingSteps = 5u;  // stop, program, a refused start, then program and start again
    loop();
    CHECK(refreshes == 1u);
}

void testClaimDeadline()
{
    startTimerWake();
    admitClient();
    loop();
    CHECK(linkIsOwner(client));
    od_bc_controller claim = {};
    claim.active = true;
    claim.owner.handle = linkIdWord(client);
    claim.owner.instance = client.epoch;
    CHECK(sdPolls && inventoryPolls);
    sdPolls = inventoryPolls = 0;
    od_claim_app_reserve(&claim);

    historyTicks = 0;
    loop();
    CHECK(historyTicks == 1);
    CHECK(!sdPolls && !inventoryPolls);
    od_claim_app_reserve(nullptr);
    loop();
    CHECK(sdPolls == 1 && inventoryPolls == 1);
    claim.challenge.admitted = now;
    od_claim_app_reserve(&claim);
    const uint8_t finish[] = {0, CMD_SEC_AUTH};
    CHECK(od_rxq_push(finish, sizeof finish, claim.owner.handle));
    now += 180000u - 1u;
    CHECK(od_ble_claim_tx_live(claim.owner.handle));
    CHECK(!od_ble_claim_tx_live(claim.owner.handle + 1));
    loop();
    CHECK(claimFrames == 2u);
    CHECK(sessionAborts == 0u && now == claim.challenge.admitted + 180000u);
    CHECK(!od_ble_claim_tx_live(claim.owner.handle));
    loop();
    CHECK(sessionAborts == 0u);
    claim.budget.count = 1;
    claim.budget.history[0].started = claim.challenge.admitted;
    od_claim_app_reserve(nullptr);
    CHECK(claimBlocksDeepSleep());
    enterDeepSleep(true, 0);
    CHECK(!sdQuiesceAttempts && !sessionAborts);
    now = claim.challenge.admitted + OD_BC_WINDOW_MS - 1;
    CHECK(claimBlocksDeepSleep());
    ++now;
    CHECK(!claimBlocksDeepSleep());
    claim.budget.cooldown_until = now + 1;
    enterDeepSleep(true, 0);
    CHECK(!sdQuiesceAttempts && !sessionAborts);
    ++now;
    claim.unresolved = true;
    enterDeepSleep(true, 0);
    CHECK(!sdQuiesceAttempts && !sessionAborts);
    claim.unresolved = false;
    sdReleaseFailed = true;
    enterDeepSleep(true, 0);
    CHECK(sdQuiesceAttempts == 1u);
}

void testClaimIdle()
{
    startTimerWake();
    admitClient();
    loop();
    od_bc_controller claim = {};
    claim.budget.count = 1;
    claim.budget.history[0].started = now;
    od_claim_app_reserve(&claim);
    od_claim_app_reserve(nullptr);
    linkRelease(client);
    client = {};
    loop();
    now += wakeWindowMs;
    for (unsigned i = 0; i < 3; ++i) {
        const auto before = now;
        loop();
        CHECK(now == before + 5 && !sdQuiesceAttempts);
    }
    now = claim.budget.history[0].started + OD_BC_WINDOW_MS;
    claim.unresolved = true;
    const auto before = now;
    loop();
    CHECK(now == before + 5 && !sdQuiesceAttempts);
    admitClient();
    loop();
    CHECK(linkIsOwner(client) && !connectEvent);
}

void testReleaseRestart()
{
    startTimerWake();
    admitClient();
    loop();
    restartDue = true;
    loop();
    CHECK(!restarts);   // the reply to UNCLAIM may still be on its way
    linkRelease(client);
    client = {};
    epdRefreshInProgress = true;
    loop();
    CHECK(!restarts);
    epdRefreshInProgress = false;
    CHECK(!od_claim_app_teardown_pending());
    uploadHeld = true;
    CHECK(od_claim_app_teardown_pending());   // SEC_STATUS says busy, as a claim would
    loop();
    CHECK(!restarts);
    uploadHeld = false;
    loop();
    CHECK(restarts == 1u);
    CHECK(!linkClaim({OWNER_BLE, 7u, linkNextEpoch()}));   // a host that connects just now would be cut off
}

void testHostAdmission(Admission timing, unsigned expectedRefreshes)
{
    startTimerWake();
    expireWindow();
    admission = timing;
    loop();
    CHECK(refreshes == expectedRefreshes);
    CHECK(linkIsOwner(client) && fullSetupLinks == 1u && !advertising_timeout_active);
    CHECK(!woke_from_deep_sleep && !od_action_busy() && wakeTimerUs == 0u);
    lanServiced = timingFlushed = false;
    loop();
    CHECK(timingFlushed);
    CHECK(refreshes == expectedRefreshes && linkIsOwner(client));
}

uint8_t wakeSleepIn() { return dynamicreturndata[wakeSlot + 1u]; }

// Sensor readings that change on every refresh must not hold the wake window open: the countdown
// republishes from cached readings, so only the advertisement's own refresh polls the sensor.
void testWakeInfoSensorRefresh()
{
    wakeInfo = noActions = sensorChurn = true;
    sleepTimeoutMs = 45000u;
    setup();
    const uint32_t start = now;
    CHECK(dynamicreturndata[wakeSlot] == OD_WAKE_CAUSE_TIMER);
    CHECK(wakeSleepIn() == 45u);
    CHECK(dynamicreturndata[wakeSlot + 2u] == regularSleepSeconds % 256u &&
          dynamicreturndata[wakeSlot + 3u] == regularSleepSeconds / 256u);
    const unsigned readingsAtBoot = sensorReadings;
    uint8_t lastSleepIn = wakeSleepIn();
    bool slept = false;
    while (!slept && now - start < 3u * sleepTimeoutMs) {
        try {
            loop();
        } catch (const DeepSleep &) {
            slept = true;
        }
        CHECK(wakeSleepIn() <= lastSleepIn);
        lastSleepIn = wakeSleepIn();
    }
    CHECK(slept && wakeTimerUs == regularSleepSeconds * 1000000ull);
    CHECK(now - start >= sleepTimeoutMs && now - start < sleepTimeoutMs + 1000u);
    CHECK(lastSleepIn == 0u && cachedPublishes >= 44u && sensorReadings == readingsAtBoot);
}

// A posted WAKE keeps the device awake until its refresh is done. The advertisement reads "no sleep
// scheduled" before each draw starts and still does when the device sleeps: the pass that ends the
// last draw sleeps before the advertising pump runs again.
void testWakeInfoWakeAction()
{
    wakeInfo = true;
    startTimerWake();
    CHECK(wakeSleepIn() == wakeWindowMs / 1000u);
    expireWindow();
    loop();
    CHECK(refreshes == 1u && od_action_busy());
    CHECK(wakeSleepIn() == OD_WAKE_INFO_SLEEP_IN_NONE);
    CHECK(airedSleepInAtDraw == OD_WAKE_INFO_SLEEP_IN_NONE);
    airedSleepInAtDraw = 0u;
    expectSleep(regularSleepSeconds);
    CHECK(refreshes == 2u && wakeSleepIn() == 0u);
    CHECK(airedSleepInAtDraw == OD_WAKE_INFO_SLEEP_IN_NONE);
    CHECK(airedSleepInAtSleep == OD_WAKE_INFO_SLEEP_IN_NONE);
}

// A TIMER slideshow waiting for its next slide holds sleep; the countdown resumes once it ends.
void testWakeInfoSlideWait()
{
    wakeInfo = useTimerSlides = true;
    sleepTimeoutMs = 65000u;   // outlasts the one-minute TIMER period
    setup();
    const uint32_t start = now;
    while (!od_action_waiting_for_slide(now) && now - start < sleepTimeoutMs) loop();
    CHECK(od_action_waiting_for_slide(now) && refreshes == 1u);
    const uint32_t waitStart = now;
    while (od_action_waiting_for_slide(now) && now - waitStart < 2000u) loop();
    CHECK(od_action_waiting_for_slide(now) && wakeSleepIn() == OD_WAKE_INFO_SLEEP_IN_NONE);
    bool slept = false;
    while (!slept && now - start < 4u * sleepTimeoutMs) {
        try {
            loop();
        } catch (const DeepSleep &) {
            slept = true;
        }
    }
    CHECK(slept && refreshes == 2u && wakeSleepIn() == 0u);
}

// The claim budget holds sleep with no end the countdown can name.
void testWakeInfoClaimHold()
{
    wakeInfo = true;
    startTimerWake();
    admitClient();
    loop();
    now += 1000u;   // past the once-a-second publish limit
    loop();
    CHECK(linkIsOwner(client) && wakeSleepIn() == OD_WAKE_INFO_SLEEP_IN_NONE);
    od_bc_controller claim = {};
    claim.budget.count = 1;
    claim.budget.history[0].started = now;
    od_claim_app_reserve(&claim);
    od_claim_app_reserve(nullptr);
    linkRelease(client);
    client = {};
    loop();
    now += wakeWindowMs;
    loop();
    CHECK(claimBlocksDeepSleep() && wakeSleepIn() == OD_WAKE_INFO_SLEEP_IN_NONE);
    now = claim.budget.history[0].started + OD_BC_WINDOW_MS;
    expectSleep(regularSleepSeconds);
    CHECK(wakeSleepIn() == 0u);
}

// Deep sleep switched off in the config: no request brings it, not even one with a length of its own.
void testSleepSwitchedOff()
{
    setup();
    globalConfig.power_option.deep_sleep_time_seconds = 0u;
    enterDeepSleep(true, 0u);
    enterDeepSleep(true, 90u);
    CHECK(wakeTimerUs == 0u);
}

#if OD_LIGHT_SLEEP
bool usbPower, bluetoothHung;
uint32_t waited;
unsigned sleepEnds, usbPolls;

// Touch is switched off by its own service, so that comes before the first light sleep.
void testTouchAfterDeepSleep()
{
    startTimerWake();
    touchServed = false;
    waited = 0u;
    loop();
    CHECK(advertising_timeout_active && touchServed && waited != 0u);
}

// On battery, no deep sleep in the config, nobody connected.
void testLightSleep()
{
    setup();
    globalConfig.power_option.deep_sleep_time_seconds = 0u;
    woke_from_deep_sleep = advertising_timeout_active = false;
    loop();
    CHECK(pace == OD_BLE_ADV_NORMAL && waited == 20000u);
    advertising = false;      // the radio refused the start
    loop();
    CHECK(waited == 1000u);
    advertising = true;
    globalConfig.touch_controller_count = 1u;
    loop();
    CHECK(waited == 5000u);
    globalConfig.touch_controller_count = 0u;
    cardSlot = true;
    loop();
    CHECK(waited == 5000u);
    cardSlot = false;

    const od_bc_controller claim = {};
    usbPolls = 0u;
    od_claim_app_reserve(&claim);
    loop();
    CHECK(usbPolls == 0u);
    od_claim_app_reserve(nullptr);
    loop();
    CHECK(usbPolls == 1u);

    now += wakeWindowMs;
    loop();
    CHECK(pace == OD_BLE_ADV_SLOW);

    loop();                   // the WAKE refresh of that pass counts as activity
    now += wakeWindowMs;
    ++dynamicreturndata[7];   // a sensor
    loop();
    loop();
    CHECK(pace == OD_BLE_ADV_SLOW);
    ++dynamicreturndata[0];   // a button
    WakeActions::noteInput();
    loop();
    loop();
    CHECK(pace == OD_BLE_ADV_NORMAL);

    waited = sleepEnds = pressesServed = 0u;
    buttonEventPending = true;   // right after a wait that ran out
    loop();
    CHECK(sleepEnds != 0u && waited == 0u && pressesServed == 1u);

    usbPower = true;
    waited = 0u;
    loop();
    CHECK(pace == OD_BLE_ADV_USB && waited == 0u);
    usbPower = false;

    sleepEnds = 0u;
    admitClient();
    loop();
    CHECK(linkIsOwner(client) && sleepEnds != 0u && waited == 0u);
    loop();
    CHECK(pace == OD_BLE_ADV_NORMAL);
    linkRelease(client);
    client = {};

    bluetoothHung = true;
    expectSleep(1u);
}

// A low battery on a device plugged into USB: sampling still happens, the low state still trips,
// but no low-battery sleep and no screen: the cable runs the display and a host must not be cut.
void testLowBatteryUsb()
{
    lowVoltage = true;
    usbPower = true;
    startTimerWake();
    expireWindow();
    try {
        loop();
    } catch (const DeepSleep &) {
        CHECK(false);   // USB power: no sleep
        return;
    }
    CHECK(batterySamples == 3u && lowBatteryScreens == 0u && wakeTimerUs == 0u);
    usbPower = false;
    // Unplugged: the next minute's tick re-judges the tripped pack and takes the sleep.
    now += batteryPollMs;
    expectSleep(1800u);
    CHECK(lowBatteryScreens == 1u);
}
#endif

} // namespace

int main(int argc, char **argv)
{
    if (argc != 2) return 1;
    CASE(argv[1]);
    if (std::strcmp(argv[1], "refresh") == 0) testWakeRefresh();
    else if (std::strcmp(argv[1], "solar") == 0) testSolarSleep(false);
    else if (std::strcmp(argv[1], "solar_after_client") == 0) testSolarSleep(true);
    else if (std::strcmp(argv[1], "usb") == 0) testUsbStaysAwake();
    else if (std::strcmp(argv[1], "press_in_refresh") == 0) testPressInLastRefresh();
    else if (std::strcmp(argv[1], "low_battery") == 0) testLowBatteryAtExpiry();
    else if (std::strcmp(argv[1], "claim_deadline") == 0) testClaimDeadline();
    else if (std::strcmp(argv[1], "advertise_before_draw") == 0) testAdvertiseBeforeDraw();
    else if (std::strcmp(argv[1], "claim_idle") == 0) testClaimIdle();
    else if (std::strcmp(argv[1], "release_restart") == 0) testReleaseRestart();
    else if (std::strcmp(argv[1], "sd_sleep") == 0) testSdSleep();
    else if (std::strcmp(argv[1], "low_battery_sd_fault") == 0) testLowBatterySdFault();
    else if (std::strcmp(argv[1], "unconfirmed_image_boot") == 0) testUnconfirmedImageBoot();
#if OD_LIGHT_SLEEP
    else if (std::strcmp(argv[1], "low_battery_usb") == 0) testLowBatteryUsb();
#endif
    else if (std::strcmp(argv[1], "host_at_expiry") == 0) testHostAdmission(Admission::AfterWakePosted, 0u);
    else if (std::strcmp(argv[1], "host_in_refresh") == 0) testHostAdmission(Admission::DuringRefresh, 1u);
    else if (std::strcmp(argv[1], "wake_info_sensor") == 0) testWakeInfoSensorRefresh();
    else if (std::strcmp(argv[1], "wake_info_solar") == 0) {
        powerMode = OD_POWER_MODE_SOLAR;
        testWakeInfoSensorRefresh();
    }
    else if (std::strcmp(argv[1], "wake_info_wake_action") == 0) testWakeInfoWakeAction();
    else if (std::strcmp(argv[1], "wake_info_claim") == 0) testWakeInfoClaimHold();
    else if (std::strcmp(argv[1], "wake_info_slide") == 0) testWakeInfoSlideWait();
    else if (std::strcmp(argv[1], "sleep_switched_off") == 0) testSleepSwitchedOff();
#if OD_LIGHT_SLEEP
    else if (std::strcmp(argv[1], "light_sleep") == 0) testLightSleep();
    else if (std::strcmp(argv[1], "touch_after_deep_sleep") == 0) testTouchAfterDeepSleep();
#endif
    else return 1;
    return OD_CHECK_REPORT("esp32_main_loop");
}

// BLE callbacks publish the owner and link event at the selected point in the pass.
BleTransport ble;
bool BleTransport::begin(const char *)
{
    CHECK(tlsReservations == 1u);
    return true;
}
bool BleTransport::isReady() const { return true; }
bool BleTransport::restartsAdvertisingOnDisconnect() const { return false; }
uint8_t BleTransport::connectedCount() const { return client.who == OWNER_BLE; }
bool BleTransport::instanceLive(uint16_t handle, uint16_t epoch) const
{
    return client.who == OWNER_BLE && handle == client.handle && epoch == client.epoch;
}
uint8_t BleTransport::instanceCapacity() { return 1u; }
uint32_t BleTransport::instanceWordAt(uint8_t) const { return linkIdWord(client); }
uint32_t BleTransport::instanceClaimDecidedWordAt(uint8_t) const { return linkIdWord(client); }
bool BleTransport::eventPending() const { return connectEvent; }
bool BleTransport::takeConnectedEvent(uint32_t *word)
{
    if (!connectEvent) return false;
    connectEvent = false;
    *word = linkIdWord(client);
    return true;
}
void BleTransport::logFirstWakeReply(uint32_t owner)
{
    CHECK(owner == linkIdWord(client));
    ++fullSetupLinks;
}
bool BleTransport::takeDisconnectedEvent(uint16_t *, uint32_t *) { return false; }
bool BleTransport::disconnect(uint16_t, uint16_t) { std::abort(); }
bool BleTransport::end() { return true; }
void BleTransport::startAdvertising() {}
void BleTransport::restartAdvertising() {}
void BleTransport::stopAdvertising() { ++advertisingStops; }
void BleTransport::requestFastLink() {}
void BleTransport::tick() {}

void od_health_app_tick()
{
    if (admission == Admission::AfterWakePosted && client.who == OWNER_NONE) {
        CHECK(od_action_busy() && od_action_stats()->fire_count == 0u);
        admitClient();
    }
}

volatile bool epdRefreshInProgress;
void displayServicePendingSlot()
{
    if (pendingSlot < 0) return;

    // The expiry sample precedes either slot refresh.
    CHECK(useTimerSlides || batterySamples == (powerMode == OD_POWER_MODE_BATTERY ? 3u : 0u));
    CHECK(pendingSlot == static_cast<int>(refreshes + 1u));
    CHECK(advertisingSteps == 0u);  // What was published before the draw is on the air.
    pendingSlot = -1;
    epdRefreshInProgress = true;
    airedSleepInAtDraw = msdAired[1];
    if (admission == Admission::DuringRefresh && refreshes == 0u) admitClient();
    now += refreshMs;
    epdRefreshInProgress = false;
    linkStampRefreshEnd();
    requestAdvertisingRestart();
    ++refreshes;
    if (refreshes == pressInRefresh) buttonEventPending = true;
    od_action_slot_done(now);
}

bool od_action_app_display_slot(uint8_t slot)
{
    CHECK(pendingSlot == -1);
    pendingSlot = slot;
    return true;
}
bool od_action_app_display_busy() { return pendingSlot >= 0 || epdRefreshInProgress; }
void od_action_app_invalidate(bool) { pendingSlot = -1; }
void od_action_app_led(uint8_t, uint8_t) { std::abort(); }
void od_action_app_led_stop() {}
void od_action_app_buzzer(uint8_t) { std::abort(); }
bool od_action_app_has_buzzer() { return false; }
bool od_action_app_has_nfc_field() { return false; }
int8_t od_action_app_temperature_c() { return INT8_MIN; }
uint32_t od_action_app_lock() { return 0u; }
void od_action_app_unlock(uint32_t) {}

const od_cfg_entry_t *od_cfg_find(uint8_t type, uint8_t nth)
{
    return !noActions && type == actionTable.type && nth == 0u ? &actionTable : nullptr;
}
uint32_t od_cfg_read(const od_cfg_entry_t *entry, uint16_t offset, uint8_t *out, uint16_t len)
{
    if (entry != &actionTable || offset + len > sizeof wakeAction) return 0u;
    std::memcpy(out, (useTimerSlides ? timerSlides : wakeAction) + offset, len);
    return len;
}
void full_config_init()
{
    // healthReady/healthSleepAsks are reset per boot
    // healthSleepAllowed is the fixture's knob and is left alone (the
    // unconfirmed-image case sets it around setup()).
    healthReady = false;
    healthSleepAsks = 0u;
    globalConfig.power_option.power_mode = powerMode;
    globalConfig.power_option.capacity_estimator = OD_CAPACITY_EST_LI_ION;
    globalConfig.manufacturer_data.manufacturer_id = OD_MANUFACTURER_SEEED;
    globalConfig.manufacturer_data.board_type = 8u;   // reTerminal E1003
    globalConfig.power_option.deep_sleep_time_seconds = regularSleepSeconds;
    globalConfig.power_option.sleep_timeout_ms = sleepTimeoutMs;
    if (wakeInfo) {
        globalConfig.power_option.sleep_flags |= OD_SLEEP_FLAG_ADV_WAKE_INFO;
        globalConfig.power_option.wake_info_byte_index = wakeSlot;
    }
    od_action_reload(now);
}

float readBatteryVoltageNow()
{
    CHECK(!epdRefreshInProgress);
    ++batterySamples;
    return lowVoltage ? 3.2f : 4.1f;
}
void od_sensor_bq27220_poll(const struct od_config *, uint32_t) {}
uint8_t od_sensor_bq27220_soc() { return UINT8_MAX; }
int8_t od_sensor_bq27220_charging(const struct od_config *) { return 0; }
bool od_claim_app_draw(enum od_setup_screen kind, uint32_t)
{
    CHECK(kind == OD_SETUP_SCREEN_LOW_BATTERY && linkOwnerId().who == OWNER_NONE);
    ++lowBatteryScreens;
    if (failSdAfterLowBatteryDraw) sdReleaseFailed = true;
    return true;
}

esp_reset_reason_t esp_reset_reason() { return resetReasonOverride ? resetReasonOverride : ESP_RST_DEEPSLEEP; }
esp_sleep_wakeup_cause_t esp_sleep_get_wakeup_cause() { return wakeupCauseSet ? wakeupCauseOverride : ESP_SLEEP_WAKEUP_TIMER; }
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t delay)
{
    wakeTimerUs = delay;
    return ESP_OK;
}
void esp_deep_sleep_start()
{
    airedSleepInAtSleep = msdAired[1];
    throw DeepSleep{};
}
void esp_restart() { std::abort(); }
size_t heap_caps_get_free_size(uint32_t) { return 0; }
size_t heap_caps_get_minimum_free_size(uint32_t) { return 0; }
size_t heap_caps_get_total_size(uint32_t) { return 0; }
size_t heap_caps_get_largest_free_block(uint32_t) { return 0; }
uint64_t od_claim_app_now_ms() { return now; }
uint32_t od_hal_uptime_ms() { return now; }
void od_hal_delay_ms(uint32_t delay) { now += delay; }

void abortToKnownState(const char *, bool dropLink, LinkId owner)
{
    if (dropLink) {
        CHECK(powerLatchClaimReserved() && linkIsOwner(owner) && linkIsOwner(client));
    } else {
        CHECK(owner.who == OWNER_NONE && linkOwnerId().who == OWNER_TERMINAL);
    }
    ++sessionAborts;
}

#if OD_LIGHT_SLEEP
bool lightSleepPossible() { return true; }
bool lightSleepWait(uint32_t maxMs)
{
    if (usbPower) return false;
    CHECK(touchServed);
    waited = maxMs;
    now += maxMs;
    return true;
}
void lightSleepEnd() { ++sleepEnds; }
bool lightSleepBluetoothHung() { return bluetoothHung; }
void usbPowerPoll() { ++usbPolls; }
bool usbPowerPresent() { return usbPower; }
esp_err_t gpio_hold_dis(gpio_num_t) { std::abort(); }
esp_err_t gpio_hold_en(gpio_num_t) { std::abort(); }
void gpio_deep_sleep_hold_en() { std::abort(); }
void od_hal_gpio_config_output(uint8_t, bool) { std::abort(); }
#endif

// Services outside the wake path are inert for this fixture.
extern "C" void od_slide_drop() { timingFlushed = false; }
extern "C" void od_slide_flush()
{
    CHECK(lanServiced || wakeTimerUs);
    timingFlushed = true;
}
void od_log_flush() { CHECK(!wakeTimerUs || timingFlushed); }
uint8_t getFirmwareMajor() { return 0u; }
uint8_t getFirmwareMinor() { return 0u; }
uint8_t getFirmwarePatch() { return 0u; }
void getChipIdHex(char *out, size_t size) { if (size != 0u) *out = '\0'; }
void od_watchdog_app_boot() {}
void od_watchdog_app_arm() {}
void od_watchdog_app_service() {}
bool od_claim_mode_active() { return false; }
void od_claim_mode_tick() { ++historyTicks; }
bool od_claim_mode_before_sleep() { return true; }
bool od_claim_mode_before_reboot() { return bootCountDisarmed = true; }
bool od_sec2_restart_due() { return restartDue; }
void reboot()
{
    CHECK(bootCountDisarmed);
    ++restarts;
}
bool od_claim_mode_defer_boot_screen() { return false; }
void od_health_app_boot() { healthReady = true; }
bool od_health_app_before_sleep() { ++healthSleepAsks; return !healthReady || healthSleepAllowed; }
void od_esp_reset_note_rtc_wake() { std::abort(); }
bool rtcConsumeWake() { return false; }
bool rtcArmWake(uint32_t) { return false; }
bool detectButtonWake(int) { return false; }
int wakeButtonFindIndex() { std::abort(); }
void armButtonWakeSources() {}
void buttonWakeDeliverSyntheticClick(int) { std::abort(); }
void powerLatchHoldForSleep() {}
void powerLatchReleaseForRtcSleep() { std::abort(); }
void sleepHoldForSleep() {}
void od_hal_gpio_write(uint8_t, bool) { std::abort(); }
void initio() {}
void securityBoot() { claimDecided = true; }
// Only a claimed display needs the TLS buffers, and only before the radio starts is there room for them.
void od_tls_reserve_records()
{
    CHECK(claimDecided);
    ++tlsReservations;
}
void odLanReserveRxBuffer() { CHECK(tlsReservations == 1u); }
void initWiFi(bool) { CHECK(tlsReservations == 1u); }
void handleWiFiServer() { lanServiced = true; }
void disconnectWiFiServer() { std::abort(); }
void restartWiFiLanAfterReconnect() { std::abort(); }
void wifiLanReapClosedSession() {}
bool wifiLanClientConnected() { return false; }
bool wifiLinkIsUp() { return false; }
void wifiLocalIpStr(char *, size_t) { std::abort(); }
void serviceSecurityPolicyReload() {}
void initDisplay(bool) {}
void displaySkipBootOnWake() { bootScreenSkipped = true; }
void displayReloadStore(bool) {}
void displayServiceDeferredStartup(bool &) {}
void displayServiceDeferredBoot() {}
void epdSessionTick() {}
void epdSessionForceOff() {}
bool displayConfigBusy() { return pendingSlot >= 0; }
void checkTransferTimeouts() {}
bool slideshowRetainedAtBoot(esp_reset_reason_t) { return true; }
void slideshowRestoreCursorIfLost(bool) {}
bool slideshowSaveCursor() { return true; }
bool powerLatchConfigured() { return false; }
extern "C" bool od_slideshow_legacy_mode() { return true; }
extern "C" void od_slideshow_note_slot(uint8_t) {}
extern "C" bool od_slideshow_step(uint8_t) { std::abort(); }
extern "C" void od_store_display_drop() {}
void od_store_qualified_esp_wake(bool, bool, uint32_t) {}
void od_sd_esp_poll(uint32_t) { ++sdPolls; }
bool od_sd_esp_detects() { return cardSlot; }
void od_store_qualified_esp_poll(uint32_t) { ++inventoryPolls; }
bool od_store_qualified_esp_sleep(bool) { return true; }
bool od_sd_esp_transaction_active() { return sdTransactionActive; }
bool od_sd_esp_quiesce()
{
    CHECK(linkOwnerId().who != OWNER_TERMINAL && !sdTransactionActive);
    ++sdQuiesceAttempts;
    return !sdReleaseFailed;
}
void updatemsdata()
{
    if (!sensorChurn || (sensorReadings != 0u && now - lastSensorPollMs < 30000u)) return;
    lastSensorPollMs = now;
    ++sensorReadings;
    ++dynamicreturndata[0];
}
void updatemsdataFromCache()
{
    ++cachedPublishes;
    std::memcpy(msdBuilt, dynamicreturndata + wakeSlot, sizeof msdBuilt);
    msdQueued = true;
}
void initButtons() {}
void processButtonEvents()
{
    if (buttonEventPending) ++pressesServed;
    buttonEventPending = false;
}
void initTouchInput() {}
void processTouchInput() { touchServed = true; }
void touchPrepareForDeepSleep() {}
void processLedFlash() {}
void ledActionStop() {}
void buzzerService() {}
void buzzerStopPlayback() {}
bool od_smp_upload_held() { return uploadHeld; }
bool od_ble_service_advertising(bool allowed)
{
    CHECK(allowed == !epdRefreshInProgress);
    if (msdQueued) std::memcpy(msdAired, msdBuilt, sizeof msdAired);
    msdQueued = false;
    if (advertisingSteps == 0u) return false;
    --advertisingSteps;
    return true;
}
bool od_ble_advertising_active() { return advertising; }
void od_ble_set_adv_pace(od_ble_adv_pace_t value) { pace = value; }
void serviceBleAuthAbuseDisconnect() {}
bool od_config_read_active() { return false; }
od_txq_status_t od_config_read_pump() { return OD_TXQ_OK; }
void od_sec2_pump() {}
od_frame_outcome_t od_dispatch_app_frame(const od_reply_t *rp, uint8_t *data, uint16_t len)
{
    CHECK(len == 2 && rp->tag == linkIdWord(client));
    if (++claimFrames == 1) {
        CHECK(data[1] == CMD_SEC_AUTH && od_rxq_reset() == 1);
        const uint8_t status[] = {0, CMD_SEC_STATUS};
        CHECK(od_rxq_push(status, sizeof status, rp->tag));
    } else {
        CHECK(data[1] == CMD_SEC_STATUS);
    }
    return OD_FRAME_AUTH_CONTROL;
}
bool od_hal_radio_tag_is_live(od_origin_t, uint32_t) { std::abort(); }
od_radio_result_t od_hal_radio_send(od_origin_t, uint32_t, const uint8_t *, uint16_t) { std::abort(); }
void od_txq_app_dropped(const od_reply_t *, uint16_t, od_radio_result_t) { std::abort(); }
