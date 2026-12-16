#include "od_ble_claim_service.h"
#include "od_ble_claim_storage.h"
#include "od_claim_app.h"
#include "od_ble_claim_epd.h"
#include "od_config_store.h"
#include "od_config_asm.h"
#include "od_xfer.h"
#include "od_sec2_app.h"
#include "od_sec2.h"
#include "opendisplay_protocol.h"

#include <stddef.h>
#include <string.h>

_Static_assert(OD_BC_CHUNK_BYTES == OD_BLE_CLAIM_CHUNK_MAX &&
               OD_BC_BUFFER_BYTES >= OD_BLE_CLAIM_PAYLOAD_MAX &&
               OD_BLE_CLAIM_HEADER_LEN == 10 &&
               OD_BLE_CLAIM_SHARE_B_LEN == sizeof(((struct od_bc_output *)0)->payload),
               "BLE claim framing");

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

static void tick(struct od_bc_controller *c)
{
    if (c->active && !live(c->owner)) od_bc_disconnect(c, c->owner, c->generation);
    od_bc_tick(c, od_claim_app_now_ms());
}

static void reply(struct od_bc_service *s, uint8_t kind, uint8_t length, bool submission)
{
    struct od_bc_controller *c = &s->controller;
    s->tx.link = c->owner;
    s->tx.transaction = c->challenge.transaction;
    s->tx.submission = submission ? c->challenge.last_id : 0;
    s->tx.kind = kind;
    s->tx.length = length;
    s->tx.offset = 0;
}

static void discard_output(struct od_bc_service *s)
{
    s->readiness = s->failure_pending = false;
    s->tx.kind = 0;
}

static void next_output(struct od_bc_service *s)
{
    s->tx.kind = 0;
    if (s->failure_pending) {
        s->failure_pending = false;
        reply(s, OD_BLE_CLAIM_KIND_CLEANUP_FAILED, 0, false);
    }
}

/* Advance on stack acceptance only. Ready samples the entry budget at
 * first successful handoff, even when the controller has been busy. */
static void send_one(struct od_bc_service *s)
{
    struct od_bc_output *t = &s->tx;
    struct od_bc_controller *c = &s->controller;
    if (!t->kind && !s->readiness) return;
    if (!live(t->link) || od_sec2_session_live(NULL)) {
        discard_output(s);
        return;
    }
    uint8_t f[OD_BLE_CLAIM_FRAME_MAX] = {0, CMD_BLE_CLAIM, t->kind, t->offset / OD_BC_CHUNK_BYTES};
    unsigned n = t->length - t->offset;
    if (n <= OD_BC_CHUNK_BYTES) f[3] |= OD_BLE_CLAIM_FRAG_LAST;
    else n = OD_BC_CHUNK_BYTES;
    little(f + 4, t->transaction, 4);
    little(f + 8, t->submission, 2);
    uint32_t remaining = 0;
    /* A one-frame poll response may interrupt a fragmented Receipt. */
    if (s->readiness) {
        f[2] = OD_BLE_CLAIM_KIND_READINESS;
        f[3] = OD_BLE_CLAIM_FRAG_LAST;
        little(f + 4, c->challenge.transaction, 4);
        little(f + 8, 0, 2);
        f[10] = c->challenge.verification == OD_BC_RESERVED ?
            OD_BLE_CLAIM_AUTH_RESERVED : OD_BLE_CLAIM_AUTH_PENDING;
        n = 1;
    } else if (t->kind == OD_BLE_CLAIM_KIND_READY && !t->offset) {
        remaining = od_bc_remaining(c, od_claim_app_now_ms());
        if (!remaining) return;
        little(t->payload + 16, remaining, 4);
    }
    if (!s->readiness) memcpy(f + 10, t->payload + t->offset, n);
    od_radio_result_t rc = od_hal_radio_send(OD_ORIGIN_BLE, t->link.handle, f, 10 + n);
    if (rc == OD_RADIO_RETRY) {
        /* Give each terminal notice one final attempt after release. */
        if (!c->active && (t->kind == OD_BLE_CLAIM_KIND_END ||
                           t->kind == OD_BLE_CLAIM_KIND_CLEANUP_FAILED))
            discard_output(s);
        return;
    }
    if (rc != OD_RADIO_SENT) {
        od_bc_disconnect(c, t->link, c->generation);
        discard_output(s);
        return;
    }
    if (s->readiness) {
        s->readiness = false;
        return;
    }
    if (remaining) s->remaining = remaining;
    t->offset += n;
    if (t->offset != t->length) return;
    if (t->kind == OD_BLE_CLAIM_KIND_MISMATCH)
        od_bc_handoff(c, c->generation, t->submission, true, od_claim_app_now_ms());
    next_output(s);
}

