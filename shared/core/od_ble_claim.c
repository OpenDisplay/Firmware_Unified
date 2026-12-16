#include "od_ble_claim.h"
#include <string.h>

_Static_assert(OD_BC_SHARE_BYTES <= OD_BC_BUFFER_BYTES &&
               OD_BC_CONFIRM_BYTES <= OD_BC_BUFFER_BYTES &&
               OD_BC_COMMIT_BYTES <= OD_BC_BUFFER_BYTES, "claim message exceeds receive buffer");

static bool pending(const struct od_bc_budget *b)
{
    return b->count && b->history[b->count - 1].outcome == OD_BC_PENDING;
}

static struct od_bc_decision admission_wait(const struct od_bc_budget *b, uint64_t now)
{
    uint64_t wait = b->cooldown_until > now ? b->cooldown_until - now : 0;
    if (b->count == OD_BC_LIMIT) {
        uint64_t age = now - b->history[0].started;
        if (age < OD_BC_WINDOW_MS && OD_BC_WINDOW_MS - age > wait) wait = OD_BC_WINDOW_MS - age;
    }
    return (struct od_bc_decision){wait ? OD_BC_WAIT : OD_BC_ELIGIBLE, (unsigned)((wait + 999) / 1000), 0};
}

struct od_bc_decision od_bc_eligibility(const struct od_bc_controller *c, struct od_bc_snapshot s, uint64_t now)
{
    const struct od_bc_budget *b = &c->budget;
    if (s.locked) return (struct od_bc_decision){.reason = OD_BC_LOCKED};
    if (s.recovering || c->recheck || c->unresolved ||
        (c->active && c->challenge.phase == OD_BC_RECOVERING) ||
        (!c->active && (pending(b) || c->slot[OD_BC_STORAGE].state != OD_BC_FREE)))
        return (struct od_bc_decision){.reason = OD_BC_CHECKING};
    if (s.claimed) return (struct od_bc_decision){.reason = OD_BC_CLAIMED};
    if (c->active || s.busy) return (struct od_bc_decision){.reason = OD_BC_BUSY};
    if (!s.configured) return (struct od_bc_decision){.reason = OD_BC_MISSING};
    if (!s.drawable || !s.draw_max_ms || s.draw_max_ms > 60000 ||
        !s.cleanup_ms || s.cleanup_ms > 60000)
        return (struct od_bc_decision){.reason = OD_BC_UNUSABLE};

    return admission_wait(b, now);
}

bool od_bc_resolve(struct od_bc_budget *b, bool durable, uint64_t now)
{
    if (!pending(b)) return false;
    b->history[b->count - 1].outcome = durable ? OD_BC_DURABLE : OD_BC_FAILED;
    /* Admission already proved all retained Starts share one window. Even
     * delayed storage resolution must use that window, not the current one. */
    if (b->count == OD_BC_LIMIT && b->history[0].outcome == OD_BC_FAILED &&
        b->history[1].outcome == OD_BC_FAILED && !durable)
        b->cooldown_until = now + OD_BC_WINDOW_MS;
    return true;
}

bool od_bc_arm(struct od_bc_controller *c, enum od_bc_source src, uint64_t generation)
{
    if ((unsigned)src >= OD_BC_SOURCES) return false;
    if (generation != c->generation || c->slot[src].state != OD_BC_FREE) return false;
    if (!c->active && src != OD_BC_STORAGE) return false;
    c->slot[src] = (struct od_bc_latch){.generation = generation, .state = OD_BC_ARMED};
    return true;
}

bool od_bc_publish(struct od_bc_controller *c, enum od_bc_source src, uint64_t generation, bool success, uint64_t completed)
{
    if ((unsigned)src >= OD_BC_SOURCES) return false;
    struct od_bc_latch *slot = &c->slot[src];
    if (slot->state != OD_BC_ARMED || generation != slot->generation) return false;
    slot->completed = completed;
    slot->success = success;
    slot->state = OD_BC_PUBLISHED;
    return true;
}

