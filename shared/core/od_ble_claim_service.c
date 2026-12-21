#include "od_ble_claim_service.h"
#include "od_ble_claim_storage.h"
#include "od_claim_app.h"
#include "od_ble_claim_epd.h"
#include "od_config_store.h"
#include "od_config_asm.h"
#include "od_xfer.h"
#include "od_reply.h"
#include "od_sec2_app.h"
#include "od_sec2.h"
#include "od_sec2_frag.h"
#include "opendisplay_protocol.h"

#include <stddef.h>
#include <string.h>

#if OD_CAP_BLE_CLAIM_V2
_Static_assert(OD_BLE_CLAIM_HEADER_LEN == 4 && OD_BLE_CLAIM_READY_LEN == 93 &&
               OD_BLE_CLAIM_SUBMIT_LEN == 97 && OD_BLE_CLAIM_PROOF_LEN == 32 &&
               OD_BLE_CLAIM_START_LEN == 12 && OD_BLE_CLAIM_MISMATCH_RETRY_LEN == 68 &&
               OD_BLE_CLAIM_MISMATCH_FINAL_LEN == 3, "R13 values");
_Static_assert(OD_BC_WAIT == OD_BLE_CLAIM_REASON_RATE_LIMITED, "eligibility");

static void little(uint8_t *out, uint32_t n, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i) out[i] = (uint8_t)(n >> (8 * i));
}

static bool live(struct od_bc_link link)
{
    return link.instance && od_claim_app_link_id(true) == link.instance &&
           od_hal_radio_tag_is_live(OD_ORIGIN_BLE, link.handle);
}

struct aligned_slot { char byte; struct od_claim_scratch w; };

static struct od_claim_scratch *workspace(void)
{
    uint32_t cap = 0;
    if (od_claim_app_workspace_busy()) return NULL;
    uint8_t *p = od_claim_app_workspace(&cap);
    /* On BG22 and Telink the record begins with the assembler metadata. */
    size_t header = offsetof(struct od_config_asm, buffer);
    if (!p || cap < header) return NULL;
    p += header;
    cap -= header;
    size_t align = offsetof(struct aligned_slot, w);
    size_t skip = (align - (uintptr_t)p % align) % align;
    if (cap < skip + sizeof(struct od_claim_scratch)) return NULL;
    return (struct od_claim_scratch *)(void *)(p + skip);
}

struct od_bc_decision od_bc_admission(struct od_bc_service *s, struct od_bc_snapshot snapshot,
                                     uint32_t instance, bool start)
{
    struct od_bc_controller *c = &s->controller;
    if (!c->active && !snapshot.claimed && !snapshot.locked && !snapshot.recovering) {
        od_mut_span_t body = od_dispatch_claim_buffer();
        /* Advisory status can share the queue. Only START needs it drained. */
        snapshot.busy |= (start && (!instance || od_txq_depth())) ||
            (instance && instance == s->used_instance) ||
            od_claim_app_teardown_pending() || od_xfer_active() ||
            !body.p || body.n < 128 || !workspace();
        if (!snapshot.busy) od_claim_app_panel_snapshot(&snapshot);
    }
    return od_bc_eligibility(c, snapshot, od_claim_app_now_ms());
}

static void od_bc_end(struct od_bc_service *s, bool close)
{
    struct od_bc_controller *c = &s->controller;
    struct od_bc_challenge *q = &c->challenge;
    if (!c->active || q->phase == OD_BC_CLEANUP) return;
    q->phase = OD_BC_CLEANUP;
    s->length = 0;
    s->rx.next = s->tx_offset = 0;
    s->calculating = false;
    od_claim_crypto_abort(&s->crypto);
    if (!q->accepted) od_bc_resolve(&c->budget, false, od_claim_app_now_ms());
    if (!q->handed) od_sec2_disconnect();
    if (close && live(c->owner)) od_sec2_app_close(c->owner.handle);
}