static void validated(struct od_bc_service *s, struct od_bc_snapshot snapshot,
                      enum od_claim_result result)
{
    struct od_bc_controller *c = &s->controller;
    if (s->check.kind == OD_BC_COMMIT &&
        (!od_claim_app_reserved(c) || od_sec2_state() != OD_SEC2_UNCLAIMED))
        snapshot.busy = true;
    tick(c);
    enum od_bc_verdict verdict = result == OD_CLAIM_CRYPTO_OK ? OD_BC_VALID :
        result == OD_CLAIM_CRYPTO_MISMATCH ? OD_BC_WRONG : OD_BC_ERROR;
    enum od_bc_reply response = od_bc_validated(c, snapshot, s->check, verdict, od_claim_app_now_ms());
    s->tx.payload[0] = c->challenge.attempts;
    if (response == OD_BC_SHARE_B) reply(s, OD_BLE_CLAIM_KIND_SHARE_B, 66, true);
    if (response == OD_BC_CONFIRM_B) reply(s, OD_BLE_CLAIM_KIND_CONFIRM_B, 33, true);
    if (response == OD_BC_MISMATCH) {
        s->tx.payload[1] = 3 - c->challenge.attempts;
        reply(s, OD_BLE_CLAIM_KIND_MISMATCH, 2, true);
    }
}

static void verify(struct od_bc_service *s, struct od_bc_snapshot snapshot, struct od_bc_result r)
{
    struct od_bc_controller *c = &s->controller;
    s->check = r.check;
    if (r.check.kind == OD_BC_SHARE) {
        struct od_claim_scratch *w = workspace();
        if (w && c->challenge.attempts == 1) memset(w, 0, sizeof *w);
        s->calculating = od_claim_crypto_share(&s->crypto, w, s->remaining, r.check.submission,
                                                c->challenge.attempts, r.message);
        if (!s->calculating) validated(s, snapshot, OD_CLAIM_CRYPTO_ERROR);
    } else if (r.check.kind == OD_BC_CONFIRM) {
        validated(s, snapshot, od_claim_crypto_confirm(&s->crypto, r.message, s->tx.payload + 1));
    } else {
        uint8_t owner[16];
        bool ok = od_claim_crypto_commit(&s->crypto, r.message.p[0], r.message.p[1],
                                         od_span_drop(r.message, 2), owner);
        validated(s, snapshot, ok ? OD_CLAIM_CRYPTO_OK : OD_CLAIM_CRYPTO_ERROR);
        if (ok && c->challenge.phase == OD_BC_COMMITTING)
            od_bc_store_owner(c, owner);
        for (unsigned i = 0; i < sizeof owner; ++i) ((volatile uint8_t *)owner)[i] = 0;
    }
}

static uint8_t auth(enum od_bc_reply a)
{
    switch (a) {
    case OD_BC_AUTH_READY: return OD_BLE_CLAIM_AUTH_READY;
    case OD_BC_AUTH_RESERVED: return OD_BLE_CLAIM_AUTH_RESERVED;
    case OD_BC_AUTH_PENDING: return OD_BLE_CLAIM_AUTH_PENDING;
    case OD_BC_AUTH_UNRESOLVED: return OD_BLE_CLAIM_AUTH_UNRESOLVED;
    default: return OD_BLE_CLAIM_AUTH_UNAVAILABLE;
    }
}

