#include "od_ble_claim.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

/* Fake host clock, independent of device uptime. */
struct host {
    uint64_t entry_until;
    unsigned clicks, corrections;
};

static bool click(struct host *h, uint64_t now)
{
    if (now >= h->entry_until || h->clicks != h->corrections) return false;
    ++h->clicks;
    return true;
}

static void editable(struct host *h, unsigned attempt, uint64_t now)
{
    if (attempt != h->clicks || attempt <= h->corrections || attempt >= 3) return;
    h->corrections = attempt;
    if (now + 30000 > h->entry_until) h->entry_until = now + 30000;
}

static const struct od_bc_snapshot working = {
    .configured = true, .drawable = true, .config_id = 7, .draw_max_ms = 18000, .cleanup_ms = 18000
};
static const struct od_bc_link first = {4, 1}, reconnect = {4, 2};

static void expect(struct od_bc_controller *c, struct od_bc_snapshot s, uint64_t now,
                   enum od_bc_reason reason, unsigned seconds)
{
    unsigned char before[sizeof *c];
    memcpy(before, c, sizeof *c);
    struct od_bc_decision d = od_bc_eligibility(c, s, now);
    CHECK(d.reason == reason && d.seconds == seconds && !d.draw_max_ms);
    CHECK(!memcmp(before, c, sizeof *c));
    if (reason != OD_BC_ELIGIBLE) {
        d = od_bc_start(c, s, reconnect, now);
        CHECK(d.reason == reason && d.seconds == seconds && !d.draw_max_ms);
        CHECK(!memcmp(before, c, sizeof *c));
    }
}

static void accept_start(struct od_bc_controller *c, struct od_bc_snapshot s, struct od_bc_link link, uint64_t now)
{
    struct od_bc_decision d = od_bc_start(c, s, link, now);
    CHECK(d.reason == OD_BC_ELIGIBLE && !d.seconds && d.draw_max_ms == s.draw_max_ms);
    CHECK(c->draw_max_ms == d.draw_max_ms);
}

static void finish(struct od_bc_controller *c, bool durable, uint64_t now)
{
    CHECK(od_bc_resolve(&c->budget, durable, now));
    CHECK(od_bc_retire(c, OD_BC_PANEL, c->generation, true));
    CHECK(od_bc_retire(c, OD_BC_LOSS, c->generation, true));
    CHECK(od_bc_release(c, c->generation));
}

static void priority_and_rolling_window(void)
{
    struct od_bc_controller c = {0};
    expect(&c, working, 0, OD_BC_ELIGIBLE, 0);
    accept_start(&c, working, first, 0);
    CHECK(c.active && c.generation == 1 && c.config_id == 7);
    CHECK(c.owner.handle == first.handle && c.owner.instance == first.instance);
    expect(&c, (struct od_bc_snapshot){0}, 1, OD_BC_BUSY, 0);
    finish(&c, false, 10);
    accept_start(&c, working, reconnect, 10);
    finish(&c, true, 20);  /* Durable despite missed verification. */
    struct od_bc_snapshot s = working;
    s.claimed = true;
    expect(&c, s, 20, OD_BC_CLAIMED, 0);
    s.claimed = false;  /* Authenticated release and in-place configuration change. */
    s.config_id++;
    s.draw_max_ms = 45000;
    accept_start(&c, s, first, 21);
    CHECK(c.config_id == s.config_id && c.budget.count == 3);
    expect(&c, s, 22, OD_BC_BUSY, 0);
    finish(&c, false, 100);

    s = (struct od_bc_snapshot){.locked = true, .recovering = true, .claimed = true, .busy = true};
    expect(&c, s, 100, OD_BC_LOCKED, 0);
    s.locked = false;
    expect(&c, s, 100, OD_BC_CHECKING, 0);
    s.recovering = false;
    expect(&c, s, 100, OD_BC_CLAIMED, 0);
    s.claimed = false;
    expect(&c, s, 100, OD_BC_BUSY, 0);
    s.busy = false;
    expect(&c, s, 100, OD_BC_MISSING, 0);
    s.configured = true;
    expect(&c, s, 100, OD_BC_UNUSABLE, 0);
    expect(&c, working, 100, OD_BC_WAIT, 600);
    expect(&c, working, 599999, OD_BC_WAIT, 1);
    expect(&c, working, 600000, OD_BC_ELIGIBLE, 0);
    accept_start(&c, working, first, 600000);
    CHECK(c.budget.count == 3 && c.budget.history[0].started == 10);
    finish(&c, false, 600001);
    expect(&c, working, 600001, OD_BC_WAIT, 1);
    accept_start(&c, working, first, 600010);
    finish(&c, true, 600020);
    s = working;
    s.claimed = true;
    expect(&c, s, 600020, OD_BC_CLAIMED, 0);
    s.claimed = false;  /* Authenticated release. */
    expect(&c, s, 600021, OD_BC_ELIGIBLE, 0);
    uint64_t late = (UINT64_C(1) << 34) + 600020;
    expect(&c, working, late, OD_BC_ELIGIBLE, 0);
    accept_start(&c, working, first, late);
    CHECK(c.budget.count == 1);
}

