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
#include "od_slot_hint.h"
#include "od_store_mark.h"

#ifndef OD_IMGSTORE_GROUPS
#define OD_IMGSTORE_GROUPS 0
#endif

#ifndef OD_IMGSTORE_GROUPS_EXCLUDED
#define OD_IMGSTORE_GROUPS_EXCLUDED 0
#endif

#if OD_IMGSTORE_GROUPS != 0 && OD_IMGSTORE_GROUPS != 1
#error "OD_IMGSTORE_GROUPS must be 0 or 1"
#endif
#if OD_IMGSTORE_GROUPS_EXCLUDED != 0 && OD_IMGSTORE_GROUPS_EXCLUDED != 1
#error "OD_IMGSTORE_GROUPS_EXCLUDED must be 0 or 1"
#endif
#if OD_IMGSTORE_GROUPS && OD_IMGSTORE_GROUPS_EXCLUDED
#error "OD_IMGSTORE_GROUPS is excluded from this profile"
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef od_store_slot_t od_imgstore_slot_t;
typedef od_store_info_t od_imgstore_info_t;

typedef enum {
    OD_IMGSTORE_INSPECT_UNREADABLE = 0,
    OD_IMGSTORE_INSPECT_BUSY,
    OD_IMGSTORE_INSPECT_UNUSABLE_GEOMETRY,
    OD_IMGSTORE_INSPECT_ERASED_PREFIX,
    OD_IMGSTORE_INSPECT_FOREIGN,
    OD_IMGSTORE_INSPECT_CORRUPT,
    OD_IMGSTORE_INSPECT_UNSUPPORTED_VERSION,
    OD_IMGSTORE_INSPECT_MISMATCH,
    OD_IMGSTORE_INSPECT_COMPATIBLE,
} od_imgstore_inspection_t;

/* Inspect the legacy superblock prefix without mounting, programming or erasing.
 * An erased prefix says nothing about the remaining flash. The caller must
 * hold the idle NOR route exclusively. A live image store returns BUSY. */
od_imgstore_inspection_t od_imgstore_inspect(const od_hal_spi_pins_t *pins,
                                            uint32_t identity_crc, uint32_t slot_payload_max);

#define OD_IMGSTORE_PREFIX_SIZE 32u

/* Extent claimed by a superblock, zero for non-IDIS data, or UINT32_MAX to protect
 * all later addresses if the prefix is incomplete or IDIS geometry cannot be decoded.
 * A claim does not authorize access. The owner must check the installed partition bounds. */
uint32_t od_imgstore_claimed_extent(od_span_t prefix);

/* Mount, or format an incompatible layout. OD_IMGSTORE_PRESERVE_UNKNOWN_LAYOUT
 * refuses a recognized store with a changed slot count or undecodable geometry. */
bool od_imgstore_mount(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
                       uint32_t slot_payload_max);

#if OD_STORE_REGISTRY
/* Mount only a compatible superblock. Publish legacy slideshow observations only
 * when raw is the selected legacy store. */
bool od_imgstore_mount_existing(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
                                uint32_t slot_payload_max, bool observe_legacy);
#if OD_CAP_STORE_INITIALIZE
/* Owner-confirmed initialization (protocols 12.3 and 13.2): erase and read back the format
 * sector and every slot header sector, publish the prefix once and read it back, program mark
 * into the first mark page and read it back, then mount only that layout. Whatever the medium
 * held is discarded. A SCRUB erases the rest of the image region beforehand. False leaves
 * nothing mounted. */
bool od_imgstore_initialize(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
                            uint32_t slot_payload_max, const uint8_t mark[OD_STORE_MARK_SIZE]);
#endif
#endif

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

#ifndef OD_IMGSTORE_DECODE
#define OD_IMGSTORE_DECODE 0
#endif
#if OD_IMGSTORE_DECODE
/* Decoding follows the legacy store's header policy. With contexts, the legacy store must be
 * write-once, and a context whose headers are decoded must be mounted write-once. */
#if OD_IMGSTORE_GROUPS || (OD_RAW_STORE_CONTEXTS && !OD_IMGSTORE_WRITE_ONCE_HEADER)
#error "OD_IMGSTORE_DECODE reads ordinary slots only"
#endif
/* Layout evaluation for a raw store whose owner reads it through its own transport, from the
 * bytes it read: the legacy store's layout and header policy, with no flash access here.
 * The prefix is the first OD_IMGSTORE_PREFIX_SIZE bytes of the medium; a slot header is the
 * first OD_IMGSTORE_SLOT_HEADER_SIZE bytes at od_imgstore_slot_address(). Geometry is
 * computed for `capacity` whatever the result; only COMPATIBLE vouches for it. */