static od_mut_span_t resources(struct od_bc_snapshot *snapshot)
{
    if (snapshot->busy || snapshot->locked || snapshot->claimed || snapshot->recovering)
        return od_mut_span_make(NULL, 0);
    od_mut_span_t body = od_dispatch_claim_buffer();
    snapshot->busy = od_claim_app_teardown_pending() || od_xfer_active() ||
                     !body.p || body.n < OD_BC_BUFFER_BYTES || !workspace();
    if (!snapshot->busy) od_claim_app_panel_snapshot(snapshot);
    return body;
}

bool od_bc_receive(struct od_bc_service *s, struct od_bc_peer *peer, od_origin_t origin,
                   struct od_bc_link source, struct od_bc_snapshot snapshot, od_span_t f)
{
    if (!od_span_has(f, 10) || f.p[0] || f.p[1] != CMD_BLE_CLAIM) return true;
    if (origin != OD_ORIGIN_BLE) {
        if (!od_hal_radio_tag_is_live(origin, source.handle)) return true;
        uint8_t rejected[12] = {0, CMD_BLE_CLAIM, OD_BLE_CLAIM_KIND_REJECTED,
                                OD_BLE_CLAIM_FRAG_LAST};
        memcpy(rejected + 4, f.p + 4, 6);
        rejected[10] = f.p[2];
        rejected[11] = OD_BLE_CLAIM_ERROR_TRANSPORT;
        return od_hal_radio_send(origin, source.handle, rejected, sizeof rejected) != OD_RADIO_RETRY;
    }
    if (!live(source) || source.handle != peer->link.handle ||
        source.instance != peer->link.instance || od_sec2_session_live(NULL)) return true;
    struct od_bc_controller *c = &s->controller;
    tick(c);
    if (c->active && c->challenge.verification >= OD_BC_HANDSHAKE) return true;
    uint8_t kind = f.p[2];
    bool poll = kind == OD_BLE_CLAIM_KIND_READINESS_QUERY &&
                s->tx.kind == OD_BLE_CLAIM_KIND_RECEIPT;
    if ((s->tx.kind || s->calculating || s->readiness) && !poll &&
        kind != OD_BLE_CLAIM_KIND_CANCEL) return false;
    struct od_bc_request r = {
        .origin = source, .index = f.p[3] & 127, .last = (f.p[3] & 128) != 0,
        .submission = f.p[8] | (f.p[9] << 8), .chunk = od_span_drop(f, 10)
    };
    for (unsigned i = 0; i < 4; ++i) r.transaction |= (uint32_t)f.p[4+i] << (8*i);
    uint8_t error = OD_BLE_CLAIM_ERROR_MALFORMED;
    switch (kind) {
    case OD_BLE_CLAIM_KIND_DISCOVER: r.kind = OD_BC_DISCOVER; break;
    case OD_BLE_CLAIM_KIND_START: r.kind = OD_BC_START; break;
    case OD_BLE_CLAIM_KIND_CANCEL: r.kind = OD_BC_CANCEL; break;
    case OD_BLE_CLAIM_KIND_READINESS_QUERY: r.kind = OD_BC_READINESS; break;
    case OD_BLE_CLAIM_KIND_SHARE_A: r.kind = OD_BC_SHARE; break;
    case OD_BLE_CLAIM_KIND_CONFIRM_A: r.kind = OD_BC_CONFIRM; break;
    case OD_BLE_CLAIM_KIND_COMMIT: r.kind = OD_BC_COMMIT; break;
    default: error = OD_BLE_CLAIM_ERROR_UNSUPPORTED; goto reject;
    }
    if (!r.transaction) goto reject;
    if (r.kind < OD_BC_SHARE) {
        unsigned len = r.kind == OD_BC_DISCOVER ? 2 : r.kind == OD_BC_START ? 10 : 0;
        if (r.index || !r.last || r.submission || r.chunk.n != len) goto reject;
        if (len && (r.chunk.p[0] != OD_BLE_CLAIM_VERSION || r.chunk.p[1] != OD_BLE_CLAIM_SUITE)) {
            error = OD_BLE_CLAIM_ERROR_UNSUPPORTED;
            goto reject;
        }
    }
    od_mut_span_t body = {0};
    if (!c->active && (r.kind == OD_BC_DISCOVER || r.kind == OD_BC_START))
        body = resources(&snapshot);
    if (c->active && c->challenge.phase == OD_BC_WAITING && !s->remaining &&
        r.kind >= OD_BC_SHARE) return false;
    bool acquired = false;
    if (r.kind == OD_BC_START && !c->active && body.p && !snapshot.busy && snapshot.drawable) {
        acquired = od_claim_app_update_hold(true);
        if (!acquired) snapshot.busy = true;
    }
    struct od_bc_result result = od_bc_dispatch(c, peer, true, snapshot, r, od_claim_app_now_ms());
    if (acquired && result.reply != OD_BC_ACCEPTED) (void)od_claim_app_update_hold(false);
    uint8_t *p = s->tx.payload;
    if (result.reply == OD_BC_DROP || result.reply == OD_BC_END) return true;
    if (result.reply == OD_BC_VERIFY) {
        verify(s, snapshot, result);
        return true;
    }
    if (result.reply == OD_BC_ACCEPTED) {
        s->redraw_started = s->redraw_late = false;
        od_config_store_claim_hold(true);
        od_claim_app_reserve(c);
        c->challenge.partial = body.p;
        uint8_t uid[8];
        od_sec2_app_uid(uid);
        if (!od_claim_crypto_start(&s->crypto, uid, r.transaction, r.chunk.p + 2, c->draw_max_ms)) {
            od_bc_entropy_failed(c, od_claim_app_now_ms());
            return true;
        }
        reply(s, OD_BLE_CLAIM_KIND_ACCEPTED, 2, false);
        little(p, c->draw_max_ms, 2);
    } else if (result.reply == OD_BC_STATUS || result.reply == OD_BC_REFUSED) {
        if (result.reply == OD_BC_STATUS) {
            reply(s, OD_BLE_CLAIM_KIND_STATUS, 14, false);
            p[0] = OD_BLE_CLAIM_VERSION;
            p[1] = OD_BLE_CLAIM_SUITE;
            od_sec2_app_uid(p + 2);
            p[13] = auth(result.auth);
            p += 10;
        } else reply(s, OD_BLE_CLAIM_KIND_REFUSED, 3, false);
        p[0] = result.decision.reason;
        little(p + 1, result.decision.seconds, 2);
    } else if (result.reply == OD_BC_AUTH_RESERVED ||
               (result.reply == OD_BC_AUTH_PENDING && c->challenge.durable)) {
        s->tx.link = source;
        s->readiness = true;
        return true;
    } else if (auth(result.reply)) {
        reply(s, OD_BLE_CLAIM_KIND_READINESS, 1, false);
        p[0] = auth(result.reply);
    } else {
        error = OD_BLE_CLAIM_ERROR_STATE;
reject:
        if (s->tx.kind || s->calculating || s->readiness) return true;
        reply(s, OD_BLE_CLAIM_KIND_REJECTED, 2, false);
        s->tx.payload[0] = kind;
        s->tx.payload[1] = error;
        s->tx.submission = r.submission;
    }
    s->tx.transaction = r.transaction;
    s->tx.link = source;
    return true;
}

