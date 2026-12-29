#ifndef OD_BLE_CLAIM_EPD_H
#define OD_BLE_CLAIM_EPD_H

#include "od_ble_claim_panel.h"
#include "od_epd.h"
#include "od_boot_screen.h"
#include "od_ble_claim.h"

#ifdef __cplusplus
extern "C" {
#endif

#if OD_CLAIM_NATIVE_PANEL
bool od_claim_epd_start(uint64_t generation, enum od_bc_panel_job job, uint32_t code,
                        uint64_t deadline);
bool od_claim_epd_poll(uint64_t generation, enum od_bc_panel_job job, bool *ok, uint64_t *at);
bool od_claim_epd_drain(uint64_t generation, enum od_bc_panel_job job, bool cancel);
#endif

/* Called on the service loop while admission owns the configuration. */
void od_claim_app_panel_snapshot(struct od_bc_snapshot *snapshot);
const struct od_config *od_claim_app_screen(struct od_boot_bufs *bufs, bool *busy, bool *native);
od_epd_t *od_claim_app_select(const struct DisplayConfig *display);
bool od_claim_app_power_up(const struct DisplayConfig *display);
void od_claim_app_power_down(void);
void od_claim_app_screen_lock(bool acquire);

struct od_claim_epd_guard {
    uint64_t drain_until;
    uint32_t drain_ms;
};

bool od_claim_epd_check(od_epd_t *epd, const struct DisplayConfig *d, uint8_t parts,
                        unsigned settle_ms, uint32_t *drain_ms);
bool od_claim_epd_isolated(od_epd_t *e, struct od_claim_epd_guard *guard, bool aborting,
                           uint64_t deadline, bool *ok, uint64_t *completed);

#if OD_CLAIM_TARGET_PANEL
/* Poll rail settling before the executor takes over the bus. */
int od_claim_app_power_poll(void);
/* Render into the reserved screen workspace. Return the packed pitch or zero.
 * Gray4 appends its converted plane after that pitch. */
unsigned od_claim_app_row(const struct DisplayConfig *d, enum od_bc_panel_job job,
                          uint32_t code, uint16_t y, uint8_t plane, const uint8_t codes[4]);
#endif

/* The target binds the reserved descriptor, bus and renderer, with mode
 * selected. NULL means nothing started. Emit one bounded chunk per call,
 * ending on a bus-safe boundary: a row, or from OD_BC_RESTORE on a plane, since
 * the boot renderer draws a frame in one go (Telink, 3.5 inch: 0.6 s). The
 * renderer owns the plane layout. */
od_epd_t *od_claim_epd_prepare(enum od_bc_panel_job job, uint32_t code);
enum od_claim_chunk { OD_CLAIM_MORE, OD_CLAIM_NEXT_PLANE, OD_CLAIM_END_PASS, OD_CLAIM_IO_ERROR };
enum od_claim_chunk od_claim_epd_emit(od_epd_t *epd, uint8_t pass);

/* Poll for physical completion and retirement, including isolation on abort.
 * Only return true once no DMA, callback or waveform can outlive this job.
 * On normal completion supply the actual physical timestamp and outcome. */
bool od_claim_epd_retired(bool aborting, uint64_t deadline, bool *ok, uint64_t *completed);

#ifdef __cplusplus
}
#endif
#endif
