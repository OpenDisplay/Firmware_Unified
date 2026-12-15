#ifndef OD_STORE_QUALIFIED_ESP_H
#define OD_STORE_QUALIFIED_ESP_H

#include <stdint.h>

#include "od_store_esp.h"

#if OD_ESP32_STORE_COEXISTENCE && OD_CAP_STORE_INVENTORY
/* True while a qualified operation holds a store. */
bool od_store_qualified_esp_busy();
/* A mount of the partition or of a card: read the ownership mark it carries now, for the legacy
 * commands' owner check. medium is null when the card could not be described; mark is the mark
 * file's bytes, null when there is none. An unreadable mark file counts as adopted, so the owner
 * check refuses rather than trusting a failed read. */
void od_store_qualified_esp_partition_mounted();
struct od_cardstore_medium;
void od_store_qualified_esp_card_mounted(const od_cardstore_medium *medium, const uint8_t *mark,
                                         bool unreadable);

/* Config reload. A changed socket configuration retires the card's proof. */
struct FlashConfig;
void od_store_qualified_esp_reload(const FlashConfig *socket);

#if OD_STORE_ORDERED_NAV
/* Main loop. Retires the card's proof on a removal the socket detected, and takes snapshots of
 * the ordered sources after a detected insertion or a config reload, retrying while busy. */
void od_store_qualified_esp_poll(uint32_t now_ms);
/* Boot, after the store reload and before WAKE posts: restore navigation kept in RTC memory
 * across deep sleep (retained) or, where the rail was cut, the cursor kept in NVS (persisted),
 * then take snapshots of the ordered sources. */
void od_store_qualified_esp_wake(bool retained, bool persisted, uint32_t now_ms);
/* Deep sleep, after display and transfer work was dropped, and power-off: keep navigation in RTC
 * memory and, with persist, the cursor in NVS. Refused while busy, it keeps neither. False only
 * when the cursor could not be persisted or dropped. */
bool od_store_qualified_esp_sleep(bool persist);

extern "C" {
/* The persisted cursor in the odstore partition (hal/od_hal_nvs_store.c). Read requires the exact
 * stored size; the results are those of od_hal_nvs_slideshow_*. */
int od_hal_nvs_store_cursor_read(void *record, uint32_t len);
int od_hal_nvs_store_cursor_write(const void *record, uint32_t len);
int od_hal_nvs_store_cursor_erase(void);
}
#endif

#if OD_CAP_STORE_DISPLAY
/* Under an open inventory lease: read the whole payload of slot and check it against digest. The
 * card is then handed to the panel; the lease keeps watching for a card change. */
bool od_store_qualified_esp_stage(uint8_t slot, uint8_t *dst, uint32_t len, uint32_t digest);
/* The final draw decision: the staged image's store is still held continuously. Touches no bus. */
bool od_store_qualified_esp_draw_current();
#endif
#endif

#endif
