#ifndef OD_FLASH_NOR_ESP_H
#define OD_FLASH_NOR_ESP_H

#include <stdbool.h>
#include <stdint.h>

struct od_flash_nor_esp_media {
    uint32_t start;
    uint32_t length;
    uint32_t capacity;
    uint32_t jedec_id;
    uint64_t flash_uid;
    uint8_t board_mac[8];
    bool has_flash_uid;
    uint8_t board_mac_len; // Zero if the factory MAC is unavailable.
};

// Collect evidence from the boot flash behind the unambiguous raw image range.
// Success without a UID means the chip explicitly reports it as unsupported.
// The caller must serialize against store selection changes.
// A caller reading the format sector itself can prove identity independently of data I/O.
bool od_flash_nor_esp_probe(od_flash_nor_esp_media *out, bool check_read = true);

#endif