bool od_bc_disconnect(struct od_bc_controller *c, struct od_bc_link link, uint64_t generation)
{
    if (link.handle != c->owner.handle || link.instance != c->owner.instance) return false;
    return od_bc_publish(c, OD_BC_LOSS, generation, false, 0);
}

bool od_bc_take(struct od_bc_controller *c, enum od_bc_source src, bool *success)
{
    if ((unsigned)src >= OD_BC_SOURCES) return false;
    struct od_bc_latch *slot = &c->slot[src];
    if (slot->state != OD_BC_PUBLISHED) return false;
    *success = slot->success;
    slot->state = OD_BC_CONSUMED;
    return true;
}

/* The driver confirms drain or cancellation before another operation can
 * use the same source and generation. Taking a result alone is insufficient. */
bool od_bc_retire(struct od_bc_controller *c, enum od_bc_source src, uint64_t generation, bool drained)
{
    if ((unsigned)src >= OD_BC_SOURCES) return false;
    struct od_bc_latch *slot = &c->slot[src];
    if (!drained || generation != slot->generation ||
        (slot->state != OD_BC_ARMED && slot->state != OD_BC_CONSUMED)) return false;
    slot->state = OD_BC_FREE;
    return true;
}

static bool outstanding(const struct od_bc_controller *c)
{
    for (unsigned i = 0; i < OD_BC_SOURCES; ++i)
        if (c->slot[i].state != OD_BC_FREE) return true;
    return false;
}

struct od_bc_decision od_bc_start(struct od_bc_controller *c, struct od_bc_snapshot s, struct od_bc_link link, uint64_t now)
{
    struct od_bc_decision d = od_bc_eligibility(c, s, now);
    if (d.reason != OD_BC_ELIGIBLE) return d;

    struct od_bc_budget *b = &c->budget;
    unsigned kept = 0;
    for (unsigned i = 0; i < b->count; ++i)
        if (now - b->history[i].started < OD_BC_WINDOW_MS)
            b->history[kept++] = b->history[i];
    b->history[kept++] = (struct od_bc_entry){now, OD_BC_PENDING};
    b->count = kept;

    ++c->generation;
    c->active = true;
    c->challenge = (struct od_bc_challenge){
        .phase = OD_BC_DRAWING, .admitted = now, .expected = OD_BC_SHARE, .overlap = s.overlap,
        .cleanup_ms = s.cleanup_ms
    };
    c->owner = link;
    c->config_id = s.config_id;
    c->draw_max_ms = s.draw_max_ms;
    od_bc_arm(c, OD_BC_LOSS, c->generation);
    od_bc_arm(c, OD_BC_PANEL, c->generation);
    d.draw_max_ms = c->draw_max_ms;
    return d;
}

bool od_bc_release(struct od_bc_controller *c, uint64_t generation)
{
    if (!c->active || generation != c->generation || outstanding(c) ||
        c->challenge.verification == OD_BC_RESERVED || c->challenge.verification == OD_BC_HANDSHAKE)
        return false;
    c->active = false;
    ++c->generation;
    return true;
}

static bool same(struct od_bc_link a, struct od_bc_link b)
{
    return a.handle == b.handle && a.instance == b.instance;
}

static void discard(struct od_bc_challenge *q)
{
    if (q->used && q->partial) memset(q->partial, 0, OD_BC_BUFFER_BYTES);
    q->used = 0;
    q->validating = false;
}

static void cleanup(struct od_bc_controller *c, uint64_t now)
{
    struct od_bc_challenge *q = &c->challenge;
    discard(q);
    q->partial = NULL;
    q->phase = OD_BC_CLEANUP;
    if (q->overlap || q->verification == OD_BC_NONE) q->cleanup_until = now + q->cleanup_ms;
}

