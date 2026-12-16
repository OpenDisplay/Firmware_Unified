/* Decoded P2 requests. The fake scheduler supplies immediate and delayed crypto results. */
#include "od_ble_claim.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); \
} } while (0)

static const struct od_bc_link original = {7, 1}, reused = {7, 2};
struct od_bc_fixture {
    struct od_bc_controller c;
    uint8_t body[OD_BC_BUFFER_BYTES];
    struct od_bc_peer peer;
    struct od_bc_snapshot s;
};

static struct od_bc_fixture boot(void)
{
    struct od_bc_fixture f = {
        .peer.link = original,
        .s = {.configured = true, .drawable = true, .config_id = 9,
              .draw_max_ms = 60000, .cleanup_ms = 60000}
    };
    return f;
}

static struct od_bc_result control(struct od_bc_fixture *f, enum od_bc_kind kind, uint32_t t, uint64_t now)
{
    struct od_bc_request r = {.origin = f->peer.link, .kind = kind, .transaction = t, .last = true};
    if (f->c.active) f->c.challenge.partial = f->body;
    return od_bc_dispatch(&f->c, &f->peer, true, f->s, r, now);
}

static enum od_bc_reply part(struct od_bc_fixture *f, unsigned id, enum od_bc_kind kind, unsigned i,
                       unsigned len, bool last, enum od_bc_verdict verdict, uint64_t now)
{
    uint8_t data[10] = {1, 1};
    if (kind == OD_BC_COMMIT) data[0] = f->c.challenge.attempts;
    struct od_bc_request r = {.origin = f->peer.link, .kind = kind, .transaction = 1,
                        .submission = id, .index = i, .last = last,
                        .chunk = od_span_make(data, len)};
    f->c.challenge.partial = f->body;
    struct od_bc_result result = od_bc_dispatch(&f->c, &f->peer, true, f->s, r, now);
    if (result.reply != OD_BC_VERIFY) return result.reply;
    CHECK(result.message.n == i * 10 + len);
    CHECK(result.message.p[0] == data[0] && result.message.p[result.message.n - 1] == data[len - 1]);
    return od_bc_validated(&f->c, f->s, result.check, verdict, now);
}

static enum od_bc_reply message(struct od_bc_fixture *f, unsigned id, enum od_bc_kind kind,
                          enum od_bc_verdict verdict, uint64_t now)
{
    unsigned size = kind == OD_BC_SHARE ? 65 : kind == OD_BC_CONFIRM ? 32 : 34;
    unsigned i = 0;
    for (; size > 10; ++i, size -= 10)
        CHECK(part(f, id, kind, i, 10, false, verdict, now) == OD_BC_DROP);
    return part(f, id, kind, i, size, true, verdict, now);
}

static struct od_bc_fixture waiting(uint64_t now)
{
    struct od_bc_fixture f = boot();
    CHECK(control(&f, OD_BC_START, 1, 0).reply == OD_BC_ACCEPTED);
    CHECK(od_bc_publish(&f.c, OD_BC_PANEL, f.c.generation, true, now));
    od_bc_tick(&f.c, now);
    CHECK(f.c.challenge.phase == OD_BC_WAITING);
    CHECK(od_bc_remaining(&f.c, now) == 120000);
    CHECK(od_bc_remaining(&f.c, now + 250) == 119750);
    CHECK(od_bc_retire(&f.c, OD_BC_PANEL, f.c.generation, true));
    return f;
}

static void expect_end(struct od_bc_controller *c, enum od_bc_cause cause, unsigned seconds)
{
    struct od_bc_end end = od_bc_take_end(c);
    CHECK(end.cause == cause && end.seconds == seconds);
    CHECK(od_bc_take_end(c).cause == OD_BC_NO_END);
}

