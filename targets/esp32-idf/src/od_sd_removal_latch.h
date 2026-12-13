#ifndef OD_SD_REMOVAL_LATCH_H
#define OD_SD_REMOVAL_LATCH_H

#include <cstdint>

#ifndef OD_SD_TRANSACTION_GUARD
#define OD_SD_TRANSACTION_GUARD 0
#endif

#if OD_SD_TRANSACTION_GUARD
struct FlashConfig;

/* Board qualification includes measured socket timing and interrupt latency. */
bool od_sd_guard_socket_qualified(const FlashConfig &socket);

/* The caller validates configured pin uses before arming. The latch claims
 * the detect input and IRQ together, before changing the pad. Main task only. */
bool od_sd_guard_latch_pin_available(const FlashConfig &socket);
bool od_sd_guard_latch_arm(const FlashConfig &socket, uint32_t &generation);
bool od_sd_guard_latch_current(uint32_t generation);

/* Disable and drain after last disk access. Failure retains detect ownership
 * and revokes continuity. Retry before reusing the pin or entering sleep. */
bool od_sd_guard_latch_disarm();
#endif

#endif
