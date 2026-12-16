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
    OD_BC_ELIGIBLE, OD_BC_LOCKED, OD_BC_CHECKING, OD_BC_CLAIMED, OD_BC_BUSY, OD_BC_MISSING,
    OD_BC_UNUSABLE, OD_BC_WAIT
};
struct od_bc_decision {
    enum od_bc_reason reason;
    unsigned seconds, draw_max_ms;
};
/* busy means a competing reservation. The validated configuration revision
 * and timing bounds must stay fixed from admission through cleanup. */
struct od_bc_snapshot {
    bool locked, recovering, claimed, busy, auth_busy;
    bool configured, drawable, overlap;
    unsigned config_id, draw_max_ms, cleanup_ms;
};
struct od_bc_link {
    unsigned handle, instance;
};
enum od_bc_source { OD_BC_LOSS, OD_BC_PANEL, OD_BC_STORAGE, OD_BC_SOURCES };
enum od_bc_state { OD_BC_FREE, OD_BC_ARMED, OD_BC_PUBLISHED, OD_BC_CONSUMED };
struct od_bc_latch {
    uint64_t generation, completed;
    enum od_bc_state state;
    bool success;
};
enum od_bc_phase {
    OD_BC_DRAWING, OD_BC_WAITING, OD_BC_PROVING, OD_BC_RETRY_PENDING, OD_BC_AWAITING_COMMIT,
    OD_BC_COMMITTING, OD_BC_RECOVERING, OD_BC_CLEANUP
};
enum od_bc_verify { OD_BC_NONE, OD_BC_RESERVED, OD_BC_HANDSHAKE, OD_BC_VERIFIED };
enum od_bc_kind {
    OD_BC_DISCOVER, OD_BC_START, OD_BC_CANCEL, OD_BC_READINESS, OD_BC_SHARE, OD_BC_CONFIRM,
    OD_BC_COMMIT
};
enum od_bc_reply {
    OD_BC_DROP, OD_BC_REJECT, OD_BC_STATUS, OD_BC_ACCEPTED, OD_BC_REFUSED, OD_BC_SHARE_B,
    OD_BC_CONFIRM_B, OD_BC_MISMATCH, OD_BC_END, OD_BC_AUTH_PENDING,
    OD_BC_AUTH_RESERVED, OD_BC_AUTH_READY, OD_BC_AUTH_UNRESOLVED, OD_BC_VERIFY
};
enum od_bc_verdict { OD_BC_VALID, OD_BC_WRONG, OD_BC_ERROR };

/* One cursor per live BLE connection, discarded on disconnect. */
struct od_bc_peer {
    struct od_bc_link link;
    uint32_t start_high, discover_high, update;
};
/* Controls have been decoded and checked for shape, version and suite.
 * For submission messages only the common header is decoded before dispatch. */
struct od_bc_request {
    struct od_bc_link origin;
    uint32_t transaction;
    uint16_t submission;
    enum od_bc_kind kind;
    unsigned index;
    bool last;
    od_span_t chunk;
};
enum od_bc_cause {
    OD_BC_NO_END, OD_BC_DRAW_FAILED, OD_BC_EXPIRED, OD_BC_PROTOCOL, OD_BC_CRYPTO,
    OD_BC_EXHAUSTED, OD_BC_CANCELLED, OD_BC_INVALID_COMMIT, OD_BC_NO_OWNER, OD_BC_UNRESOLVED
};
struct od_bc_end {
    enum od_bc_cause cause;
    unsigned seconds;
};
struct od_bc_check {
    struct od_bc_link link;
    uint64_t generation;
    uint32_t transaction;
    uint16_t submission;
    enum od_bc_kind kind;
    unsigned attempt;
};
struct od_bc_result {
    struct od_bc_check check;
    od_span_t message;
    enum od_bc_reply reply, auth; /* Status uses DROP for unavailable. */
    struct od_bc_decision decision;
};
/* The single receive allocation is also large enough for a SEC2 HELLO. */
enum { OD_BC_SHARE_BYTES = 65, OD_BC_CONFIRM_BYTES = 32, OD_BC_COMMIT_BYTES = 34,
       OD_BC_CHUNK_BYTES = 10, OD_BC_BUFFER_BYTES = 82 };
