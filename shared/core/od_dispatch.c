/* od_dispatch.c -- see od_dispatch.h; the ordering comment there is the specification. */

#include "od_dispatch.h"

#include "od_ble_claim_runtime.h"
#include "od_cmd_app.h"
#include "od_dispatch_ops.h"
#include "od_cfg_policy.h"
#include "od_config_read.h"
#include "od_gate.h"
#include "od_log.h"
#include "od_log_budget.h"
#include "od_nfc.h"
#include "od_pipe.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_store_inventory_app.h"
#include "od_xfer.h"

#include <string.h>

/* THE DECRYPT SCRATCH, owned here. One buffer for the whole command path: the gate opens records
 * into it and the body handed to a handler points into it, so it must outlive the handler and
 * must not be shared with anything that runs inside one. */
static uint8_t s_plain[OD_SEC2_PLAIN_MAX];

#if OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_DEBUG
/* A deferred frame is re-offered on every loop pass. One flag per cause keeps the first command
 * visible without turning an episode -- including alternating opcodes -- into per-frame output. */
static bool s_config_defer_logged;
static bool s_capacity_defer_logged;

static void log_config_deferred(uint16_t cmd)
{
    if (!s_config_defer_logged) {
        od_log_debug("Command 0x%04X deferred while configuration read is active",
                     (unsigned)cmd);
        s_config_defer_logged = true;
    }
}

static void log_capacity_deferred(uint16_t cmd, uint8_t budget)
{
    if (!s_capacity_defer_logged) {
        od_log_debug("Command 0x%04X deferred for response capacity (budget=%u)",
                     (unsigned)cmd, (unsigned)budget);
        s_capacity_defer_logged = true;
    }
}

static void clear_config_deferred(void) { s_config_defer_logged = false; }
static void clear_capacity_deferred(void) { s_capacity_defer_logged = false; }
#else
#define log_config_deferred(cmd_)          ((void)(cmd_))
#define log_capacity_deferred(cmd_, budget_) ((void)(cmd_), (void)(budget_))
#define clear_config_deferred()            ((void)0)
#define clear_capacity_deferred()          ((void)0)
#endif

#if OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_WARN
#define OD_DISPATCH_WARN_INTERVAL_MS 5000u

/* The peer controls all three malformed-input paths. Separate budgets prevent one class from
 * silencing another; `armed` keeps uptime zero from looking like an unused timestamp. */
static od_log_budget_t s_short_budget;
static od_log_budget_t s_oversize_budget;
static od_log_budget_t s_unknown_budget;

static bool warning_allowed(od_log_budget_t *budget)
{
    return od_log_budget_allows(budget, od_sec2_app_now_ms(),
                                OD_DISPATCH_WARN_INTERVAL_MS);
}

static void log_short_frame(unsigned len)
{
    if (warning_allowed(&s_short_budget)) {
        od_log_warn("Command frame is too short (%u B)", (unsigned)len);
    }
}

static void log_oversize_frame(uint16_t cmd, unsigned len, uint16_t ceiling)
{
    if (warning_allowed(&s_oversize_budget)) {
        od_log_warn("Command 0x%04X exceeds dispatch limit (%u > %u B)", (unsigned)cmd,
                    (unsigned)len, (unsigned)ceiling);
    }
}

static void log_unknown_command(uint16_t cmd)
{
    if (warning_allowed(&s_unknown_budget)) {
        od_log_warn("Unknown command 0x%04X", (unsigned)cmd);
    }
}
#else
#define log_short_frame(len_)                    ((void)(len_))
#define log_oversize_frame(cmd_, len_, ceiling_) \
    ((void)(cmd_), (void)(len_), (void)(ceiling_))
#define log_unknown_command(cmd_)                ((void)(cmd_))
#endif

/* Dispatcher ceilings, per origin. BLE's is below the 253-byte value admission so the
 * 245..253 band is a dispatcher NACK rather than a silent transport drop -- a host can discover
 * the first and cannot discover the second. */
#define OD_DISPATCH_MAX_BLE  244u
#define OD_DISPATCH_MAX_LAN  4094u

/* How many response slots one opcode may need, worst case. Under-reserving is the bug that matters:
 * a handler that mutates state and then cannot answer looks to the host exactly like a command
 * that never ran.
 *
 * 0x80 is 2: its ack, then a data NACK when the panel cannot be prepared.
 * 0x81 is 3 because od_pipe_data can emit the data ACK, the END ack AND the refresh status
 * in one call. 0x71 is 2 because it emits the data ack OR calls END, never both. The END opcodes
 * are 2: their own ack, then the post-refresh status -- and that reservation is HELD ACROSS THE
 * REFRESH, which is free here because capacity is a counter rather than a parked slot. */