static void panel_timing(void)
{
    struct od_bc_fixture f = boot();
    CHECK(control(&f, OD_BC_START, 1, 0).reply == OD_BC_ACCEPTED);
    struct od_bc_fixture late = f;
    CHECK(od_bc_publish(&late.c, OD_BC_PANEL, 1, true, 60001));
    od_bc_tick(&late.c, 60200);
    expect_end(&late.c, OD_BC_DRAW_FAILED, 0);
    CHECK(od_bc_publish(&f.c, OD_BC_PANEL, 1, true, 60000));
    od_bc_tick(&f.c, 60200);
    CHECK(od_bc_remaining(&f.c, 60200) == 119800);
    od_bc_tick(&f.c, 180000);
    expect_end(&f.c, OD_BC_EXPIRED, 0);
}

static void delayed_validation(void)
{
    struct od_bc_fixture f = waiting(1);
    f.c.challenge.partial = f.body;
    const unsigned sizes[] = {65, 32, 34};
    const enum od_bc_reply replies[] = {OD_BC_SHARE_B, OD_BC_CONFIRM_B, OD_BC_DROP};
    for (unsigned i = 0; i < 3; ++i) {
        uint8_t data[65] = {1, 1};
        for (unsigned j = 2; j < sizes[i]; ++j) data[j] = j;
        struct od_bc_request r = {.origin = original, .kind = OD_BC_SHARE + i,
                                  .transaction = 1, .submission = 13};
        struct od_bc_result out;
        for (unsigned pos = 0; pos < sizes[i]; pos += 10) {
            unsigned left = sizes[i] - pos;
            r.index = pos / 10;
            r.last = left <= 10;
            r.chunk = od_span_make(data + pos, r.last ? left : 10);
            out = od_bc_dispatch(&f.c, &f.peer, true, f.s, r, 2 + i * 6000);
            CHECK(out.reply == (r.last ? OD_BC_VERIFY : OD_BC_DROP));
        }
        CHECK(out.message.n == sizes[i] && out.message.p != data);
        for (unsigned j = 0; j < sizes[i]; ++j) CHECK(out.message.p[j] == data[j]);
        uint64_t now = 2 + i * 6000;
        struct od_bc_check wrong = out.check;
        wrong.link = reused;
        CHECK(od_bc_validated(&f.c, f.s, wrong, OD_BC_VALID, now) == OD_BC_DROP);
        wrong = out.check;
        ++wrong.attempt;
        CHECK(od_bc_validated(&f.c, f.s, wrong, OD_BC_VALID, now) == OD_BC_DROP);
        wrong = out.check;
        ++wrong.generation;
        CHECK(od_bc_validated(&f.c, f.s, wrong, OD_BC_VALID, now) == OD_BC_DROP);
        wrong = out.check;
        ++wrong.submission;
        CHECK(od_bc_validated(&f.c, f.s, wrong, OD_BC_VALID, now) == OD_BC_DROP);
        wrong = out.check;
        ++wrong.transaction;
        CHECK(od_bc_validated(&f.c, f.s, wrong, OD_BC_VALID, now) == OD_BC_DROP);
        wrong = out.check;
        wrong.kind = i ? OD_BC_SHARE : OD_BC_CONFIRM;
        CHECK(od_bc_validated(&f.c, f.s, wrong, OD_BC_VALID, now) == OD_BC_DROP);
        CHECK(f.c.challenge.validating && f.c.challenge.used == sizes[i]);
        struct od_bc_fixture expired = f;
        expired.c.challenge.partial = expired.body;
        CHECK(od_bc_validated(&expired.c, f.s, out.check, OD_BC_VALID, 15002) == OD_BC_DROP);
        expect_end(&expired.c, OD_BC_EXPIRED, 0);
        CHECK(!expired.c.challenge.used && !expired.body[0]);
        struct od_bc_fixture cancelled = f;
        CHECK(control(&cancelled, OD_BC_CANCEL, 1, now).reply == OD_BC_END);
        CHECK(od_bc_validated(&cancelled.c, f.s, out.check, OD_BC_VALID, now) == OD_BC_DROP);
        expect_end(&cancelled.c, OD_BC_CANCELLED, 0);
        struct od_bc_fixture lost = f;
        lost.c.challenge.partial = lost.body;
        CHECK(od_bc_disconnect(&lost.c, original, lost.c.generation));
        CHECK(od_bc_validated(&lost.c, f.s, out.check, OD_BC_VALID, now) == OD_BC_DROP);
        CHECK(lost.c.challenge.lost && lost.c.challenge.phase == OD_BC_CLEANUP);
        CHECK(lost.c.slot[OD_BC_STORAGE].state == OD_BC_FREE);
        CHECK(od_bc_validated(&f.c, f.s, out.check, OD_BC_VALID, i < 2 ? now + 6000 : 15001)
              == replies[i]);
        CHECK(!f.c.challenge.validating && !f.c.challenge.used && !f.c.challenge.partial[0]);
    }
    CHECK(f.c.challenge.phase == OD_BC_COMMITTING);
}

