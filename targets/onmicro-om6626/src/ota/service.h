#pragma once
#include <stdbool.h>
#include <stdint.h>
bool om_ota_init(void);
bool om_ota_arm(void);
bool om_ota_armed(void);
bool om_ota_active(void);
void om_ota_reset(void);
void om_ota_closed(void); /* the link is gone */
void om_ota_loop(uint8_t conn, uint32_t epoch, uint32_t now);
bool om_ota_write(uint16_t handle, const uint8_t *data, unsigned n);
