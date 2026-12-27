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
uint32_t od_om66_rng(void);
/* Marks a render that a boot can start (the boot screen, a stored slot), in a register that
 * survives a reset but not a power-down; od_om66_render_died() is true on a boot that followed a
 * reset during one, or a watchdog reset. */
void od_om66_render_mark(bool rendering);
bool od_om66_render_died(void);

/* Supply voltage in mV from the internal VBAT channel (the SlideTag has no divider), cached for
 * a minute (250 ms on OTA builds); 0 when the ADC gave no reading. */
uint16_t od_om66_battery_mv(void);
uint16_t od_om66_battery_mv_slow(void);

/* Idle states of the board pins this firmware does not use, and the external flash put to
 * sleep. Once at boot, after od_om66_hal_boot. */
void od_om66_board_idle(void);

/* Die temperature in degrees C from the ADC's temperature channel, cached for a minute. */
float od_om66_chip_temperature_c(void);

/* od_om66_button.c */
void od_om66_button_init(void);
void od_om66_button_poll(void);
/* The config's button pins as a GPIO mask, and whether any of them is down. */
uint32_t od_om66_button_pin_mask(void);
bool od_om66_button_any_pressed(void);

/* od_om66_imgstore.c: the image store in the flash the config's flash record names, mounted for
 * the config's first display (at boot and after every config change), and the action runner. */
void od_om66_imgstore_mount(void);
void od_om66_action_reload(bool boot);
void od_om66_action_service(void);
/* A picture is on the panel: it takes the place of a BOOT that is still held back. */
void od_om66_action_picture_drawn(void);
/* od_om66_display.c: a config change would swap the panel or the store under running work. */
bool od_om66_display_config_busy(void);

/* od_om66_sleep.c: idle power. init after the buttons and the BLE stack; service at the end of
 * each superloop pass. */
void od_om66_sleep_init(void);
/* Makes the config's buttons the pins that wake the chip; call again when they change. */
void od_om66_sleep_wake_pins(void);
void od_om66_sleep_service(uint32_t now_ms);
/* A wait of `ms` inside a panel pass, slept through where the state allows. */
void od_om66_sleep_wait_ms(uint32_t ms);
/* The advert's dynamic area with the button bytes; NULL when no button is configured. */
const uint8_t *od_om66_button_dynamic(void);

/* od_om66_buzzer.c */
void od_om66_buzzer_init(void);
/* CMD_BUZZER's body: 0 accepted, else the error byte of the NACK. */
int od_om66_buzzer_activate(const uint8_t *payload, uint16_t payload_len);
/* Advance the melody; cheap when idle. From the loop and the panel bus's waits. */
void od_om66_buzzer_service(void);
bool od_om66_buzzer_running(void);

/* od_om66_led.c */
void od_om66_led_init(void);
/* CMD_LED_ACTIVATE and CMD_LED_STOP: 0 accepted, else the error byte of the NACK. */
int od_om66_led_activate(uint8_t instance, const uint8_t *pattern, uint16_t len);
int od_om66_led_stop(uint8_t instance, bool instance_given);
/* Advance the pattern; cheap when idle. From the loop and the panel bus's waits. */
void od_om66_led_service(void);

/* od_om66_display.c */
/* Drive a config pin as a push-pull output; a pin the board may not drive is ignored. */
void od_om66_pin_output(uint8_t pin, bool high);
/* Set the level of a pin that is an output already. */
void od_om66_pin_level(uint8_t pin, bool high);
void od_om66_display_init(void);
void od_om66_display_request_boot(void);
void od_om66_display_service(void);
/* Nothing for the display to do: no boot screen pending, no transfer, no refresh running. */
bool od_om66_display_idle(void);

#endif /* OD_OM66_TARGET_H */
