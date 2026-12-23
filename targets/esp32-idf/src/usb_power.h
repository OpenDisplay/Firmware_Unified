#pragma once

#include "light_sleep.h"

// Is there power on the chip's own USB port (GPIO19/20)? For boards that have no pin on the USB
// voltage. Only watched where light sleep is possible: the console leaves the bus for it while
// nothing is plugged in.
#if OD_LIGHT_SLEEP && CONFIG_ESP_CONSOLE_USB_CDC

// Loop task only.
void usbPowerPoll(void);
bool usbPowerPresent(void);
void usbPowerArmWake(bool arm);   // let a plug end light sleep

#else

static inline void usbPowerPoll(void) {}
static inline bool usbPowerPresent(void) { return false; }
static inline void usbPowerArmWake(bool arm) { (void)arm; }

#endif