struct od_bc_challenge {
    uint64_t admitted, verify_at, cleanup_until, progress;
    uint32_t transaction;
    unsigned cleanup_ms, used;
    enum od_bc_verify verification;
    enum od_bc_kind expected;
    bool lost, overlap, cleaned, durable, validating;
    struct od_bc_end end;
    /* Bind the SEC2 body after admission and detach before verification. */
    uint8_t *partial;
    enum od_bc_phase phase;
    unsigned attempts;
    uint64_t entry_until, exchange_start;
    uint16_t last_id;
};
struct od_bc_controller {
    struct od_bc_challenge challenge;
    struct od_bc_budget budget;
    uint64_t generation;
    struct od_bc_latch slot[OD_BC_SOURCES];
    bool active, recheck, unresolved;
    bool reconciling;
    uint64_t writer, unresolved_writer, recheck_id;
    struct od_bc_link owner;
    unsigned config_id, draw_max_ms;
};

/* Loop-side timeout checks use the original admission even after retries. */
static inline bool od_bc_holds_link(const struct od_bc_controller *c, unsigned tag,
                                    unsigned instance, uint64_t now)
{
    return c && c->active && !c->challenge.lost && instance && c->owner.handle == tag &&
           c->owner.instance == instance && now - c->challenge.admitted < 358000;
}

enum od_bc_event {
    OD_BC_FIRST_A, OD_BC_INVALID_A, OD_BC_CONTINUATION, OD_BC_INVALID_CONTINUATION,
    OD_BC_MISMATCH_BLOCKED, OD_BC_MISMATCH_SENT, OD_BC_VALID_PROOF
};
struct od_bc_decision od_bc_eligibility(const struct od_bc_controller *c, struct od_bc_snapshot s, uint64_t now);
bool od_bc_resolve(struct od_bc_budget *b, bool durable, uint64_t now);
bool od_bc_arm(struct od_bc_controller *c, enum od_bc_source src, uint64_t generation);
bool od_bc_publish(struct od_bc_controller *c, enum od_bc_source src, uint64_t generation, bool success, uint64_t completed);
bool od_bc_disconnect(struct od_bc_controller *c, struct od_bc_link link, uint64_t generation);
bool od_bc_take(struct od_bc_controller *c, enum od_bc_source src, bool *success);
bool od_bc_retire(struct od_bc_controller *c, enum od_bc_source src, uint64_t generation, bool drained);
struct od_bc_decision od_bc_start(struct od_bc_controller *c, struct od_bc_snapshot s, struct od_bc_link link, uint64_t now);
bool od_bc_release(struct od_bc_controller *c, uint64_t generation);
void od_bc_tick(struct od_bc_controller *c, uint64_t now);
void od_bc_submit(struct od_bc_controller *c, struct od_bc_link link, uint64_t generation,
                   uint16_t id, enum od_bc_event event, uint64_t now);
/* VERIFY exposes the complete message until the next controller operation.
 * Keep only the check token for asynchronous work. A terminal reply or tick
 * exposes one cause and wait through od_bc_take_end before final release. */
struct od_bc_result od_bc_dispatch(struct od_bc_controller *c, struct od_bc_peer *peer, bool direct_ble,
                              struct od_bc_snapshot s, struct od_bc_request r, uint64_t now);
enum od_bc_reply od_bc_validated(struct od_bc_controller *c, struct od_bc_snapshot s,
                                 struct od_bc_check check, enum od_bc_verdict verdict, uint64_t now);
void od_bc_entropy_failed(struct od_bc_controller *c, uint64_t now);
struct od_bc_end od_bc_take_end(struct od_bc_controller *c);
/* Completed panel refresh and Ready handoff can have different timestamps. */
uint32_t od_bc_remaining(const struct od_bc_controller *c, uint64_t now);
bool od_bc_hello(struct od_bc_controller *c, struct od_bc_link link, uint64_t now);
bool od_bc_verified(struct od_bc_controller *c, struct od_bc_link link, uint64_t generation,
                    bool success, uint64_t now);
bool od_bc_storage(struct od_bc_controller *c, uint64_t generation, bool known, bool durable, uint64_t now);
/* Pass drained only after cleanup and callback retirement. The caller
 * retries when verification finishes if cleanup finished first. */
bool od_bc_close_claim(struct od_bc_controller *c, uint64_t generation, bool drained, uint64_t now);
/* MISMATCH requests transmission. Only the first successful BLE handoff
 * reopens entry. A blocked send stays pending under the same deadline. */
enum od_bc_reply od_bc_handoff(struct od_bc_controller *c, uint64_t generation,
                                uint16_t submission, bool accepted, uint64_t now);
/* Pass known=true only on a fresh read after any write is quiescent. */
bool od_bc_rechecked(struct od_bc_controller *c, uint64_t generation, uint64_t recheck_id,
                     bool known, bool durable, uint64_t now);

uint32_t od_bc_update(struct od_bc_controller *c, struct od_bc_peer *peer);
#endif