static void terminate(struct od_bc_controller *c, enum od_bc_cause cause, uint64_t now)
{
    if (cause != OD_BC_UNRESOLVED) od_bc_resolve(&c->budget, false, now);
    else {
        /* The backend owns any delayed write. No callback or borrowed buffer
         * from this generation is needed to reconcile it once quiescent. */
        c->unresolved = true;
        c->slot[OD_BC_STORAGE].state = OD_BC_FREE;
    }
    if (!c->challenge.lost)
        c->challenge.end = (struct od_bc_end){cause, admission_wait(&c->budget, now).seconds};
    cleanup(c, now);
}

void od_bc_entropy_failed(struct od_bc_controller *c, uint64_t now)
{
    if (c->active && c->challenge.phase == OD_BC_DRAWING) terminate(c, OD_BC_CRYPTO, now);
}

struct od_bc_end od_bc_take_end(struct od_bc_controller *c)
{
    struct od_bc_end end = c->challenge.end;
    c->challenge.end = (struct od_bc_end){0};
    if (!c->active || c->challenge.lost) return (struct od_bc_end){0};
    return end;
}

void od_bc_tick(struct od_bc_controller *c, uint64_t now)
{
    struct od_bc_challenge *q = &c->challenge;
    bool ok;
    if (!c->active) {
        if (c->recheck && !c->recheck_until)
            c->recheck_until = now + 5000;
        if (c->recheck && now >= c->recheck_until)
            od_bc_rechecked(c, c->generation, c->recheck_id, false, false, now);
        return;
    }
    if (od_bc_take(c, OD_BC_LOSS, &ok)) {
        q->lost = true;
        q->verification = OD_BC_NONE;
        if (q->phase < OD_BC_COMMITTING) terminate(c, OD_BC_EXPIRED, now);
    }
    if (now - q->admitted >= 358000) {
        if (q->phase < OD_BC_COMMITTING) terminate(c, OD_BC_EXPIRED, now);
        else if (q->phase < OD_BC_CLEANUP) terminate(c, OD_BC_UNRESOLVED, now);
        if (q->verification != OD_BC_VERIFIED) q->verification = OD_BC_NONE;
        q->cleanup_until = q->admitted + 358000;
        q->cleaned = true;
        return;
    }
    if (q->phase == OD_BC_COMMITTING && now >= q->storage_until) {
        q->phase = OD_BC_RECOVERING;
        q->storage_until += 5000;
    }
    if ((q->phase == OD_BC_COMMITTING || q->phase == OD_BC_RECOVERING) &&
        od_bc_take(c, OD_BC_STORAGE, &ok) && c->slot[OD_BC_STORAGE].completed < q->storage_until) {
        if (!ok) terminate(c, OD_BC_NO_OWNER, now);
        else {
            od_bc_resolve(&c->budget, true, now);
            q->durable = true;
            if (!q->lost) {
                q->verification = OD_BC_RESERVED;
                q->verify_at = now;
            }
            cleanup(c, now);
        }
    }
    if (q->phase == OD_BC_RECOVERING && now >= q->storage_until)
        terminate(c, OD_BC_UNRESOLVED, now);
    if (q->phase == OD_BC_CLEANUP) {
        if ((q->verification == OD_BC_RESERVED && now - q->verify_at > 2000) ||
            (q->verification == OD_BC_HANDSHAKE && now - q->verify_at > 8000))
            q->verification = OD_BC_NONE;
        if (!q->cleanup_until && (q->verification == OD_BC_NONE || q->verification == OD_BC_VERIFIED))
            q->cleanup_until = now + q->cleanup_ms;
        if (q->cleanup_until && now >= q->cleanup_until)
            q->cleaned = true;
        return;
    }

    if (q->phase == OD_BC_DRAWING) {
        if (!od_bc_take(c, OD_BC_PANEL, &ok)) {
            if (now - q->admitted > c->draw_max_ms) terminate(c, OD_BC_DRAW_FAILED, now);
            return;
        }
        uint64_t completed = c->slot[OD_BC_PANEL].completed;
        if (!ok || completed < q->admitted || completed > now ||
            completed - q->admitted > c->draw_max_ms) {
            terminate(c, OD_BC_DRAW_FAILED, now);
            return;
        }
        q->phase = OD_BC_WAITING;
        q->entry_until = completed + 120000;
    }
    if ((q->phase == OD_BC_WAITING && now >= q->entry_until) ||
        (q->phase == OD_BC_RETRY_PENDING && now - q->exchange_start > 8000) ||
        (q->used && !q->validating && now - q->progress >= 5000) ||
        ((q->phase == OD_BC_PROVING || q->phase == OD_BC_AWAITING_COMMIT) &&
         now - q->exchange_start >= 15000))
        terminate(c, OD_BC_EXPIRED, now);
}

