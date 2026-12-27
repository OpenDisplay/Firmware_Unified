#pragma once

#include "od_hal_radio.h"
#include <mutex>

extern std::mutex od_ble_security_link;
bool od_ble_claim_tx_live(uint32_t tag);
od_radio_result_t od_ble_security_send(uint32_t tag, const uint8_t *data, uint16_t len);