void od_bc_recovery_update(struct od_bc_service *s, struct od_bc_peer *peer,
                            struct od_bc_snapshot snapshot)
{
    if (!peer->update || s->readiness || s->tx.kind || s->calculating) return;
    uint32_t t = od_bc_update(&s->controller, peer);
    if (!t || !live(peer->link)) return;
    if (!s->controller.active) (void)resources(&snapshot);
    struct od_bc_decision d = od_bc_eligibility(&s->controller, snapshot, od_claim_app_now_ms());
    reply(s, OD_BLE_CLAIM_KIND_RECOVERY_UPDATE, 4, false);
    s->tx.link = peer->link;
    s->tx.transaction = t;
    s->tx.payload[0] = d.reason;
    little(s->tx.payload + 1, d.seconds, 2);
    s->tx.payload[3] = d.reason == OD_BC_CHECKING ? OD_BLE_CLAIM_AUTH_UNRESOLVED :
        d.reason != OD_BC_CLAIMED ? OD_BLE_CLAIM_AUTH_UNAVAILABLE :
        s->controller.active || snapshot.auth_busy ? OD_BLE_CLAIM_AUTH_PENDING : OD_BLE_CLAIM_AUTH_READY;
}

void od_bc_panel_done(struct od_bc_service *s, uint64_t generation, enum od_bc_panel_job job,
                      bool ok, uint64_t completed)
{
    struct od_bc_controller *c = &s->controller;
    if (!c->active || generation != c->generation || !job || job != s->panel) return;
    if (s->panel_reported) return;
    s->panel_reported = true;
    s->panel_completed = completed;
    s->panel_ok = ok && completed >= c->challenge.admitted && completed <= od_claim_app_now_ms();
}

