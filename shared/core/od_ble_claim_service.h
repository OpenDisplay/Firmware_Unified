#ifndef OD_BLE_CLAIM_SERVICE_H
#define OD_BLE_CLAIM_SERVICE_H

#include "od_ble_claim.h"
#include "od_ble_claim_panel.h"
#include "od_claim_crypto.h"
#include "od_dispatch.h"
#include "od_sec2_frag.h"

struct od_bc_service {
    struct od_bc_controller controller;
    struct od_claim_crypto crypto;
    uint8_t *body;
    unsigned length;
    struct od_sec2_rx rx;
    struct od_bc_link start_link;
    uint8_t start_body[OD_BLE_CLAIM_START_FRAG_LEN];
    uint8_t tx_offset;
    enum od_bc_panel_job panel;
    bool calculating, terminal, borrowed;
    bool panel_done, panel_ok;
    uint64_t completed;
    uint32_t used_instance, checked_instance;
};

struct od_bc_decision od_bc_admission(struct od_bc_service *s, struct od_bc_snapshot snapshot,
                                     uint32_t instance, bool start);
bool od_bc_guard(struct od_bc_service *s);
void od_bc_pump(struct od_bc_service *s);
bool od_bc_route(struct od_bc_service *s, struct od_bc_snapshot snapshot,
                 const od_reply_t *rp, od_span_t frame, od_frame_outcome_t *outcome);

#endif