uint8_t od_dispatch_budget(uint16_t cmd)
{
    switch (cmd) {
#define OD_BUDGET_CASE(cmd_, hook_, budget_) case cmd_: return (uint8_t)(budget_);
        OD_DISPATCH_OPCODE_ROWS(OD_BUDGET_CASE)
#undef OD_BUDGET_CASE
    default:
        return 1u;
    }
}

/* Per-row capacity checks, generated from the same source as route and budget. A named typedef per
 * hook is C99-safe and unique even under the canonical header's pre-C11 static-assert fallback. */
#define OD_ASSERT_ROW_FITS(cmd_, hook_, budget_)                                      \
    typedef char od_dispatch_budget_fits_##hook_[                                     \
        ((budget_) <= (OD_TXQ_SLOTS - 1u)) ? 1 : -1];
OD_DISPATCH_OPCODE_ROWS(OD_ASSERT_ROW_FITS)
#undef OD_ASSERT_ROW_FITS
typedef char od_dispatch_budget_fits_authenticate[(1u <= (OD_TXQ_SLOTS - 1u)) ? 1 : -1];
typedef char od_dispatch_budget_fits_firmware_version[(1u <= (OD_TXQ_SLOTS - 1u)) ? 1 : -1];

static uint16_t origin_ceiling(od_origin_t origin)
{
    return (origin == OD_ORIGIN_BLE) ? OD_DISPATCH_MAX_BLE : OD_DISPATCH_MAX_LAN;
}

/* SECURITY_V2 section 6 rule 1: answered in plaintext in every state, inside a session too. */
static bool od_dispatch_plaintext_set(uint16_t cmd)
{
    return cmd == CMD_AUTHENTICATE || cmd == CMD_SEC_STATUS || cmd == CMD_SEC_CLAIM ||
           cmd == CMD_BLE_CLAIM || cmd == CMD_BLE_CLAIM_V2 ||
           cmd == CMD_SEC_AUTH || cmd == CMD_FIRMWARE_VERSION || cmd == CMD_READ_MSD ||
           cmd == CMD_READ_IDENT;
}

/* THE OVERSIZE REFUSAL, and its bytes are the two donors' rather than this dispatcher's invention:
 * [0xFF][cmd_lo][0xFE]. Firmware_NRF54 (opendisplay_pipe.c:1366) and Firmware_Silabs
 * (opendisplay_pipe.c:1235) both ship exactly that, and DIVERGENCE 1.3 records it.
 *
 * THE SHAPE IS LOAD-BEARING TWICE OVER. A leading 0xFF is the hard-NACK family; a leading 0x00 is
 * the "status carried as data" ACK family (DIVERGENCE 1.1/1.2). And [00][cmd][FF] is ALREADY
 * taken -- it is the decrypt-failure answer -- so emitting it here would leave a host unable to
 * tell "your frame was too big" from "your frame failed to authenticate". Two meanings, one byte
 * string, on a path a host reaches by sending 245..253 bytes.
 *
 * Reserves for itself: this refuses before any budget was claimed, where a one-slot reserve is the
 * whole cost. */
static void refuse_oversize(const od_reply_t *rp, uint16_t cmd)
{
    od_tx_reservation_t r;
    uint8_t frame[3];

    if (od_txq_reserve(1u, &r) != OD_TXQ_OK) {
        return;                       /* nothing to say it with; the host times out */
    }
    frame[0] = RESP_NACK;
    frame[1] = (uint8_t)(cmd & 0xFFu);
    /* 0xFE, and deliberately NOT spelled RESP_AUTH_REQUIRED even though the value matches: this is
     * an error byte inside a hard NACK, not the [00][cmd][FE] auth-required frame. The canonical
     * header names no constant for "frame too long" and is frozen, so the literal stays with this
     * note rather than borrowing a name that means something else. */
    frame[2] = 0xFEu;
    /* SECURITY_V2 9.5: inside a session the refusal is SEALED like every other answer to a gated
     * opcode, so a conforming client, which discards unsealed frames there, sees it instead of
     * waiting out its timeout. Nothing of the refused frame is read to do so. The plaintext set
     * keeps its plaintext answers, and so does a link with no session (it has no key to read a
     * sealed one with). */
    if (od_dispatch_plaintext_set(cmd)) {
        (void)od_reply_plain(&r, rp, frame, sizeof frame);
    } else {
        (void)od_reply_refusal(&r, rp, frame, sizeof frame);
    }
    od_txq_release(&r);
}

