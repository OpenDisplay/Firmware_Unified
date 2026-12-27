#ifndef OD_BLE_CLAIM_STORAGE_H
#define OD_BLE_CLAIM_STORAGE_H

#include "od_ble_claim.h"

/* The serialized consumer copies the candidate into the synchronous target
 * writer. No buffer or callback may be retained by that writer. */
void od_bc_store_owner(struct od_bc_controller *c, const uint8_t owner[16]);
void od_bc_storage_pump(struct od_bc_controller *c);

#endif
