#ifndef OD_SLIDESHOW_H
#define OD_SLIDESHOW_H

#include "od_caps.h"
#include "od_store.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OD_SLIDESHOW_NONE 0xFFu

#if OD_CAP_SLIDESHOW
#ifdef OD_SLIDESHOW_STORAGE
/* Clear invalid retained state and report whether it was valid. */
bool od_slideshow_validate_retained(void);
#endif
/* True when the display arm accepted the selected slot. */
bool od_slideshow_step(uint8_t effect);
void od_slideshow_note_slot(uint8_t slot);
/* Call with false at the start of any refresh. Call with true only after all
 * passes of a stored frame have succeeded, with the digest of that frame. */
void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest);
void od_slideshow_observe_slot(uint8_t slot, const od_store_slot_t *metadata);
void od_slideshow_slot_changed(uint8_t slot);
void od_slideshow_media_changed(void);
void od_slideshow_reset(void);
uint8_t od_slideshow_cursor(void);
uint8_t od_slideshow_panel_slot(void);
void od_slideshow_restore(uint8_t cursor);
#endif

#ifdef __cplusplus
}
#endif
#endif
