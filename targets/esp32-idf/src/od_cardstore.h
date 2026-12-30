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
bool od_cardstore_slot(uint8_t index, od_store_slot_t *out, bool direct = false);
uint8_t od_cardstore_playable(od_mut_span_t mask);
bool od_cardstore_erase(uint8_t index);
bool od_cardstore_erase_all();

bool od_cardstore_storing();
bool od_cardstore_begin(uint8_t index, uint32_t len);
bool od_cardstore_write(const uint8_t *data, uint32_t len);
bool od_cardstore_finish(uint32_t *digest_out);
void od_cardstore_abort();
bool od_cardstore_upload_lost(uint32_t now);
bool od_cardstore_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len,
                       od_store_slot_t *loaded = nullptr);

#ifndef OD_ESP32_STORE_COEXISTENCE
#define OD_ESP32_STORE_COEXISTENCE 0
#endif

#if OD_STORE_LEGACY_OWNER
#include "od_sd_esp.h"
#include "od_store_mark.h"
#include "opendisplay_protocol.h"

od_legacy_mark_t od_cardstore_legacy_mark(bool erase);
bool od_cardstore_begin_legacy(uint8_t index, uint32_t len, bool was_protected);

/* The inserted card as one qualified store. Open holds the card until close. A non-ReadOnly
 * intent needs a guarded mount, which latches removal and binds the live card ID for every
 * later access; a ReadOnly open only reads. */
struct od_cardstore_medium {
    uint8_t id[16];
    uint64_t capacity;
    uint32_t serial;
    uint32_t changes;
    uint32_t layout;
    uint32_t frame_bytes;
    uint8_t slot_count;
    bool compatible;
    bool guarded;
};
#endif

#if OD_ESP32_STORE_COEXISTENCE && OD_CAP_STORE_INVENTORY
enum class od_cardstore_open : uint8_t { Ok, Absent, Busy, Failed };

od_cardstore_open od_cardstore_medium_open(od_sd_mount_intent intent, od_cardstore_medium &out);
/* Reads only. False once the open card can no longer be proven present. */
bool od_cardstore_medium_current();
/* Close the card for the panel while the store stays held. Any card change detected from then on
 * fails current for good, even for the same card; once anything mounts a card again, current
 * also requires that card to be the held one by card ID, size and FAT serial. */
bool od_cardstore_medium_handoff();
/* Current, and after a handoff the socket still reports a card now. Touches no bus. */
bool od_cardstore_medium_continuous();
#if OD_STORE_SHUFFLE_LIST
bool od_cardstore_medium_list(od_mut_span_t mask);
#endif
/* Slot metadata of the held card. After a handoff the card is mounted again, proven to be the
 * held one, read and handed back to the panel. */
bool od_cardstore_medium_slot(uint8_t index, od_store_slot_t *out, bool direct = false);
/* False when continuity was lost or cleanup failed. After only_read, a failed read is no lost
 * continuity while the same card still answers. */
bool od_cardstore_medium_close(bool only_read = false);
/* Drop the mount and any open upload without a further write to the card. */
void od_cardstore_medium_discard();
/* Under a guarded open: zero for a regular file or an empty path, 1 for a managed path holding
 * something the device does not manage, 2 when it cannot be read. */
uint8_t od_cardstore_medium_check(uint8_t index);
bool od_cardstore_medium_erase(uint8_t index);
bool od_cardstore_medium_erase_all();
/* The held card's OD_STORE_MARK_FILE: 1 with its bytes, 0 when absent or not exactly one mark
 * long, -1 when it cannot be read. */
int od_cardstore_medium_mark(uint8_t (&out)[OD_STORE_MARK_SIZE]);
/* Under a guarded open: replace the mark file with mark, sync and close it, remount the same card
 * and read it back. True only when the reread bytes are mark. Touches no slot file. */
bool od_cardstore_medium_mark_write(const uint8_t (&mark)[OD_STORE_MARK_SIZE]);
#if OD_CAP_STORE_WRITE
/* Publish the open upload on a guarded mount only, and close the card. The data and an incomplete
 * header are synced before the VALID header. True only when the slot was reread VALID with this
 * digest on the same card. A card removed during the header's sync can keep a valid file that was
 * reported as failed: a lost card cannot be written to. */
bool od_cardstore_medium_publish(uint32_t *digest_out);
#endif
#endif

#endif