static void terminal_causes(void)
{
    struct od_bc_fixture f = waiting(1);
    CHECK(message(&f, 1, OD_BC_SHARE, OD_BC_VALID, 2) == OD_BC_SHARE_B);
    CHECK(part(&f, 1, OD_BC_CONFIRM, 0, 9, false, OD_BC_VALID, 3) == OD_BC_END);
    expect_end(&f.c, OD_BC_PROTOCOL, 0);
    f = waiting(1);
    for (unsigned id = 1; id <= 3; ++id) {
        CHECK(message(&f, id, OD_BC_SHARE, OD_BC_VALID, 2 * id) == OD_BC_SHARE_B);
        CHECK(message(&f, id, OD_BC_CONFIRM, OD_BC_WRONG, 2 * id + 1) ==
              (id < 3 ? OD_BC_MISMATCH : OD_BC_END));
        if (id < 3) {
            CHECK(f.c.challenge.phase == OD_BC_RETRY_PENDING);
            CHECK(od_bc_handoff(&f.c, 1, id, true, 2 * id + 1) == OD_BC_DROP);
        }
    }
    expect_end(&f.c, OD_BC_EXHAUSTED, 0);
}


static void admission(void)
{
    struct od_bc_fixture f = boot();
    od_bc_tick(&f.c, 600000);
    CHECK(!f.c.active && !f.c.budget.count);
    struct od_bc_request r = {.origin = original, .kind = OD_BC_START, .transaction = 1};
    CHECK(od_bc_dispatch(&f.c, &f.peer, false, f.s, r, 600000).reply == OD_BC_REJECT);
    CHECK(control(&f, OD_BC_START, 0, 600000).reply == OD_BC_REJECT);
    f.s.busy = true;
    CHECK(control(&f, OD_BC_DISCOVER, 5, 600000).decision.reason == OD_BC_BUSY);
    CHECK(control(&f, OD_BC_DISCOVER, 5, 600000).reply == OD_BC_DROP);
    CHECK(control(&f, OD_BC_START, 1, 600000).decision.reason == OD_BC_BUSY);
    f.s.busy = false;
    CHECK(control(&f, OD_BC_START, 1, 600000).reply == OD_BC_DROP);
    CHECK(!f.c.budget.count);
    f.s.draw_max_ms = 60001;
    CHECK(control(&f, OD_BC_START, 6, 600000).decision.reason == OD_BC_UNUSABLE);
    f.s.draw_max_ms = 1000;
    CHECK(control(&f, OD_BC_START, 7, 600000).decision.draw_max_ms == 1000);
    CHECK(control(&f, OD_BC_START, 8, 600000).reply == OD_BC_REFUSED);
    CHECK(f.c.challenge.transaction == 7 && f.c.budget.count == 1);
    CHECK(control(&f, OD_BC_CANCEL, 8, 600000).reply == OD_BC_DROP);
    od_bc_tick(&f.c, 601001);
    CHECK(f.c.challenge.phase == OD_BC_CLEANUP && !f.c.challenge.entry_until);
    CHECK(!od_bc_close_claim(&f.c, 1, false, 601002));
    CHECK(od_bc_close_claim(&f.c, 1, true, 601003));
    CHECK(control(&f, OD_BC_START, 8, 601004).reply == OD_BC_DROP);
    CHECK(control(&f, OD_BC_START, 9, 601005).reply == OD_BC_ACCEPTED);
    CHECK(od_bc_publish(&f.c, OD_BC_PANEL, f.c.generation, false, 601006));
    od_bc_tick(&f.c, 601006);
    CHECK(f.c.challenge.phase == OD_BC_CLEANUP && !od_bc_remaining(&f.c, 601006));
    CHECK(od_bc_close_claim(&f.c, 3, true, 601007));
    CHECK(control(&f, OD_BC_START, 10, 601008).reply == OD_BC_ACCEPTED);
    struct od_bc_result ended = control(&f, OD_BC_CANCEL, 10, 601009);
    CHECK(ended.reply == OD_BC_END && ended.decision.seconds == 600);
    expect_end(&f.c, OD_BC_CANCELLED, 600);
    CHECK(od_bc_close_claim(&f.c, 5, true, 601010));
    CHECK(control(&f, OD_BC_START, 11, 601011).decision.seconds == 600);
}

