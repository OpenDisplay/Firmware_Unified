#ifndef OD_STORE_INVENTORY_APP_H
#define OD_STORE_INVENTORY_APP_H

#include "od_caps.h"

#if OD_CAP_STORE_INVENTORY
#include "od_cmd.h"
#include "od_span.h"
#include "od_store_registry.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t proof;
    uint32_t frame_bytes;
    uint32_t stride_bytes;
    uint32_t region_bytes;
    uint32_t erase_bytes;
    uint16_t flags;
    uint8_t location;
    uint8_t state;
    uint8_t slot_count;
} od_store_inventory_snapshot_t;

enum { OD_STORE_INDEX_DETAIL_SIZE = 18u };

/* Main-loop hooks for board-approved locations. The registry stays valid throughout a command.
 * A snapshot is cached or obtained exclusively through read-only inspection. Never call a mount
 * that can write, recover by writing or access the panel. Use UNKNOWN for insufficient evidence
 * and BLANK only for a raw format sector proven erased under SECTION 12.3. Report the
 * configured physical location even when absent, and only report verified geometry. Snapshot
 * returns zero or a wire error. Report BUSY when contention bars a coherent snapshot.
 *
 * Proof is a nonzero boot-local incarnation for the independently verified physical medium,
 * layout and configuration at this location. Invalidate it before publishing replacement,
 * deconfiguration, reset or uncertain continuity. Never reuse it at this location after
 * invalidation. After detecting STALE, retire the rejected proof from cached and ordinary
 * snapshots so STORE INFO cannot issue it again. Publish a fresh proof only after independent
 * read-only requalification. Zero gives no authority; use it when continuity cannot be proven. Flags
 * SLOT_LIST and SLOT_DETAIL denote actual read operations. ADOPTED requires durable adoption
 * evidence for this proof. ADOPT requires compatible layout, proven identity, live continuity
 * and eligibility under current recovery evidence for an unadopted store. INITIALIZE marks a
 * board-approved raw region in a BLANK, FOREIGN or INCOMPATIBLE state that meets 13.2's proof
 * requirements, also over an earlier adoption; never set it for a current adoption. A target
 * must not set it when the store-record journal is unloadable or BLOCKED or a reset is pending;
 * it reports QUARANTINED instead. Its proof stands for the inspected format sector, recovery state, config, medium, bounds, non-overlap
 * and layout: any change in them publishes a new proof, even when the state stays the same.
 * RESET_REPORT can be enabled only with a durable reader satisfying the canonical owner rules. */
const od_store_registry_t *od_store_inventory_app_registry(void);
uint8_t od_store_inventory_app_snapshot(const od_store_binding_t *binding,
                                        od_store_inventory_snapshot_t *out);

#if OD_STORE_SLIDESHOW
/* Same proof and read eligibility as STORE INFO, using cached evidence only. No probe,
 * mount or media access. Keep this snapshot coherent with the reported navigation state. */
uint8_t od_store_inventory_app_cached_snapshot(const od_store_binding_t *binding,
                                               od_store_inventory_snapshot_t *out);
#endif

/* Open rechecks the exact proof under exclusive read ownership, without legacy selection, panel
 * access or any write to the medium or device metadata. Return zero or a wire error with protocol
 * precedence. On success, hold continuity through all reads and close. Close always releases
 * ownership and reports STALE for invalidated continuity or IO for failed cleanup. A failed open
 * holds no resource. Slot and detail use the ordinary and named 0x0048/0x004E semantics for the
 * selected store. Detail supplies the indexed reply's bytes 2..19, without sampling the panel. */
uint8_t od_store_inventory_app_open(const od_store_binding_t *binding, uint64_t proof);
bool od_store_inventory_app_slot(uint8_t index, od_store_slot_t *out);
bool od_store_inventory_app_detail(uint8_t index, uint8_t out[OD_STORE_INDEX_DETAIL_SIZE]);
uint8_t od_store_inventory_app_close(void);

/* ATT MTU for this live BLE tag. Zero indicates no usable budget. */
uint16_t od_store_inventory_app_att_mtu(const od_reply_t *rp);

#if OD_CAP_STORE_RESET_REPORT
typedef struct {
    uint8_t id;
    uint8_t backend;
    uint8_t outcome;
} od_store_reset_entry_t;

typedef struct {
    uint64_t epoch;
    uint16_t count;
    uint8_t flags;
    od_store_reset_entry_t records[OD_STORE_PAGE_MAX];
} od_store_reset_page_t;

/* Read one coherent durable snapshot. Count is the total number of records. Populate at most
 * capacity records from start, in durable report order. With capacity zero, read metadata only.
 * Zero epoch, flags and count represent an absent report. Return zero or a wire error. */
uint8_t od_store_inventory_app_reset_report(uint16_t start, uint8_t capacity,
                                            od_store_reset_page_t *out);
#endif

/* Connection and SEC2 lifecycle changes expire issued bindings, even if a tag is reused. */
void od_store_inventory_invalidate_bindings(void);

#if OD_CAP_STORE_INITIALIZE
/* Call before sleep. Clears the session's initialization offer; invalidating bindings, a
 * session change or an expired reference clears it too. */
void od_store_initialize_cancel(void);
#endif

/* Routed by the common dispatcher after its reservation and generic gates. */
od_cmd_result_t od_cmd_store(const od_cmd_ctx_t *ctx, od_span_t body);

#ifdef __cplusplus
}
#endif
#endif /* OD_CAP_STORE_INVENTORY */
#endif /* OD_STORE_INVENTORY_APP_H */
