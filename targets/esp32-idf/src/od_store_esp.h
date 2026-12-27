#ifndef OD_STORE_ESP_H
#define OD_STORE_ESP_H

#include <stdint.h>
#include "od_caps.h"

#ifndef OD_ESP32_STORE_COEXISTENCE
#define OD_ESP32_STORE_COEXISTENCE 0
#endif

// Stable board locations: the internal partition and the SD socket.
constexpr uint8_t OD_STORE_ESP_PARTITION_ID = 1u;
constexpr uint8_t OD_STORE_ESP_SOCKET_ID = 2u;

#if OD_ESP32_STORE_COEXISTENCE
#include "od_store_registry.h"

#if !OD_STORE_REGISTRY || !OD_STORE_REGISTRY_SD
#error "ESP32 store coexistence requires both registry backends"
#endif

const od_store_registry_t *od_store_esp_registry();
bool od_store_esp_status(uint8_t store_id, od_store_info_t &status);
#if OD_CAP_STORE_INVENTORY
#if OD_CAP_STORE_INITIALIZE
bool od_store_esp_partition_padding(const uint8_t *page);
bool od_store_esp_partition_identity(uint32_t &identity);
bool od_store_esp_partition_remount();
#else
/* The partition's INFO state when it is not mounted for the current config: ABSENT, BLANK,
 * FOREIGN, INCOMPATIBLE or UNKNOWN. AVAILABLE when it is mounted. Evaluated at reload. */
uint8_t od_store_esp_partition_state();
#endif
#endif
/* Layout key of the partition store; false unless it is mounted for the current config. */
bool od_store_esp_partition_layout(uint32_t &layout);
uint32_t od_store_esp_frame_size();
/* The panel the stores are laid out for; false without one. */
bool od_store_esp_panel(uint16_t &width, uint16_t &height, uint8_t &scheme);
#endif

#if OD_ESP32_STORE_COEXISTENCE || OD_STORE_LEGACY_OWNER
/* True when the config selects an SD record, which makes the card the legacy store. */
bool od_store_esp_card_selected();
#endif

#if OD_STORE_LEGACY_OWNER
bool od_store_esp_begin_legacy(uint8_t slot, uint16_t width, uint16_t height, uint8_t scheme,
                               uint32_t len, bool was_protected);
#endif

struct od_config;

void od_store_esp_reload(const struct od_config &config, uint32_t frame_size, bool retained = false);
bool od_store_esp_erase_partition(void);
uint8_t *od_store_esp_alloc_frame(uint32_t frame_size);
bool od_store_esp_frame_fits(uint32_t frame_size);
bool od_store_esp_upload_lost(uint32_t now);

#endif