bool od_bc_guard(struct od_bc_service *s)
{
    struct od_bc_controller *c = &s->controller;
    if (!c->active || c->challenge.phase == OD_BC_CLEANUP) return false;
    if (!live(c->owner) || !od_claim_app_reserved(c) || od_claim_app_teardown_pending() ||
        od_config_store_generation() != c->config_id ||
        !od_sec2_claim_link(od_sec2_app_link(c->owner.handle), c->challenge.frag_max) ||
        od_claim_app_now_ms() - c->challenge.admitted >= OD_BLE_CLAIM_DEADLINE_MS) {
        od_bc_end(s, true);
        return false;
    }
    return true;
}

static void reply(struct od_bc_service *s, uint8_t kind, unsigned length, bool terminal)
{
    s->body[0] = RESP_ACK;
    s->body[1] = CMD_BLE_CLAIM_V2;
    s->body[2] = kind;
    s->body[3] = 0x80;
    s->length = 4 + length;
    s->terminal = terminal;
}

static void error(struct od_bc_service *s, uint8_t sub, uint8_t reason)
{
    reply(s, OD_BLE_CLAIM_KIND_ERROR, 2, true);
    s->body[4] = sub;
    s->body[5] = reason;
    od_claim_crypto_abort(&s->crypto);
    od_sec2_disconnect();
}

static void transmit(struct od_bc_service *s)
{
    struct od_bc_controller *c = &s->controller;
    struct od_bc_challenge *q = &c->challenge;
    uint8_t *p = s->body;
    const uint8_t sub = p[2];
    if (!od_bc_guard(s)) return;
    uint32_t sample = s->crypto.remaining_ms;
    if (sub == OD_BLE_CLAIM_KIND_READY && !s->tx_offset) {
        uint64_t age = od_claim_app_now_ms() - q->admitted;
        if (age >= OD_BLE_CLAIM_DEADLINE_MS) {
            od_bc_end(s, true);
            return;
        }
        sample = OD_BLE_CLAIM_DEADLINE_MS - (uint32_t)age;
        little(p + 28, sample, 4);
    }
    /* After release, reuse the last four consumed bytes for the next
     * header. The unsent payload stays in place during retries. */
    uint8_t *frame = p + s->tx_offset;
    unsigned len = s->length;
    const bool split = q->frag_max && len > q->frag_max;
    if (split)
        len = od_sec2_fragment(frame, p[1], sub, p + 4, len - 4, s->tx_offset, q->frag_max);
    od_radio_result_t result = od_hal_radio_send(OD_ORIGIN_BLE, c->owner.handle, frame, len);
    s->borrowed = !od_claim_app_released(c->owner.handle);
    if (result == OD_RADIO_RETRY) return;
    if (result == OD_RADIO_SENT && split && !(frame[3] & OD_SEC2_WHOLE_VALUE)) {
        if (sub == OD_BLE_CLAIM_KIND_READY) s->crypto.remaining_ms = sample;
        s->tx_offset += len - 4;
        return;
    }
    s->tx_offset = 0;
    s->length = 0;
    if (result != OD_RADIO_SENT) {
        od_bc_end(s, true);
    } else if (s->terminal) {
        od_bc_end(s, false);
    } else if (sub == OD_BLE_CLAIM_KIND_READY) {
        s->crypto.remaining_ms = sample;
        q->phase = OD_BC_ENTRY;
    } else if (sub >= OD_BLE_CLAIM_KIND_PROOF_1 && sub <= OD_BLE_CLAIM_KIND_PROOF_3) {
        q->phase = OD_BC_INSTALLING;
    } else if (p[0] == RESP_ACK && sub == OD_SEC2_AUTH_HELLO) {
        od_sec2_install_hello_sent();
    } else if (p[0] == RESP_ACK && sub == OD_SEC2_AUTH_FINISH) {
        od_sec2_install_open();
        q->handed = true;
        od_bc_end(s, false);
    }
}

