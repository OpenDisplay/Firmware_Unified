#ifndef OD_BLE_CLAIM_EPD_H
#define OD_BLE_CLAIM_EPD_H

#include "od_ble_claim_panel.h"
#include "od_epd.h"

/* The target binds the reserved descriptor, bus and renderer, with mode
 * selected. NULL means nothing started. Emit one bounded chunk per call,
 * ending on a bus-safe boundary. The renderer owns the plane layout. */
od_epd_t *od_claim_epd_prepare(enum od_bc_panel_job job, uint32_t code);
enum od_claim_chunk { OD_CLAIM_MORE, OD_CLAIM_NEXT_PLANE, OD_CLAIM_END_PASS, OD_CLAIM_IO_ERROR };
enum od_claim_chunk od_claim_epd_emit(od_epd_t *epd, uint8_t pass);

/* Poll for physical completion and retirement, including isolation on abort.
 * Only return true once no DMA, callback or waveform can outlive this job.
 * On normal completion supply the actual physical timestamp and outcome. */
bool od_claim_epd_retired(bool aborting, bool *ok, uint64_t *completed);

#endif
