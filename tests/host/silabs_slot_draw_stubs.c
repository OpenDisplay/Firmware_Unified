/* Target glue the BG22 display file links against, for silabs_slot_draw_test. */

#include "od_hal_radio.h"
#include "fake_silabs.h"
#include "od_action.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_dispatch.h"
#include "od_epd_io_silabs.h"
#include "od_flash_app.h"
#include "od_sec2_app.h"
#include "od_txq.h"
#include "opendisplay_pipe.h"
#include "opendisplay_ble.h"
#include "od_cfg_index.h"
#include "od_config_asm.h"
#include "em_cmu.h"
#include "em_system.h"
#include "sl_sleeptimer.h"

#include <string.h>

void od_epd_io_silabs_delay_ms(uint32_t ms) { fake_silabs_now_ms += ms; }
uint32_t od_sec2_app_now_ms(void) { return fake_silabs_now_ms; }
void od_sec2_app_uid(uint8_t uid[8]) { memset(uid, 0x11, 8u); }
uint8_t od_sec2_app_dflags(void) { return 0u; }
const struct SecurityConfig *od_sec2_app_security(void) { return NULL; }

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag, const uint8_t *data,
                                    uint16_t len)
{
    (void)tag;
    if (origin == OD_ORIGIN_LAN_PLAIN) {
        return OD_RADIO_SENT;
    }
    const sl_status_t status = sl_bt_gatt_server_send_notification(opendisplay_pipe_connection(),
        opendisplay_pipe_characteristic(), len, data);
    if (status == SL_STATUS_NO_MORE_RESOURCE) {
        return OD_RADIO_RETRY;
    }
    return status == SL_STATUS_OK ? OD_RADIO_SENT : OD_RADIO_ERROR;
}
bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    return origin == OD_ORIGIN_LAN_PLAIN ||
        (origin == OD_ORIGIN_BLE && opendisplay_pipe_connection() != 0xFFu &&
         tag == opendisplay_pipe_connection_tag());
}
void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{
    (void)rp; (void)len; (void)why;
}

/* The fixture routes only the slot commands, through their production handlers. */
od_frame_outcome_t od_dispatch_frame(const od_reply_t *rp, od_span_t frame)
{
    od_tx_reservation_t reservation;

    if (frame.n != 3u || frame.p[0] != 0u ||
        (frame.p[1] != CMD_FLASH_DISPLAY && frame.p[1] != CMD_FLASH_ERASE)) {
        return OD_FRAME_UNKNOWN_OPCODE;
    }
    if (od_txq_reserve(1u, &reservation) != OD_TXQ_OK) {
        return OD_FRAME_DEFERRED;
    }
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(*rp, &reservation, (uint16_t)frame.n, false);
    const od_span_t slot = od_span_make(&frame.p[2], 1u);
    const od_cmd_result_t result = frame.p[1] == CMD_FLASH_DISPLAY
        ? od_cmd_app_flash_display(&ctx, slot) : od_cmd_app_flash_erase(&ctx, slot);
    od_txq_release(&reservation);
    return result == OD_CMD_OK ? OD_FRAME_ACCEPTED : OD_FRAME_HANDLER_NACK;
}

void opendisplay_ble_health_served(void) { }
void opendisplay_ble_stamp_activity(void) { }
uint16_t opendisplay_ble_get_app_version(void) { return 0x0300u; }
uint8_t opendisplay_ble_get_app_version_patch(void) { return 0u; }

void opendisplay_ble_process(void) { opendisplay_pipe_process(); }
bool fake_silabs_slot_arm_on_action;
uint32_t od_action_service(uint32_t now_ms)
{
    (void)now_ms;
    if (fake_silabs_slot_arm_on_action) {
        fake_silabs_slot_arm_on_action = false;
        (void)od_display_from_slot_arm(0u);
    }
    return OD_ACTION_IDLE;
}
uint32_t od_action_next_delay(uint32_t now_ms) { (void)now_ms; return OD_ACTION_IDLE; }

unsigned fake_silabs_slot_timer_starts;
uint32_t sl_sleeptimer_get_max_ms32_conversion(void) { return UINT32_MAX; }
sl_status_t sl_sleeptimer_stop_timer(sl_sleeptimer_timer_handle_t *handle)
{
    (void)handle;
    return SL_STATUS_NOT_FOUND;
}
sl_status_t sl_sleeptimer_start_timer_ms(sl_sleeptimer_timer_handle_t *handle, uint32_t ms,
                                        sl_sleeptimer_timer_callback_t callback, void *data,
                                        uint8_t priority, uint16_t flags)
{
    (void)handle; (void)ms; (void)callback; (void)data; (void)priority; (void)flags;
    ++fake_silabs_slot_timer_starts;
    return SL_STATUS_OK;
}

void CMU_ClockEnable(CMU_Clock_TypeDef clock, bool enable) { (void)clock; (void)enable; }
uint64_t SYSTEM_GetUnique(void) { return 0x0102030405060708ull; }
void sl_sleeptimer_delay_millisecond(uint16_t time_ms) { fake_silabs_now_ms += time_ms; }

struct od_config_asm *opendisplay_config_assembler(void)
{
    static struct od_config_asm assembler;
    return &assembler;
}