#if OD_IMGSTORE_WRITE_ONCE_HEADER
#define OD_IMGSTORE_SLOT_HEADER_SIZE 24u
#else
#define OD_IMGSTORE_SLOT_HEADER_SIZE 20u
#endif
od_imgstore_inspection_t od_imgstore_decode_prefix(od_span_t prefix, uint32_t capacity,
                                                   uint32_t identity_crc,
                                                   uint32_t slot_payload_max,
                                                   od_imgstore_info_t *geometry);
#if OD_CAP_STORE_INITIALIZE
/* The prefix a fresh format writes for this layout, with its geometry: what decoding reads back
 * as COMPATIBLE. False, writing nothing, when no slot fits `capacity`. */
bool od_imgstore_encode_prefix(uint32_t capacity, uint32_t identity_crc, uint32_t slot_payload_max,
                               uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE],
                               od_imgstore_info_t *geometry);
#endif
uint32_t od_imgstore_slot_address(const od_imgstore_info_t *geometry, uint8_t index);
bool od_imgstore_decode_slot(const od_imgstore_info_t *geometry, od_span_t header,
                             od_imgstore_slot_t *out);
#endif

#if OD_IMGSTORE_GROUPS
#define OD_IMGSTORE_GROUP_MAX_PASSES 8u

typedef struct {
    uint32_t frame_bytes;
    uint32_t digest;
    uint32_t key;
    uint16_t width;
    uint16_t height;
    uint8_t head;
    uint8_t mode;
    uint8_t passes;
    uint8_t scheme;
} od_imgstore_group_t;

typedef enum {
    OD_IMGSTORE_GROUP_IO = 0,
    OD_IMGSTORE_GROUP_ORDINARY,
    OD_IMGSTORE_GROUP_HEAD,
    OD_IMGSTORE_GROUP_MEMBER,
    OD_IMGSTORE_GROUP_ORPHAN,
    OD_IMGSTORE_GROUP_BAD,
} od_imgstore_group_kind_t;

typedef enum {
    OD_IMGSTORE_GROUP_ERROR = 0,
    OD_IMGSTORE_GROUP_CHUNK,
    OD_IMGSTORE_GROUP_DONE,
#if OD_CAP_SLOT_HINTS
    OD_IMGSTORE_GROUP_CONFIRM, /* First scan failed. Finish the independent scan or abort. */
#endif
} od_imgstore_group_step_t;

typedef enum {
    OD_IMGSTORE_GROUP_FAILED = 0,
    OD_IMGSTORE_GROUP_COMMITTED,
    OD_IMGSTORE_GROUP_UNCERTAIN,
} od_imgstore_group_result_t;

typedef struct {
    od_span_t bytes;
    uint32_t offset;
    uint8_t pass;
    bool pass_end;
} od_imgstore_group_chunk_t;

/* Inspect physical metadata without notifying the slideshow or qualifying the mode.
 * The descriptor is available for HEAD and MEMBER. A read failure yields IO. */
od_imgstore_group_kind_t od_imgstore_group_inspect(uint8_t index, od_imgstore_group_t *out);
/* Read one index without observing the slideshow. kind and group are optional.
 * The group descriptor is available for HEAD and MEMBER. */
bool od_imgstore_slot_inspect(uint8_t index, od_imgstore_slot_t *out,
                              od_imgstore_group_kind_t *kind, od_imgstore_group_t *group);
bool od_imgstore_group_allows_ordinary(uint8_t index);
#if OD_CAP_SLOT_HINTS
/* Automatic paths project a structurally matching hint as BAD. Explicit host
 * rechecks bypass hints but still require fresh structural and replay checks.
 * Busy or failed medium access yields IO. */
od_imgstore_group_kind_t od_imgstore_group_inspect_playable(uint8_t index, bool host_recheck,
                                                           od_imgstore_group_t *out);
#endif

typedef enum {
    OD_IMGSTORE_GROUP_DEST_IO,
    OD_IMGSTORE_GROUP_DEST_CONFLICT,
    OD_IMGSTORE_GROUP_DEST_AVAILABLE,
} od_imgstore_group_dest_t;

