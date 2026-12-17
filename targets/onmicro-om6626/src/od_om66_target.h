/* Target-internal interfaces between this target's own files. */
#ifndef OD_OM66_TARGET_H
#define OD_OM66_TARGET_H

#include <stdint.h>

/* od_om66_hal.c */

/* Power, pins and the log UART (USART1 TX on GPIO5, 115200 8N1), then the hardware watchdog. */
void od_om66_hal_boot(void);
void od_om66_feed_watchdog(void);

#endif /* OD_OM66_TARGET_H */
