#include "od_ble_security.h"
#include "od_ble.h"
#include "od_claim_app.h"
#include "od_sec2_app.h"
#include "od_log.h"
#include "od_rxq_app.h"
#include "od_txq.h"
#include "od_xfer.h"
#include "od_sec2.h"
#include "ble_transport.h"
#include "link_owner.h"
#include "opendisplay_protocol.h"

#include <cassert>
#include <initializer_list>
#include <thread>

BleTransport ble;
static uint32_t owner = linkPackWord(OWNER_BLE, 0, 1);
static uint16_t mtu;
static bool subscribed, live;
static unsigned sends, closes;
static od_radio_result_t result;
static uint8_t frame[OD_BLE_CLAIM_NOTIFY_MIN];

bool od_sec2_needs_session() { return false; }
uint16_t od_txq_depth() { return 0; }
bool od_xfer_log_quiet(uint16_t) { return false; }
void od_log_hex_line(char *, size_t, const char *, const uint8_t *, uint16_t) { assert(false); }
bool BleTransport::notify(const uint8_t *, uint16_t) { assert(false); return false; }

uint32_t linkOwnerWord() { return owner; }
bool BleTransport::notifyReady() const { return subscribed; }
bool BleTransport::disconnect(uint16_t handle, uint16_t epoch)
{
    assert(linkPackWord(OWNER_BLE, handle, epoch) == owner);
    ++closes;
    return true;
}
bool od_ble_claim_tx_live(uint32_t tag) { return tag == owner && live; }
void od_ble_link_params(uint16_t handle, uint8_t *, uint8_t *, uint16_t *out, uint16_t *)
{
    assert(handle == 0);
    *out = mtu;
}
od_radio_result_t od_ble_notify_handle(uint16_t handle, const uint8_t *data, uint16_t len)
{
    assert(!handle && data == frame && len == sizeof frame);
    ++sends;
    return result;
}

int main()
{
    assert(od_rxq_app_quiet(CMD_SEC_AUTH));
    assert(od_rxq_app_quiet(CMD_BLE_CLAIM_V2));
    assert(!od_rxq_app_quiet(CMD_PIPE_WRITE_DATA));
    frame[1] = CMD_BLE_CLAIM_V2;
    const auto tag = owner;
    mtu = OD_BLE_CLAIM_MTU_MIN;
    assert(!od_sec2_app_link(tag).mtu);
    subscribed = true;
    mtu = 0;
    assert(!od_sec2_app_link(tag).write);
    mtu = OD_SEC2_AUTH_MTU_MIN;
    assert(od_sec2_app_link(tag).write == OD_SEC2_AUTH_WRITE_MIN);
    live = true;
    assert(od_hal_radio_send(OD_ORIGIN_BLE, tag, frame, sizeof frame) == OD_RADIO_GONE);
    mtu = OD_BLE_CLAIM_MTU_MIN;
    assert(od_sec2_app_link(tag).write == OD_BLE_CLAIM_WRITE_MIN);
    live = false;
    assert(od_hal_radio_send(OD_ORIGIN_BLE, tag, frame, sizeof frame) == OD_RADIO_GONE);
    live = true;
    {
        std::lock_guard<std::mutex> guard(od_ble_security_link);
        std::thread sender([&] {
            assert(od_hal_radio_send(OD_ORIGIN_BLE, tag, frame, sizeof frame) == OD_RADIO_RETRY);
        });
        sender.join();
    }
    assert(!sends);
    for (auto outcome : {OD_RADIO_RETRY, OD_RADIO_ERROR, OD_RADIO_SENT}) {
        result = outcome;
        assert(od_hal_radio_send(OD_ORIGIN_BLE, tag, frame, sizeof frame) == outcome);
        assert(od_claim_app_released(tag));
    }
    frame[0] = RESP_NACK;
    frame[1] = CMD_SEC_AUTH;
    assert(od_hal_radio_send(OD_ORIGIN_BLE, tag, frame, sizeof frame) == OD_RADIO_SENT);
    owner = linkPackWord(OWNER_BLE, 0, 2);
    assert(od_hal_radio_send(OD_ORIGIN_BLE, tag, frame, sizeof frame) == OD_RADIO_GONE);
    assert(sends == 4);
    od_sec2_app_close(tag);
    assert(!closes);
    od_sec2_app_close(owner);
    assert(closes == 1);
}
