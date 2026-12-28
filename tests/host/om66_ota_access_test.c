/* om66_ota_access: who may use the update service of the SlideTag (targets/onmicro-om6626/src/ota/service.c). */
#include "../../targets/onmicro-om6626/src/ota/service.c"

#include "od_check.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"

#include <string.h>

static enum od_sec2_state state;
static bool shut, session;
static unsigned requests;
static uint8_t answer[16];

const uint8_t ob_att_char_def[2], ob_att_cccd_def[2];
uint32_t ob_gatts_send_hvx(uint8_t conn, const ob_gatts_hvx_t *hvx)
{
    (void)conn;
    memcpy(answer, hvx->data, (size_t)hvx->len);
    return OB_ERROR_NO_ERR;
}
enum od_sec2_state od_sec2_state(void) { return state; }
bool od_sec2_dfu_needs_unlock(void) { return state != OD_SEC2_UNCLAIMED || shut; }
static bool reply_fails;
od_txq_status_t od_reply(od_tx_reservation_t *r, const od_reply_t *rp, const uint8_t *frame, uint16_t len)
{
    (void)r; (void)rp; (void)frame; (void)len;
    return reply_fails ? OD_TXQ_FULL : OD_TXQ_OK;
}
od_txq_status_t od_reply_refusal(od_tx_reservation_t *r, const od_reply_t *rp, const uint8_t *frame,
                                 uint16_t len)
{
    return od_reply(r, rp, frame, len);
}
bool od_sec2_session_live(const od_reply_t *rp) { (void)rp; return session; }
void od_sec2_app_claim_mode(struct od_sec2_claim_mode *cm) { memset(cm, 0, sizeof *cm); }
bool od_claim_mode_before_reboot(void) { return true; }
void od_hal_reset_reboot(void) { }
uint32_t od_hal_uptime_ms(void) { return 0; }
bool od_xfer_active(void) { return false; }
bool od_om66_display_idle(void) { return true; }
bool od_om66_ble_idle(void) { return true; }
void dfu_expire(void) { }
bool dfu_pending(void) { return false; }
bool dfu_finished(void) { return false; }
bool dfu_packet(const uint8_t *p, unsigned n) { (void)p; (void)n; return false; }
unsigned dfu_poll(uint8_t *rsp) { (void)rsp; return 0; }
unsigned dfu_receipt(uint8_t *rsp) { (void)rsp; return 0; }
void validate_tick(void) { }
unsigned dfu_control(const uint8_t *req, unsigned n, uint8_t *rsp)
{
    (void)n;
    ++requests;
    rsp[0] = 0x60;
    rsp[1] = req[0];
    rsp[2] = 1;
    return 3;
}

/* The status that the host gets for one control-point request: 1 taken, 8 refused. */
static uint8_t request(void)
{
    static const uint8_t select[] = {6, 1};

    memset(answer, 0, sizeof answer);
    CHECK(om_ota_write(handle + 2, select, sizeof select));
    om_ota_loop(0, 1, 0);
    return answer[2];
}

int main(void)
{
    static const uint8_t on[] = {1, 0};

    CHECK(om_ota_init());
    CHECK(om_ota_write(handle + 3, on, sizeof on));

    CASE("unclaimed: open to anyone, unless updates are shut");
    shut = true;
    CHECK(request() == 8 && requests == 0 && !om_ota_active());
    shut = false;
    CHECK(request() == 1 && requests == 1 && om_ota_active());

    CASE("unclaimed: ENTER_DFU is answered and arms nothing, and leaves the running update alone");
    const od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){0}, NULL, 0u, false);
    CHECK(od_cmd_app_enter_dfu(&ctx, (od_span_t){0}) == OD_CMD_OK && !om_ota_armed() && om_ota_active());
    CHECK(od_cmd_app_enter_dfu(&ctx, (od_span_t){(const uint8_t[]){1}, 1}) == OD_CMD_NACK);
    reply_fails = true;   /* also when the answer is lost */
    CHECK(od_cmd_app_enter_dfu(&ctx, (od_span_t){0}) == OD_CMD_NACK && om_ota_active());
    reply_fails = false;

    CASE("the tag becomes claimed: the update that runs ends at once");
    state = OD_SEC2_CLAIMED;
    om_ota_loop(0, 1, 0);
    CHECK(!om_ota_active() && request() == 8 && requests == 1);

    CASE("claimed: only the session that armed it");
    session = true;
    CHECK(request() == 8 && om_ota_arm() && request() == 1);
    session = false;
    om_ota_loop(0, 1, 0);
    CHECK(!om_ota_active() && request() == 8);
    CHECK(od_cmd_app_enter_dfu(&ctx, (od_span_t){0}) == OD_CMD_NACK && !om_ota_armed());
    session = true;
    CHECK(od_cmd_app_enter_dfu(&ctx, (od_span_t){0}) == OD_CMD_OK && request() == 1);
    om_ota_reset();
    reply_fails = true;
    CHECK(od_cmd_app_enter_dfu(&ctx, (od_span_t){0}) == OD_CMD_NACK && request() == 8);
    return OD_CHECK_REPORT("om66_ota_access");
}
