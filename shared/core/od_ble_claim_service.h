#ifndef OD_BLE_CLAIM_SERVICE_H
#define OD_BLE_CLAIM_SERVICE_H

#include "od_ble_claim.h"
#include "od_claim_crypto.h"
#include "od_dispatch.h"

struct od_bc_output {
    struct od_bc_link link;
    uint32_t transaction;
    uint16_t submission;
    uint8_t kind, length, offset, payload[66];
};

enum od_bc_panel_job { OD_BC_IDLE, OD_BC_CLEAR, OD_BC_CODE, OD_BC_RESTORE, OD_BC_RESTORE_RETRY };
struct od_bc_service {
    struct od_bc_controller controller;
    struct od_claim_crypto crypto;
    struct od_bc_check check;
    struct od_bc_output tx;
    uint32_t remaining;
    enum od_bc_panel_job panel;
    uint64_t panel_completed;
    bool panel_reported, panel_ok;
    unsigned redraws;
    bool readiness, failure_pending;
    bool calculating, cleared, cleanup_started, restored, reported;
};

/* A rejected start leaves no work. Otherwise copy arguments and publish
 * physical completion on the pump. Drain polls buffer release and callback
 * retirement for that job, initiating cancellation when requested. */
bool od_claim_app_panel_start(uint64_t generation, enum od_bc_panel_job job, uint32_t code);
bool od_claim_app_panel_drain(uint64_t generation, enum od_bc_panel_job job, bool cancel);
void od_bc_panel_done(struct od_bc_service *s, uint64_t generation, enum od_bc_panel_job job,
                      bool ok, uint64_t completed);

/* Storage copies the verified key before returning. */
void od_bc_store_owner(uint64_t generation, const uint8_t owner[16]);

/* Source contains the RX tag and connection instance captured at enqueue.
 * False defers the unmodified frame until the current reply has left. */
bool od_bc_receive(struct od_bc_service *s, struct od_bc_peer *peer, od_origin_t origin,
                   struct od_bc_link source, struct od_bc_snapshot snapshot, od_span_t frame);
void od_bc_recovery_update(struct od_bc_service *s, struct od_bc_peer *peer,
                            struct od_bc_snapshot snapshot);
void od_bc_pump(struct od_bc_service *s, struct od_bc_snapshot snapshot);
/* Check at execution, after tag validation and before decrypt or reassembly.
 * The first reserved HELLO consumes its reservation here. */
bool od_bc_permit(struct od_bc_service *s, const od_reply_t *rp, uint32_t instance, od_span_t frame);
bool od_bc_pinned(const struct od_bc_service *s, struct od_bc_link link);

#endif
