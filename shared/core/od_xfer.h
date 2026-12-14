/* od_xfer.h -- shared legacy direct/partial transfer command policy. */
#ifndef OD_XFER_H
#define OD_XFER_H

#include "od_caps.h"
#include "od_cmd.h"
#include "od_color.h"
#include "od_span.h"
#if defined(OD_IMGSTORE_GROUPS) && OD_IMGSTORE_GROUPS
#include "od_imgstore.h"
#endif

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

od_cmd_result_t od_xfer_direct_start(const od_cmd_ctx_t *ctx, od_span_t body);
od_cmd_result_t od_xfer_data(const od_cmd_ctx_t *ctx, od_span_t body);
od_cmd_result_t od_xfer_end(const od_cmd_ctx_t *ctx, od_span_t body);
od_cmd_result_t od_xfer_partial_start(const od_cmd_ctx_t *ctx, od_span_t body);

/* Adopt a full-frame transfer whose panel the APP has ALREADY brought up.
 *
 * For CMD_DRIVE_WRITE_START (0x0085), which names a config-declared drive mode: resolving that
 * mode, enforcing its temp_policy and powering the glass are the target's to do, and they must
 * all happen before the byte count is even known (it is passes x frame). So unlike
 * od_xfer_direct_start this does NOT call od_xfer_app_begin_full -- the hardware is adopted,
 * not started -- and it sends no reply, because 0x0085 answers with its own
 * [mode][passes][temp_c] ACK rather than the direct-write one.
 *
 * `inline_data` is the stream tail already present in the START frame, past any
 * uncompressed-size field. DATA (0x0071) and END (0x0072) then continue the transfer unchanged.
 * Returns false having already failed the transfer and powered down, and writes the START NACK
 * error to start_error if supplied. */
#if OD_CAP_DRIVE_WRITE
bool od_xfer_adopt_full(const od_reply_t *owner, const od_color_geometry_t *geometry,
                        uint32_t expected_bytes, bool compressed, od_span_t inline_data,
                        uint8_t *start_error);
#endif

#if OD_CAP_STORE_WRITE
/* Register a full-frame Direct or PIPE transfer whose qualified destination is already open
 * and bound (od_store_write.h). Sends no reply; DATA and END continue unchanged. */
void od_xfer_adopt_store(const od_reply_t *owner, const od_color_geometry_t *geometry, bool pipe,
                         bool compressed);
#endif

#if OD_IMGSTORE_GROUPS
/* Adopt a preflighted raw group. START owns its ACK and resets the transfer if
 * that ACK cannot be queued. Adoption prepares the head and holds store and
 * config ownership until abort or verified completion. */
bool od_xfer_adopt_named(const od_cmd_ctx_t *ctx, const od_imgstore_group_t *desc,
                        bool compressed, uint32_t generation);
bool od_xfer_named_active(void);
/* While a named operation is on the stack, admission must leave its resources alone. */
bool od_xfer_named_busy(void);
#endif

/* End the active transfer, if any, as replaced (aborting its hardware through the app).
 * For a START handler that is about to take the panel itself, as 0x0085 does before
 * od_xfer_adopt_full: refused or not, the old transfer cannot outlive its panel. */
void od_xfer_replace_active(void);

void od_xfer_reset(void);
bool od_xfer_active(void);
bool od_xfer_owns_hardware(void);
bool od_xfer_frames_may_arrive(void);
bool od_xfer_owner(od_reply_t *out);
/* Reports a strict elapsed > limit timeout without clearing state. A true result must be followed
 * immediately by the caller's existing full teardown path. */
bool od_xfer_report_timeout(uint32_t now_ms, uint32_t limit_ms);

/* True once an active transfer has begun consuming DATA frames. Safe to call from a radio
 * callback while the loop task owns the transfer state. */
bool od_xfer_log_quiet(uint16_t opcode);

#ifdef __cplusplus
}
#endif

#endif /* OD_XFER_H */
