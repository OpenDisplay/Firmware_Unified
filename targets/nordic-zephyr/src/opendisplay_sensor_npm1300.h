#ifndef OPENDISPLAY_SENSOR_NPM1300_H
#define OPENDISPLAY_SENSOR_NPM1300_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void opendisplay_sensor_npm1300_init(void);

/* From the main loop on every pass, never from an interrupt: watches the battery and its charger every
 * 30 s and has the advertisement rebuilt when charging begins or ends. */
void opendisplay_sensor_npm1300_poll(void);

/* Before the settings are replaced or erased, which alone know the way to the chip, and before a
 * restart that a host asks for, which can bring another firmware: switches the charger off and empties
 * the advertised byte. If the chip does not obey, every later check tries again over the same pins, also
 * after a restart. The next poll measures and decides again. */
void opendisplay_sensor_npm1300_release(void);

/* True when config has OD_SENSOR_TYPE_NPM1300. */
bool opendisplay_sensor_npm1300_is_configured(void);

/* Last polled battery voltage in volts, or -1 if unknown. */
float opendisplay_sensor_npm1300_voltage_volts(void);

/* Enter nPM1300 hibernate/ship-style low power (best-effort). */
void opendisplay_sensor_npm1300_enter_hibernate(void);

#ifdef __cplusplus
}
#endif

#endif
