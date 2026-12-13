/* Internal command admission for the opt-in raw named store. */
#ifndef OD_NAMED_STORE_H
#define OD_NAMED_STORE_H

#include "od_imgstore.h"

#if OD_IMGSTORE_GROUPS
#include "od_cmd.h"
#include "od_epd_cfg.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OD_NAMED_MODE_OK,
    OD_NAMED_MODE_IO,
    OD_NAMED_MODE_ABSENT,
    OD_NAMED_MODE_SEQUENCE,
    OD_NAMED_MODE_UNSUPPORTED,
} od_named_mode_status_t;

typedef struct {
    od_imgstore_group_t group;
    bool compression; /* Display transmission_modes bit 0 and a usable inflater. */
} od_named_mode_t;

od_cmd_result_t od_named_preload(const od_cmd_ctx_t *ctx, od_span_t body);
od_cmd_result_t od_named_start(const od_cmd_ctx_t *ctx, od_span_t body);
bool od_named_has_arm(const od_reply_t *owner);
int od_named_take_ordinary_arm(const od_reply_t *owner);
void od_named_clear_arm(const od_reply_t *owner);
void od_named_invalidate_arms(void);
void od_named_drop_closed_ble_arm(uint32_t live_tag);
bool od_named_allows_ordinary(uint8_t slot);

/* No panel I/O in these queries. Busy includes the panel, raw SPI and an unavailable
 * backend/config lock. For named requests writable also requires proved raw media. */
bool od_named_app_busy(void);
bool od_named_app_writable(bool named);
od_epd_cfg_view_t od_named_app_view(void);
od_named_mode_status_t od_named_app_mode(uint8_t mode, od_epd_cfg_view_t view,
                                         uint32_t generation, od_named_mode_t *out);
bool od_named_app_fits(const od_imgstore_group_t *group, bool compressed);
/* Post or coalesce deferred identification. Return 01 pending, 02 failed or 05 busy. */
uint8_t od_named_app_request_binding(const od_reply_t *owner, uint32_t generation);

/* Apply the active mode's qualified restrictions to exactly the offered bytes. */
bool od_named_app_pixels(const od_imgstore_group_t *group, uint8_t pass, uint32_t pass_offset,
                         od_span_t bytes);
/* True only after the END ACK can leave on its original connection. */
bool od_named_app_before_commit(const od_reply_t *owner);

#ifdef __cplusplus
}
#endif
#endif /* OD_IMGSTORE_GROUPS */
#endif /* OD_NAMED_STORE_H */