/* The backend reports only quiescent results. An unknown result enters
 * reconciliation immediately, never converting a pending write to absence. */
bool od_bc_storage(struct od_bc_controller *c, uint64_t generation, bool known, bool durable, uint64_t now)
{
    if (!c->active || c->generation != generation) return false;
    od_bc_tick(c, now);
    struct od_bc_challenge *q = &c->challenge;
    if (q->phase != OD_BC_COMMITTING && q->phase != OD_BC_RECOVERING) return false;
    if (!known) {
        if (q->phase == OD_BC_COMMITTING) {
            q->phase = OD_BC_RECOVERING;
            q->storage_until = now + 5000;
        }
        return true;
    }
    if (!od_bc_publish(c, OD_BC_STORAGE, generation, durable, now)) return false;
    od_bc_tick(c, now);
    return true;
}

uint32_t od_bc_remaining(const struct od_bc_controller *c, uint64_t now)
{
    const struct od_bc_challenge *q = &c->challenge;
    if (!c->active || q->phase != OD_BC_WAITING || q->attempts || now >= q->entry_until)
        return 0;
    return (uint32_t)(q->entry_until - now);
}

bool od_bc_hello(struct od_bc_controller *c, struct od_bc_link link, uint64_t now)
{
    od_bc_tick(c, now);
    if (!c->active || !same(c->owner, link) || c->challenge.verification != OD_BC_RESERVED)
        return false;
    c->challenge.verification = OD_BC_HANDSHAKE;
    return true;
}

bool od_bc_verified(struct od_bc_controller *c, struct od_bc_link link, uint64_t generation,
                    bool success, uint64_t now)
{
    if (generation != c->generation) return false;
    od_bc_tick(c, now);
    if (!c->active || !same(c->owner, link) || c->challenge.verification != OD_BC_HANDSHAKE)
        return false;
    c->challenge.verification = success ? OD_BC_VERIFIED : OD_BC_NONE;
    od_bc_tick(c, now);
    return true;
}

/* Called after the driver confirms all outstanding callbacks are retired.
 * Release cannot shorten an in-flight verification. */
bool od_bc_close_claim(struct od_bc_controller *c, uint64_t generation, bool drained, uint64_t now)
{
    if (!c->active || generation != c->generation || !drained) return false;
    od_bc_tick(c, now);
    struct od_bc_challenge *q = &c->challenge;
    if (q->phase != OD_BC_CLEANUP || !q->cleanup_until) return false;
    q->cleaned = true;
    if (q->verification == OD_BC_HANDSHAKE || q->verification == OD_BC_RESERVED) return false;
    for (unsigned i = 0; i < OD_BC_SOURCES; ++i) {
        bool ignored;
        od_bc_take(c, i, &ignored);
        od_bc_retire(c, i, generation, true);
    }
    return od_bc_release(c, generation);
}

bool od_bc_rechecked(struct od_bc_controller *c, uint64_t generation, uint64_t recheck_id,
                     bool known, bool durable, uint64_t now)
{
    if (c->active || generation != c->generation || !c->recheck ||
        recheck_id != c->recheck_id || !c->recheck_until) return false;
    if (now >= c->recheck_until) known = false;
    c->recheck = false;
    c->recheck_until = 0;
    c->unresolved = !known;
    if (known) od_bc_resolve(&c->budget, durable, now);
    return true;
}