static void fragments(void)
{
    struct od_bc_fixture f = waiting(1);
    CHECK(part(&f, 2, OD_BC_SHARE, 0, 10, false, OD_BC_VALID, 2) == OD_BC_DROP);
    CHECK(f.c.challenge.used == 10 && f.c.challenge.attempts == 1);
    struct od_bc_fixture bad = f;
    CHECK(part(&bad, 2, OD_BC_SHARE, 0, 10, false, OD_BC_VALID, 5001) == OD_BC_DROP);
    od_bc_tick(&bad.c, 5002);
    CHECK(bad.c.challenge.phase == OD_BC_CLEANUP && !bad.c.challenge.used);
    bad = f;
    CHECK(part(&bad, 2, OD_BC_SHARE, 2, 10, false, OD_BC_VALID, 3) == OD_BC_END);
    bad = f;
    CHECK(part(&bad, 2, OD_BC_SHARE, 1, 10, true, OD_BC_VALID, 3) == OD_BC_END);
    bad = f;
    CHECK(part(&bad, 2, OD_BC_CONFIRM, 0, 10, false, OD_BC_VALID, 3) == OD_BC_END);
    bad = f;
    CHECK(part(&bad, 3, OD_BC_SHARE, 0, 10, false, OD_BC_VALID, 3) == OD_BC_END);
    CHECK(bad.c.challenge.attempts == 1);
    bad = f;
    CHECK(control(&bad, OD_BC_CANCEL, 1, 3).reply == OD_BC_END);
    CHECK(!bad.c.challenge.used && !bad.body[0]);
    uint8_t changed[10] = {0};
    struct od_bc_request r = {.origin = reused, .kind = OD_BC_SHARE, .transaction = 1, .submission = 2,
                        .chunk = od_span_make(changed, sizeof changed)};
    CHECK(od_bc_dispatch(&f.c, &f.peer, true, f.s, r, 3).reply == OD_BC_REJECT);
    r.origin = original;
    CHECK(od_bc_dispatch(&f.c, &f.peer, true, f.s, r, 3).reply == OD_BC_END);
    CHECK(f.c.challenge.phase == OD_BC_CLEANUP);
    f = waiting(1);
    CHECK(part(&f, 3, OD_BC_SHARE, 0, 9, false, OD_BC_VALID, 3) == OD_BC_END);
    CHECK(f.c.challenge.attempts == 1);
    f = waiting(1);
    CHECK(part(&f, 3, OD_BC_SHARE, 1, 10, false, OD_BC_VALID, 3) == OD_BC_END);
    CHECK(!f.c.challenge.attempts);
    f = waiting(1);
    CHECK(message(&f, 3, OD_BC_SHARE, OD_BC_ERROR, 3) == OD_BC_END);
    expect_end(&f.c, OD_BC_CRYPTO, 0);
}

