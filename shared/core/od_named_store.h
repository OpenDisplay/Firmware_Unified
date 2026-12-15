/* Internal command admission for the opt-in raw named store. */
#ifndef OD_NAMED_STORE_H
#define OD_NAMED_STORE_H

#include "od_imgstore.h"

#if OD_IMGSTORE_GROUPS
#include "od_cmd.h"

#ifdef __cplusplus
extern "C" {
#endif

od_cmd_result_t od_named_preload(const od_cmd_ctx_t *ctx, od_span_t body);
int od_named_take_ordinary_arm(const od_reply_t *owner);
void od_named_clear_arm(const od_reply_t *owner);
void od_named_invalidate_arms(void);
void od_named_drop_closed_ble_arm(uint32_t live_tag);
bool od_named_allows_ordinary(uint8_t slot);

/* No panel I/O in these queries. Busy includes the panel, raw SPI and an unavailable
 * backend/config lock. */
bool od_named_app_busy(void);
bool od_named_app_writable(void);

#ifdef __cplusplus
}
#endif
#endif /* OD_IMGSTORE_GROUPS */
#endif /* OD_NAMED_STORE_H */
