/* CMD_DRIVE_WRITE_START (0x0085): a temp_policy SUBSTITUTE that a compressed START cannot take.
 *
 * A compressed START declares uncompressed_size up front and its first zlib bytes ride in the
 * same frame, both rendered for the mode the host asked for. When SUBSTITUTE swaps in mode 0 and
 * mode 0's stream is a different size (fewer passes, or another scheme), the transfer cannot
 * proceed: an ACK would promise a mode-0 transfer while the stream already sent is the other
 * mode's. So the START is refused OD_ERR_DRIVE_TEMP_RANGE with the NACK's mode byte naming the
 * mode the device would have run, before any panel I/O. A host tells this from a plain
 * out-of-window refusal by the mode byte: it differs from the requested mode only here.
 *
 * A declared size that matches neither mode is the host's mistake and stays BAD_SIZE; one that
 * matches the substituted mode (same size, or a host that already re-rendered) is accepted.
 * Both 0x0085 handlers run this (shared/core/od_cmd_drive.c, targets/efr32bg22-slc).
 */
#ifndef OD_DRIVE_SUBST_H
#define OD_DRIVE_SUBST_H

#include "od_caps.h"
#include "od_span.h"

#include <stdbool.h>
#include <stdint.h>

#if OD_CAP_DRIVE_WRITE

/* `size_tail` starts at the START's uncompressed_size (after old_etag and the rectangle).
 * `asked_total` / `run_total`: passes * frame (+ any inline prefix) of the requested mode and of
 * the mode selected to run. True when the START must be refused as a substitution. */
static inline bool od_drive_subst_refused(bool compressed, od_span_t size_tail,
                                          uint32_t asked_total, uint32_t run_total)
{
    uint32_t declared;

    if (!compressed || asked_total == run_total || size_tail.p == NULL || size_tail.n < 4u) {
        return false;
    }
    declared = (uint32_t)size_tail.p[0] | ((uint32_t)size_tail.p[1] << 8)
             | ((uint32_t)size_tail.p[2] << 16) | ((uint32_t)size_tail.p[3] << 24);
    return declared == asked_total;
}

#endif /* OD_CAP_DRIVE_WRITE */
#endif /* OD_DRIVE_SUBST_H */
