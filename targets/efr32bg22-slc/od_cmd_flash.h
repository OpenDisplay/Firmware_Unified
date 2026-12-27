/* od_cmd_flash -- image-store management handlers, and the preload arm they set. */
#ifndef OD_CMD_FLASH_H
#define OD_CMD_FLASH_H

#include <stdbool.h>
#include <stdint.h>

#include "od_cmd.h"
#include "od_flash_app.h"
#include "od_span.h"

#ifdef __cplusplus
extern "C" {
#endif

struct od_config;
void od_flash_store_mount(const struct od_config *cfg);

od_cmd_result_t od_cmd_app_flash_info(const od_cmd_ctx_t *ctx, od_span_t body);
od_cmd_result_t od_cmd_app_flash_list(const od_cmd_ctx_t *ctx, od_span_t body);
od_cmd_result_t od_cmd_app_flash_erase(const od_cmd_ctx_t *ctx, od_span_t body);
od_cmd_result_t od_cmd_app_flash_preload(const od_cmd_ctx_t *ctx, od_span_t body);
od_cmd_result_t od_cmd_app_flash_display(const od_cmd_ctx_t *ctx, od_span_t body);

od_cmd_result_t od_cmd_app_action_info(const od_cmd_ctx_t *ctx, od_span_t body);
od_cmd_result_t od_cmd_app_action_fire(const od_cmd_ctx_t *ctx, od_span_t body);

#ifdef __cplusplus
}
#endif
#endif /* OD_CMD_FLASH_H */
