#ifndef OD_BOOT_SCREEN_H
#define OD_BOOT_SCREEN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "od_claim_app.h"
#include "od_ble_claim_panel.h"
#include "od_config.h"

#ifdef __cplusplus
extern "C" {
#endif

struct od_boot_bufs {
  uint8_t *row;
  size_t row_len;
  uint8_t *qr;
  size_t qr_len;
};

/* Direct MONO/GRAY16 row for the reserved panel. Returns pitch or zero.
 * The status page has no dependency on owner keys or configuration text. */
unsigned od_boot_claim_row(const struct od_config *cfg, enum od_bc_panel_job job,
                           uint32_t code, uint16_t y, const struct od_boot_bufs *bufs);

/* The normal boot screen. Pass true to use the configured partial-update flag alone.
 * The key lines and QR use od_boot_screen_key(). */
bool od_boot_screen_render(const struct od_config *cfg,
                           bool partial_available,
                           const struct od_boot_bufs *bufs);

/* One screen of the setup family (SECURITY_V2 7.8: SETUP, CODE, RESET) into the same sink. A
 * fixed layout of firmware text (od_setup_content_build): no 0x2C header, no footer, no swatches;
 * the only variable inputs are the device id, the firmware version and target, the code digits
 * and, inside the QR only, the simple-config indices. kind NORMAL is refused (false). */
bool od_boot_screen_render_setup(const struct od_config *cfg, enum od_setup_screen kind,
                                 uint32_t code, const struct od_boot_bufs *bufs);

#ifdef __cplusplus
}
#endif

#endif
