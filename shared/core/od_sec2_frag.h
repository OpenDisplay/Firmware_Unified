/* Variable request fragments and deterministic replies. Callers own the link, message
 * length and buffer. No state survives the owning exchange. */
#ifndef OD_SEC2_FRAG_H
#define OD_SEC2_FRAG_H

#include "od_sec2_app.h"
#include "od_span.h"
#include "opendisplay_protocol.h"
#include <string.h>

static inline bool od_sec2_fragment_link(struct od_sec2_link link, unsigned limit)
{
    return limit >= OD_SEC2_FRAG_MAX_MIN && limit <= OD_SEC2_FRAG_MAX_MAX &&
           link.mtu >= limit + 3 && link.write >= limit && link.notify >= limit;
}

static inline bool od_sec2_claim_link(struct od_sec2_link link, uint8_t frag_max)
{
    if (frag_max) return od_sec2_fragment_link(link, frag_max);
    return link.mtu >= OD_BLE_CLAIM_MTU_MIN && link.write >= OD_BLE_CLAIM_WRITE_MIN &&
           link.notify >= OD_BLE_CLAIM_NOTIFY_MIN;
}

/* The request index counts writes, independently of bytes received.
 * next == 0 means idle, including immediately after LAST. */
struct od_sec2_rx {
    uint32_t last_ms, tick_ms;
    uint8_t next, used, sub;
};

/* A blocked loop cannot process incoming writes. Exclude its stall from
 * the fragment gap, without changing the claim or installation deadline. */
static inline void od_sec2_rx_tick(struct od_sec2_rx *rx, uint32_t now, uint32_t stall_ms)
{
    if (!rx->next) return;
    const uint32_t gap = now - rx->tick_ms;
    rx->tick_ms = now;
    if (gap > stall_ms) rx->last_ms += gap;
    if (now - rx->last_ms > OD_SEC2_FRAGMENT_GAP_MS) rx->next = 0;
}

/* Input begins at the marker. All requests have a fixed body length
 * except START, whose optional last byte selects the reply ceiling. */
static inline bool od_sec2_append(struct od_sec2_rx *rx, uint8_t sub, od_span_t part,
                                  uint8_t *body, unsigned min, unsigned max,
                                  unsigned limit, uint32_t now)
{
    const unsigned used = rx->next ? rx->used : 0;
    const size_t n = part.n ? part.n - 1 : 0;
    const bool last = part.n && (part.p[0] & OD_SEC2_WHOLE_VALUE);
    if (!part.n || limit < 4 || n > limit - 4u || (part.p[0] & 0x7f) != rx->next ||
        (rx->next && sub != rx->sub)) goto malformed;
    if ((!last && (!n || rx->next == 127)) || used + n > max ||
        (last && used + n < min)) goto malformed;
    if (n) memcpy(body + used, part.p + 1, n);
    rx->used = used + n;
    rx->sub = sub;
    rx->next = last ? 0 : rx->next + 1;
    rx->tick_ms = rx->last_ms = now;
    return true;
malformed:
    rx->next = 0;
    return false;
}

/* Bytes are consumed only after the transport accepts this fragment. */
static inline uint8_t od_sec2_fragment(uint8_t *out, uint8_t cmd, uint8_t sub,
                                      const uint8_t *body, unsigned size, uint8_t offset,
                                      uint8_t frag_max)
{
    const unsigned chunk = frag_max - 4u;
    unsigned n = size - offset;
    out[0] = RESP_ACK;
    out[1] = cmd;
    out[2] = sub;
    out[3] = offset / chunk;
    if (n <= chunk) out[3] |= OD_SEC2_WHOLE_VALUE;
    else n = chunk;
    if (out + 4 != body + offset) memcpy(out + 4, body + offset, n);
    return 4 + n;
}
#endif