static struct od_bc_fixture committing(void)
{
    struct od_bc_fixture f = waiting(100);
    CHECK(message(&f, 9, OD_BC_SHARE, OD_BC_VALID, 101) == OD_BC_SHARE_B);
    CHECK(part(&f, 9, OD_BC_SHARE, 0, 10, false, OD_BC_VALID, 101) == OD_BC_DROP);
    CHECK(message(&f, 9, OD_BC_CONFIRM, OD_BC_VALID, 102) == OD_BC_CONFIRM_B);
    CHECK(part(&f, 9, OD_BC_COMMIT, 0, 10, false, OD_BC_VALID, 103) == OD_BC_DROP);
    CHECK(control(&f, OD_BC_READINESS, 1, 104).reply == OD_BC_AUTH_PENDING);
    CHECK(f.c.challenge.used == 10 && f.c.challenge.progress == 103);
    struct od_bc_fixture bad = f;
    CHECK(control(&bad, OD_BC_CANCEL, 1, 104).reply == OD_BC_END);
    CHECK(part(&bad, 9, OD_BC_COMMIT, 1, 10, false, OD_BC_VALID, 105) == OD_BC_REJECT);
    CHECK(bad.c.slot[OD_BC_STORAGE].state == OD_BC_FREE);
    bad = f;
    CHECK(od_bc_disconnect(&bad.c, original, 1));
    CHECK(part(&bad, 9, OD_BC_COMMIT, 1, 10, false, OD_BC_VALID, 105) == OD_BC_DROP);
    CHECK(bad.c.challenge.phase == OD_BC_CLEANUP && bad.c.slot[OD_BC_STORAGE].state == OD_BC_FREE);
    bad = f;
    bad.s.claimed = true;
    CHECK(message(&bad, 9, OD_BC_COMMIT, OD_BC_VALID, 105) == OD_BC_END);
    bad = f;
    CHECK(message(&bad, 9, OD_BC_COMMIT, OD_BC_WRONG, 105) == OD_BC_END);
    expect_end(&bad.c, OD_BC_INVALID_COMMIT, 0);
    CHECK(message(&f, 9, OD_BC_COMMIT, OD_BC_VALID, 105) == OD_BC_DROP);
    CHECK(control(&f, OD_BC_CANCEL, 1, 106).reply == OD_BC_DROP);
    CHECK(f.c.challenge.phase == OD_BC_COMMITTING);
    CHECK(part(&f, 10, OD_BC_SHARE, 0, 10, false, OD_BC_VALID, 107) == OD_BC_REJECT);
    f.c.challenge.partial = NULL;
    return f;
}

