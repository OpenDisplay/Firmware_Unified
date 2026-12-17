/* The display service and the panel half of the app seams. The panel bus and the board's panel
 * arrive in later commits; until then the tag reports no panel, refuses every transfer at START,
 * and draws no setup screen. */
#include "od_om66_target.h"

#include "od_claim_app.h"
#include "od_hal_time.h"
#include "od_sec2_app.h"
#include "od_xfer_app.h"

#include <stddef.h>

void od_om66_display_init(void)
{
}

void od_om66_display_request_boot(void)
{
}

void od_om66_display_service(void)
{
}

bool od_om66_display_idle(void)
{
    return true;
}

/* ---- od_xfer_app: no panel ---- */

uint32_t od_xfer_app_now_ms(void)
{
    return od_hal_uptime_ms();
}

void od_xfer_app_prepare_start(void)
{
}

bool od_xfer_app_panel_info(od_xfer_panel_info_t *out)
{
    (void)out;
    return false;
}

bool od_xfer_app_begin_full(const od_color_geometry_t *geometry)
{
    (void)geometry;
    return false;
}

uint32_t od_xfer_app_write(uint32_t stream_offset, od_span_t data)
{
    (void)stream_offset;
    (void)data;
    return 0u;
}

od_mut_span_t od_xfer_app_inflate_scratch(void)
{
    od_mut_span_t none = { NULL, 0u };
    return none;
}

void od_xfer_app_abort(od_xfer_abort_reason_t reason)
{
    (void)reason;
}

od_xfer_barrier_t od_xfer_app_before_refresh(const od_reply_t *owner)
{
    (void)owner;
    return OD_XFER_BARRIER_ABORT;
}

void od_xfer_app_barrier_abort(const od_reply_t *owner)
{
    (void)owner;
}

bool od_xfer_app_refresh(uint8_t mode, bool *completed)
{
    (void)mode;
    if (completed != NULL) {
        *completed = false;
    }
    return false;
}

/* ---- the panel half of od_claim_app and od_sec2_app ---- */

bool od_claim_app_draw(enum od_setup_screen kind, uint32_t code)
{
    (void)kind;
    (void)code;
    return false;
}

/* No reset pin on this board yet: every pin is reported invalid. */
bool od_claim_app_pin_input(uint8_t pin, bool pull_up, bool pull_down)
{
    (void)pin;
    (void)pull_up;
    (void)pull_down;
    return false;
}

int od_claim_app_pin_read(uint8_t pin)
{
    (void)pin;
    return -1;
}

void od_sec2_app_key_screen_changed(void)
{
}
