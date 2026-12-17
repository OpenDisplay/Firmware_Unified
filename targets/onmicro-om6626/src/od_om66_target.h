/* Target-internal interfaces between this target's own files. */
#ifndef OD_OM66_TARGET_H
#define OD_OM66_TARGET_H

#include <stdbool.h>
#include <stdint.h>

struct od_config;

/* od_om66_cmd.c: the parsed config and the one config workspace. */
bool od_om66_config_load(void);
const struct od_config *od_om66_config(void);
bool od_om66_config_loaded(void);
void od_om66_config_reload(void);
void od_om66_cmd_reset(void);
uint8_t *od_om66_config_workspace(uint32_t *cap);
bool od_om66_config_assembling(void);

/* od_om66_hal.c */

/* Power, pins and the log UART (USART1 TX on GPIO5, 115200 8N1), then the hardware watchdog. */
void od_om66_hal_boot(void);
void od_om66_feed_watchdog(void);
/* Marks a boot-screen render in progress, in a register that survives a reset but not a
 * power-down; od_om66_render_died() is true on a boot that followed a reset during one. */
void od_om66_render_mark(bool rendering);
bool od_om66_render_died(void);

/* Supply voltage in mV from the internal VBAT channel (the SlideTag has no divider), cached for
 * a minute; 0 when the ADC gave no reading. */
uint16_t od_om66_battery_mv(void);
/* Die temperature in degrees C from the ADC's temperature channel, cached for a minute. */
float od_om66_chip_temperature_c(void);

/* od_om66_button.c */
void od_om66_button_init(void);
void od_om66_button_poll(void);
/* The advert's dynamic area with the button bytes; NULL when no button is configured. */
const uint8_t *od_om66_button_dynamic(void);

/* od_om66_display.c */
void od_om66_display_init(void);
void od_om66_display_request_boot(void);
void od_om66_display_service(void);
/* Nothing for the display to do: no boot screen pending, no transfer, no refresh running. */
bool od_om66_display_idle(void);

#endif /* OD_OM66_TARGET_H */