static void retire_panel(struct od_bc_service *s, bool ok, uint64_t completed)
{
    struct od_bc_controller *c = &s->controller;
    enum od_bc_panel_job job = s->panel;
    s->panel_reported = false;
    s->panel = OD_BC_IDLE;
    uint64_t retired = od_claim_app_now_ms();
    if (job == OD_BC_RESTORE || job == OD_BC_RESTORE_RETRY) {
        s->restored = ok && retired < c->challenge.cleanup_until;
        return;
    }
    /* Entry time starts at physical completion, but the draw budget includes drain. */
    ok = ok && retired - c->challenge.admitted <= c->draw_max_ms;
    if (job == OD_BC_CLEAR && ok) s->cleared = true;
    else od_bc_publish(c, OD_BC_PANEL, c->generation, ok, completed);
}

static void draw(struct od_bc_service *s, enum od_bc_panel_job job)
{
    uint32_t code = 0;
    if (job == OD_BC_CODE)
        for (unsigned i = 0; i < 6; ++i) code = code * 10 + s->crypto.digits[i] - '0';
    s->panel = job;
    struct od_bc_controller *c = &s->controller;
    uint64_t deadline = job == OD_BC_CODE || job == OD_BC_CLEAR ?
                        c->challenge.admitted + c->draw_max_ms : c->challenge.cleanup_until;
    if (!od_claim_app_panel_start(c->generation, job, code, deadline))
        retire_panel(s, false, od_claim_app_now_ms());
    else if (job >= OD_BC_RESTORE)
        s->redraw_started = true;
}

