#include "od_ble_claim_storage.h"

#include "od_claim_app.h"
#include "od_hal_radio.h"
#include "od_sec2.h"
#include "od_sec2_app.h"

static void clear(volatile uint8_t *p, size_t len)
{
    while (len--) *p++ = 0;
}

void od_bc_store_owner(struct od_bc_controller *c, const uint8_t owner[16])
{
    uint8_t record[OD_SEC2_OS2K_LEN];
    if (!c->active || c->challenge.phase != OD_BC_COMMITTING ||
        c->writer != c->generation || od_sec2_owner_pending()) return;
    if (!od_sec2_owner_begin(c->writer, owner, record)) {
        od_bc_storage(c, c->writer, true, false, od_claim_app_now_ms());
        return;
    }
    enum od_secret_status status = od_hal_secret_put(OD_HAL_SECRET_KEY, record, sizeof record);
    clear(record, sizeof record);
    if (status != OD_SECRET_OK) od_bc_storage(c, c->writer, false, false, od_claim_app_now_ms());
}

/* Each pump visits at most one pair. A write error or an incomplete first
 * lookup starts reconciliation. Only an actual second failure is terminal. */
void od_bc_storage_pump(struct od_bc_controller *c)
{
    const bool advisory = !c->writer;
    if (advisory && (c->active || !c->recheck)) return;
    if (!od_hal_secret_idle()) return;

    struct od_sec2_records records;
    records.key_status = od_hal_secret_lookup(OD_HAL_SECRET_KEY, records.key, sizeof records.key);
    records.state_status = od_hal_secret_lookup(OD_HAL_SECRET_STATE, records.state, sizeof records.state);
    /* Re-scanning would replace the startup digest and overwrite scratch. */
    const bool secrets = od_sec2_boot_secrets();
    const struct SecurityConfig *sec = od_sec2_app_security();
    struct od_sec2_evidence evidence;
    if (od_sec2_owner_pending()) {
        uint64_t expected = advisory ? c->unresolved_writer : c->writer;
        evidence = od_sec2_owner_settle(expected, &records, sec, secrets);
        c->unresolved_writer = evidence.known ? 0 : expected;
        if (evidence.durable) od_claim_app_revoke();
    } else {
        evidence = od_sec2_evaluate(&records, sec, secrets, NULL);
        if (evidence.known) {
            bool claimed = od_sec2_state() == OD_SEC2_CLAIMED;
            evidence.known = od_sec2_owner_refresh(&records, sec, secrets);
            if (evidence.known && !claimed && evidence.state == OD_SEC2_CLAIMED)
                od_claim_app_revoke();
        }
    }
    clear((uint8_t *)&records, sizeof records);
    if (advisory) {
        od_bc_rechecked(c, c->generation, c->recheck_id, evidence.known, evidence.durable,
                        od_claim_app_now_ms());
    } else {
        if (c->active && (od_claim_app_link_id(true) != c->owner.instance ||
            !od_hal_radio_tag_is_live(OD_ORIGIN_BLE, c->owner.handle)))
            od_bc_disconnect(c, c->owner, c->generation);
        od_bc_storage(c, c->writer, evidence.known, evidence.durable, od_claim_app_now_ms());
    }
}