static void draw(struct od_bc_service *s, enum od_bc_panel_job job)
{
    struct od_bc_controller *c = &s->controller;
    uint32_t code = 0;
    if (job == OD_BC_CODE)
        for (unsigned i = 0; i < 6; ++i) code = code * 10 + s->crypto.digits[i] - '0';
    uint64_t deadline = job == OD_BC_RESTORE ? od_claim_app_now_ms() + 60000 :
                        c->challenge.admitted + OD_BLE_CLAIM_DEADLINE_MS;
    if (od_claim_app_panel_start(c->generation, job, code, deadline)) s->panel = job;
    else if (job != OD_BC_RESTORE) error(s, OD_BLE_CLAIM_KIND_START, OD_BLE_CLAIM_ERROR_DRAW);
}

/* Poll may report completion only once. Preserve it while drain is busy. */
static bool retired(struct od_bc_service *s)
{
    uint64_t generation = s->controller.generation;
    if (!s->panel_done)
        s->panel_done = od_claim_app_panel_poll(generation, s->panel, &s->panel_ok, &s->completed);
    if (!s->panel_done || !od_claim_app_panel_drain(generation, s->panel, false)) return false;
    s->panel_done = false;
    return true;
}

static void cleanup(struct od_bc_service *s)
{
    struct od_bc_controller *c = &s->controller;
    if (s->panel && s->panel != OD_BC_RESTORE) {
        if (!od_claim_app_panel_drain(c->generation, s->panel, true)) return;
        s->panel = OD_BC_IDLE;
        s->panel_done = false;
    }
    if (!s->panel) {
        draw(s, OD_BC_RESTORE);
        if (s->panel) return;
    } else {
        if (!retired(s)) return;
        s->panel = OD_BC_IDLE;
    }
    if (c->challenge.handed && live(c->owner))
        od_claim_app_rebase(c->owner.instance, od_claim_app_now_ms());
    for (unsigned i = 0; i < 128; ++i) ((volatile uint8_t *)s->body)[i] = 0;
    s->body = NULL;
    od_config_store_claim_hold(false);
    od_claim_app_reserve(NULL);
    (void)od_claim_app_update_hold(false);
    c->active = false;
}

static void drawing(struct od_bc_service *s)
{
    struct od_bc_controller *c = &s->controller;
    if (!s->panel) {
        draw(s, OD_BC_CODE);
        return;
    }
    if (!retired(s)) return;
    s->panel = OD_BC_IDLE;
    if (!od_bc_guard(s)) return;
    if (!s->panel_ok || s->completed < c->challenge.admitted || s->completed > od_claim_app_now_ms()) {
        error(s, OD_BLE_CLAIM_KIND_START, OD_BLE_CLAIM_ERROR_DRAW);
    } else {
        struct od_claim_scratch *w = workspace();
        if (w) memset(w, 0, sizeof *w);
        if (!od_claim_crypto_prepare(&s->crypto, w)) {
            error(s, OD_BLE_CLAIM_KIND_START, OD_BLE_CLAIM_ERROR_CRYPTO);
            return;
        }
        reply(s, OD_BLE_CLAIM_KIND_READY, 93, false);
        memcpy(s->body + 4, s->crypto.uid, 8);
        memcpy(s->body + 12, s->crypto.d, 16);
        memcpy(s->body + 32, w->tt.pb, 65);
    }
}

