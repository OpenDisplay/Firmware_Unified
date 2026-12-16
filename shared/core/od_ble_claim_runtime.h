#ifndef OD_BLE_CLAIM_RUNTIME_H
#define OD_BLE_CLAIM_RUNTIME_H

#include "od_dispatch.h"

/* One consumer owns all of these calls. Never re-enter dispatch or pump
 * from a transport callback. */
bool od_bc_runtime_route(const od_reply_t *rp, od_span_t frame, od_frame_outcome_t *outcome);
void od_bc_runtime_pump(void);
bool od_bc_verifying(void);
bool od_bc_finish(bool success);

#endif