static void recovery(void)
{
    struct od_bc_fixture f = committing();
    CHECK(od_bc_publish(&f.c, OD_BC_STORAGE, 1, true, 108));
    od_bc_tick(&f.c, 109);
    CHECK(f.c.challenge.durable && f.c.challenge.verification == OD_BC_RESERVED);
    CHECK(f.c.budget.history[0].outcome == OD_BC_DURABLE);
    CHECK(!od_bc_publish(&f.c, OD_BC_STORAGE, 1, false, 110));
    CHECK(od_bc_take_end(&f.c).cause == OD_BC_NO_END);
    f = committing();
    CHECK(od_bc_disconnect(&f.c, original, 1));
    CHECK(od_bc_storage(&f.c, 1, true, true, 108));
    CHECK(f.c.challenge.durable && !od_bc_hello(&f.c, reused, 109));
    CHECK(od_bc_close_claim(&f.c, 1, true, 110));
    f = committing();
    CHECK(od_bc_storage(&f.c, 1, false, false, 108));
    CHECK(f.c.challenge.phase == OD_BC_RECOVERING);
    CHECK(od_bc_storage(&f.c, 1, true, false, 109));
    CHECK(!f.c.challenge.durable && f.c.budget.history[0].outcome == OD_BC_FAILED);
    expect_end(&f.c, OD_BC_NO_OWNER, 0);
    f = committing();
    for (unsigned i = 0; i < 3; ++i) {
        od_bc_tick(&f.c, 5104 + i);
        od_bc_tick(&f.c, 10104 + i);
        CHECK(f.c.challenge.phase == OD_BC_COMMITTING && f.c.writer == 1);
        CHECK(f.c.budget.history[0].outcome == OD_BC_PENDING);
        CHECK(od_bc_storage(&f.c, 1, true, true, 10104 + i));
        CHECK(f.c.challenge.durable);
        f = committing();
    }
    CHECK(od_bc_storage(&f.c, 1, false, false, 108));
    od_bc_tick(&f.c, 10104);
    CHECK(f.c.challenge.phase == OD_BC_RECOVERING);
    CHECK(control(&f, OD_BC_READINESS, 1, 10104).reply == OD_BC_AUTH_PENDING);
    CHECK(od_bc_storage(&f.c, 1, false, false, 10105));
    CHECK(control(&f, OD_BC_READINESS, 1, 10105).reply == OD_BC_AUTH_UNRESOLVED);
    expect_end(&f.c, OD_BC_UNRESOLVED, 0);
    CHECK(f.c.slot[OD_BC_STORAGE].state == OD_BC_FREE);
    CHECK(!od_bc_publish(&f.c, OD_BC_STORAGE, 1, true, 10106));
    CHECK(!od_bc_storage(&f.c, 1, true, true, 10106));
    CHECK(od_bc_close_claim(&f.c, 1, true, 10107));
    CHECK(control(&f, OD_BC_DISCOVER, 2, 10108).decision.reason == OD_BC_CHECKING);
    CHECK(control(&f, OD_BC_START, 3, 10109).decision.reason == OD_BC_CHECKING);
    CHECK(!od_bc_update(&f.c, &f.peer));
    CHECK(!od_bc_rechecked(&f.c, 1, 1, true, true, 10110));
    CHECK(od_bc_rechecked(&f.c, 2, 1, false, false, 10111));
    CHECK(!f.c.recheck && f.c.budget.history[0].outcome == OD_BC_PENDING);
    CHECK(od_bc_update(&f.c, &f.peer) == 3 && !od_bc_update(&f.c, &f.peer));
    struct od_bc_result status = control(&f, OD_BC_DISCOVER, 4, 10112);
    CHECK(status.decision.reason == OD_BC_CHECKING && status.auth == OD_BC_AUTH_UNRESOLVED);
    CHECK(!od_bc_rechecked(&f.c, 2, 1, true, false, 10112));
    CHECK(f.c.recheck && f.c.budget.history[0].outcome == OD_BC_PENDING);
    CHECK(od_bc_rechecked(&f.c, 2, 2, true, true, 10113));
    CHECK(f.c.budget.history[0].outcome == OD_BC_DURABLE && !f.c.active);
    CHECK(!od_bc_hello(&f.c, original, 10114));
    CHECK(od_bc_update(&f.c, &f.peer) == 4);
    f.s.claimed = true;
    f.s.auth_busy = true;
    CHECK(control(&f, OD_BC_DISCOVER, 5, 10115).auth == OD_BC_AUTH_PENDING);
    f.s.auth_busy = false;
    CHECK(control(&f, OD_BC_DISCOVER, 6, 10116).auth == OD_BC_AUTH_READY);

    /* A checking reply on a replacement link queues one idle read even
     * if the original transaction is still in immediate reconciliation. */
    f = committing();
    CHECK(od_bc_disconnect(&f.c, original, 1));
    CHECK(od_bc_storage(&f.c, 1, false, false, 108));
    f.peer = (struct od_bc_peer){.link = reused};
    status = control(&f, OD_BC_DISCOVER, 1, 109);
    CHECK(status.decision.reason == OD_BC_CHECKING && status.auth == OD_BC_AUTH_PENDING);
    CHECK(control(&f, OD_BC_START, 2, 110).decision.reason == OD_BC_CHECKING);
    CHECK(f.c.recheck && f.c.recheck_id == 1);
    CHECK(od_bc_storage(&f.c, 1, true, true, 111));
    CHECK(!od_bc_update(&f.c, &f.peer));
    CHECK(od_bc_close_claim(&f.c, 1, true, 112));
    od_bc_tick(&f.c, 113);
    CHECK(f.c.recheck && !f.c.active);
    CHECK(od_bc_rechecked(&f.c, f.c.generation, 1, true, true, 114));
    CHECK(od_bc_update(&f.c, &f.peer) == 2 && !od_bc_update(&f.c, &f.peer));

    f = committing();
    struct od_bc_fixture just_in_time = f;
    CHECK(od_bc_storage(&just_in_time.c, 1, true, true, 289999));
    CHECK(just_in_time.c.challenge.verification == OD_BC_RESERVED);
    od_bc_tick(&f.c, 290000);
    CHECK(f.c.challenge.lost && f.c.challenge.phase == OD_BC_CLEANUP);
    CHECK(od_bc_take_end(&f.c).cause == OD_BC_NO_END);
    CHECK(od_bc_close_claim(&f.c, 1, true, 350000));
    od_bc_tick(&f.c, 400000);
    CHECK(f.c.writer == 1 && !f.c.active && !f.c.unresolved);
    CHECK(f.c.budget.history[0].outcome == OD_BC_PENDING);
    CHECK(control(&f, OD_BC_START, 3, 400001).decision.reason == OD_BC_CHECKING);
    CHECK(!od_bc_rechecked(&f.c, 2, 1, true, false, 400002));
    CHECK(!od_bc_storage(&f.c, 2, true, true, 400003));
    CHECK(od_bc_storage(&f.c, 1, true, true, 400004));
    CHECK(f.c.budget.history[0].outcome == OD_BC_DURABLE && !f.c.active);
    CHECK(!od_bc_hello(&f.c, original, 400005));

    f = boot();
    f.s.recovering = true;
    status = control(&f, OD_BC_DISCOVER, 1, 0);
    CHECK(status.decision.reason == OD_BC_CHECKING && status.auth == OD_BC_AUTH_PENDING);
    f.s.recovering = false;
    od_bc_tick(&f.c, 5000);
    CHECK(!f.c.unresolved && f.c.recheck && !f.c.budget.count);
    CHECK(od_bc_rechecked(&f.c, 0, 1, false, false, 5000));
    CHECK(f.c.unresolved && !f.c.recheck && !f.c.budget.count);
    CHECK(od_bc_update(&f.c, &f.peer) == 1);
    CHECK(control(&f, OD_BC_START, 2, 5001).decision.reason == OD_BC_CHECKING);
    CHECK(!od_bc_rechecked(&f.c, 0, 1, true, true, 5001));
    CHECK(f.c.unresolved && f.c.recheck);
    CHECK(od_bc_rechecked(&f.c, 0, 2, true, false, 5002));
    CHECK(!f.c.budget.count && !f.c.active && !f.c.unresolved);
}

