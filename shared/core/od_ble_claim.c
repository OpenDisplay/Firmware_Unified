#include "od_ble_claim.h"

static bool pending(const struct od_bc_budget *b)
{
    return b->count && b->history[b->count - 1].outcome == OD_BC_PENDING;
}

struct od_bc_decision od_bc_wait(const struct od_bc_budget *b, uint64_t now)
{
    uint64_t wait = b->cooldown_until > now ? b->cooldown_until - now : 0;
    if (b->count == OD_BC_LIMIT) {
        uint64_t age = now - b->history[0].started;
        if (age < OD_BC_WINDOW_MS && OD_BC_WINDOW_MS - age > wait) wait = OD_BC_WINDOW_MS - age;
    }
    return (struct od_bc_decision){wait ? OD_BC_WAIT : OD_BC_ELIGIBLE, (unsigned)((wait + 999) / 1000)};
}

struct od_bc_decision od_bc_eligibility(const struct od_bc_controller *c, struct od_bc_snapshot s, uint64_t now)
{
    const struct od_bc_budget *b = &c->budget;
    if (s.recovering || c->recheck || c->unresolved || c->writer || (!c->active && pending(b)))
        return (struct od_bc_decision){.reason = OD_BC_CHECKING};
    if (s.locked) return (struct od_bc_decision){.reason = OD_BC_LOCKED};
    if (s.claimed) return (struct od_bc_decision){.reason = OD_BC_CLAIMED};
    if (s.key_gen == UINT16_MAX) return (struct od_bc_decision){.reason = OD_BC_EXHAUSTED};
    if (c->active || s.busy) return (struct od_bc_decision){.reason = OD_BC_BUSY};
    if (!s.configured) return (struct od_bc_decision){.reason = OD_BC_MISSING};
    if (!s.drawable)
        return (struct od_bc_decision){.reason = OD_BC_UNUSABLE};

    return od_bc_wait(b, now);
}

bool od_bc_resolve(struct od_bc_budget *b, bool durable, uint64_t now)
{
    if (!pending(b)) return false;
    b->history[b->count - 1].outcome = durable ? OD_BC_DURABLE : OD_BC_FAILED;
    if (b->count == OD_BC_LIMIT && now - b->history[0].started < OD_BC_WINDOW_MS &&
        b->history[0].outcome == OD_BC_FAILED &&
        b->history[1].outcome == OD_BC_FAILED && !durable)
        b->cooldown_until = now + OD_BC_WINDOW_MS;
    return true;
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
    c->challenge = (struct od_bc_challenge){.phase = OD_BC_DRAWING, .admitted = now};
    c->owner = link;
    c->config_id = s.config_id;
    c->key_gen = s.key_gen;
    return d;
}

bool od_bc_storage(struct od_bc_controller *c, uint64_t generation, bool known, bool durable, uint64_t now)
{
    if (!generation || generation != c->writer) return false;
    if (!known && !c->reconciling) {
        c->reconciling = true;
        return true;
    }
    c->writer = 0;
    c->reconciling = false;
    c->unresolved = !known;
    if (known) od_bc_resolve(&c->budget, durable, now);
    if (c->active && c->challenge.phase == OD_BC_INSTALLING)
        c->challenge.durable = known && durable;
    return true;
}

bool od_bc_rechecked(struct od_bc_controller *c, uint64_t generation, uint64_t recheck_id,
                     bool known, bool durable, uint64_t now)
{
    if (c->active || generation != c->generation || !c->recheck ||
        recheck_id != c->recheck_id || c->writer) return false;
    c->recheck = false;
    c->unresolved = !known;
    if (known) od_bc_resolve(&c->budget, durable, now);
    return true;
}