/* Logical events only. OD_BC_MISMATCH_SENT marks the first successful BLE handoff.
 * A continuation of the current submission carries no accounting event. */
void od_bc_submit(struct od_bc_controller *c, struct od_bc_link link, uint64_t generation,
                   uint16_t id, enum od_bc_event event, uint64_t now)
{
    struct od_bc_challenge *q = &c->challenge;
    if (!c->active || generation != c->generation ||
        link.instance != c->owner.instance || link.handle != c->owner.handle) return;
    od_bc_tick(c, now);
    if (q->used || q->phase >= OD_BC_COMMITTING || (q->attempts && id < q->last_id)) return;
    if (!q->attempts || id > q->last_id) {
        if (q->phase != OD_BC_WAITING || (event != OD_BC_FIRST_A && event != OD_BC_INVALID_A)) {
            terminate(c, OD_BC_PROTOCOL, now);
            return;
        }
        q->last_id = id;
        ++q->attempts;
        q->exchange_start = now;
        q->phase = OD_BC_PROVING;
        if (event == OD_BC_INVALID_A) terminate(c, OD_BC_PROTOCOL, now);
        return;
    }
    if (q->phase != OD_BC_PROVING && q->phase != OD_BC_RETRY_PENDING) return;
    if (q->phase == OD_BC_PROVING && (event == OD_BC_INVALID_A || event == OD_BC_INVALID_CONTINUATION)) {
        terminate(c, OD_BC_PROTOCOL, now);
    } else if (event == OD_BC_VALID_PROOF && q->phase == OD_BC_PROVING) {
        q->phase = OD_BC_AWAITING_COMMIT;
    } else if (event == OD_BC_MISMATCH_BLOCKED || event == OD_BC_MISMATCH_SENT) {
        if (q->attempts == 3 || now - q->exchange_start > 8000) {
            terminate(c, q->attempts == 3 ? OD_BC_EXHAUSTED : OD_BC_EXPIRED, now);
            return;
        }
        if (event == OD_BC_MISMATCH_BLOCKED) {
            q->phase = OD_BC_RETRY_PENDING;
            return;
        }
        if (now + 32000 > q->entry_until) q->entry_until = now + 32000;
        q->expected = OD_BC_SHARE;
        q->phase = OD_BC_WAITING;
    }
}

enum od_bc_reply od_bc_handoff(struct od_bc_controller *c, uint64_t generation,
                                uint16_t submission, bool accepted, uint64_t now)
{
    struct od_bc_challenge *q = &c->challenge;
    if (!c->active || c->generation != generation || q->phase != OD_BC_RETRY_PENDING ||
        submission != q->last_id) return OD_BC_DROP;
    if (accepted) od_bc_submit(c, c->owner, generation, submission, OD_BC_MISMATCH_SENT, now);
    else od_bc_tick(c, now);
    return q->phase == OD_BC_CLEANUP ? OD_BC_END : OD_BC_DROP;
}

/* Identical fragments are ignored without renewing the progress deadline. */
static enum od_bc_reply fragment(struct od_bc_controller *c, struct od_bc_request r, uint64_t now)
{
    struct od_bc_challenge *q = &c->challenge;
    if (!q->partial || !r.submission || q->phase >= OD_BC_COMMITTING) return OD_BC_REJECT;
    if (q->attempts && r.submission < q->last_id) return OD_BC_DROP;
    if (!q->attempts || r.submission > q->last_id) {
        if (q->phase != OD_BC_WAITING || r.kind != OD_BC_SHARE || r.index != 0) goto invalid;
        od_bc_submit(c, r.origin, c->generation, r.submission, OD_BC_FIRST_A, now);
    } else if (q->phase == OD_BC_WAITING || q->phase == OD_BC_RETRY_PENDING || r.kind < q->expected) {
        return OD_BC_DROP;
    }

