#ifndef OD_NAMED_STORE_DIAG_H
#define OD_NAMED_STORE_DIAG_H

#include "od_imgstore.h"
#include "od_txq.h"

#if OD_IMGSTORE_GROUPS

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    od_store_info_t info;
    uint8_t reason;
    uint8_t arg;
    bool indexed; /* False for runtime ordinary-only media, including read-only mounts. */
} od_named_store_snapshot_t;

typedef enum {
    OD_NAMED_GROUP_NO_POSSIBLE_MATCH = 0,
    OD_NAMED_GROUP_BOUND_MISMATCH,
    OD_NAMED_GROUP_PENDING,
    OD_NAMED_GROUP_MATCH
} od_named_group_match_t;

typedef struct {
    od_named_group_match_t match;
    bool payload_failed;
    bool restricted;
    int16_t glass_min;
    int16_t glass_max;
    uint16_t error_low;
    uint16_t error_high;
} od_named_group_evidence_t;

typedef struct {
    uint8_t source; /* 0 fresh, 1 unknown or stale, 2 absent or unsupported. */
    int8_t celsius;
} od_named_temperature_t;

/* Copy an already evaluated INFO and diagnostic snapshot without touching storage.
 * The publishing target invalidates it before changing config or medium, and
 * returns false while reevaluating. */
bool od_named_app_store_snapshot(od_named_store_snapshot_t *out);
uint16_t od_named_app_att_mtu(const od_reply_t *owner);

/* Inspect the current qualified sets and a matching integrity hint without panel
 * I/O or a payload scan. PENDING and BOUND_MISMATCH require at least one possible
 * qualified match. False indicates a metadata read error. */
bool od_named_app_group_evidence(const od_imgstore_group_t *group,
                                 od_named_group_evidence_t *out);
/* Read metadata/temperature and estimate resources without probing or reserving. */
od_named_temperature_t od_named_app_sample_temperature(void);
bool od_named_app_group_staging(const od_imgstore_group_t *group);

#ifdef __cplusplus
}
#endif
#endif /* OD_IMGSTORE_GROUPS */
#endif /* OD_NAMED_STORE_DIAG_H */
