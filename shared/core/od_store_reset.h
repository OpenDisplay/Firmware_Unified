#ifndef OD_STORE_RESET_H
#define OD_STORE_RESET_H

#include "od_caps.h"

#if OD_STORE_FACTORY_RESET
#include "od_store_records.h"

#if OD_CAP_STORE_RESET_RETRY || OD_CAP_STORE_RETIRE
#include "od_cmd.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Serialize with all inventory writers. The boot reset caller supplies physical authority
 * only for a newly persisted intent from a physical trigger in the current boot. */
od_store_record_result_t od_store_reset_begin(void);
od_store_record_result_t od_store_reset_finish(bool physical, bool require_intent,
                                               bool *incomplete);

/* Own the approved routes and serialize with all store-record writers through release.
 * Keep all image operations quiescent. A failed acquire holds no resource.
 * No media writes from inventory, probes, or release. */
bool od_store_reset_app_acquire(void);
void od_store_reset_app_release(void);

/* Evaluate all implicit image stores, including internal flash and the ordinary legacy
 * route. Return at most ACTIVE_MAX independently proven provisioning records. A compatible
 * layout or occupied socket is insufficient proof. Other provisioned stores must already
 * have durable ownership or legacy records. If a route might contain a provisioned store
 * without durable evidence and cannot be proven now, return RECOVERY. A successful empty
 * inventory requires that every implicit store is already recorded or unprovisioned. */
uint8_t od_store_reset_app_inventory(od_store_evidence_t out[OD_STORE_RECORD_ACTIVE_MAX],
                                     size_t *count);

#define OD_STORE_RESET_SCAN_END 0xffu

/* Scan the board's approved routes including deconfigured and excluded routes. PENDING
 * supplies fresh evidence and pins that selection until the next probe or release. Fill
 * location/backend even on ABSENT, UNPROVEN, IO or METADATA. SCAN_END ends enumeration. */
uint8_t od_store_reset_app_probe(size_t candidate, od_store_evidence_t *current);

/* Scrub the pinned selection under continuous ownership. Return VERIFIED only after full
 * raw blank verification or verified managed card deletion, and after recovery metadata
 * cleanup. Preserve foreign recovery evidence and unmanaged card content. */
uint8_t od_store_reset_app_scrub(const od_store_evidence_t *current);

#if OD_CAP_STORE_RETIRE
/* Additional fresh evidence of irretrievable absence for this entry after a complete scan. */
bool od_store_reset_app_irretrievably_missing(uint64_t epoch, uint16_t index,
                                             const od_store_record_item_t *entry);
#endif

#if OD_CAP_STORE_RESET_RETRY || OD_CAP_STORE_RETIRE
/* Process a trusted local confirmation on the serialized dispatch pump. The event must
 * explicitly confirm this action and entry for the exact session that presented it. */
bool od_store_reset_confirm(uint8_t sub, const od_reply_t *owner, uint64_t epoch, uint16_t index);

/* Returns zero after durable publication or a wire error. */
uint8_t od_store_reset_recover_entry(uint8_t sub, const od_cmd_ctx_t *ctx,
                                     uint64_t epoch, uint16_t index, bool reply_fits);
void od_store_reset_invalidate_confirmation(void);
#endif

#ifdef __cplusplus
}
#endif
#endif /* OD_STORE_FACTORY_RESET */
#endif /* OD_STORE_RESET_H */