/* Check the raw run independently of the requested per-pass payload size. */
od_imgstore_group_dest_t od_imgstore_group_destination(uint8_t head, uint8_t passes);
uint32_t od_imgstore_group_frame_capacity(void);

/* The caller supplies independently qualified mode and pixel rules, and holds the
 * config generation for the lifetime of the lease. The adapter must acquire the same
 * physical medium and range as the mounted NOR and retain it until release.
 * Unmount is ignored while the lease is active. Finish or abort before unmounting. */
bool od_imgstore_group_can_begin(const od_imgstore_group_t *desc);
bool od_imgstore_group_begin(const od_imgstore_group_t *desc, uint32_t *lease);
bool od_imgstore_group_write(uint32_t lease, od_span_t bytes);
bool od_imgstore_group_verify_begin(uint32_t lease);
bool od_imgstore_group_replay_begin(const od_imgstore_group_t *expected, uint32_t *lease);

/* Each CHUNK borrows scratch until accept. Check the qualified pixel rules on those
 * exact bytes and accept before advancing or passing a replay chunk to the panel.
 * Chunks never cross a pass. Inspect DONE before starting replay or finishing a write.
 * An invalid pixel in a preflight scan is recorded and rejects DONE after the full read.
 * On CONFIRM, keep the lease, continue with the same checks and expect ERROR even if
 * the second scan passes. Abort on cancellation.
 * After starting playback, abort the lease after panel cleanup even on ERROR. */
od_imgstore_group_step_t od_imgstore_group_next(uint32_t lease, od_mut_span_t scratch,
                                               od_imgstore_group_chunk_t *out);
bool od_imgstore_group_accept(uint32_t lease, bool pixels_ok);
#if OD_CAP_SLOT_HINTS
/* Report the first invalid code in this chunk by absolute byte offset, or
 * UINT32_MAX when valid. A confirmation scan can create a hint, never a draw. */
bool od_imgstore_group_accept_checked(uint32_t lease, uint32_t invalid_offset, uint8_t code);
#endif
bool od_imgstore_group_replay_start(uint32_t lease);

/* Finish publishes once after an accepted write scan. UNCERTAIN can leave a published
 * head and requires inspection before retrying. Abort releases the current lease. */
od_imgstore_group_result_t od_imgstore_group_finish(uint32_t lease, od_mut_span_t scratch);
void od_imgstore_group_abort(uint32_t lease);
#endif

#if OD_RAW_STORE_CONTEXTS
#include "od_flash_nor.h"
#include "od_imgstore_state.h"

/* The storage owner serializes calls and reserves a single context for each
 * route. Use zero-initialized contexts and keep them at a stable address.
 * The adapter resolves an initialized NOR device from a trusted board route.
 * Keep the route, device and header policy stable while mounted. If group
 * support is enabled, the raw adapter for that route must prove the same
 * chip and whole-device image area under its group lease. */
const od_flash_nor_device_t *od_imgstore_ctx_app_device(uint8_t route);

/* The caller supplies the known header policy and full replay identity.
 * Inspect and mount read the existing geometry. Mount accepts compatible
 * media only. The storage owner separately admits the medium for mutation. */
od_imgstore_inspection_t od_imgstore_ctx_inspect(uint8_t route, uint32_t identity_crc,
                                                 uint32_t slot_payload_max, bool write_once);
bool od_imgstore_ctx_mount(od_imgstore_ctx_t *ctx, uint8_t route, uint32_t identity_crc,
                           uint32_t slot_payload_max, bool write_once);
#if OD_CAP_STORE_INITIALIZE
/* As od_imgstore_initialize(), for the context's route. */
bool od_imgstore_ctx_initialize(od_imgstore_ctx_t *ctx, uint8_t route, uint32_t identity_crc,
                                uint32_t slot_payload_max, bool write_once,
                                const uint8_t mark[OD_STORE_MARK_SIZE]);
#endif
/* Finish or abort active operations first. The board owns the NOR lifecycle. */
bool od_imgstore_ctx_unmount(od_imgstore_ctx_t *ctx);
const od_imgstore_info_t *od_imgstore_ctx_status(const od_imgstore_ctx_t *ctx);

