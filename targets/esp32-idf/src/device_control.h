#ifndef DEVICE_CONTROL_H
#define DEVICE_CONTROL_H

#include "od_cmd.h"
#include "opendisplay_structs.h"

#include <stdint.h>   // was <Arduino.h>, which this header used for uint8_t alone

#include "light_sleep.h"

// ESP32's BinaryInputs.input_type for resistor-ladder buttons.
#define BINARY_INPUT_TYPE_ADC_LADDER 3

void reboot();
void processButtonEvents();
/** Feedback for a physical press of button_id (0..7). With a 0xB2 action table in the config it
 *  fires OD_TRIG_BUTTON_PRESS and returns; without one it is the LED flash / buzzer chirp of
 *  OD_LED_FLAG_BUTTON_PRESS and OD_BUZZER_FLAG_BUTTON_PRESS, blocking (~60 ms each). Call after
 *  publishing the press. */
void buttonPressFeedback(uint8_t button_id);
/** od_action's LED effect: a single non-blocking flash on LED instance 0. */
void ledActionFlash(uint8_t colour, uint8_t brightness);
/** od_action's LED_STOP effect. */
void ledActionStop(void);
/** Publish the press that woke the device from deep sleep (press, then release if the button
 *  is already up), with feedback. Call once after initButtons() on a button wake. */
void buttonWakeDeliverSyntheticClick(int idx);
void flashLed(uint8_t color, uint8_t brightness);
/** The pin of the fourth LED, or 0xFF for none. 0 is what the presets of the XIAO boards have for
 *  "none". There it is the pin of the BOOT button, and driving it low costs 0.33 mA through the
 *  pull-up. Only four separate LEDs can use GPIO0. */
static inline uint8_t fourthLedPin(const struct LedConfig *led) {
    return led->led_4 == 0 && led->led_type != OD_LED_TYPE_FOUR_SEPARATE ? 0xFF : led->led_4;
}
void processLedFlash();
/** Deep sleep is for a display that lives on its own charge: a battery, or one that a solar cell
 *  fills. */
static inline bool deepSleepPowerMode(uint8_t power_mode) {
    return power_mode == OD_POWER_MODE_BATTERY || power_mode == OD_POWER_MODE_SOLAR;
}
void initButtons();
#if OD_LIGHT_SLEEP
bool buttonsNeedPolling(void);     // ADC buttons
bool powerOffButtonDown(void);     // its hold is timed by polling
void buttonsArmWake(bool arm);     // let every button end light sleep, then back to edges
#endif
od_cmd_result_t handleLedActivate(const od_cmd_ctx_t *ctx, uint8_t* data, uint16_t len);
od_cmd_result_t handleLedStop(const od_cmd_ctx_t *ctx, uint8_t* data, uint16_t len);
void enterDFUMode();
bool claimBlocksDeepSleep();
od_cmd_result_t handleDeepSleepCommand(const od_cmd_ctx_t *ctx, const uint8_t* payload, uint16_t payloadLen);
// Deep-sleep cycle set by an extended 0x0053 without PERSIST. Held in RTC memory (main.cpp):
// survives deep sleep, gone on reset or RTC power-off. 0 = none; the stored
// deep_sleep_time_seconds is then the cycle.
uint32_t deepSleepRtcCycle(void);
void deepSleepSetRtcCycle(uint32_t seconds);
void deepSleepClearRtcCycle(void);
od_cmd_result_t handlePowerOffCommand(const od_cmd_ctx_t *ctx, const uint8_t* payload, uint16_t payloadLen);

#endif