static void calculate(struct od_bc_service *s)
{
    struct od_bc_controller *c = &s->controller;
    unsigned i = c->challenge.attempts;
    enum od_claim_result rc = od_claim_crypto_step(&s->crypto);
    if (!od_bc_guard(s) || rc == OD_CLAIM_CRYPTO_MORE) return;
    s->calculating = false;
    uint8_t *p = s->body;
    if (rc == OD_CLAIM_CRYPTO_OK)
        rc = od_claim_crypto_confirm(&s->crypto, od_span_make(p + 65, 32), p + 4);
    if (rc == OD_CLAIM_CRYPTO_OK) {
        reply(s, OD_BLE_CLAIM_KIND_PROOF_1 + i - 1, 32, false);
    } else if (rc == OD_CLAIM_CRYPTO_MISMATCH) {
        unsigned wait = 0;
        if (i < 3) {
            if (!od_claim_crypto_prepare(&s->crypto, workspace())) {
                error(s, OD_BLE_CLAIM_KIND_START + i, OD_BLE_CLAIM_ERROR_CRYPTO);
                return;
            }
            memcpy(p + 7, s->crypto.work->tt.pb, 65);
        } else {
            uint64_t now = od_claim_app_now_ms();
            od_bc_resolve(&c->budget, false, now);
            wait = od_bc_wait(&c->budget, now).seconds;
        }
        reply(s, OD_BLE_CLAIM_KIND_MISMATCH_1 + i - 1, i < 3 ? 68 : 3, i == 3);
        p[4] = 3 - i;
        little(p + 5, wait, 2);
    } else {
        error(s, OD_BLE_CLAIM_KIND_START + i, rc == OD_CLAIM_CRYPTO_BAD_POINT ?
              OD_BLE_CLAIM_ERROR_BAD_POINT : OD_BLE_CLAIM_ERROR_CRYPTO);
    }
}

void od_bc_pump(struct od_bc_service *s)
{
    struct od_bc_controller *c = &s->controller;
    struct od_bc_challenge *q = &c->challenge;
    if (s->rx.next) od_sec2_rx_tick(&s->rx, (uint32_t)od_claim_app_now_ms(), OD_SEC2_STALL_MS);
    od_bc_guard(s);
    od_bc_storage_pump(c);
    if (!c->active) return;
    od_bc_guard(s);
    if (s->borrowed && !od_claim_app_released(c->owner.handle)) return;
    s->borrowed = false;
    if (q->phase == OD_BC_CLEANUP) {
        cleanup(s);
        return;
    }
    if (q->phase == OD_BC_INSTALLING && !q->accepted &&
        (!s->length || s->body[3] == OD_SEC_ERR_BUSY) && od_sec2_install_expired()) {
        od_bc_end(s, true);
        return;
    }
    if (!s->length) {
        if (q->phase == OD_BC_DRAWING) drawing(s);
        else if (s->calculating) calculate(s);
        else if (q->accepted && !c->writer) {
            if (c->unresolved || (!q->durable && od_sec2_state() == OD_SEC2_CLAIMED)) {
                od_bc_end(s, true);
                return;
            }
            uint8_t *p = s->body;
            p[0] = q->durable ? RESP_ACK : RESP_NACK;
            p[1] = CMD_SEC_AUTH;
            p[2] = OD_SEC2_AUTH_FINISH;
            p[3] = q->durable ? 0x80 : OD_SEC_ERR_STORAGE_ERROR;
            if (q->durable) od_sec2_install_reply(p + 4);
            s->terminal = !q->durable;
            s->length = q->durable ? 22 : 4;
        }
    }
    if (s->length && !od_txq_depth()) transmit(s);
}

static bool refuse_start(const od_reply_t *rp, const uint8_t *frame, uint16_t len)
{
#if OD_CAP_RXQ
    return od_hal_radio_send(rp->origin, rp->tag, frame, len) != OD_RADIO_RETRY;
#else
    /* With no RX queue the input cannot be replayed after a busy send.
     * Queue only the immediate refusal, never a proof or timed READY. */
    od_tx_reservation_t r;
    if (od_txq_reserve(1, &r) != OD_TXQ_OK) return false;
    od_txq_status_t status = od_reply_plain(&r, rp, frame, len);
    od_txq_release(&r);
    return status == OD_TXQ_OK;
#endif
}

