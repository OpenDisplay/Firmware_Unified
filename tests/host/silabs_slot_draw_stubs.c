/* Target glue the BG22 display file links against, for silabs_slot_draw_test. Nothing here is
 * on the slot-draw path except the clock; these only satisfy the link. */

#include "od_hal_radio.h"
#include "od_epd_io_silabs.h"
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

static uint32_t s_now_ms;

uint32_t od_hal_uptime_ms(void) { return s_now_ms; }
void od_epd_io_silabs_delay_ms(uint32_t ms) { s_now_ms += ms; }
uint32_t od_sec2_app_now_ms(void) { return s_now_ms; }
void od_sec2_app_uid(uint8_t uid[8]) { memset(uid, 0x11, 8u); }
uint8_t od_sec2_app_dflags(void) { return 0u; }
const struct SecurityConfig *od_sec2_app_security(void) { return NULL; }

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag, const uint8_t *data,
                                    uint16_t len)
{
    (void)origin; (void)tag; (void)data; (void)len;
    return OD_RADIO_SENT;
}
bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    (void)tag;
    return origin == OD_ORIGIN_LAN_PLAIN;
}
void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{
    (void)rp; (void)len; (void)why;
}

/* The boot renderer's GRAY4 map reader (od_cfg_index.c); the slot draw never renders a boot
 * screen. */
void od_cfg_gray4_code_map(uint8_t instance, uint16_t panel_ic, uint8_t out[4])
{
    static const uint8_t base[4] = { 3u, 1u, 2u, 0u };
    (void)instance; (void)panel_ic;
    memcpy(out, base, 4u);
}

uint8_t opendisplay_pipe_connection(void) { return 0xFFu; }
bool opendisplay_pipe_flush_before_refresh(uint32_t tag, uint32_t deadline_ms)
{
    (void)tag; (void)deadline_ms;
    return true;
}
void opendisplay_pipe_abort_xfer_barrier(uint32_t tag) { (void)tag; }

void opendisplay_ble_set_connectable(bool connectable) { (void)connectable; }
uint16_t opendisplay_ble_get_app_version(void) { return 0x0300u; }
uint8_t opendisplay_ble_get_app_version_patch(void) { return 0u; }

void CMU_ClockEnable(CMU_Clock_TypeDef clock, bool enable) { (void)clock; (void)enable; }
uint64_t SYSTEM_GetUnique(void) { return 0x0102030405060708ull; }
void sl_sleeptimer_delay_millisecond(uint16_t time_ms) { s_now_ms += time_ms; }

struct od_config_asm *opendisplay_config_assembler(void)
{
    static struct od_config_asm assembler;
    return &assembler;
}