    unsigned len = r.kind == OD_BC_SHARE ? OD_BC_SHARE_BYTES :
                   r.kind == OD_BC_CONFIRM ? OD_BC_CONFIRM_BYTES : OD_BC_COMMIT_BYTES;
    if (r.kind != q->expected || r.index > (len - 1) / OD_BC_CHUNK_BYTES ||
        !od_span_valid(r.chunk)) goto invalid;
    unsigned offset = OD_BC_CHUNK_BYTES * r.index;
    if (offset > q->used || r.last != (len - offset <= OD_BC_CHUNK_BYTES) ||
        r.chunk.n != (r.last ? len - offset : OD_BC_CHUNK_BYTES)) goto invalid;
    if (offset < q->used) {
        if (memcmp(q->partial + offset, r.chunk.p, r.chunk.n)) goto invalid;
        return OD_BC_DROP;
    }
    memcpy(q->partial + offset, r.chunk.p, r.chunk.n);
    q->used += r.chunk.n;
    q->progress = now;
    if (!r.last) return OD_BC_DROP;

    if (r.kind == OD_BC_COMMIT && (q->partial[0] != q->attempts || q->partial[1] != 1)) {
        terminate(c, OD_BC_INVALID_COMMIT, now);
        return OD_BC_END;
    }
    q->validating = true;
    return OD_BC_VERIFY;

invalid:
    terminate(c, OD_BC_PROTOCOL, now);
    return OD_BC_END;
}

enum od_bc_reply od_bc_validated(struct od_bc_controller *c, struct od_bc_snapshot s,
                                 struct od_bc_check check, enum od_bc_verdict verdict, uint64_t now)
{
    struct od_bc_challenge *q = &c->challenge;
    if (!c->active || !q->validating || !same(c->owner, check.link) ||
        check.generation != c->generation || check.transaction != q->transaction ||
        check.submission != q->last_id || check.kind != q->expected ||
        check.attempt != q->attempts) return OD_BC_DROP;
    od_bc_tick(c, now);
    if (!q->validating) return OD_BC_DROP;
    discard(q);
    if (check.kind == OD_BC_CONFIRM && verdict == OD_BC_WRONG) {
        od_bc_submit(c, check.link, c->generation, check.submission, OD_BC_MISMATCH_BLOCKED, now);
        return q->phase == OD_BC_CLEANUP ? OD_BC_END : OD_BC_MISMATCH;
    }
    if (verdict != OD_BC_VALID) goto invalid;
    if (check.kind == OD_BC_SHARE) {
        q->expected = OD_BC_CONFIRM;
        return OD_BC_SHARE_B;
    }
    if (check.kind == OD_BC_CONFIRM) {
        od_bc_submit(c, check.link, c->generation, check.submission, OD_BC_VALID_PROOF, now);
        q->expected = OD_BC_COMMIT;
        return OD_BC_CONFIRM_B;
    }
    if (s.locked || s.claimed || s.recovering || s.busy || !s.configured || !s.drawable ||
        s.config_id != c->config_id ||
        !od_bc_arm(c, OD_BC_STORAGE, c->generation)) goto invalid;
    q->phase = OD_BC_COMMITTING;
    q->storage_until = now + 5000;
    return OD_BC_DROP;

invalid:
    terminate(c, check.kind == OD_BC_COMMIT ? OD_BC_INVALID_COMMIT : OD_BC_CRYPTO, now);
    return OD_BC_END;
}

/* Dispatch already decoded controls (version, suite and shape validated)
 * before comparing submission IDs. The connection cursor outlives cleanup. */