/* THE OPCODE MAP, and it is here rather than in each target for a reason that is not tidiness.
 * Two copies of this switch is how one target answers an opcode the other treats as unknown -- and
 * "unknown" is wire-visible: od_frame_policy() gives OD_FRAME_UNKNOWN_OPCODE no activity stamp, so
 * a recognised opcode holds an exclusive link open where an unrecognised one does not. A target
 * supplies target-specific command behaviour through od_cmd_app.h and hardware behaviour through
 * subsystem seams such as od_xfer_app.h; it does not get to invent the routing.
 *
 * Target-owned rows require every target to define their hook, so an incomplete addition is a
 * link error. Promoted rows name their shared state machine directly; capability-off behaviour is
 * compiled into that shared implementation.
 *
 * The plaintext set (0x0043, 0x0044, 0x0046, 0x0050, 0x0054-0x0056) is absent: od_dispatch_frame()
 * answers it before the gate. */
static od_cmd_result_t dispatch_plain(const od_cmd_ctx_t *ctx, uint16_t cmd, od_span_t body)
{
    switch (cmd) {
#define OD_ROUTE_CASE(cmd_, hook_, budget_) case cmd_: return hook_(ctx, body);
        OD_DISPATCH_OPCODE_ROWS(OD_ROUTE_CASE)
#undef OD_ROUTE_CASE
    default:
        return OD_CMD_UNKNOWN;
    }
}

/* An opcode nobody implements is answered [FF][cmd_lo] so a client need not wait out a timeout.
 * PIPE DATA (0x0081) and DEEP_SLEEP (0x0053) are exempt: their senders expect no reply to them,
 * so a NACK would arrive as the answer to the next command. The outcome stays UNKNOWN_OPCODE (no
 * activity stamp). Spends the unit the handler did not. */
static void refuse_unknown(od_tx_reservation_t *r, const od_reply_t *rp, uint16_t cmd)
{
    const uint8_t frame[2] = { RESP_NACK, (uint8_t)(cmd & 0xFFu) };

    if (cmd == CMD_PIPE_WRITE_DATA || cmd == CMD_DEEP_SLEEP) {
        return;
    }
    if (od_dispatch_plaintext_set(cmd)) {
        (void)od_reply_plain(r, rp, frame, sizeof frame);
    } else {
        (void)od_reply_refusal(r, rp, frame, sizeof frame);
    }
}

/* Turn a handler's verdict into the dispatcher's conclusion. One place, because the mapping is
 * policy: UNKNOWN is NOT folded into NACK -- an unrecognised opcode must not stamp activity, or
 * unknown-command traffic keeps an exclusive link alive. */
static od_frame_outcome_t outcome_of(uint16_t cmd, od_cmd_result_t rc)
{
    switch (rc) {
    case OD_CMD_OK:            return OD_FRAME_ACCEPTED;
    case OD_CMD_NACK:          return OD_FRAME_HANDLER_NACK;
    case OD_CMD_AUTH_REJECTED: return OD_FRAME_AUTH_REQUIRED;
    case OD_CMD_UNKNOWN:
        log_unknown_command(cmd);
        return OD_FRAME_UNKNOWN_OPCODE;
    }
    /* No default above, so -Wswitch fails the build on a new od_cmd_result_t. Unreachable. */
    return OD_FRAME_HANDLER_NACK;
}

od_mut_span_t od_dispatch_claim_buffer(void)
{
    if (od_config_read_active() || od_sec2_app_display_busy())
        return od_mut_span_make(NULL, 0);
    return od_sec2_claim_buffer();
}