static void cooldown_and_recovery(void)
{
    struct od_bc_controller c = {0};
    uint64_t t = UINT32_MAX - 100;
    for (unsigned i = 0; i < 2; ++i) {
        accept_start(&c, working, first, t);
        finish(&c, false, t);
    }
    accept_start(&c, working, first, t + 1);
    struct od_bc_controller unresolved = c;
    CHECK(od_bc_resolve(&c.budget, false, t + 50));
    CHECK(!od_bc_resolve(&c.budget, false, t + 100));
    expect(&c, working, t + 20000, OD_BC_BUSY, 0); /* Cleanup overlaps cooldown. */
    CHECK(od_bc_retire(&c, OD_BC_PANEL, c.generation, true));
    CHECK(od_bc_retire(&c, OD_BC_LOSS, c.generation, true));
    CHECK(od_bc_release(&c, c.generation));
    expect(&c, working, t + 20050, OD_BC_WAIT, 580);
    struct od_bc_controller wake = c; /* Retained RAM and elapsed sleep time. */
    expect(&wake, working, t + 600049, OD_BC_WAIT, 1);
    expect(&wake, working, t + 600050, OD_BC_ELIGIBLE, 0);
    CHECK(!wake.active && wake.budget.count == 3);
    c = (struct od_bc_controller){0}; /* Actual restart. */
    expect(&c, working, 0, OD_BC_ELIGIBLE, 0);
    CHECK(!od_bc_resolve(&c.budget, false, 1));
    CHECK(od_bc_arm(&c, OD_BC_STORAGE, c.generation));
    expect(&c, working, 1, OD_BC_CHECKING, 0);

    c = unresolved;
    uint64_t old = c.generation;
    CHECK(od_bc_retire(&c, OD_BC_PANEL, old, true));
    CHECK(od_bc_retire(&c, OD_BC_LOSS, old, true));
    CHECK(od_bc_release(&c, old));
    uint64_t later = t + 900000;
    expect(&c, working, later, OD_BC_CHECKING, 0);
    CHECK(od_bc_arm(&c, OD_BC_STORAGE, c.generation));
    CHECK(!od_bc_publish(&c, OD_BC_STORAGE, old, true, 0));
    CHECK(od_bc_publish(&c, OD_BC_STORAGE, c.generation, false, 0));
    bool success;
    CHECK(od_bc_take(&c, OD_BC_STORAGE, &success) && !success);
    CHECK(od_bc_retire(&c, OD_BC_STORAGE, c.generation, true));
    expect(&c, working, later, OD_BC_CHECKING, 0); /* Inconclusive read. */
    struct od_bc_controller found = c;
    CHECK(od_bc_resolve(&found.budget, true, later));
    struct od_bc_snapshot s = working;
    s.claimed = true;
    expect(&found, s, later, OD_BC_CLAIMED, 0);
    CHECK(!od_bc_resolve(&found.budget, false, later + 1));
    s.claimed = false;  /* Authenticated release. */
    expect(&found, s, later + 1, OD_BC_ELIGIBLE, 0);
    CHECK(od_bc_resolve(&c.budget, false, later));
    expect(&c, working, later, OD_BC_WAIT, 600);
    expect(&c, working, later + 600000, OD_BC_ELIGIBLE, 0);
}

