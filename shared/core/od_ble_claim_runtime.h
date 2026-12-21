#ifndef OD_BLE_CLAIM_RUNTIME_H
#define OD_BLE_CLAIM_RUNTIME_H

#include "od_dispatch.h"

/* Serialized with SEC2 dispatch, transport handoff and the storage pump. */
bool od_bc_runtime_route(const od_reply_t *rp, od_span_t frame, od_frame_outcome_t *outcome);
void od_bc_runtime_pump(void);
/* While the claim only waits for the peer's SUBMIT, the ms until its deadline: frames and link
 * changes arrive as events, so a superloop may sleep this long. 0 while it has work to do now
 * (drawing, calculating, sending, installing, cleanup) or no claim is running. */
uint32_t od_bc_runtime_wait_ms(void);
void od_bc_status(const od_reply_t *rp, uint8_t status[19]);
bool od_bc_restoring(void);
uint8_t od_bc_frag_max(void);
const uint8_t *od_bc_candidate(void);
bool od_bc_uid_matches(const uint8_t uid[8]);
bool od_bc_accept(void);
void od_bc_auth_reply(uint8_t sub, const uint8_t *reply, unsigned len, uint8_t error);

#endif
