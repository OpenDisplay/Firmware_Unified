#ifndef OD_BG22_SECRET_H
#define OD_BG22_SECRET_H

#include <stdint.h>

/* Service an unresolved NVM3 reopen. Return the next retry delay in ms
 * or UINT32_MAX when the shared instance needs no recovery. */
uint32_t od_bg22_secret_poll(uint32_t now_ms);

#endif