static void cleanup(struct od_bc_service *s)
{
    struct od_bc_controller *c = &s->controller;
    struct od_bc_challenge *q = &c->challenge;
    if (!s->cleanup_started && q->durable && !q->lost && q->verification == OD_BC_RESERVED) {
        if (s->tx.kind == OD_BLE_CLAIM_KIND_READINESS) {
            s->readiness = true;
            s->tx.kind = 0;
        }
        s->tx.payload[0] = q->attempts;
        s->tx.payload[1] = OD_BLE_CLAIM_OUTCOME_DURABLE;
        /* At-rest repair may have reused the released assembler. */
        struct od_claim_scratch *w = workspace();
        if (w) memset(w, 0, sizeof *w);
        if (od_claim_crypto_receipt(&s->crypto, w, s->tx.payload + 2))
            reply(s, OD_BLE_CLAIM_KIND_RECEIPT, 34, true);
    }
    s->cleanup_started = true;
    s->calculating = false;
    od_claim_crypto_abort(&s->crypto);
    struct od_bc_end end = od_bc_take_end(c);
    if (end.cause) {
        reply(s, OD_BLE_CLAIM_KIND_END, 3, false);
        s->tx.payload[0] = end.cause;
        little(s->tx.payload + 1, end.seconds, 2);
    }
    /* A complete Receipt also prompts HELLO, which cleanup now excludes. */
    if (q->verification == OD_BC_NONE && s->tx.kind == OD_BLE_CLAIM_KIND_RECEIPT)
        next_output(s);
    if (q->lost || q->verification >= OD_BC_HANDSHAKE) {
        discard_output(s);
    }
    send_one(s);
    if (!q->cleanup_until) return;
    /* Continue safe cleanup after a timing miss. The deadline never
     * authorizes reuse of a panel with outstanding hardware work. */
    uint64_t due = q->cleanup_until - q->cleanup_ms + 1000;
    if (!s->redraw_started && od_claim_app_now_ms() > due) s->redraw_late = true;
    if (s->panel) {
        if ((s->panel == OD_BC_RESTORE || s->panel == OD_BC_RESTORE_RETRY) && !q->cleaned) return;
        if (!od_claim_app_panel_drain(c->generation, s->panel, true)) return;
        s->panel_reported = false;
        s->panel = OD_BC_IDLE;
    }
    /* Drain can cross the deadline. Never grant a retry a fresh budget. */
    if (!s->restored && !q->cleaned && s->redraws < 2 &&
        od_claim_app_now_ms() < q->cleanup_until) {
        if (!s->redraw_started && od_claim_app_now_ms() > due) s->redraw_late = true;
        ++s->redraws;
        draw(s, s->redraws == 1 ? OD_BC_RESTORE : OD_BC_RESTORE_RETRY);
        return;
    }
    if (!s->restored && !s->reported && !q->lost && q->verification < OD_BC_HANDSHAKE) {
        s->reported = true;
        if (s->tx.kind) s->failure_pending = true;
        else {
            reply(s, OD_BLE_CLAIM_KIND_CLEANUP_FAILED, 0, false);
            send_one(s);
        }
    }
    uint64_t released = od_claim_app_now_ms();
    if (od_bc_close_claim(c, c->generation, true, released)) {
        if (q->verification == OD_BC_VERIFIED && live(c->owner))
            od_claim_app_rebase(c->owner.instance, released);
        od_config_store_claim_hold(false);
        od_claim_app_reserve(NULL);
        (void)od_claim_app_update_hold(false);
        /* Terminal retries own only the original link and transaction. */
        s->readiness = false;
        if (s->tx.kind != OD_BLE_CLAIM_KIND_END && s->tx.kind != OD_BLE_CLAIM_KIND_CLEANUP_FAILED)
            next_output(s);
        s->reported = false;
        s->cleared = s->cleanup_started = s->restored = false;
        s->remaining = s->redraws = 0;
    }
}

