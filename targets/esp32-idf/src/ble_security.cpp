#include "od_ble_security.h"
#include "od_ble.h"
#include "od_sec2_app.h"
#include "od_claim_app.h"
#include "ble_transport.h"
#include "link_owner.h"
#include "opendisplay_protocol.h"

// NimBLE cannot publish a replacement for a handle until disconnect returns.
// Serialize its retirement and subscription changes with the final enqueue.
std::mutex od_ble_security_link;

extern "C" od_sec2_link od_sec2_app_link(uint32_t tag)
{
    if (!linkIsOwnerWord(tag) || !ble.notifyReady()) return {};
    uint16_t mtu = 0;
    od_ble_link_params(linkUnpackWord(tag).handle, nullptr, nullptr, &mtu, nullptr);
    if (mtu <= 3 || !ble.notifyReady()) return {};
    const uint16_t value = (mtu < OD_BLE_MAX_FRAME ? mtu : OD_BLE_MAX_FRAME) - 3;
    return {mtu, value, value};
}

extern "C" bool od_claim_app_released(uint32_t)
{
    return true; // NimBLE owns an independent mbuf before submission.
}

od_radio_result_t od_ble_security_send(uint32_t tag, const uint8_t *data, uint16_t len)
{
    std::unique_lock<std::mutex> lock(od_ble_security_link, std::try_to_lock);
    if (!lock) return OD_RADIO_RETRY;
    if (od_sec2_app_link(tag).notify < len || !od_ble_claim_tx_live(tag)) return OD_RADIO_GONE;
    return od_ble_notify_handle(linkUnpackWord(tag).handle, data, len);
}

extern "C" void od_sec2_app_close(uint32_t tag)
{
    std::lock_guard<std::mutex> lock(od_ble_security_link);
    const LinkId id = linkUnpackWord(tag);
    if (id.who == OWNER_BLE && linkIsOwnerWord(tag)) ble.disconnect(id.handle, id.epoch);
}
