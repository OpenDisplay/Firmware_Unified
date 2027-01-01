/* Target seam for the shared CMD_DRIVE_WRITE_START handler (shared/core/od_cmd_drive.c).
 *
 * The handler owns the wire: argument checks, mode selection, temp_policy, geometry and the
 * reply. The target owns the panel's rail, bus and pins, and the transfer state the shared
 * od_xfer layer writes into through od_xfer_app_write(). BG22 keeps its own handler.
 */
#ifndef OD_DRIVE_APP_H
#define OD_DRIVE_APP_H

#include "od_color.h"
#include "od_drive_rect.h"
#include "od_epd_cfg.h"
#include "od_span.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct DisplayConfig;

/* Temperature the handler reports, and skips policy on, when there is no reading. */
#define OD_DRIVE_TEMP_UNKNOWN ((int8_t)0x7F)

/* The display a drive transfer targets; NULL when none is configured. */
const struct DisplayConfig *od_drive_app_display(void);
/* The wire half of od_epd_cfg for that display. Must outlive the session. */
const od_epd_cfg_bus_t *od_drive_app_bus(void);
/* True while something the loop thread cannot abort (the Nordic boot render) is driving the
 * panel from another thread. START then answers PANEL_BUSY before touching the panel, the
 * active transfer or the od_epd_cfg descriptor. */
bool od_drive_app_panel_busy(void);
/* Ends any transfer or raw session holding the panel. */
void od_drive_app_abort(void);
/* Rail up, bus acquired, D/C CS RST BUSY claimed (BUSY pulled toward
 * od_epd_cfg_busy_idle_level()). False leaves the panel down. */
bool od_drive_app_panel_up(const struct DisplayConfig *d);
void od_drive_app_panel_down(void);
/* Takes over transfer state for a drive stream; pass 0 is already open. Returns false if the
 * size check in od_epd_cfg_stream_init() refuses it. */
bool od_drive_app_adopt(const od_color_geometry_t *frame, uint8_t passes, bool compressed,
                        od_span_t tail);
/* Glass temperature estimate in whole degrees C, or OD_DRIVE_TEMP_UNKNOWN. */
int8_t od_drive_app_temp_c(void);

/* Built-in controller drivers (0xB3). Where a target sets OD_DRIVE_NATIVE=1 and display 0 is on
 * one, a drive mode does not carry a sequence: its 0xAE has seq_len 0, passes 1, and lut_slot[0]
 * names a waveform the controller holds (IT8951: 0 INIT, 1 DU, 2 GC16, 3 GL16, 4 GLR16, 5 GLD16,
 * 6 A2, 7 DU4). The mode's color_scheme (or the display's, for 0xFF) sets the frame's depth, so
 * one config serves 1-bit and 16-gray modes. lut_slot[1], when not OD_DRIVE_NATIVE_NONE, is a
 * waveform drawn from the same frame before lut_slot[0] (INIT before GC16: the glass cleared, then
 * the frame drawn), so lut_slot[0] is always the one that leaves the frame on the glass.
 *
 * Which modes draw against the controller's record of the glass is the config's to say: the mode's
 * 0xAE tail flag FAST (od_drive_rect.h). Such a mode cannot run once that record is lost (a power
 * cut). The host is asked for the prior through the displayed etag: a START whose
 * old_etag matches is then refused ETAG_MISMATCH with the displayed etag kept, and the host sends
 * the frame the glass shows in the load-state mode (lut_slot[0] = OD_DRIVE_NATIVE_LOAD_STATE),
 * claiming the same old_etag and naming it again as END new_etag, and retries. A host that sent a
 * stale prior is refused again on the load-state write, so a wrong record is never loaded. A
 * START that claims nothing is drawn with a full refresh instead.
 *
 * Every built-in controller behind this seam draws a RECT_LIST (od_drive_rect.h). */
/* OD_DRIVE_NATIVE_LOAD_STATE / OD_DRIVE_NATIVE_NONE: opendisplay_structs.h 2.9 (via od_drive_rect.h). */
#ifndef OD_DRIVE_NATIVE
#define OD_DRIVE_NATIVE 0
#endif
#if OD_DRIVE_NATIVE
/* Display 0 is on a built-in controller driver. */
bool od_drive_app_native(void);
/* Whether the controller can draw a frame of this scheme with this waveform (or, for
 * OD_DRIVE_NATIVE_LOAD_STATE, take it as its record of the glass). */
bool od_drive_app_native_accepts(uint8_t color_scheme, uint8_t waveform);
/* Whether `waveform` can be drawn now. If the mode needs the controller's record of the glass
 * (`needs_record`) and that is lost: false when the host claimed a prior (it is asked for it) or
 * substitution is not allowed (a rectangle), otherwise true with *waveform replaced by the
 * controller's full refresh. */
bool od_drive_app_native_ready(uint8_t *waveform, bool needs_record, bool prior_claimed,
                               bool may_substitute);
/* Panel up and the transfer state taken over for one frame of `frame`, drawn at END with `clear`
 * (unless it is OD_DRIVE_NATIVE_NONE) and then `waveform`: the whole panel, or `rect` (NULL =
 * whole panel), whose frame `frame` describes. With `list` (RECT_LIST, NULL for none), `rect` is
 * the list's bounding box, the stream is each listed rectangle's frame in table order
 * (frame->total_bytes their sum), and each listed rectangle is drawn alone. False leaves the
 * panel down. */
bool od_drive_app_native_adopt(const od_color_geometry_t *frame, uint8_t color_scheme,
                               uint8_t clear, uint8_t waveform, const od_drive_rect_t *rect,
                               const od_drive_rect_list_t *list);
#endif

#ifdef __cplusplus
}
#endif

#endif /* OD_DRIVE_APP_H */
