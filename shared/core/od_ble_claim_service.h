#ifndef OD_BLE_CLAIM_SERVICE_H
#define OD_BLE_CLAIM_SERVICE_H

#include "od_ble_claim.h"
#include "od_ble_claim_panel.h"
#include "od_claim_crypto.h"
#include "od_dispatch.h"

struct od_bc_output {
    struct od_bc_link link;
    uint32_t transaction;
    uint16_t submission;
    uint8_t kind, length, offset, payload[66];
};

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
    bool redraw_started, redraw_late; /* local timing evidence until the next admission */
    bool readiness, failure_pending;
    bool calculating, cleared, cleanup_started, restored, reported;
};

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
/* After tag liveness and before reserve/decrypt. True supplies the final
 * frame outcome. One peer per live BLE connection, zero on boot. */
bool od_bc_route(struct od_bc_service *s, struct od_bc_peer *peer, struct od_bc_snapshot snapshot,
                 const od_reply_t *rp, od_span_t frame, od_frame_outcome_t *outcome);
bool od_bc_pinned(const struct od_bc_service *s, struct od_bc_link link);

#endif
