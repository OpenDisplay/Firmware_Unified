#include "ble_transport.h"
#include "buzzer_control.h"
#include "buzzer_hw.h"
#include "device_control.h"
#include "display_native.h"
#include "link_owner.h"
#include "od_action.h"
#include "od_ble_claim_epd.h"
#include "od_cfg_policy.h"
#include "od_claim_app.h"
#include "od_cmd_reply.h"
#include "od_config_asm.h"
#include "od_config_store.h"
#include "od_display.h"
#include "od_hal_gpio.h"
#include "od_hal_time.h"
#include "od_sd_esp.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_spi_raw_app.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"
#include "structs.h"
extern "C" {
#include "od_ble_claim_service.h"
}

#include <cassert>
#include <cstdlib>

extern struct od_config globalConfig;
extern uint8_t activeLedInstance;
struct od_config_asm g_configAsm;
BleTransport ble;
static uint32_t now;
static bool script, tone, updateAvailable;
static unsigned ledWrites, tones, refused;

LinkId linkOwnerId() { return {OWNER_BLE, 1, 2}; }
extern "C" bool od_smp_upload_held() { return false; }
bool BleTransport::instanceLive(uint16_t, uint16_t) const { return true; }
uint32_t od_hal_uptime_ms() { return now; }
uint64_t od_claim_app_now_ms() { return now; }
void od_hal_delay_us(uint32_t) {}
void od_hal_gpio_write(uint8_t, bool) { ++ledWrites; }
bool buzzer_hw_tone_start(uint8_t, uint32_t, uint8_t) { ++tones; tone = true; return true; }
void buzzer_hw_tone_stop(uint8_t) { tone = false; }
od_txq_status_t od_cmd_reply(const od_cmd_ctx_t *, const uint8_t *, uint16_t) { return OD_TXQ_OK; }
od_txq_status_t od_cmd_reply_refusal(const od_cmd_ctx_t *, const uint8_t *, uint16_t) { std::abort(); }
void od_txq_app_dropped(const od_reply_t *, uint16_t, od_radio_result_t) { std::abort(); }
bool od_action_busy() { return script; }
bool od_sd_esp_transaction_active() { return false; }
bool opendisplay_display_spi_raw_is_open() { return false; }
bool od_display_active() { return false; }
bool od_watchdog_app_safe_mode() { return false; }
bool displayUsesNativeDriver() { return true; }
bool od_xfer_active() { return false; }
void od_claim_app_panel_snapshot(od_bc_snapshot *s)
{
    od_boot_bufs bufs;
    bool native;
    od_claim_app_screen(&bufs, &s->busy, &native);
    s->configured = s->drawable = true;
}
bool od_claim_app_update_hold(bool acquire) { return !acquire || updateAvailable; }
uint8_t *od_claim_app_workspace(uint32_t *cap)
{
    static uint8_t space[2048];
    *cap = sizeof space;
    return space;
}
bool od_claim_app_workspace_busy() { return false; }
bool od_cfg_policy_claim_fits() { return true; }
od_mut_span_t od_dispatch_claim_buffer() { static uint8_t data[128]; return od_mut_span_make(data, sizeof data); }
uint32_t od_config_store_generation() { return 0; }
void od_config_store_claim_hold(bool) {}
void od_sec2_app_uid(uint8_t[8]) {}
od_sec2_link od_sec2_app_link(uint32_t) { return {104, 101, 97}; }
void od_sec2_app_close(uint32_t) { std::abort(); }
bool od_hal_radio_tag_is_live(od_origin_t, uint32_t) { return true; }
bool od_claim_app_released(uint32_t) { return true; }
bool od_sec2_boot_uncertain() { return false; }
void od_sec2_disconnect() { std::abort(); }
bool od_claim_crypto_start(od_claim_crypto *, const uint8_t[8], const uint8_t[12]) { return true; }
bool od_claim_crypto_submit(od_claim_crypto *, od_span_t) { std::abort(); }
void od_claim_crypto_abort(od_claim_crypto *) { std::abort(); }
od_radio_result_t od_hal_radio_send(od_origin_t, uint32_t, const uint8_t *p, uint16_t len)
{
    assert(len == 7 && p[2] == OD_BLE_CLAIM_KIND_REFUSED && p[4] == OD_BC_BUSY);
    ++refused;
    return OD_RADIO_SENT;
}

int main()
{
    globalConfig.led_count = globalConfig.passive_buzzer_count = 1;
    globalConfig.passive_buzzers[0].enable_pin = OD_PIN_UNUSED;
    uint8_t led[] = {0, 1, 0xff, 0x11, 2, 0, 0, 0, 0, 0, 0, 0xff, 0};
    uint8_t melody[] = {0, 0, 1, 1, 120, 10};
    assert(handleLedActivate(nullptr, led, sizeof led) == OD_CMD_OK);
    assert(handleBuzzerActivate(nullptr, melody, sizeof melody) == OD_CMD_OK);
    assert(ledWrites && activeLedInstance == 0 && tone && buzzerActive());

    od_bc_service service = {};
    const od_reply_t rp = {OD_ORIGIN_BLE, linkIdWord(linkOwnerId())};
    uint8_t start[16] = {0, CMD_BLE_CLAIM_V2, OD_BLE_CLAIM_KIND_START, 0x80, 1};
    auto request = [&] {
        od_frame_outcome_t outcome;
        assert(od_bc_route(&service, {}, &rp, od_span_make(start, sizeof start), &outcome));
        (void)od_txq_process();
    };
    // SEC_STATUS uses the same advisory admission check as START.
    const unsigned initialWrites = ledWrites;
    assert(!od_bc_admission(&service, {}, 2, false).reason);
    assert(ledWrites == initialWrites && tone && !service.controller.budget.count);
    updateAvailable = true;
    script = true;
    request();
    script = false;
    updateAvailable = false;
    request();
    assert(refused == 2 && !service.controller.budget.count);
    assert(ledWrites == initialWrites && activeLedInstance == 0 && tone && buzzerActive());
    updateAvailable = true;
    request();
    assert(service.controller.budget.count == 1 && od_claim_app_reserved(&service.controller));
    assert(activeLedInstance == 0xff && !tone && !buzzerActive());
    const unsigned stopped = ledWrites;
    for (unsigned pass = 0; pass < 2; ++pass) {
        now += 1000;
        processLedFlash();
        buzzerService();
        assert(ledWrites == stopped && tones == 1 && !tone);
        if (!pass) od_claim_app_reserve(nullptr);
    }
}
