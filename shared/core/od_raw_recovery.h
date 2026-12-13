/* Guarded raw image-store recovery. The store stays offline during these operations. */
#ifndef OD_RAW_RECOVERY_H
#define OD_RAW_RECOVERY_H

#include "od_caps.h"
#include "od_span.h"

#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
#include "od_cmd.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define OD_RAW_SUPERBLOCK_SIZE 32u
#define OD_RAW_ID_SIZE 16u
#define OD_RAW_RECOVERY_KEY_SIZE 116u

typedef enum {
    OD_RAW_MEDIA_UNPROVEN = 0,
    OD_RAW_MEDIA_ORDINARY_ONLY,
    OD_RAW_MEDIA_IDENTIFIED
} od_raw_media_proof_t;

typedef struct {
    od_raw_media_proof_t proof;
    uint8_t board[OD_RAW_ID_SIZE];
    uint8_t serial[OD_RAW_ID_SIZE];
    uint8_t medium;           /* Stable nonzero backing-medium type. */
    uint32_t start;
    uint32_t length;
    uint32_t capacity;
    uint32_t continuity;    /* Adapter's selection generation, including bus and CS. */
    bool fixed;             /* Physical replacement breaks live ownership. */
} od_raw_media_t;

typedef struct {
    uint32_t generation;
    uint32_t legacy_crc;
    uint32_t checked_crc;
    uint32_t executor_crc;
    uint32_t map_prefix_crc; /* CRC of identity bytes 0–13 when map_variable is set. */
    uint32_t stride;
    uint8_t count;
    bool map_variable;
} od_raw_config_t;

typedef enum {
    OD_RAW_KEY_IO = 0,
    OD_RAW_KEY_CLEAN,
    OD_RAW_KEY_PRESENT,
    OD_RAW_KEY_MALFORMED
} od_raw_key_state_t;

typedef enum {
    OD_RAW_RETRY = 0,
    OD_RAW_CONFIG_REPAIR,
    OD_RAW_PENDING_CONFIG_REPAIR,
    OD_RAW_CORRUPT_KEY,
    OD_RAW_MEDIA_UNAVAILABLE,
    OD_RAW_MEDIA_MISMATCH,
    OD_RAW_DAMAGED,
    OD_RAW_UNSUPPORTED_VERSION,
    OD_RAW_MAP_RESTORE,
    OD_RAW_RESET_PENDING,
    OD_RAW_MOUNT_WRITABLE,
    OD_RAW_MOUNT_READ_ONLY,
    OD_RAW_FORMAT_REQUIRED,
    OD_RAW_FORMAT_DONE,
    OD_RAW_RETIREMENT_REQUIRED  /* Inspection found an eligible interrupted format record. */
} od_raw_recovery_status_t;

typedef struct {
    od_raw_recovery_status_t status;
    uint8_t arg; /* Version or map byte when applicable. */
    bool ordinary_only;
} od_raw_recovery_result_t;

typedef enum {
    OD_RAW_SCRUB_INCOMPLETE = 0,
    OD_RAW_SCRUB_KEY_FAILURE, /* Full partition verified blank. */
    OD_RAW_SCRUB_DONE
} od_raw_scrub_result_t;

/* Evaluate recovery admission without modifying the key or medium. */
od_raw_recovery_result_t od_raw_recovery_inspect(void);

/* Evaluate recovery admission and retire an eligible interrupted format record. Never erase.
 * The caller must serialize exposing the result with media/config changes. */
od_raw_recovery_result_t od_raw_recovery_mount(void);

/* Fresh automatic format. Re-evaluates clean-key admission under exclusive
 * ownership. Ordinary-only media require fixed backing and live continuity. */
od_raw_recovery_result_t od_raw_recovery_format(void);

/* Call only during the authorized physical reset image phase. A fresh invocation
 * captures the selected part in *bound and may replace a foreign key. A retry
 * must supply that same binding. An ordinary-only store requires fixed backing
 * and nonzero live continuity. It can be scrubbed without key mutation and
 * reports KEY_FAILURE after blank verification.
 * After boot a retry may pass a zero-initialized binding to use a matching RESET
 * marker, with the current selection still resolved independently. */
od_raw_scrub_result_t od_raw_recovery_scrub(bool fresh, od_raw_media_t *bound);

/* Target hooks. Acquire pins the selection, config generation and I/O route,
 * and excludes competing operations. A successful probe checks the real selected
 * backing medium and the dedicated image range. IDENTIFIED entails a proven
 * unique immutable board and chip ID. ORDINARY_ONLY entails checked selection,
 * I/O, bounds and live continuity even without a usable unique chip serial.
 * The first probe after acquire re-reads the media identity. Further probes are
 * made around sector operations and may use that proof only while continuity
 * remains positively established. Return UNPROVEN on loss of ownership,
 * selection, bounds or communication.
 * All addresses are absolute within the backing medium, starting at media.start.
 * I/O must never follow a changed selection or operate after ownership loss.
 * Each read issues an independent uncached transaction. Mutations wait for
 * completion. The shared scrub services the target between sectors. Hooks
 * service watchdog/BLE during longer operations and exclude concurrent mutations. */
