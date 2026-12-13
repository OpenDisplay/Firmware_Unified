#ifndef OD_CARDSTORE_H
#define OD_CARDSTORE_H

#include "od_store.h"

struct DisplayConfig;

void od_cardstore_reload(const DisplayConfig *display, uint32_t frame_size, bool retained);
/* Close the file and end any upload before the driver unmounts FatFs. */
bool od_cardstore_before_unmount();
/* Drop file state after media loss without calling FatFs. */
void od_cardstore_discard_unmount();
void od_cardstore_wake();
void od_cardstore_sleep();
const od_store_info_t *od_cardstore_status();
bool od_cardstore_slot(uint8_t index, od_store_slot_t *out);
uint8_t od_cardstore_playable(od_mut_span_t mask);
bool od_cardstore_erase(uint8_t index);
bool od_cardstore_erase_all();
bool od_cardstore_factory_reset();

bool od_cardstore_storing();
bool od_cardstore_begin(uint8_t index, uint32_t len);
bool od_cardstore_write(const uint8_t *data, uint32_t len);
bool od_cardstore_finish(uint32_t *digest_out);
void od_cardstore_abort();
bool od_cardstore_upload_lost(uint32_t now);
bool od_cardstore_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len);

#endif