bool od_imgstore_ctx_storing(od_imgstore_ctx_t *ctx);
bool od_imgstore_ctx_slot(od_imgstore_ctx_t *ctx, uint8_t index, od_imgstore_slot_t *out);
#if OD_CAP_SLIDESHOW
uint8_t od_imgstore_ctx_playable(od_imgstore_ctx_t *ctx, od_mut_span_t mask);
#endif
bool od_imgstore_ctx_erase(od_imgstore_ctx_t *ctx, uint8_t index);
bool od_imgstore_ctx_erase_all(od_imgstore_ctx_t *ctx);
bool od_imgstore_ctx_begin(od_imgstore_ctx_t *ctx, uint8_t index, uint16_t w, uint16_t h,
                           uint8_t scheme, uint8_t passes, uint32_t payload_len);
bool od_imgstore_ctx_write(od_imgstore_ctx_t *ctx, od_span_t data);
bool od_imgstore_ctx_finish(od_imgstore_ctx_t *ctx, uint32_t *digest_out);
void od_imgstore_ctx_abort(od_imgstore_ctx_t *ctx);
bool od_imgstore_ctx_read(od_imgstore_ctx_t *ctx, uint8_t index, uint32_t offset, od_mut_span_t dst);
/* Before finish: CRC-32 of the payload the active write has programmed, read back from the
 * part, so a commit does not publish a digest the part does not hold. The second form is the
 * legacy store's. */
bool od_imgstore_ctx_written_crc(od_imgstore_ctx_t *ctx, uint32_t *crc_out);
bool od_imgstore_written_crc(uint32_t *crc_out);
/* The legacy writer has received the entire payload and its readback matches the input. */
bool od_imgstore_written_matches(void);

#if OD_IMGSTORE_GROUPS
od_imgstore_group_kind_t od_imgstore_ctx_group_inspect(od_imgstore_ctx_t *ctx, uint8_t index,
                                                       od_imgstore_group_t *out);
#if OD_CAP_SLOT_HINTS
od_imgstore_group_kind_t od_imgstore_ctx_group_inspect_playable(od_imgstore_ctx_t *ctx, uint8_t index,
                                                                bool host_recheck,
                                                                od_imgstore_group_t *out);
#endif
bool od_imgstore_ctx_group_allows_ordinary(od_imgstore_ctx_t *ctx, uint8_t index);
od_imgstore_group_dest_t od_imgstore_ctx_group_destination(od_imgstore_ctx_t *ctx, uint8_t head,
                                                           uint8_t passes);
uint32_t od_imgstore_ctx_group_frame_capacity(od_imgstore_ctx_t *ctx);
bool od_imgstore_ctx_group_can_begin(od_imgstore_ctx_t *ctx, const od_imgstore_group_t *desc);
bool od_imgstore_ctx_group_begin(od_imgstore_ctx_t *ctx, const od_imgstore_group_t *desc,
                                 uint32_t *lease);
bool od_imgstore_ctx_group_write(od_imgstore_ctx_t *ctx, uint32_t lease, od_span_t bytes);
bool od_imgstore_ctx_group_verify_begin(od_imgstore_ctx_t *ctx, uint32_t lease);
bool od_imgstore_ctx_group_replay_begin(od_imgstore_ctx_t *ctx, const od_imgstore_group_t *expected,
                                        uint32_t *lease);
od_imgstore_group_step_t od_imgstore_ctx_group_next(od_imgstore_ctx_t *ctx, uint32_t lease,
                                                    od_mut_span_t scratch,
                                                    od_imgstore_group_chunk_t *out);
bool od_imgstore_ctx_group_accept(od_imgstore_ctx_t *ctx, uint32_t lease, bool pixels_ok);
#if OD_CAP_SLOT_HINTS
bool od_imgstore_ctx_group_accept_checked(od_imgstore_ctx_t *ctx, uint32_t lease,
                                          uint32_t invalid_offset, uint8_t code);
#endif
bool od_imgstore_ctx_group_replay_start(od_imgstore_ctx_t *ctx, uint32_t lease);
void od_imgstore_ctx_group_abort(od_imgstore_ctx_t *ctx, uint32_t lease);
od_imgstore_group_result_t od_imgstore_ctx_group_finish(od_imgstore_ctx_t *ctx, uint32_t lease,
                                                        od_mut_span_t scratch);
bool od_imgstore_ctx_slot_inspect(od_imgstore_ctx_t *ctx, uint8_t index, od_imgstore_slot_t *out,
                                  od_imgstore_group_kind_t *kind, od_imgstore_group_t *group);
#endif
#endif /* OD_RAW_STORE_CONTEXTS */

#ifdef __cplusplus
}
#endif
#endif /* OD_IMGSTORE_H */