void od_bc_pump(struct od_bc_service *s, struct od_bc_snapshot snapshot)
{
    struct od_bc_controller *c = &s->controller;
    struct od_bc_challenge *q = &c->challenge;
    if (s->panel) tick(c);
    if (s->panel && !s->panel_reported &&
        (q->phase == OD_BC_DRAWING || (s->panel >= OD_BC_RESTORE && !q->cleaned))) {
        bool ok;
        uint64_t completed;
        if (od_claim_app_panel_poll(c->generation, s->panel, &ok, &completed))
            od_bc_panel_done(s, c->generation, s->panel, ok, completed);
    }
    if (s->panel_reported && od_claim_app_panel_drain(c->generation, s->panel, false))
        retire_panel(s, s->panel_ok, s->panel_completed);
    tick(c);
    od_bc_storage_pump(c);
    if (c->active && q->phase == OD_BC_CLEANUP) {
        cleanup(s);
        return;
    }
    if (s->tx.kind || !c->active) {
        send_one(s);
        return;
    }
    if (q->phase == OD_BC_DRAWING && !s->panel) {
        draw(s, s->cleared ? OD_BC_CODE : OD_BC_CLEAR);
    } else if (q->phase == OD_BC_WAITING && !s->remaining) {
        reply(s, OD_BLE_CLAIM_KIND_READY, 20, false);
        memcpy(s->tx.payload, s->crypto.d, 16);
        send_one(s);
    } else if (s->calculating) {
        enum od_claim_result rc = od_claim_crypto_step(&s->crypto, s->tx.payload + 1);
        if (rc == OD_CLAIM_CRYPTO_MORE) return;
        s->calculating = false;
        validated(s, snapshot, rc);
    }
}

bool od_bc_pinned(const struct od_bc_service *s, struct od_bc_link link)
{
    const struct od_bc_controller *c = &s->controller;
    return od_bc_holds_link(c, link.handle, link.instance, od_claim_app_now_ms()) && live(link);
}

bool od_bc_permit(struct od_bc_service *s, const od_reply_t *rp, uint32_t instance, od_span_t frame)
{
    if (!od_span_has(frame, 2)) return false;
    unsigned cmd = (frame.p[0] << 8) | frame.p[1];
    if (cmd == CMD_SEC_CLAIM || cmd == CMD_BLE_CLAIM) return false;
    struct od_bc_controller *c = &s->controller;
    tick(c);
    if (cmd == CMD_SEC_STATUS) return true;
    if (!c->active) return !c->writer && !c->unresolved && !c->recheck;
    struct od_bc_link source = {rp->tag, instance};
    if (rp->origin != OD_ORIGIN_BLE || !od_bc_pinned(s, source) ||
        cmd != CMD_SEC_AUTH || !od_span_has(frame, 4)) return false;
    if (c->challenge.verification == OD_BC_HANDSHAKE)
        return frame.p[2] == OD_SEC2_AUTH_FINISH ||
               (frame.p[2] == OD_SEC2_AUTH_HELLO && (frame.p[3] & 127));
    if (frame.p[2] != OD_SEC2_AUTH_HELLO || (frame.p[3] & 127) ||
        !od_bc_hello(c, source, od_claim_app_now_ms())) return false;
    discard_output(s);
    return true;
}

bool od_bc_route(struct od_bc_service *s, struct od_bc_peer *peer, struct od_bc_snapshot snapshot,
                 const od_reply_t *rp, od_span_t frame, od_frame_outcome_t *outcome)
{
    if (!od_span_has(frame, 2)) {
        *outcome = OD_FRAME_REJECTED_FRAME;
        return true;
    }
    unsigned cmd = (frame.p[0] << 8) | frame.p[1];
    const bool ble = rp->origin == OD_ORIGIN_BLE;
    /* Every target queues its epoch in tag. Revalidate after reading the
     * instance so a concurrent close cannot pair it with an older slot. */
    struct od_bc_link source = {rp->tag, ble ? od_claim_app_link_id(true) : 0};
    if ((ble && !source.instance) || !od_hal_radio_tag_is_live(rp->origin, rp->tag)) {
        *outcome = OD_FRAME_STALE_TAG;
        return true;
    }
    if (cmd == CMD_BLE_CLAIM) {
        if (ble && (peer->link.handle != source.handle || peer->link.instance != source.instance))
            *peer = (struct od_bc_peer){.link = source};
        *outcome = od_bc_receive(s, peer, rp->origin, source, snapshot, frame)
                   ? OD_FRAME_AUTH_CONTROL : OD_FRAME_DEFERRED;
        return true;
    }
    if (od_bc_permit(s, rp, source.instance, frame)) return false;
    *outcome = OD_FRAME_REJECTED_FRAME;
    return true;
}
