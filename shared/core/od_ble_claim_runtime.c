#include "od_ble_claim_runtime.h"
#include "od_ble_claim_service.h"
#include "od_claim_app.h"
#include "od_config_store.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "opendisplay_protocol.h"

/* Ordinary static data survives system-on idle. A cold boot gets neither a
 * live transaction nor a reservation, even when the key survived. */
static struct od_bc_service service;
static struct od_bc_peer peer;
static uint64_t handshake;

static struct od_bc_snapshot snapshot(void)
{
    const bool checking = od_sec2_boot_uncertain() || od_sec2_owner_pending();
    return (struct od_bc_snapshot){
        .locked = !checking && od_sec2_state() == OD_SEC2_LOCKED,
        .recovering = checking,
        .claimed = od_sec2_state() == OD_SEC2_CLAIMED,
        .auth_busy = od_sec2_auth_busy(),
        /* Admission fills these from the current panel. During the hold
         * the controller checks its reservation and this revision again. */
        .configured = service.controller.active,
        .drawable = service.controller.active,
        .config_id = od_config_store_generation()
    };
}

bool od_bc_verifying(void)
{
    return handshake != 0;
}

bool od_bc_finish(bool success)
{
    struct od_bc_controller *c = &service.controller;
    if (!handshake) return false;
    bool live = od_bc_pinned(&service, c->owner);
    bool accepted = od_bc_verified(c, c->owner, handshake, success && live, od_claim_app_now_ms());
    handshake = 0;
    return live && accepted;
}

static void expire(void)
{
    struct od_bc_controller *c = &service.controller;
    if (handshake && (!c->active || c->generation != handshake ||
        c->challenge.verification != OD_BC_HANDSHAKE || !od_bc_pinned(&service, c->owner))) {
        handshake = 0;
        od_sec2_disconnect();
    }
}

bool od_bc_runtime_route(const od_reply_t *rp, od_span_t frame, od_frame_outcome_t *outcome)
{
    struct od_bc_controller *c = &service.controller;
    bool handled = od_bc_route(&service, &peer, snapshot(), rp, frame, outcome);
    expire();
    if (!handled && c->active && c->challenge.verification == OD_BC_HANDSHAKE)
        handshake = c->generation;
    if (!handled && od_sec2_boot_uncertain() && (frame.p[0] || frame.p[1] != CMD_SEC_STATUS)) {
        *outcome = OD_FRAME_REJECTED_FRAME;
        return true;
    }
    return handled;
}

void od_bc_runtime_pump(void)
{
    od_bc_pump(&service, snapshot());
    expire();
    if (!service.controller.active && !service.controller.unresolved && !service.controller.recheck)
        od_sec2_owner_repair();
    if (peer.update) od_bc_recovery_update(&service, &peer, snapshot());
}