static bool start(struct od_bc_service *s, struct od_bc_snapshot snapshot,
                  const od_reply_t *rp, struct od_bc_link source, const uint8_t *h, uint8_t frag_max)
{
    struct od_bc_controller *c = &s->controller;
    struct od_bc_decision d = od_bc_admission(s, snapshot, source.instance, true);
    if (!d.reason && !od_claim_app_update_hold(true)) d.reason = OD_BC_BUSY;
    if (!d.reason) {
        d = od_bc_admission(s, snapshot, source.instance, true);
        od_mut_span_t body = od_dispatch_claim_buffer();
        if (!live(source) || !body.p || od_config_store_generation() != snapshot.config_id)
            d.reason = OD_BC_BUSY;
        if (!d.reason) {
            snapshot.configured = snapshot.drawable = true;
            d = od_bc_start(c, snapshot, source, od_claim_app_now_ms());
        }
        if (!d.reason) {
            c->challenge.frag_max = frag_max;
            s->used_instance = source.instance;
            s->body = body.p;
            od_config_store_claim_hold(true);
            od_claim_app_reserve(c);
            uint8_t uid[8];
            od_sec2_app_uid(uid);
            if (!od_claim_crypto_start(&s->crypto, uid, h))
                error(s, OD_BLE_CLAIM_KIND_START, OD_BLE_CLAIM_ERROR_CRYPTO);
            return true;
        }
        (void)od_claim_app_update_hold(false);
    }
    uint8_t frame[] = {0, CMD_BLE_CLAIM_V2, OD_BLE_CLAIM_KIND_REFUSED, 0x80,
                       (uint8_t)d.reason, 0, 0};
    little(frame + 5, d.seconds, 2);
    return refuse_start(rp, frame, sizeof frame);
}

