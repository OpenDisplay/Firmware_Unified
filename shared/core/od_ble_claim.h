/* Isolated BLE claim controller. Zero on boot, retain across sleep.
 * The caller serializes admission with its snapshot and all operations with
 * publication and callback retirement. No operation retains a borrowed span. */
#ifndef OD_BLE_CLAIM_H
#define OD_BLE_CLAIM_H

#include "od_span.h"
#include <stdbool.h>
#include <stdint.h>

enum { OD_BC_WINDOW_MS = 600000, OD_BC_LIMIT = 3 };
enum od_bc_outcome { OD_BC_PENDING, OD_BC_FAILED, OD_BC_DURABLE };
struct od_bc_entry {
    uint64_t started;
    enum od_bc_outcome outcome;
};
struct od_bc_budget {
    struct od_bc_entry history[OD_BC_LIMIT];
    unsigned count;
    uint64_t cooldown_until;
};

enum od_bc_reason {
    OD_BC_ELIGIBLE, OD_BC_CHECKING, OD_BC_LOCKED, OD_BC_CLAIMED, OD_BC_EXHAUSTED,
    OD_BC_BUSY, OD_BC_MISSING, OD_BC_UNUSABLE, OD_BC_WAIT, OD_BC_UNSUPPORTED
};
struct od_bc_decision {
    enum od_bc_reason reason;
    unsigned seconds;
};
struct od_bc_snapshot {
    bool locked, recovering, claimed, busy, configured, drawable;
    unsigned config_id;
    uint16_t key_gen;
};
struct od_bc_link {
    unsigned handle, instance;
};
enum od_bc_phase { OD_BC_DRAWING, OD_BC_ENTRY, OD_BC_INSTALLING, OD_BC_CLEANUP };
struct od_bc_challenge {
    uint64_t admitted;
    enum od_bc_phase phase;
    unsigned attempts;
    bool accepted, durable, handed;
    uint8_t frag_max;
};
struct od_bc_controller {
    struct od_bc_challenge challenge;
    struct od_bc_budget budget;
    uint64_t generation;
    bool active, recheck, unresolved, reconciling;
    uint64_t writer, unresolved_writer, recheck_id;
    struct od_bc_link owner;
    unsigned config_id;
    uint16_t key_gen;
};

static inline bool od_bc_holds_link(const struct od_bc_controller *c, unsigned tag,
                                    unsigned instance, uint64_t now)
{
    return c && c->active && c->challenge.phase != OD_BC_CLEANUP &&
           instance && c->owner.handle == tag && c->owner.instance == instance &&
           now - c->challenge.admitted < 180000;
}

struct od_bc_decision od_bc_eligibility(const struct od_bc_controller *c, struct od_bc_snapshot s, uint64_t now);
struct od_bc_decision od_bc_start(struct od_bc_controller *c, struct od_bc_snapshot s, struct od_bc_link link, uint64_t now);
struct od_bc_decision od_bc_wait(const struct od_bc_budget *b, uint64_t now);
bool od_bc_resolve(struct od_bc_budget *b, bool durable, uint64_t now);
bool od_bc_storage(struct od_bc_controller *c, uint64_t generation, bool known, bool durable, uint64_t now);
bool od_bc_rechecked(struct od_bc_controller *c, uint64_t generation, uint64_t recheck_id,
                     bool known, bool durable, uint64_t now);
#endif
