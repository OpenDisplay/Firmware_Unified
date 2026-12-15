/* PRELOAD state and target hooks for the slot commands. */
#ifndef OD_FLASH_APP_H
#define OD_FLASH_APP_H

#include "od_color.h"
#include "od_txq.h"
#if OD_STORE_LEGACY_OWNER
#include "od_store_mark.h"
#endif

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { OD_FLASH_ARM_NONE = -1, OD_FLASH_ARM_INVALID = -2 };

/* Return a slot or one of the arm states above. Taking spends either kind of arm. */
int od_cmd_flash_take_arm(const od_reply_t *owner);
void od_cmd_flash_clear_arm(const od_reply_t *owner);
void od_cmd_flash_invalidate_arms(void);
void od_cmd_flash_drop_closed_ble_arm(uint32_t live_tag);
#if OD_CAP_STORE_WRITE
/* True while the owner holds a valid or invalidated arm, without spending it. */
bool od_cmd_flash_has_arm(const od_reply_t *owner);
#endif
#if OD_STORE_LEGACY_OWNER
/* The legacy write admission for the mark of the medium reached by the operation. */
bool od_cmd_flash_owner_allows(od_legacy_mark_t mark, bool was_protected);
#endif

/* Open and bind the store to the transfer before acknowledging START. */
bool od_xfer_app_begin_store(uint8_t slot, const od_color_geometry_t *geometry, bool was_protected);

/* Bracket command I/O. Cached status needs no wake, and an upload owns its own wake/sleep. */
void od_flash_store_wake(void);
void od_flash_store_sleep(void);

/* Queue a compatible VALID slot so the ACK can leave before the refresh. */
bool od_display_from_slot_arm(uint8_t index);

#ifdef __cplusplus
}
#endif
#endif /* OD_FLASH_APP_H */
