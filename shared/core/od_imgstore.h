/* od_imgstore -- fixed slots of panel-ready image data in SPI NOR.
 *
 * NO BUFFER. A 2.6" BWRY frame is 16560 bytes and this part has 480 bytes of RAM to spare, so
 * bytes are programmed as they arrive and the digest is accumulated over the same stream.
 * Nothing is ever held, which is also why the image cannot be verified by reading it back
 * during the write.
 *
 * 4 KB SECTORS, NOT 64 KB BLOCKS. The measured part is 512 KiB; at a 64 KB stride it would
 * hold seven slots and waste most of itself. Sector granularity gives 25 slots of a 2.6"
 * frame. Slots are sector-aligned so rewriting one cannot disturb a neighbour.
 *
 * state = WRITING IS THE TORN-WRITE GUARD. The header goes down first as WRITING, the payload
 * streams, and only then is the header's first page rewritten to VALID. Power loss at any
 * point leaves a WRITING slot, which mount treats as free. No slot can ever be half-valid, so
 * there is no scan-time repair and no partially-correct image to display.
 */
#ifndef OD_IMGSTORE_H
#define OD_IMGSTORE_H

#include <stdbool.h>
#include <stdint.h>

#include "od_hal_spi.h"
#include "od_store.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef od_store_slot_t od_imgstore_slot_t;
typedef od_store_info_t od_imgstore_info_t;

/* Mount, or format if the superblock does not match the full replay identity. */
bool od_imgstore_mount(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
                       uint32_t slot_payload_max);

void od_imgstore_unmount(void);

const od_imgstore_info_t *od_imgstore_status(void);
bool od_imgstore_storing(void);

bool od_imgstore_slot(uint8_t index, od_imgstore_slot_t *out);
#if OD_CAP_SLIDESHOW
uint8_t od_imgstore_playable(od_mut_span_t mask);
#endif

/* Erase one slot, or every slot. Blocking: a sector erase is tens of ms and a slot is
 * several sectors. Called from command handling, never from a refresh path. */
bool od_imgstore_erase(uint8_t index);
bool od_imgstore_erase_all(void); /* Only slot header sectors. */

/* Probe and scrub all sectors after the superblock, independent of mount state. */
bool od_imgstore_erase_part(const od_hal_spi_pins_t *pins);

/* Streaming write. begin -> write* -> finish, and abort if anything goes wrong in between.
 * `payload_len` must be known up front: it sizes the erase and is written into the header
 * before any payload byte exists to describe it. */
bool od_imgstore_begin(uint8_t index, uint16_t w, uint16_t h, uint8_t scheme,
                       uint8_t passes, uint32_t payload_len);
bool od_imgstore_write(const uint8_t *data, uint32_t len);
bool od_imgstore_finish(uint32_t *digest_out);
void od_imgstore_abort(void);

/* Read payload bytes back out of a VALID slot. */
bool od_imgstore_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len);

/* CRC-32 of a payload, for a host that wants to predict a digest before uploading. */
uint32_t od_imgstore_crc32(uint32_t crc, const uint8_t *data, uint32_t len);

#ifdef __cplusplus
}
#endif
#endif /* OD_IMGSTORE_H */