od_frame_outcome_t od_dispatch_frame(const od_reply_t *rp, od_span_t frame)
{
    od_tx_reservation_t r;
    od_frame_outcome_t outcome;
    od_span_t body;
    bool was_protected = false;
    uint16_t ceiling;
    uint16_t cmd;

    if (rp == NULL) {
        od_log_error("Command frame has no reply target");
        return OD_FRAME_REJECTED_FRAME;
    }
    if (!od_span_has(frame, 2u)) {
        log_short_frame((unsigned)frame.n);
        return OD_FRAME_REJECTED_FRAME;   /* no opcode: nothing to echo, nothing to answer */
    }
    cmd = (uint16_t)(((uint16_t)frame.p[0] << 8) | frame.p[1]);
    body = od_span_drop(frame, 2u);
    ceiling = origin_ceiling(rp->origin);

    /* ---- structural ---- */
    if (frame.n > ceiling && cmd != CMD_SEC_CLAIM && cmd != CMD_BLE_CLAIM &&
        cmd != CMD_BLE_CLAIM_V2 && cmd != CMD_SEC_AUTH) {
        /* Refused by the DISPATCHER, deliberately, rather than dropped by the transport: the band
         * between this and the 253-byte value admission tells a host its frame was too big. */
        log_oversize_frame(cmd, (unsigned)frame.n, ceiling);
        refuse_oversize(rp, cmd);
        return OD_FRAME_REJECTED_FRAME;
    }

    /* ---- tag liveness ---- */
    if (!od_hal_radio_tag_is_live(rp->origin, rp->tag)) {
        /* The peer that sent this is gone. Answering would deliver to whoever inherited the slot. */
        od_log_debug("Command 0x%04X ignored because its reply target is stale", (unsigned)cmd);
        return OD_FRAME_STALE_TAG;
    }

    if (od_txq_auth_pending() || (cmd == CMD_SEC_AUTH && od_txq_depth()))
        return OD_FRAME_DEFERRED;

    if (cmd == CMD_SEC_CLAIM || cmd == CMD_BLE_CLAIM) {
        /* The withdrawn command never enters reassembly, even on a
         * continuation, missing subcommand or an occupied SEC2 buffer. */
        const uint8_t reply[] = {RESP_NACK, (uint8_t)cmd, body.n ? body.p[0] : 0,
            rp->origin == OD_ORIGIN_BLE ? OD_SEC_ERR_UNSUPPORTED : OD_SEC_ERR_WRONG_TRANSPORT};
        if (od_txq_reserve(1, &r) != OD_TXQ_OK) return OD_FRAME_DEFERRED;
        (void)od_reply_plain(&r, rp, reply, sizeof reply);
        od_txq_release(&r);
        return OD_FRAME_AUTH_CONTROL;
    }
#if OD_CAP_BLE_CLAIM
    if (cmd != CMD_SEC_AUTH && od_bc_runtime_route(rp, frame, &outcome)) return outcome;
#endif
    if (cmd == CMD_BLE_CLAIM_V2) {
        if (rp->origin == OD_ORIGIN_BLE && od_sec2_app_link(rp->tag).notify < 7) {
            od_sec2_app_close(rp->tag);
            return OD_FRAME_AUTH_CONTROL;
        }
        const uint8_t sub = body.n ? body.p[0] : 0;
        const bool start = rp->origin == OD_ORIGIN_BLE && sub == OD_BLE_CLAIM_KIND_START;
        const bool submit = sub >= OD_BLE_CLAIM_KIND_SUBMIT_1 && sub <= OD_BLE_CLAIM_KIND_SUBMIT_3;
        const uint8_t error = rp->origin != OD_ORIGIN_BLE ? OD_BLE_CLAIM_ERROR_TRANSPORT :
            submit && body.n == 99 && body.p[1] == 0x80 ? OD_BLE_CLAIM_ERROR_STATE :
            OD_BLE_CLAIM_ERROR_MALFORMED;
        const uint8_t reply[] = {RESP_ACK, CMD_BLE_CLAIM_V2,
            start ? OD_BLE_CLAIM_KIND_REFUSED : OD_BLE_CLAIM_KIND_ERROR, 0x80,
            start ? OD_BLE_CLAIM_REASON_UNSUPPORTED : sub, start ? 0 : error, 0};
        if (od_txq_reserve(1, &r) != OD_TXQ_OK) return OD_FRAME_DEFERRED;
        (void)od_reply_plain(&r, rp, reply, start ? 7 : 6);
        od_txq_release(&r);
        return OD_FRAME_AUTH_CONTROL;
    }

    /* ---- producer conflict, BEFORE reserve and BEFORE decrypt ----
     * A live CONFIG_READ owns the config scratch, and a write reloads through the same buffer;
     * letting one land between two chunks splices two configs into one CRC-valid read-back.
     * Deferring here leaves the replay window and the caller's bytes untouched, which is the whole
     * reason this check cannot move below the gate. */
    if (od_config_read_active() &&
        (cmd == CMD_CONFIG_READ || od_cmd_mutates_config(cmd))) {
        log_config_deferred(cmd);
        return OD_FRAME_DEFERRED;
    }
    if (!od_config_read_active()) {
        clear_config_deferred();
    }

    /* ---- budget and reserve ---- */
    {
        const uint8_t budget = od_dispatch_budget(cmd);

        if (od_txq_reserve(budget, &r) != OD_TXQ_OK) {
            /* No capacity to answer, so the handler must not run: it would mutate state and then
             * be unable to say so. Deferred rather than refused -- the frame is still good. */
            log_capacity_deferred(cmd, budget);
            return OD_FRAME_DEFERRED;
        }
    }
    clear_capacity_deferred();

    /* ---- the plaintext set (SECURITY_V2 section 6 rule 1) ----
     * Answered in plaintext in every state, inside a session too, and never parsed as a record.
     * Everything below has a slot. */
#if OD_CAP_BLE_CLAIM
    if (cmd == CMD_SEC_AUTH && od_bc_runtime_route(rp, frame, &outcome)) {
        od_txq_release(&r);
        return outcome;
    }
#endif
    if (cmd == CMD_AUTHENTICATE || cmd == CMD_SEC_STATUS || cmd == CMD_SEC_AUTH) {
        outcome = od_sec2_command(&r, rp, cmd, body);
        od_txq_release(&r);
        return outcome;
    }
    if (cmd == CMD_FIRMWARE_VERSION || cmd == CMD_READ_MSD
#if OD_CAP_READ_IDENT
        || cmd == CMD_READ_IDENT
#endif
        ) {
        /* DISCOVERY rather than ACCEPTED, so a poll cannot stamp activity and hold the exclusive
         * link indefinitely. */
        const od_cmd_ctx_t ctx = { *rp, &r, (uint16_t)frame.n, false };
        od_cmd_result_t rc;

        od_reply_plain_scope(true);
        if (cmd == CMD_FIRMWARE_VERSION) {
            rc = od_cmd_app_firmware_version(&ctx, body);
        } else if (cmd == CMD_READ_MSD) {
            rc = od_cmd_app_read_msd(&ctx, body);
        } else {
#if OD_CAP_READ_IDENT
            rc = od_cmd_app_read_ident(&ctx, body);
#else
            rc = OD_CMD_UNKNOWN;
#endif
        }
        od_reply_plain_scope(false);
        if (rc == OD_CMD_UNKNOWN) {
            refuse_unknown(&r, rp, cmd);
        }
        od_txq_release(&r);
        return (rc == OD_CMD_OK) ? OD_FRAME_DISCOVERY : outcome_of(cmd, rc);
    }

    /* ---- gate: FE / FD / record open (SECURITY_V2 sections 6, 9.5) ---- */
    {
        const od_gate_result_t g = od_gate_admit(&r, rp, cmd, body, s_plain, sizeof s_plain);
        if (g.outcome != OD_FRAME_ACCEPTED) {
            od_txq_release(&r);
            return g.outcome;
        }
        body = g.body;
        was_protected = g.sealed;
    }

#if OD_CAP_BLE_CLAIM_V2
    if (od_bc_restoring()) {
        const uint8_t busy[] = {RESP_NACK, (uint8_t)cmd, OD_SEC_ERR_BUSY};
        (void)od_reply_refusal(&r, rp, busy, sizeof busy);
        od_txq_release(&r);
        return OD_FRAME_HANDLER_NACK;
    }
#endif

    /* ---- config lock (ManufacturerData CONFIG_READ_ONLY) ----
     * After the gate, so a device that needs a session says so first. Refused before the handler
     * so a chunked write stops at its first frame. */
    if ((cmd == CMD_CONFIG_WRITE || cmd == CMD_CONFIG_CHUNK || cmd == CMD_CONFIG_CLEAR) &&
        od_cfg_policy_read_only()) {
        const uint8_t locked[4] = { RESP_NACK, (uint8_t)(cmd & 0xFFu), OD_ERR_CONFIG_READ_ONLY, 0u };

        (void)od_reply_refusal(&r, rp, locked, cmd == CMD_CONFIG_CLEAR ? 2u : (uint16_t)sizeof locked);
        od_txq_release(&r);
        return OD_FRAME_HANDLER_NACK;
    }

    /* ---- handler ---- */
#if OD_CAP_STORE_INVENTORY
    r.store_reply = cmd == CMD_STORE;
#endif
    {
        const od_cmd_ctx_t ctx = { *rp, &r, (uint16_t)frame.n, was_protected };
        const od_cmd_result_t rc = dispatch_plain(&ctx, cmd, body);
        if (rc == OD_CMD_UNKNOWN) {
            refuse_unknown(&r, rp, cmd);
        }
        od_txq_release(&r);
        return outcome_of(cmd, rc);
    }
}