static void occupancy(void)
{
    struct od_bc_fixture f = waiting(60000);
    CHECK(message(&f, 5, OD_BC_SHARE, OD_BC_VALID, 179999) == OD_BC_SHARE_B);
    CHECK(message(&f, 5, OD_BC_CONFIRM, OD_BC_WRONG, 180000) == OD_BC_MISMATCH);
    CHECK(od_bc_handoff(&f.c, 1, 5, false, 187998) == OD_BC_DROP);
    CHECK(f.c.challenge.phase == OD_BC_RETRY_PENDING && f.c.challenge.entry_until == 180000);
    struct od_bc_fixture blocked = f;
    CHECK(od_bc_handoff(&blocked.c, 1, 5, true, 188000) == OD_BC_END);
    CHECK(blocked.c.challenge.entry_until == 180000);
    expect_end(&blocked.c, OD_BC_EXPIRED, 0);
    blocked = f;
    CHECK(od_bc_handoff(&blocked.c, 1, 5, false, 188000) == OD_BC_END);
    expect_end(&blocked.c, OD_BC_EXPIRED, 0);
    CHECK(od_bc_handoff(&f.c, 1, 5, true, 187999) == OD_BC_DROP);
    CHECK(od_bc_handoff(&f.c, 1, 5, true, 188000) == OD_BC_DROP);
    CHECK(f.c.challenge.phase == OD_BC_WAITING && f.c.challenge.entry_until == 219999);
    CHECK(message(&f, 9, OD_BC_SHARE, OD_BC_VALID, 219998) == OD_BC_SHARE_B);
    CHECK(message(&f, 9, OD_BC_CONFIRM, OD_BC_WRONG, 227997) == OD_BC_MISMATCH);
    CHECK(od_bc_handoff(&f.c, 1, 5, true, 227998) == OD_BC_DROP);
    CHECK(od_bc_handoff(&f.c, 1, 11, true, 227998) == OD_BC_DROP);
    CHECK(f.c.challenge.phase == OD_BC_RETRY_PENDING && f.c.challenge.entry_until == 219999);
    CHECK(od_bc_handoff(&f.c, 1, 9, true, 227998) == OD_BC_DROP);
    CHECK(f.c.challenge.entry_until == 259998 && f.c.budget.count == 1);
    CHECK(message(&f, 13, OD_BC_SHARE, OD_BC_VALID, 259997) == OD_BC_SHARE_B);
    CHECK(message(&f, 13, OD_BC_CONFIRM, OD_BC_VALID, 260000) == OD_BC_CONFIRM_B);
    struct od_bc_fixture late = f;
    CHECK(part(&late, 13, OD_BC_COMMIT, 0, 10, false, OD_BC_VALID, 274997) == OD_BC_REJECT);
    CHECK(late.c.challenge.phase == OD_BC_CLEANUP);
    CHECK(message(&f, 13, OD_BC_COMMIT, OD_BC_VALID, 274996) == OD_BC_DROP);
    od_bc_tick(&f.c, 279996);
    CHECK(od_bc_storage(&f.c, 1, true, true, 284995));
    CHECK(control(&f, OD_BC_READINESS, 1, 284995).reply == OD_BC_AUTH_RESERVED);
    struct od_bc_fixture expired = f;
    CHECK(control(&expired, OD_BC_READINESS, 1, 286996).reply == OD_BC_AUTH_PENDING);
    expired.peer.link = reused;
    expired.s.claimed = true;
    CHECK(control(&expired, OD_BC_DISCOVER, 2, 286997).auth == OD_BC_AUTH_PENDING);
    CHECK(od_bc_close_claim(&expired.c, 1, true, 286998));
    CHECK(control(&expired, OD_BC_DISCOVER, 3, 286999).auth == OD_BC_AUTH_READY);
    CHECK(!od_bc_hello(&f.c, reused, 284996));
    CHECK(od_bc_hello(&f.c, original, 286995));
    CHECK(!od_bc_hello(&f.c, original, 286995));
    CHECK(control(&f, OD_BC_READINESS, 1, 286995).reply == OD_BC_DROP);
    CHECK(!od_bc_close_claim(&f.c, 1, true, 286996));
    CHECK(!od_bc_verified(&f.c, original, 0, true, 290000));
    CHECK(od_bc_verified(&f.c, original, 1, true, 292995));
    CHECK(f.c.challenge.cleanup_until == 352995);
    od_bc_tick(&f.c, 352995);
    CHECK(f.c.challenge.cleaned && od_bc_close_claim(&f.c, 1, true, 352995));
    CHECK(!f.c.active && f.c.generation == 2 && 5000 + f.c.challenge.cleanup_until <= 358000);
    f = waiting(10);
    od_bc_tick(&f.c, 358000);
    CHECK(f.c.challenge.cleaned && f.c.challenge.phase == OD_BC_CLEANUP);
}

static void overlapping(void)
{
    struct od_bc_fixture f = committing();
    f.c.challenge.overlap = true;
    CHECK(od_bc_storage(&f.c, 1, true, true, 108));
    CHECK(!od_bc_close_claim(&f.c, 1, true, 109) && f.c.challenge.cleaned);
    struct od_bc_fixture late = f;
    CHECK(!od_bc_hello(&late.c, original, 2109));
    CHECK(od_bc_hello(&f.c, original, 110));
    late = f;
    CHECK(!od_bc_verified(&late.c, original, 1, true, 8109));
    CHECK(od_bc_verified(&f.c, original, 1, false, 111));
    CHECK(!od_bc_hello(&f.c, original, 112));
    CHECK(od_bc_close_claim(&f.c, 1, true, 113));
}

int main(void)
{
    panel_timing();
    delayed_validation();
    terminal_causes();
    admission();
    fragments();
    recovery();
    occupancy();
    overlapping();
    return 0;
}
