#ifndef OD_IMGSTORE_STATE_H
#define OD_IMGSTORE_STATE_H

#if OD_IMGSTORE_GROUPS
#include "od_raw_recovery.h"
#endif

#ifndef OD_IMGSTORE_WRITE_ONCE_HEADER
#define OD_IMGSTORE_WRITE_ONCE_HEADER 0
#endif

/* In-flight write. No payload buffer -- see the header. */
typedef struct {
    bool     active;
    uint8_t  index;
    uint32_t addr;        /* next flash address to program */
    uint32_t remaining;
    uint32_t crc;
#if OD_RAW_STORE_CONTEXTS || OD_IMGSTORE_WRITE_ONCE_HEADER
    uint32_t payload_len;
    uint16_t w, h;
    uint8_t scheme, passes;
#endif
} od_imgstore_writer_t;

#if OD_IMGSTORE_GROUPS
typedef enum {
    OD_IMGSTORE_GROUP_IDLE = 0,
    OD_IMGSTORE_GROUP_LOCKED,
    OD_IMGSTORE_GROUP_WRITE,
    OD_IMGSTORE_GROUP_VERIFY_WRITE,
    OD_IMGSTORE_GROUP_WRITE_READY,
    OD_IMGSTORE_GROUP_VERIFY_REPLAY,
#if OD_CAP_SLOT_HINTS
    OD_IMGSTORE_GROUP_CONFIRM_REPLAY,
#endif
    OD_IMGSTORE_GROUP_REPLAY_READY,
    OD_IMGSTORE_GROUP_REPLAY,
} od_imgstore_group_phase_t;

typedef struct {
    od_raw_media_t media;
    od_imgstore_group_t desc;
    od_imgstore_group_phase_t phase;
    uint32_t lease;
    uint32_t offset;
    uint32_t crc;
    od_span_t pending;
    uint32_t checkpoints[OD_IMGSTORE_GROUP_MAX_PASSES];
    bool pixels_ok;
#if OD_RAW_STORE_CONTEXTS
    bool owns_transfer;
#endif
#if OD_CAP_SLOT_HINTS
    uint32_t config_generation;
    uint32_t invalid_offset;
    uint32_t failed_crc;
    uint32_t failed_offset;
    uint8_t invalid_code;
    uint8_t failed_code;
    bool failed_pixels_ok;
#endif
} od_imgstore_group_state_t;
#endif

/* Public builds allocate this state statically or within their storage owner. */
typedef struct {
    od_imgstore_info_t info;
    od_imgstore_writer_t writer;
#if OD_IMGSTORE_GROUPS
    od_imgstore_group_state_t group;
#if OD_CAP_SLOT_HINTS
    uint32_t hint_layout;
#if OD_RAW_STORE_CONTEXTS
    od_slot_hint_ctx_t hints;
#endif
#endif
#endif
#if OD_RAW_STORE_CONTEXTS
    const od_flash_nor_device_t *device;
    uint8_t route;
    bool write_once;
#endif
} od_imgstore_ctx_t;

#endif /* OD_IMGSTORE_STATE_H */
