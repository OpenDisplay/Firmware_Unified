#pragma once

#include "light_sleep.h"

// Is there USB power? For boards that have no pin on the USB voltage. The chip's own USB port
// (GPIO19/20) is only watched where light sleep is possible: the console leaves the bus for it while
// nothing is plugged in. Behind a USB-UART chip the battery charger tells.
#if OD_LIGHT_SLEEP

// Loop task only.
void usbPowerPoll(void);
#if CONFIG_ESP_CONSOLE_USB_CDC
static inline bool usbPowerKnown(void) { return false; }   // not for sure: some chargers leave the data lines open
#else
bool usbPowerKnown(void);         // whether this board can tell
#endif
bool usbPowerPresent(void);
void usbPowerArmWake(bool arm);   // let a plug end light sleep

#else

static inline void usbPowerPoll(void) {}
static inline bool usbPowerPresent(void) { return false; }
static inline void usbPowerArmWake(bool arm) { (void)arm; }

#endif
