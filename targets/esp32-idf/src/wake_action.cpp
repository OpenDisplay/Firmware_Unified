#include "wake_action.h"

#include "ble_transport.h"
#include "device_control.h"
#include "od_action.h"
#include "od_claim_mode.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "wake_button.h"

// Input publishers and the activity poll share the loop task.
static bool s_inputPending;
static bool s_servicingActions;
static bool s_wakeAuthorized;
static uint32_t s_wakeGeneration;

WakeCause nativeWakeCause(esp_sleep_wakeup_cause_t cause)
{
    if (cause == ESP_SLEEP_WAKEUP_UNDEFINED) return WakeCause::Reset;
    if (detectButtonWake(cause)) return WakeCause::Button;
    return cause == ESP_SLEEP_WAKEUP_TIMER ? WakeCause::NativeTimer : WakeCause::OtherNative;
}

WakeCause selectWakeCause(WakeCause native, bool rtcAlarm, esp_reset_reason_t reset)
{
    const bool rtcWake = rtcAlarm && reset == ESP_RST_POWERON;
    return native == WakeCause::Reset && rtcWake ? WakeCause::LatchTimer : native;
}

void deliverWakeButton(WakeCause cause)
{
    if (cause != WakeCause::Button) return;
    const int index = wakeButtonFindIndex();
    if (index >= 0) buttonWakeDeliverSyntheticClick(index);
}

void WakeActions::start(WakeCause cause)
{
    s_wakeAuthorized = false;
    pending_ = false;
    // Claim mode runs none of the device's own content sources (SECURITY_V2 7.4).
    if (od_claim_mode_active()) return;
    // BOOT is a once-per-reset trigger. Running it at every deep-sleep wake costs battery.
    if (cause == WakeCause::Reset) od_action_trigger(OD_TRIG_BOOT, 0u);
    if (od_action_stats()->tables == 0u ||
        (cause != WakeCause::NativeTimer && cause != WakeCause::LatchTimer)) return;
    const auto admission = linkAdmissionSnapshot();
    s_wakeGeneration = admission.generation;
    pending_ = admission.owner == OWNER_NONE;
}

void WakeActions::noteInput()
{
    s_inputPending = true;
}

bool WakeActions::notePolledActivity(bool linkActivity, bool dynamicChanged, bool advertisingRestartPending)
{
    // A new sensor reading changes the dynamic data too, but is no use of the device. Only input
    // publishers and link activity can restore the idle wait after WAKE posts.
    const bool stampIdleClock = linkActivity || (dynamicChanged && s_inputPending) || advertisingRestartPending;
    if (stampIdleClock) noteActivity(linkActivity || s_inputPending);
    s_inputPending = false;
    return stampIdleClock;
}

void WakeActions::postIfExpired(uint32_t idleMs, uint32_t timeoutMs, bool minHold)
{
    if (!pending_) return;
    const auto admission = linkAdmissionSnapshot();
    if (admission.owner != OWNER_NONE || admission.generation != s_wakeGeneration) {
        pending_ = false;
        posted_ = false;
        return;
    }
    if (idleMs < timeoutMs || minHold) return;
    s_wakeAuthorized = true;
    pending_ = false;
    posted_ = true;
    od_log_debug("BLE wake window expired; posting WAKE");
    od_action_trigger(OD_ACTION_TRIG_WAKE, 0u);
}

bool WakeActions::cancelOnAdmission()
{
    if (s_wakeAuthorized) {
        const auto admission = linkAdmissionSnapshot();
        if (admission.owner == OWNER_NONE && admission.generation == s_wakeGeneration) return false;
        s_wakeAuthorized = false;
        return od_action_cancel_wake();
    }
    const auto owner = linkOwnerId().who;
    return (owner == OWNER_BLE || owner == OWNER_LAN) && od_action_cancel_wake();
}

void WakeActions::serviceActions(uint32_t now)
{
    const bool wasServicingActions = s_servicingActions;
    s_servicingActions = true;
    (void)od_action_service(now);
    s_servicingActions = wasServicingActions;
}

bool WakeActions::allowSlot()
{
    if (!s_servicingActions || od_action_stats()->last_trigger != OD_ACTION_TRIG_WAKE) return true;
    cancelOnAdmission();
    return s_wakeAuthorized;
}

LinkId WakeActions::finishOnConnection(bool &windowActive)
{
    if (!windowActive) return {};
    // Only the admitted owner can close the window. ble.isConnected() includes
    // contenders that have to be refused, so it cannot drive full setup.
    const LinkId owner = linkOwnerId();
    if (owner.who != OWNER_BLE) return {};
    od_action_cancel_wake();
    s_wakeAuthorized = false;
    // A client that disconnected within one loop pass still used the wake window.
    pending_ = false;
    posted_ = false;
    if (!ble.instanceLive(owner.handle, owner.epoch)) return {};
    windowActive = false;
    return owner;
}

bool WakeActions::windowReadyForSleep(uint32_t idleMs, uint32_t timeoutMs, bool minHold) const
{
    // A WAKE refresh can restart advertising and stamp activity after the window expires.
    return (posted_ || idleMs >= timeoutMs) && !minHold && !pending_ && !od_action_busy();
}

uint32_t WakeActions::windowPollDelay(uint32_t idleMs, uint32_t timeoutMs) const
{
    constexpr uint32_t pollMs = 50u;
    if (pending_ && idleMs < timeoutMs && timeoutMs - idleMs < pollMs) {
        return timeoutMs - idleMs;
    }
    return pollMs;
}

bool WakeActions::canSleep(bool force, bool lowBattery, bool minHold)
{
    if (lowBattery) pending_ = false;
    // These gates must run before advertising stops. After that, an abort would leave
    // the device awake with the radio dark. Forced host sleep bypasses the minimum hold.
    // Recheck the physical link here because a central can connect after the idle check.
    // Claim mode stays awake, and commitSleep disarms the power-cycle count (SECURITY_V2 7.2).
    if (od_claim_mode_active()) return false;
    return force || (!ble.isConnected() && !minHold && !pending_ &&
                     (!od_action_busy() || (lowBattery && od_action_waiting_for_slide(od_hal_uptime_ms()))));
}

bool WakeActions::commitSleep(bool force, LinkId &displaced)
{
    if (force) {
        displaced = linkMarkTerminal();
    } else if (!linkMarkTerminalIfUnowned()) {
        return false;
    }
    (void)od_claim_mode_before_sleep();
    return true;
}