struct od_bc_result od_bc_dispatch(struct od_bc_controller *c, struct od_bc_peer *peer, bool direct_ble,
                              struct od_bc_snapshot s, struct od_bc_request r, uint64_t now)
{
    struct od_bc_result out = { .reply = OD_BC_REJECT };
    if (!direct_ble || !r.transaction || !same(peer->link, r.origin)) return out;
    od_bc_tick(c, now);
    struct od_bc_challenge *q = &c->challenge;
    bool owner = c->active && !q->lost && same(c->owner, peer->link);
    if (owner && (q->verification == OD_BC_HANDSHAKE || q->verification == OD_BC_VERIFIED))
        return (struct od_bc_result){.reply = OD_BC_DROP};
    if (r.kind < OD_BC_SHARE && r.submission) return out;
    if (r.kind == OD_BC_DISCOVER || r.kind == OD_BC_START) {
        if (r.kind == OD_BC_DISCOVER && owner) return out;
        uint32_t *high = r.kind == OD_BC_START ? &peer->start_high : &peer->discover_high;
        if (r.transaction <= *high) return (struct od_bc_result){.reply = OD_BC_DROP};
        *high = r.transaction;
        if (r.kind == OD_BC_DISCOVER) {
            out.reply = OD_BC_STATUS;
            out.decision = od_bc_eligibility(c, s, now);
        } else {
            out.decision = od_bc_start(c, s, peer->link, now);
            out.reply = out.decision.reason == OD_BC_ELIGIBLE ? OD_BC_ACCEPTED : OD_BC_REFUSED;
            if (out.reply == OD_BC_ACCEPTED) q->transaction = r.transaction;
        }
        if (out.reply == OD_BC_STATUS) {
            if (out.decision.reason == OD_BC_CHECKING)
                out.auth = c->unresolved && !c->recheck ? OD_BC_AUTH_UNRESOLVED : OD_BC_AUTH_PENDING;
            else if (out.decision.reason == OD_BC_CLAIMED)
                out.auth = c->active || s.auth_busy ? OD_BC_AUTH_PENDING : OD_BC_AUTH_READY;
        }
        peer->update = out.decision.reason == OD_BC_CHECKING ? r.transaction : 0;
        if (peer->update && !c->recheck) {
            ++c->recheck_id;
            c->recheck = true;
            if (!c->active) c->recheck_until = now + 5000;
        }
        return out;
    }
    if (!owner || q->transaction != r.transaction) return (struct od_bc_result){.reply = OD_BC_DROP};
    if (r.kind == OD_BC_CANCEL) {
        if (q->phase < OD_BC_COMMITTING) {
            terminate(c, OD_BC_CANCELLED, now);
            out.reply = OD_BC_END;
        } else out.reply = OD_BC_DROP;
    } else if (r.kind == OD_BC_READINESS) {
        if (q->phase < OD_BC_CLEANUP) out.reply = OD_BC_AUTH_PENDING;
        else if (q->verification == OD_BC_RESERVED) out.reply = OD_BC_AUTH_RESERVED;
        else if (q->durable) out.reply = OD_BC_AUTH_PENDING;
        else if (pending(&c->budget)) out.reply = OD_BC_AUTH_UNRESOLVED;
    } else if (r.kind >= OD_BC_SHARE && r.kind <= OD_BC_COMMIT) {
        out.reply = fragment(c, r, now);
        if (out.reply == OD_BC_VERIFY) {
            out.check = (struct od_bc_check){c->owner, c->generation, q->transaction, q->last_id, r.kind, q->attempts};
            out.message = od_span_make(q->partial, q->used);
        }
    }
    if (out.reply == OD_BC_END) out.decision.seconds = q->end.seconds;
    return out;
}

/* Consume the latest check destination once, after the initiating reply.
 * Reporting the new snapshot must not itself queue another check. */
uint32_t od_bc_update(struct od_bc_controller *c, struct od_bc_peer *peer)
{
    if (c->recheck || (c->active && c->challenge.phase == OD_BC_RECOVERING)) return 0;
    uint32_t transaction = peer->update;
    peer->update = 0;
    return transaction;
}
