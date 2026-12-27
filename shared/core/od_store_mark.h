/* od_store_mark -- the ownership mark of protocol 13.5: codec, adoption test and the raw page log.
 *
 * Plain C over byte buffers. A raw store keeps marks in pages OD_STORE_MARK_PAGE_FIRST to
 * OD_STORE_MARK_PAGE_LAST of its format sector; a card keeps one in OD_STORE_MARK_FILE. The target
 * reads and programs the medium; this module decides what the bytes mean. */
#ifndef OD_STORE_MARK_H
#define OD_STORE_MARK_H

#include <stdbool.h>
#include <stdint.h>

#include "od_caps.h"
#include "opendisplay_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    OD_STORE_MARK_ID_SIZE = 16u,
    /* A mark fills the first OD_STORE_MARK_SIZE bytes of its page; the rest stays erased. */
    OD_STORE_MARK_PAGES = OD_STORE_MARK_PAGE_LAST - OD_STORE_MARK_PAGE_FIRST + 1u,
    OD_STORE_MARK_PREFIX_SIZE = 32u,
};

typedef struct {
    uint8_t device[OD_STORE_MARK_ID_SIZE];
    uint8_t medium[OD_STORE_MARK_ID_SIZE];
    uint64_t nonce;
    uint32_t bind;
} od_store_mark_t;

/* The live identity a mark is checked against. nonce is the current adopted incarnation: the
 * nonce of a valid mark naming this device, medium and bind, or zero when the store reads
 * unadopted. room is false for a raw store whose page 15 is not erased (ADOPT gives CAPACITY). */
typedef struct {
    uint8_t medium[OD_STORE_MARK_ID_SIZE];
    uint32_t bind;
    uint64_t nonce;
    bool room;
} od_store_mark_live_t;

void od_store_mark_encode(const od_store_mark_t *mark, uint8_t out[OD_STORE_MARK_SIZE]);
/* True for a valid mark: magic, version, kind ADOPTED, zero reserved bytes, nonzero nonce, CRC. */
bool od_store_mark_decode(const uint8_t in[OD_STORE_MARK_SIZE], od_store_mark_t *out);

/* CRC-32 of the layout key: a raw store's 32-byte prefix, start:u32le and length:u32le; a card's
 * capacity:u64le and FAT volume serial:u32le. */
uint32_t od_store_mark_bind_raw(const uint8_t prefix[OD_STORE_MARK_PREFIX_SIZE], uint32_t start,
                                uint32_t length);
uint32_t od_store_mark_bind_sd(uint64_t capacity, uint32_t serial);

/* The mark's nonce when it names this device, medium and bind; zero otherwise. */
uint64_t od_store_mark_adopted(const od_store_mark_t *mark,
                               const uint8_t device[OD_STORE_MARK_ID_SIZE],
                               const uint8_t medium[OD_STORE_MARK_ID_SIZE], uint32_t bind);

/* A card's mark file: exactly OD_STORE_MARK_SIZE bytes holding one valid mark. */
bool od_store_mark_file(const uint8_t *bytes, uint32_t len, od_store_mark_t *out);

/* The raw page log, fed the pages of one read of the format sector in ascending order. The
 * current mark is the one in the highest page that holds one; ADOPT programs the lowest erased
 * page above the highest page that is not erased in all of its bytes. */
typedef struct {
    od_store_mark_t mark;
    uint8_t mark_page;  /* 0: no page holds a mark */
    uint8_t last_used;  /* highest page not erased throughout; 0: none */
    uint8_t fed;        /* the next page expected */
} od_store_mark_log_t;

void od_store_mark_log_init(od_store_mark_log_t *log);
/* False when page is out of order or out of range; the log is then unusable. */
bool od_store_mark_log_page(od_store_mark_log_t *log, uint8_t page,
                            const uint8_t bytes[OD_STORE_MARK_PAGE_SIZE]);
/* True once every mark page was fed. */
bool od_store_mark_log_complete(const od_store_mark_log_t *log);
/* The page ADOPT programs next, or zero when page 15 is not erased. */
uint8_t od_store_mark_log_next(const od_store_mark_log_t *log);
/* The current mark, or NULL. */
const od_store_mark_t *od_store_mark_log_current(const od_store_mark_log_t *log);
/* The live view of a completely fed log for this device, medium and bind. */
void od_store_mark_log_live(const od_store_mark_log_t *log,
                            const uint8_t device[OD_STORE_MARK_ID_SIZE],
                            const uint8_t medium[OD_STORE_MARK_ID_SIZE], uint32_t bind,
                            od_store_mark_live_t *out);

/* A programmed page read back: the encoded mark followed by an erased suffix. */
bool od_store_mark_page_holds(const uint8_t page[OD_STORE_MARK_PAGE_SIZE],
                              const uint8_t mark[OD_STORE_MARK_SIZE]);

#if OD_STORE_LEGACY_OWNER
typedef enum {
    OD_LEGACY_MARK_UNPROVEN,
    OD_LEGACY_MARK_UNADOPTED,
    OD_LEGACY_MARK_ADOPTED,
    OD_LEGACY_MARK_UNREADABLE,
} od_legacy_mark_t;

/* Ownership evidence for the selected legacy store. For an erase with storage held,
 * a removable backend opens the final guarded mount and reads its mark. */
od_legacy_mark_t od_store_adopt_app_legacy_mark(bool erase);

/* This device in a mark: the SECURITY_V2 uid (od_sec2_app_uid(), stable on one chip across
 * firmware updates, unclaim and factory reset) followed by eight zero bytes. Not secret. */
void od_store_mark_device(uint8_t out[OD_STORE_MARK_ID_SIZE]);
#endif

#if OD_CAP_STORE_ADOPT
/* A fresh mark for this device naming medium and bind, with a nonzero nonce from the
 * cryptographic random source. False when the source fails. */
bool od_store_mark_new(const uint8_t medium[OD_STORE_MARK_ID_SIZE], uint32_t bind,
                       uint8_t out[OD_STORE_MARK_SIZE], uint64_t *nonce);
#endif

#ifdef __cplusplus
}
#endif
#endif /* OD_STORE_MARK_H */