static void callbacks(void)
{
    struct od_bc_controller c = {0};
    bool ok;
    CHECK(!od_bc_arm(&c, OD_BC_PANEL, 0));
    accept_start(&c, working, first, 0);
    uint64_t old = c.generation;
    CHECK(od_bc_disconnect(&c, first, old));
    CHECK(!od_bc_release(&c, old));
    CHECK(od_bc_take(&c, OD_BC_LOSS, &ok) && !ok);
    CHECK(!od_bc_take(&c, OD_BC_LOSS, &ok));
    CHECK(!od_bc_retire(&c, OD_BC_PANEL, old, false));
    finish(&c, false, 1);
    CHECK(c.generation == old + 1);
    CHECK(!od_bc_publish(&c, OD_BC_PANEL, old, true, 0));
    accept_start(&c, working, reconnect, 1);
    uint64_t g = c.generation;
    CHECK(g == old + 2);
    CHECK(!od_bc_disconnect(&c, first, g));
    CHECK(!od_bc_disconnect(&c, (struct od_bc_link){5, 2}, g));
    CHECK(!od_bc_disconnect(&c, reconnect, old));
    CHECK(!od_bc_take(&c, OD_BC_LOSS, &ok));
    CHECK(!od_bc_arm(&c, OD_BC_STORAGE, old));
    CHECK(!od_bc_retire(&c, OD_BC_PANEL, old, true));
    CHECK(!od_bc_arm(&c, OD_BC_PANEL, g));
    CHECK(!od_bc_publish(&c, OD_BC_PANEL, old, true, 0));
    CHECK(od_bc_publish(&c, OD_BC_PANEL, g, false, 0));
    CHECK(!od_bc_publish(&c, OD_BC_PANEL, old, true, 0));
    CHECK(!od_bc_publish(&c, OD_BC_PANEL, g, true, 0));
    CHECK(!od_bc_retire(&c, OD_BC_PANEL, g, true));
    CHECK(od_bc_take(&c, OD_BC_PANEL, &ok) && !ok);
    CHECK(!od_bc_arm(&c, OD_BC_PANEL, g));
    CHECK(!od_bc_retire(&c, OD_BC_PANEL, g, false));
    CHECK(od_bc_retire(&c, OD_BC_PANEL, g, true));
    CHECK(!od_bc_publish(&c, OD_BC_PANEL, g, true, 0));
    CHECK(od_bc_arm(&c, OD_BC_PANEL, g));
    CHECK(od_bc_arm(&c, OD_BC_STORAGE, g));
    CHECK(od_bc_disconnect(&c, reconnect, g));
    CHECK(od_bc_publish(&c, OD_BC_STORAGE, g, true, 0));
    CHECK(od_bc_publish(&c, OD_BC_PANEL, g, false, 0));
    CHECK(od_bc_take(&c, OD_BC_LOSS, &ok) && !ok);
    CHECK(od_bc_take(&c, OD_BC_PANEL, &ok) && !ok);
    CHECK(od_bc_take(&c, OD_BC_STORAGE, &ok) && ok);
    CHECK(od_bc_resolve(&c.budget, ok, 10));
    CHECK(od_bc_retire(&c, OD_BC_LOSS, g, true));
    CHECK(od_bc_retire(&c, OD_BC_PANEL, g, true));
    CHECK(!od_bc_release(&c, g));
    CHECK(od_bc_retire(&c, OD_BC_STORAGE, g, true));
    CHECK(!od_bc_release(&c, old));
    CHECK(od_bc_release(&c, g));
    CHECK(!od_bc_release(&c, c.generation));
}

static void ready(struct od_bc_controller *c, uint64_t now)
{
    CHECK(od_bc_publish(c, OD_BC_PANEL, c->generation, true, now));
    od_bc_tick(c, now);
    CHECK(c->challenge.phase == OD_BC_WAITING && c->challenge.entry_until == now + 120000);
    CHECK(od_bc_retire(c, OD_BC_PANEL, c->generation, true));
}

