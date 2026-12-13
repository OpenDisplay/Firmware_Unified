#ifndef TEST_ESP_MAC_H
#define TEST_ESP_MAC_H

#include <stddef.h>
#include "esp_flash.h"

enum esp_mac_type_t { ESP_MAC_IEEE802154 };

esp_err_t esp_efuse_mac_get_default(uint8_t *mac);
size_t esp_mac_addr_len_get(esp_mac_type_t type);

#endif
