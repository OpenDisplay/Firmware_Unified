/* PRELOAD state and target hooks for the slot commands. */
#ifndef OD_FLASH_APP_H
#define OD_FLASH_APP_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Consume the arm when a host upload is directed to a slot. */
bool od_cmd_flash_take_arm(uint8_t *slot_out);
void od_cmd_flash_clear_arm(void);

/* Bracket command I/O. Cached status needs no wake, and an upload owns its own wake/sleep. */
void od_flash_store_wake(void);
void od_flash_store_sleep(void);

/* Queue a compatible VALID slot so the ACK can leave before the refresh. */
bool od_display_from_slot_arm(uint8_t index);

#ifdef __cplusplus
}
#endif
#endif /* OD_FLASH_APP_H */