static void late_corrections(void)
{
    struct od_bc_controller c = {0};
    struct host h = {.entry_until = 119000}; /* Ready at 1 s, less both transit allowances. */
    accept_start(&c, working, first, 0);
    uint64_t g = c.generation;
    ready(&c, 0);
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t m = 119000 + i * 31000;
        uint64_t id = 7 + i * 10;
        CHECK(click(&h, m - 1000) && !click(&h, m - 999));
        od_bc_submit(&c, first, g, id, OD_BC_FIRST_A, m - 500);
        od_bc_submit(&c, first, g, id, OD_BC_FIRST_A, m - 400);
        od_bc_submit(&c, first, g, id, OD_BC_CONTINUATION, m - 300);
        od_bc_submit(&c, first, g, id - 1, OD_BC_VALID_PROOF, m - 200);
        CHECK(c.challenge.phase == OD_BC_PROVING && c.challenge.exchange_start == m - 500);
        CHECK(c.challenge.attempts == i + 1 && c.challenge.last_id == id);
        od_bc_submit(&c, first, g, id, OD_BC_MISMATCH_SENT, m);
        CHECK(c.challenge.phase == OD_BC_WAITING && c.challenge.entry_until == m + 32000);
        od_bc_submit(&c, first, g, id, OD_BC_MISMATCH_SENT, m + 100);
        od_bc_submit(&c, first, g, id, OD_BC_FIRST_A, m + 200);
        od_bc_submit(&c, first, g, id - 1, OD_BC_FIRST_A, m + 300);
        CHECK(c.challenge.phase == OD_BC_WAITING && c.challenge.attempts == i + 1);
        CHECK(c.challenge.entry_until == m + 32000);
        editable(&h, i + 1, m + 1000);
        editable(&h, i + 1, m + 2000);
        CHECK(h.entry_until == m + 31000);
        CHECK(c.owner.handle == first.handle && c.owner.instance == first.instance);
        CHECK(c.generation == g && c.slot[OD_BC_PANEL].state == OD_BC_FREE && c.budget.count == 1);
    }
    struct od_bc_controller expired = c;
    struct host expired_host = h;
    CHECK(!click(&expired_host, 181000));
    od_bc_submit(&expired, first, g, 99, OD_BC_FIRST_A, 182000);
    CHECK(expired.challenge.phase == OD_BC_CLEANUP && expired.challenge.attempts == 2);
    CHECK(click(&h, 180999));
    od_bc_submit(&c, first, g, 99, OD_BC_FIRST_A, 181999);
    CHECK(c.challenge.phase == OD_BC_PROVING && c.challenge.attempts == 3);
    struct od_bc_controller correct = c;
    od_bc_submit(&correct, first, g, 99, OD_BC_VALID_PROOF, 196998);
    CHECK(correct.challenge.phase == OD_BC_AWAITING_COMMIT);
    od_bc_tick(&correct, 196999);
    CHECK(correct.challenge.phase == OD_BC_CLEANUP);
    struct od_bc_controller third = c;
    od_bc_submit(&third, first, g, 99, OD_BC_MISMATCH_SENT, 182000);
    CHECK(third.challenge.phase == OD_BC_CLEANUP && third.challenge.attempts == 3);
    od_bc_submit(&c, first, g, 99, OD_BC_MISMATCH_SENT, 191000);
    CHECK(c.challenge.phase == OD_BC_CLEANUP && c.budget.history[0].outcome == OD_BC_FAILED);
    editable(&h, 3, 191001);
    CHECK(!click(&h, 191002));
    od_bc_submit(&c, first, g, 100, OD_BC_FIRST_A, 191002);
    CHECK(c.challenge.phase == OD_BC_CLEANUP && c.challenge.attempts == 3);
}