bool od_bc_route(struct od_bc_service *s, struct od_bc_snapshot snapshot,
                 const od_reply_t *rp, od_span_t f, od_frame_outcome_t *outcome)
{
    struct od_bc_controller *c = &s->controller;
    struct od_bc_challenge *q = &c->challenge;
    const unsigned cmd = (f.p[0] << 8) | f.p[1];
    const bool ble = rp->origin == OD_ORIGIN_BLE;
    const struct od_bc_link source = {rp->tag, ble ? od_claim_app_link_id(true) : 0};
    *outcome = OD_FRAME_REJECTED_FRAME;
    if (ble && !live(source)) {
        *outcome = OD_FRAME_STALE_TAG;
        return true;
    }
    const uint32_t now = (uint32_t)od_claim_app_now_ms();
    od_sec2_rx_tick(&s->rx, now, OD_SEC2_STALL_MS);
    if (!c->active && s->rx.next && ble &&
        (source.handle != s->start_link.handle || source.instance != s->start_link.instance ||
         cmd != CMD_BLE_CLAIM_V2 || f.n < 3 || f.p[2] != OD_BLE_CLAIM_KIND_START))
        s->rx.next = 0;
    bool owner = c->active && ble && c->owner.handle == source.handle &&
                 c->owner.instance == source.instance;
    if (c->active && q->phase != OD_BC_CLEANUP && !od_bc_guard(s) && owner) return true;
    if (s->borrowed && od_claim_app_released(c->owner.handle)) s->borrowed = false;
    if (owner && (s->borrowed || s->length || s->calculating)) {
        od_bc_end(s, true);
        return true;
    }
    if (owner && s->rx.next && (cmd != CMD_BLE_CLAIM_V2 || f.n < 3 ||
        f.p[2] != OD_BLE_CLAIM_KIND_SUBMIT_1 + q->attempts)) {
        od_bc_end(s, true);
        return true;
    }
    if ((cmd == CMD_SEC_STATUS || (source.instance && s->checked_instance != source.instance)) &&
        !c->recheck && (c->unresolved || od_sec2_boot_uncertain())) {
        c->recheck = true;
        ++c->recheck_id;
        s->checked_instance = source.instance;
    }
    if (cmd == CMD_SEC_STATUS) return false;
    if (cmd != CMD_BLE_CLAIM_V2) {
        if (!c->active) return c->writer || c->unresolved || od_sec2_boot_uncertain();
        if (owner && q->handed && cmd != CMD_SEC_AUTH) return false;
        return !owner || cmd != CMD_SEC_AUTH || q->phase != OD_BC_INSTALLING || q->accepted;
    }
    const uint8_t sub = f.n > 2 ? f.p[2] : 0;
    const bool begin = sub == OD_BLE_CLAIM_KIND_START;
    const bool submit = sub >= OD_BLE_CLAIM_KIND_SUBMIT_1 && sub <= OD_BLE_CLAIM_KIND_SUBMIT_3;
    if (!ble || (!begin && !owner)) return false;
    *outcome = OD_FRAME_AUTH_CONTROL;
    if (begin) {
        /* START precedes reservation. Buffer only its nonce and optional
         * ceiling, and keep the previous index if dispatch must retry. */
        struct od_sec2_rx rx = s->rx;
        if (c->active) rx.next = 0;
        if (!rx.next) s->start_link = source;
        const bool valid_start = (!c->active || (f.n >= 4 && f.p[3] == OD_SEC2_WHOLE_VALUE)) &&
            od_sec2_append(&rx, sub, od_span_drop(f, 3), s->start_body, OD_BLE_CLAIM_START_LEN,
                           OD_BLE_CLAIM_START_FRAG_LEN, OD_SEC2_FRAG_MAX_MIN, now);
        if (valid_start && rx.next) {
            s->rx = rx;
            return true;
        }
        const uint8_t *h = s->start_body;
        const bool extended = valid_start && rx.used == OD_BLE_CLAIM_START_FRAG_LEN;
        const uint8_t frag_max = extended ? h[OD_BLE_CLAIM_START_LEN] : 0;
        if (!od_sec2_claim_link(od_sec2_app_link(source.handle), frag_max)) {
            if (!c->active) s->rx.next = 0;
            return false;
        }
        if (valid_start && (!extended || (frag_max && frag_max < OD_BLE_CLAIM_WRITE_MIN)) &&
            (h[0] | h[1] | h[2] | h[3])) {
            const bool active = c->active;
            if (!start(s, snapshot, rp, source, h, frag_max)) *outcome = OD_FRAME_DEFERRED;
            else if (!active) s->rx.next = 0;
            return true;
        }
    }
    bool valid = false;
    if (owner && q->phase == OD_BC_ENTRY && submit &&
        sub == OD_BLE_CLAIM_KIND_SUBMIT_1 + q->attempts) {
        const unsigned limit = q->frag_max ? q->frag_max : OD_BLE_CLAIM_WRITE_MIN;
        valid = od_sec2_append(&s->rx, sub, od_span_drop(f, 3), s->body,
                               OD_BLE_CLAIM_SUBMIT_LEN, OD_BLE_CLAIM_SUBMIT_LEN, limit, now);
        if (valid && s->rx.next) return true;
    } else if (submit && f.n == 101 && f.p[3] == OD_SEC2_WHOLE_VALUE) {
        valid = true;  /* complete but out of phase */
    }
    if (!owner || q->accepted || q->phase == OD_BC_CLEANUP) {
        if (!begin) return false;
        uint8_t malformed[] = {0, CMD_BLE_CLAIM_V2, OD_BLE_CLAIM_KIND_ERROR, 0x80,
                               sub, OD_BLE_CLAIM_ERROR_MALFORMED};
        if (!refuse_start(rp, malformed, sizeof malformed))
            *outcome = OD_FRAME_DEFERRED;
        else if (!c->active) s->rx.next = 0;
    } else if (!valid || q->phase != OD_BC_ENTRY || sub != OD_BLE_CLAIM_KIND_SUBMIT_1 + q->attempts) {
        error(s, sub, valid ? OD_BLE_CLAIM_ERROR_STATE : OD_BLE_CLAIM_ERROR_MALFORMED);
    } else {
        ++q->attempts;
        s->calculating = od_claim_crypto_submit(&s->crypto, od_span_make(s->body, 65));
        if (!s->calculating) error(s, sub, OD_BLE_CLAIM_ERROR_BAD_POINT);
    }
    return true;
}
#endif
