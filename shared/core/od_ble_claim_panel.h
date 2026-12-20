#ifndef OD_BLE_CLAIM_PANEL_H
#define OD_BLE_CLAIM_PANEL_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum od_bc_panel_job { OD_BC_IDLE, OD_BC_CLEAR, OD_BC_CODE, OD_BC_RESTORE, OD_BC_RESTORE_RETRY };

/* Single pump owner. A rejected start leaves no work. Deadline is absolute
 * claim uptime. Poll performs bounded work and reports physical completion.
 * With OD_CLAIM_ONE_SHOT that work is the whole draw and blocks for the refresh.
 * Drain also initiates cancellation if requested and must confirm release
 * of all buffers, bus activity and callbacks before the next job. */
bool od_claim_app_panel_start(uint64_t generation, enum od_bc_panel_job job, uint32_t code,
                              uint64_t deadline);
bool od_claim_app_panel_poll(uint64_t generation, enum od_bc_panel_job job,
                             bool *ok, uint64_t *completed);
bool od_claim_app_panel_drain(uint64_t generation, enum od_bc_panel_job job, bool cancel);

#ifdef __cplusplus
}
#endif
#endif
