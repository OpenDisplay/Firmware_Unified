#include "od_om66_sdk.h"
#include "omble.h"
#include "od_hal_time.h"
#include "od_hal_reset.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_claim_mode.h"
#include "od_xfer.h"
#include "od_om66_target.h"
#include "od_om66_ble.h"
#include "service.h"
#include "dfu.h"
#include "ota12.h"

#define UUID(x)                                                                                    \
    {0x50, 0xea, 0xda, 0x30, 0x88, 0x83, 0xb8, 0x9f, 0x60, 0x4f, 0x15, 0xf3, x, 0x00, 0xc9, 0x8e}
static const uint8_t uuid[] = {0x59, 0xfe}, cp[] = UUID(1), packet[] = UUID(2);
static const ob_gatt_item_t items[] = {
    {ob_att_char_def, OB_UUID_16BIT, OB_ATT_PROP_READ, 0, 0},
    {cp, OB_UUID_128BIT, OB_ATT_PROP_WRITE | OB_ATT_PROP_NTF, 0, 0},
    {ob_att_cccd_def, OB_UUID_16BIT, OB_ATT_PROP_READ | OB_ATT_PROP_WRITE, 0, 0},
    {ob_att_char_def, OB_UUID_16BIT, OB_ATT_PROP_READ, 0, 0},
    {packet, OB_UUID_128BIT, OB_ATT_PROP_WRITE_CMD, 0, 0}};
static const ob_gatt_serv_t service = {uuid, OB_UUID_16BIT, 5, items};
static uint16_t handle;
static uint32_t reboot_at;
static struct {
    bool notify, receipt, armed, active, retry;
    uint8_t req[6], rsp[16], nr, ns;
    uint32_t last;
} link;

bool om_ota_init(void) { return ob_gatts_add_service(&service, &handle) == OB_ERROR_NO_ERR; }

bool om_ota_armed(void) { return link.armed; }
bool om_ota_active(void) { return link.active || reboot_at; }

void om_ota_reset(void) {
    // The host enables notifications once per link, and a reset can come in the middle of one.
    const bool notify = link.notify;
    dfu_expire();
    memset(&link, 0, sizeof link);
    link.notify = notify;
    /* Published metadata must reboot even if the central leaves immediately. */
}

void om_ota_closed(void) {
    om_ota_reset();
    link.notify = false;
}

static bool available(void) {
    struct od_sec2_claim_mode cm;
    od_sec2_app_claim_mode(&cm);
    return !cm.active && !cm.quarantined && !od_xfer_active() && !od_om66_config_assembling() &&
           od_om66_display_idle();
}

/* Only called by the sealed ENTER_DFU handler on this connection. */
bool om_ota_arm(void) {
    if (om_ota_active() || !available() || od_sec2_state() != OD_SEC2_CLAIMED)
        return false;
    link.armed = true;
    link.last = od_hal_uptime_ms();
    return true;
}

static bool permitted(uint32_t epoch) {
    od_reply_t rp = {.origin = OD_ORIGIN_BLE, .tag = epoch};
    switch (od_sec2_state()) {
    case OD_SEC2_UNCLAIMED:
        return !link.armed && !od_sec2_dfu_needs_unlock();
    case OD_SEC2_CLAIMED:
        return link.armed && od_sec2_session_live(&rp);
    default:
        return false;
    }
}

/* The event handler just receives objects. All authorization checks and
 * mutations of the flash run after evt_schedule, on the main loop. */
bool om_ota_write(uint16_t h, const uint8_t *p, unsigned n) {
    if (!handle || h <= handle || h > handle + 5)
        return false;
    if (reboot_at)
        return true;
    if (h == handle + 3) {
        if (n == 2 && p[0] == 1 && !p[1])
            link.notify = true;
        else
            om_ota_closed();
    } else if (link.notify && !dfu_pending() && !link.nr && !link.ns && n) {
        if (h == handle + 2 && n <= sizeof link.req) {
            memcpy(link.req, p, n);
            link.nr = n;
        } else if (h == handle + 5 && link.active) {
            if (dfu_packet(p, n))
                link.receipt = true;
        }
    }
    return true;
}

void om_ota_loop(uint8_t conn, uint32_t epoch, uint32_t now) {
    if (reboot_at && (int32_t)(now - reboot_at) >= 0) {
        (void)od_claim_mode_before_reboot();
        od_hal_reset_reboot();
    }
    if (conn == 255 || !(link.armed || link.active || link.nr || link.ns))
        return;
    if (!reboot_at && (link.armed || link.active) &&
        ((uint32_t)(now - link.last) >= 120000u || !available() || !permitted(epoch))) {
        om_ota_reset();
        return;
    }
    if (!reboot_at && !link.ns && od_om66_ble_idle()) {
        if (link.nr) {
            if (!available() || !permitted(epoch)) {
                link.rsp[0] = 0x60;
                link.rsp[1] = link.req[0];
                link.rsp[2] = 8;
                link.ns = 3;
            } else {
                link.active = true;
                link.last = now;
                link.ns = dfu_control(link.req, link.nr, link.rsp);
            }
            link.nr = 0;
        } else if (dfu_pending()) {
            validate_tick();
            link.ns = dfu_poll(link.rsp);
            if (dfu_finished())
                reboot_at = (now + 1500u) | 1u;
        } else if (link.receipt) {
            link.ns = dfu_receipt(link.rsp);
            link.receipt = false;
        }
    }
    if (link.ns) {
        ob_gatts_hvx_t h = {.type = OB_HANDLE_VALUE_NTF,
                            .att_hdl = handle + 2,
                            .data = link.rsp,
                            .len = link.ns,
                            .id = 0xffff};
        uint32_t status = ob_gatts_send_hvx(conn, &h);
        link.retry = status != OB_ERROR_NO_ERR;
        if (!link.retry)
            link.ns = 0;
    }
}
