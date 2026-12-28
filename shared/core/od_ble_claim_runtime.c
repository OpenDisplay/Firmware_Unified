#include "od_ble_claim_runtime.h"
#include "od_ble_claim_service.h"
#include "od_ble_claim_storage.h"
#include "od_claim_app.h"
#include "od_config_store.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "opendisplay_protocol.h"

#include <string.h>

#if OD_CAP_BLE_CLAIM_V2
static struct od_bc_service service;

static struct od_bc_snapshot snapshot(void)
{
    return (struct od_bc_snapshot){
        .locked = od_sec2_state() == OD_SEC2_LOCKED,
        .recovering = od_sec2_boot_uncertain() || od_sec2_owner_pending(),
        .claimed = od_sec2_state() == OD_SEC2_CLAIMED,
        .config_id = od_config_store_generation(),
        .key_gen = od_sec2_owner_generation()
    };
}

void od_bc_status(const od_reply_t *rp, uint8_t f[19])
{
    uint32_t instance = rp->origin == OD_ORIGIN_BLE ? od_claim_app_link_id(true) : 0;
    struct od_bc_decision d = od_bc_admission(&service, snapshot(), instance, false);
    f[4] |= OD_SEC2_SFLAG_CLAIM_V2;
    if (service.controller.active) f[4] |= OD_SEC2_SFLAG_CONFIG_LOCKED;
    if (d.reason == OD_BC_CHECKING) f[3] = OD_SEC2_STATE_LOCKED;
    f[5] = (uint8_t)d.seconds;
    f[6] = (uint8_t)(d.seconds >> 8);
    f[18] = (uint8_t)d.reason;
}

bool od_bc_restoring(void)
{
    return service.controller.active && service.controller.challenge.phase == OD_BC_CLEANUP;
}

const uint8_t *od_bc_candidate(void)
{
    struct od_bc_controller *c = &service.controller;
    return c->active && c->challenge.phase == OD_BC_INSTALLING &&
           !c->challenge.accepted ? service.crypto.owner : NULL;
}

bool od_bc_uid_matches(const uint8_t uid[8])
{
    return !memcmp(uid, service.crypto.uid, sizeof service.crypto.uid);
}

bool od_bc_accept(void)
{
    struct od_bc_controller *c = &service.controller;
    if (!od_bc_candidate() || od_sec2_state() != OD_SEC2_UNCLAIMED ||
        od_sec2_owner_pending() || od_sec2_owner_generation() != c->key_gen ||
        !od_bc_guard(&service) || od_sec2_install_expired()) return false;
    c->challenge.accepted = true;
    c->writer = c->generation;
    od_bc_store_owner(c, service.crypto.owner);
    od_claim_crypto_abort(&service.crypto);
    return true;
}

void od_bc_auth_reply(uint8_t sub, const uint8_t *reply, unsigned len, uint8_t error)
{
    if (!od_bc_guard(&service)) return;
    uint8_t *p = service.body;
    if (len) memmove(p + 4, reply, len);
    p[0] = error ? RESP_NACK : RESP_ACK;
    p[1] = CMD_SEC_AUTH;
    p[2] = sub;
    p[3] = error ? error : 0x80;
    service.length = 4 + len;
    service.terminal = error && error != OD_SEC_ERR_BUSY;
}

bool od_bc_runtime_route(const od_reply_t *rp, od_span_t frame, od_frame_outcome_t *outcome)
{
    return od_bc_route(&service, snapshot(), rp, frame, outcome);
}

void od_bc_runtime_pump(void)
{
    struct od_bc_controller *c = &service.controller;
    od_bc_pump(&service);
    if (!c->active && !c->writer && !c->unresolved && !c->recheck && !od_claim_app_teardown_pending())
        od_sec2_owner_repair();
}

uint32_t od_bc_runtime_wait_ms(void)
{
    const struct od_bc_controller *c = &service.controller;
    const struct od_bc_challenge *q = &c->challenge;
    if (!c->active || q->phase != OD_BC_ENTRY || q->accepted || c->writer || service.calculating ||
        service.length || service.borrowed || service.panel != OD_BC_IDLE) return 0;
    uint64_t age = od_claim_app_now_ms() - q->admitted;
    return age < OD_BLE_CLAIM_DEADLINE_MS ? OD_BLE_CLAIM_DEADLINE_MS - (uint32_t)age : 0;
}
#else
/* Storage evidence can be rechecked even when claim admission is disabled. */
static struct od_bc_controller recovery;
static uint32_t checked_instance;

bool od_bc_runtime_route(const od_reply_t *rp, od_span_t frame, od_frame_outcome_t *outcome)
{
    if (!od_sec2_boot_uncertain()) return false;
    uint32_t instance = rp->origin == OD_ORIGIN_BLE ? od_claim_app_link_id(true) : 0;
    unsigned cmd = (frame.p[0] << 8) | frame.p[1];
    if (cmd == CMD_SEC_STATUS || (instance && instance != checked_instance)) {
        recovery.recheck = true;
        checked_instance = instance;
    }
    if (cmd == CMD_SEC_STATUS || cmd == CMD_BLE_CLAIM_V2 || cmd == CMD_FIRMWARE_VERSION ||
        cmd == CMD_READ_IDENT || cmd == CMD_READ_MSD) return false;
    *outcome = OD_FRAME_REJECTED_FRAME;
    return true;
}

void od_bc_runtime_pump(void)
{
    if (recovery.recheck) od_bc_storage_pump(&recovery);
    if (!od_sec2_boot_uncertain() && !od_claim_app_teardown_pending()) od_sec2_owner_repair();
}

uint32_t od_bc_runtime_wait_ms(void)
{
    return 0;
}
#endif
