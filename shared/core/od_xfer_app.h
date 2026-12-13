/* od_xfer_app.h -- target hardware seam for the shared direct/partial transfer machine.
 *
 * Shared code owns wire parsing, ownership, byte accounting, compression and replies. Targets
 * own panel setup, controller-plane side effects, refresh and transport recovery. Every offered
 * write is non-empty and carries its pre-write logical stream offset; returning fewer bytes than
 * offered refuses the transfer.
 */
#ifndef OD_XFER_APP_H
#define OD_XFER_APP_H

#include "od_caps.h"
#include "od_color.h"
#include "od_span.h"
#include "od_txq.h"
#include "opendisplay_protocol.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 1 on a target whose display path can take a SPLIT_HALVES frame (dual-controller panels whose
 * drive sequence routes each half with CS_SELECT + IMAGE_SLICE). 0 keeps the START refusal and
 * the code exactly as before. */
#ifndef OD_XFER_SPLIT_HALVES
#define OD_XFER_SPLIT_HALVES 0
#endif

typedef struct {
    od_color_geometry_t geometry;
    uint16_t width;
    uint16_t height;
    bool partial_enabled;
    /* The config has a display but no drive packets for it (od_display_needs_migration()).
     * Every upload start refuses with OD_ERR_NEEDS_MIGRATION before the panel is touched. */
    bool needs_migration;
    /* 0x20 transmission_modes has bit 0 or bit 1 set (bit 1 is a deprecated alias of bit 0).
     * Without it a compressed START is refused. */
    bool compression_ok;
#if OD_XFER_SPLIT_HALVES
    /* The target streams SPLIT_HALVES frames (left half, then right half, as od_color lays
     * them out); without it a split layout is refused at START. */
    bool split_halves_ok;
#endif
} od_xfer_panel_info_t;

/* The START NACK data bytes OD_ERR_NEEDS_MIGRATION (0x08) and OD_ERR_PANEL_BUSY (0x09) are in
 * opendisplay_protocol.h section 4h. */

/* Called by od_xfer_app_begin_full / _begin_partial before returning false, to give the START
 * NACK a specific data byte (OD_ERR_PANEL_BUSY). Without a call the NACK is the generic one. */
void od_xfer_app_note_start_error(uint8_t err);

typedef enum {
    OD_XFER_BARRIER_PROCEED = 0,
    OD_XFER_BARRIER_ABORT,
} od_xfer_barrier_t;

/* The target owns panel power policy. In particular, ESP32 distinguishes failures that must
 * force the panel off from replacement/incomplete paths that may release it warm. */
typedef enum {
    OD_XFER_ABORT_REPLACED = 0,
    OD_XFER_ABORT_START_FAILED,
    OD_XFER_ABORT_STREAM_FAILED,
    OD_XFER_ABORT_INCOMPLETE,
    OD_XFER_ABORT_PIPE_INCOMPLETE,
    OD_XFER_ABORT_REPLY_FAILED,
    OD_XFER_ABORT_REFRESH_FAILED,
    OD_XFER_ABORT_RESET,
} od_xfer_abort_reason_t;

void od_xfer_app_prepare_start(void);
bool od_xfer_app_panel_info(od_xfer_panel_info_t *out);
#if OD_CAP_PANEL_CANDIDATES
/* Implemented on ESP32. A partial START needs the bound drive set. */
bool od_xfer_app_panel_info_for_partial(od_xfer_panel_info_t *out);
#else
#define od_xfer_app_panel_info_for_partial od_xfer_app_panel_info
#endif
bool od_xfer_app_begin_full(const od_color_geometry_t *geometry);
#if OD_CAP_PARTIAL
bool od_xfer_app_begin_partial(uint16_t x, uint16_t y, uint16_t width, uint16_t height,
                               uint32_t plane_bytes);
#endif
uint32_t od_xfer_app_write(uint32_t stream_offset, od_span_t data);
od_mut_span_t od_xfer_app_inflate_scratch(void);
void od_xfer_app_abort(od_xfer_abort_reason_t reason);
od_xfer_barrier_t od_xfer_app_before_refresh(const od_reply_t *owner);
void od_xfer_app_barrier_abort(const od_reply_t *owner);
bool od_xfer_app_refresh(uint8_t mode, bool *completed);
/* Called by a target from inside od_xfer_app_refresh() when this END STORED the frame instead of
 * drawing it (an image-store preload). The glass still shows the previous image, so the END then
 * leaves the displayed etag exactly as it was. A target that never calls it is unaffected. */
void od_xfer_note_refresh_stored(void);
#if OD_CAP_DRIVE_WRITE
/* Report the cause of a failed app write during live drive START. */
void od_xfer_note_drive_write_error(uint8_t err);
/* Called from od_xfer_app_refresh() when an attempted completion hit an execution fault.
 * The app can return true (completion attempted) with *completed false. Live drive END then
 * replies with its NACK instead of the refresh timeout notification. */
void od_xfer_note_refresh_fault(void);
#endif
#if OD_CAP_DISPLAYED_ETAG
uint32_t od_xfer_app_displayed_etag(void);
void od_xfer_app_set_displayed_etag(uint32_t etag);
#endif
uint32_t od_xfer_app_now_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* OD_XFER_APP_H */