bool od_raw_app_acquire(void);
void od_raw_app_release(void);
od_raw_media_t od_raw_app_probe(void);
/* True only for complete checked config and proven executor evidence. */
bool od_raw_app_config(od_raw_config_t *out);
/* The board-local key survives config, claim and settings wipes. CLEAN proves
 * durable absence. PRESENT fills the whole span. MALFORMED indicates a record
 * of the wrong size. Replace and clear must be durable old-or-new operations,
 * including through power cuts, compaction and low space. */
od_raw_key_state_t od_raw_app_key_read(od_mut_span_t bytes);
bool od_raw_app_key_replace(od_span_t bytes);
bool od_raw_app_key_clear(void);
/* A fresh reset is about to replace a foreign or uncertain key. Warn that
 * any absent medium's contents remain unsanitized and need a separate reset. */
void od_raw_app_warn_reset_key_replace(bool confirmed_foreign);
bool od_raw_app_read(uint32_t address, od_mut_span_t bytes);
bool od_raw_app_erase_sector(uint32_t address);
bool od_raw_app_program_page(uint32_t address, od_span_t bytes);
void od_raw_app_service(void);

/* A route is a board binding index. Keep it fixed for the store's lifetime. */
typedef struct {
    uint8_t route;
} od_raw_recovery_ctx_t;

#if OD_STORE_FACTORY_RESET
/* Qualified factory reset. The caller owns the exact route continuously from fresh
 * proof through this scrub and result publication, under durable inventory intent.
 * NULL uses the legacy raw route. A foreign recovery key is preserved. */
od_raw_scrub_result_t od_raw_recovery_scrub_proven(const od_raw_recovery_ctx_t *ctx,
                                                  const od_raw_media_t *current);
#endif

#if defined(OD_RAW_STORE_CONTEXTS) && OD_RAW_STORE_CONTEXTS
/* Same admission and retirement policies as the legacy entry points. A format
 * result describes the layout and never grants permission to initialize it. */
od_raw_recovery_result_t od_raw_recovery_ctx_inspect(const od_raw_recovery_ctx_t *ctx);
od_raw_recovery_result_t od_raw_recovery_ctx_mount(const od_raw_recovery_ctx_t *ctx);

/* Use the same ownership and I/O guarantees as the legacy hooks. Each route
 * uses a separate durable recovery record, including when media are absent. */
bool od_raw_ctx_app_acquire(uint8_t route);
void od_raw_ctx_app_release(uint8_t route);
od_raw_media_t od_raw_ctx_app_probe(uint8_t route);
bool od_raw_ctx_app_config(uint8_t route, od_raw_config_t *out);
od_raw_key_state_t od_raw_ctx_app_key_read(uint8_t route, od_mut_span_t bytes);
bool od_raw_ctx_app_key_clear(uint8_t route);
bool od_raw_ctx_app_read(uint8_t route, uint32_t address, od_mut_span_t bytes);
bool od_raw_ctx_app_erase_sector(uint8_t route, uint32_t address);
bool od_raw_ctx_app_program_page(uint8_t route, uint32_t address, od_span_t bytes);
void od_raw_ctx_app_service(uint8_t route);
#endif

#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
/* Dispatch only after the normal gates, with the current CCM-open context.
 * The command and invalidation run on the same serialized dispatch pump.
 * Call invalidate on sleep/reset/session end or any intervening change to
 * config, media selection, recovery key or store, including reversible ones. */
od_cmd_result_t od_raw_reinit_command(const od_cmd_ctx_t *ctx, od_span_t body);
void od_raw_reinit_invalidate(void);

/* These hooks run under the raw mutation lock. Ready proves a qualified
 * NOR store and a real current BLE link, excludes transfer, pending arm,
 * queued display, raw SPI and config activity, and reports the ATT MTU.
 * For ordinary-only NOR, qualification must prove physical replacement
 * ends the session and continuity must include model, bus and CS. */
bool od_raw_app_reinit_ready(const od_reply_t *owner, uint16_t *att_mtu);
/* Reserve the timing, I/O ownership and durable key capacity until release.
 * No persistent writes. Reject before mutation if the watchdog, time budget,
 * power or storage guarantees cannot be met. */
bool od_raw_app_reinit_reserve(const od_raw_media_t *media, unsigned erase_count,
                              uint32_t budget_ms);
/* Called once after final admission, before the first persistent mutation. */
void od_raw_app_reinit_invalidate_store(void);
/* Remount with the existing hold, clean key and checked v2 layout. Verify
 * that the exposed store really is empty. Never writes or auto-formats. */
bool od_raw_app_reinit_mount_empty(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* OD_RAW_RECOVERY_H */
