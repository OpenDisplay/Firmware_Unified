/* Image-slot storage interface. */
#ifndef OD_STORE_H
#define OD_STORE_H

#include "od_caps.h"
#include "od_span.h"
#include "opendisplay_protocol.h"

#ifndef OD_STORE_SLOT_MAX
#define OD_STORE_SLOT_MAX OD_FLASH_SLOT_COUNT_MAX
#endif

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* STATE VALUES ARE A BIT LATTICE, NOT LABELS. A NOR program can only clear bits, so each
 * state must be reachable from the one before it by clearing bits alone -- otherwise the
 * header would need an erase to advance, and an erase cannot be atomic with the payload it
 * is meant to validate. FREE is the erased value, and
 *
 *     FREE 0xFF  ->  WRITING 0xFE  ->  VALID 0xFC  ->  BAD 0x00
 *
 * is monotonically decreasing in set bits. Picking a memorable constant like 0xA5 for VALID
 * instead silently ANDs with 0xFE and stores 0xA4, which reads back as no state at all. */
enum {
    OD_SLOT_FREE = 0xFFu,
    OD_SLOT_WRITING = 0xFEu,
    OD_SLOT_VALID = 0xFCu,
    OD_SLOT_BAD = 0x00u
};

typedef struct {
    uint8_t  state;
    uint16_t width;
    uint16_t height;
    uint8_t  colour_scheme;
    uint8_t  pass_count;
    uint32_t payload_len;
    uint32_t digest;          /* CRC-32 over the stored payload */
} od_store_slot_t;

typedef struct {
    bool     mounted;
    uint8_t  slot_count;
    uint8_t  backend;         /* zero omits the optional INFO backend byte */
    uint32_t slot_stride;     /* bytes, a multiple of the sector size */
    uint32_t capacity;
} od_store_info_t;

const od_store_info_t *od_store_status(void);

/* True while a stored upload owns the backend. */
bool od_store_storing(void);

bool od_store_slot(uint8_t index, od_store_slot_t *out);

#if OD_CAP_SLIDESHOW
/* Read the playable bits into mask (LSB first), and return the number of slots.
 * Call while the backend is awake and idle. A missing store returns zero. */
uint8_t od_store_playable(od_mut_span_t mask);
#endif

/* Erase one slot, or every slot. Blocking: a sector erase is tens of ms and a slot is
 * several sectors. Called from command handling, never from a refresh path. */
bool od_store_erase(uint8_t index);
bool od_store_erase_all(void); /* Raw stores erase only slot header sectors. */

/* Streaming write. begin -> write* -> finish, and abort if anything goes wrong in between.
 * `payload_len` must be known up front: it sizes the erase and is written into the header
 * before any payload byte exists to describe it. */
bool od_store_begin(uint8_t index, uint16_t w, uint16_t h, uint8_t scheme,
                    uint8_t passes, uint32_t payload_len);
bool od_store_write(const uint8_t *data, uint32_t len);
bool od_store_finish(uint32_t *digest_out);
void od_store_abort(void);

/* Read payload bytes back out of a VALID slot. */
bool od_store_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len);

#ifdef __cplusplus
}
#endif
#endif /* OD_STORE_H */
