#ifndef OD_STORE_QUALIFIED_ESP_H
#define OD_STORE_QUALIFIED_ESP_H

#include <stdint.h>

#include "od_store_esp.h"

#if OD_ESP32_STORE_COEXISTENCE && OD_CAP_STORE_INVENTORY
/* True while a qualified operation holds a store. */
bool od_store_qualified_esp_busy();
/* True when INFO would report the medium QUARANTINED, or its records cannot be read: legacy image
 * access and playback are refused for it as well. */
bool od_store_qualified_esp_partition_blocked();
struct od_cardstore_medium;
bool od_store_qualified_esp_card_blocked(const od_cardstore_medium &medium);

/* Config reload. A changed socket configuration retires the card's proof. */
struct FlashConfig;
void od_store_qualified_esp_reload(const FlashConfig *socket);

#if OD_CAP_STORE_DISPLAY
/* Under an open inventory lease: read the whole payload of slot and check it against digest. The
 * card is then handed to the panel; the lease keeps watching for a card change. */
bool od_store_qualified_esp_stage(uint8_t slot, uint8_t *dst, uint32_t len, uint32_t digest);
/* The final draw decision: the staged image's store is still held continuously. Touches no bus. */
bool od_store_qualified_esp_draw_current();
#endif
#endif

#endif
