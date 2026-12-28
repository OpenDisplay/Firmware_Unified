#pragma once

#include <stdint.h>

#include "sdkconfig.h"

// Light sleep between Bluetooth adverts, for a device on battery that nobody is connected to.
// Built in where the board takes boards/_lightsleep.sdkconfig; the stubs below leave every other
// image as it is.
#if CONFIG_PM_ENABLE && CONFIG_FREERTOS_USE_TICKLESS_IDLE && CONFIG_IDF_TARGET_ESP32S3
#define OD_LIGHT_SLEEP 1
#else
#define OD_LIGHT_SLEEP 0
#endif

#if OD_LIGHT_SLEEP

// Loop task only.
bool lightSleepPossible(void);          // by its config; whether it may sleep now is lightSleepWait()'s call
bool lightSleepWait(uint32_t maxMs);    // false, without waiting, when the device has to stay awake.
                                        // Ends early for a connection, a button or USB power.
void lightSleepEnd(void);               // back to full speed; before anything that needs its timing or pins
bool lightSleepBluetoothHung(void);

// Any task, and an ISR: end the wait.
void lightSleepWake(void);
void lightSleepWakeFromIsr(void);

// Bluetooth layer: around the controller's start, before its stop, and on every link change.
void lightSleepBtStarting(void);
void lightSleepBtStarted(void);
void lightSleepBtResets(bool on);       // NimBLE is about to reset the controller, or is done with it
void lightSleepBtStopping(void);
void lightSleepLinkChanged(bool up);

#else

static inline bool lightSleepPossible(void) { return false; }
static inline bool lightSleepWait(uint32_t maxMs) { (void)maxMs; return false; }
static inline void lightSleepEnd(void) {}
static inline bool lightSleepBluetoothHung(void) { return false; }
static inline void lightSleepWake(void) {}
static inline void lightSleepBtStarting(void) {}
static inline void lightSleepBtStarted(void) {}
static inline void lightSleepBtResets(bool on) { (void)on; }
static inline void lightSleepBtStopping(void) {}
static inline void lightSleepLinkChanged(bool up) { (void)up; }

#endif