static void submission_errors(void)
{
    struct od_bc_controller c = {0};
    uint64_t t = UINT32_MAX - 100;
    accept_start(&c, working, first, t);
    uint64_t g = c.generation;
    struct od_bc_controller bad = c;
    od_bc_submit(&bad, first, g, 0, OD_BC_FIRST_A, t);
    CHECK(bad.challenge.phase == OD_BC_CLEANUP && !bad.challenge.attempts);
    ready(&c, t);
    bad = c;
    od_bc_submit(&bad, first, g, 0, OD_BC_CONTINUATION, t);
    CHECK(bad.challenge.phase == OD_BC_CLEANUP && !bad.challenge.attempts);
    bad = c;
    od_bc_submit(&bad, first, g, 0, OD_BC_INVALID_A, t);
    CHECK(bad.challenge.phase == OD_BC_CLEANUP && bad.challenge.attempts == 1);
    od_bc_submit(&c, first, g, 0, OD_BC_FIRST_A, t);
    CHECK(c.challenge.phase == OD_BC_PROVING && c.challenge.attempts == 1);
    bad = c;
    od_bc_submit(&bad, first, g, 0, OD_BC_INVALID_CONTINUATION, t);
    CHECK(bad.challenge.phase == OD_BC_CLEANUP && bad.challenge.attempts == 1);
    CHECK(bad.budget.history[0].outcome == OD_BC_FAILED);
    bad = c;
    od_bc_submit(&bad, first, g, 0, OD_BC_INVALID_A, t);
    CHECK(bad.challenge.phase == OD_BC_CLEANUP && bad.challenge.attempts == 1);
    bad = c;
    od_bc_submit(&bad, first, g, 1, OD_BC_FIRST_A, t);
    CHECK(bad.challenge.phase == OD_BC_CLEANUP && bad.challenge.attempts == 1);
    bad = c;
    od_bc_submit(&bad, first, g, 0, OD_BC_VALID_PROOF, t);
    od_bc_submit(&bad, first, g, 1, OD_BC_FIRST_A, t);
    CHECK(bad.challenge.phase == OD_BC_CLEANUP && bad.challenge.attempts == 1);
    bad = c;
    od_bc_submit(&bad, first, g, 0, OD_BC_FIRST_A, t + 1000);
    od_bc_submit(&bad, first, g, 0, OD_BC_MISMATCH_SENT, t + 8001);
    CHECK(bad.challenge.phase == OD_BC_CLEANUP && bad.challenge.entry_until == t + 120000);
    od_bc_submit(&c, first, g, 0, OD_BC_MISMATCH_BLOCKED, t + 7000);
    CHECK(c.challenge.phase == OD_BC_RETRY_PENDING);
    bad = c;
    od_bc_tick(&bad, t + 8001);
    CHECK(bad.challenge.phase == OD_BC_CLEANUP && bad.challenge.entry_until == t + 120000);
    od_bc_submit(&c, first, g, 0, OD_BC_INVALID_A, t + 7500);
    od_bc_submit(&c, first, g, 0, OD_BC_INVALID_CONTINUATION, t + 7600);
    CHECK(c.challenge.phase == OD_BC_RETRY_PENDING && c.challenge.attempts == 1);
    od_bc_submit(&c, first, g, 0, OD_BC_MISMATCH_SENT, t + 8000);
    od_bc_submit(&c, first, g, 0, OD_BC_INVALID_CONTINUATION, t + 8000);
    CHECK(c.challenge.phase == OD_BC_WAITING && c.challenge.entry_until == t + 120000);
    struct host h = {.entry_until = 119000};
    CHECK(click(&h, 1));
    editable(&h, 1, 9000);
    CHECK(h.entry_until == 119000 && click(&h, 9000));
    bad = c;
    od_bc_submit(&bad, first, g, 1, OD_BC_CONTINUATION, t + 8000);
    CHECK(bad.challenge.phase == OD_BC_CLEANUP && bad.challenge.attempts == 1);
    od_bc_submit(&c, first, g, 1, OD_BC_FIRST_A, t + 119999);
    od_bc_submit(&c, first, g, 1, OD_BC_MISMATCH_SENT, t + 120001);
    CHECK(c.challenge.phase == OD_BC_WAITING && c.challenge.entry_until == t + 152001);

    CHECK(od_bc_disconnect(&c, first, g));
    od_bc_submit(&c, first, g, 3, OD_BC_FIRST_A, t + 120002);
    CHECK(c.challenge.phase == OD_BC_CLEANUP && c.challenge.attempts == 2);
    CHECK(od_bc_retire(&c, OD_BC_LOSS, g, true) && od_bc_release(&c, g));
    accept_start(&c, working, reconnect, t + 120003);
    ready(&c, t + 120004);
    od_bc_submit(&c, first, c.generation, 77, OD_BC_FIRST_A, t + 120005);
    od_bc_submit(&c, reconnect, g, 77, OD_BC_CONTINUATION, t + 120005);
    CHECK(!od_bc_disconnect(&c, first, g));
    CHECK(!c.challenge.attempts && c.challenge.phase == OD_BC_WAITING);
    od_bc_submit(&c, reconnect, c.generation, 0, OD_BC_FIRST_A, t + 120006);
    od_bc_submit(&c, reconnect, g, 0, OD_BC_INVALID_CONTINUATION, t + 120006);
    CHECK(c.challenge.phase == OD_BC_PROVING && c.challenge.attempts == 1);
}

int main(void)
{
    priority_and_rolling_window();
    cooldown_and_recovery();
    callbacks();
    late_corrections();
    submission_errors();
    return 0;
}
