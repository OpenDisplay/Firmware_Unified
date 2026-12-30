#pragma once

#include "esp_sleep.h"
#include "esp_system.h"
#include "link_owner.h"

enum class WakeCause { Reset, NativeTimer, Button, OtherNative, LatchTimer };

WakeCause nativeWakeCause(esp_sleep_wakeup_cause_t cause);
// rtcAlarm counts only after a power-on reset: the RTC flag also stays set through a restart.
WakeCause selectWakeCause(WakeCause native, bool rtcAlarm, esp_reset_reason_t reset);
void deliverWakeButton(WakeCause cause);

class WakeActions {
public:
    void start(WakeCause cause);
    bool pending() const { return pending_; }
    bool posted() const { return posted_; }
    void noteActivity(bool interaction) { if (interaction) posted_ = false; }
    static void noteInput();
    bool notePolledActivity(bool linkActivity, bool dynamicChanged, bool advertisingRestartPending);
    void postIfExpired(uint32_t idleMs, uint32_t timeoutMs, bool minHold);
    static bool cancelOnAdmission();
    static void serviceActions(uint32_t now);
    static bool allowSlot();
    LinkId finishOnConnection(bool &windowActive);

    bool windowReadyForSleep(uint32_t idleMs, uint32_t timeoutMs, bool minHold) const;
    uint32_t windowPollDelay(uint32_t idleMs, uint32_t timeoutMs) const;
    bool canSleep(bool force, bool lowBattery, bool minHold);
    bool commitSleep(bool force, LinkId &displaced);

private:
    bool pending_ = false;
    bool posted_ = false;
};
