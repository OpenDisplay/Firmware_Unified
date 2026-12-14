#ifndef OD_STORE_RECORDS_H
#define OD_STORE_RECORDS_H

#include "od_caps.h"

#include <stdint.h>

#if OD_STORE_RECORDS

#include <stdbool.h>
#include <stddef.h>

#include "od_raw_recovery.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OD_STORE_RECORD_ACTIVE_MAX 4u
#define OD_STORE_RECORD_MAX 12u
#define OD_STORE_RECORD_ID_SIZE 16u
#define OD_STORE_RECORD_BYTES (20u + 48u * OD_STORE_RECORD_MAX)

typedef enum {
    OD_STORE_RECORD_OK = 0,
    OD_STORE_RECORD_IO,
    OD_STORE_RECORD_RECOVERY,
    OD_STORE_RECORD_CONFLICT,
    OD_STORE_RECORD_STALE,
    OD_STORE_RECORD_CAPACITY,
    OD_STORE_RECORD_UNPROVEN
} od_store_record_result_t;

typedef enum {
    OD_STORE_RECORD_UNADOPTED = 0,
    OD_STORE_RECORD_ADOPTED,
    OD_STORE_RECORD_BLOCKED
} od_store_record_access_t;

/* Evidence supplied under exclusive ownership, from the current device and board-approved
 * region. A proven identity is the adapter's canonical, stable identifier for the physical
 * backing medium, independent of its socket. Use a fixed identity only when replacement
 * is physically impossible. A model, label, layout checksum or saved record is insufficient.
 *
 * Raw start/length are byte bounds; SD uses zero bounds. Capacity is in bytes. Layout is
 * the adapter's checked layout key, used with identity and bounds. An invalid or
 * incompatible layout cannot match an adopted incarnation. */
typedef struct {
    uint64_t capacity;
    uint32_t start;
    uint32_t length;
    uint32_t layout;
    uint8_t identity[OD_STORE_RECORD_ID_SIZE];
    uint8_t id;
    uint8_t backend;
    bool proven;
    bool compatible;
} od_store_evidence_t;

/* Caller-owned workspace for one device. Serialize load, use and updates with all metadata
 * writers. Keep it at a fixed address and reload after a failed publication. The bytes and
 * loaded flag are private to the implementation. No image-media I/O is performed here. */
typedef struct {
    uint8_t bytes[OD_STORE_RECORD_BYTES];
    bool loaded;
} od_store_records_t;

typedef struct {
    uint64_t epoch;
    uint16_t count;
    uint8_t flags;
} od_store_record_report_t;

typedef struct {
    uint8_t id;
    uint8_t backend;
    uint8_t outcome;
} od_store_record_item_t;

od_store_record_result_t od_store_records_load(od_store_records_t *records);

/* A blocked result applies to legacy access as well. A successful adoption lookup still
 * requires the caller to prove live continuity before opening or accessing the image store. */
od_store_record_access_t od_store_records_lookup(const od_store_records_t *records,
                                                const od_store_evidence_t *current,
                                                uint64_t *nonce_out);

/* Structural validation of identity and bounds. The adapter supplies live proof. */
bool od_store_records_evidence_valid(const od_store_evidence_t *current);

/* Check adoption and capacity with the same loaded record used for publication.
 * Keep the record serialized between this check and adoption. */
od_store_record_result_t od_store_records_adopt_check(const od_store_records_t *records,
                                                    const od_store_evidence_t *current);

/* For explicit owner adoption, after independent read-only qualification and authorization.
 * A successful commit allocates a fresh nonce. No publication on a refused admission. */
od_store_record_result_t od_store_records_adopt(od_store_records_t *records,
                                              const od_store_evidence_t *current,
                                              uint64_t *nonce_out);

#if OD_CAP_STORE_INITIALIZE
/* For owner-confirmed initialization of a raw region. Intended evidence is the current medium
 * and bounds with the layout about to be published. This medium's entry at the same location
 * and bounds may record any layout and adoption, and is replaced. Every other condition that
 * blocks a lookup refuses with RECOVERY. Check before the first erase with the same loaded
 * record used for publication, which must admit every publication the sequence makes.
 * Retire_bytes is the record that retires the existing entry, or zero when none is needed;
 * commit_bytes is the record that commits the new incarnation. */
od_store_record_result_t od_store_records_initialize_check(const od_store_records_t *records,
                                                         const od_store_evidence_t *intended,
                                                         uint32_t *retire_bytes,
                                                         uint32_t *commit_bytes);

/* Before the first media write, record the intended layout unadopted in place of an existing
 * entry at this location, so that no cut leaves media matching an earlier incarnation's nonce.
 * Writes nothing when there is no entry or it already says exactly that. */
od_store_record_result_t od_store_records_initialize_begin(od_store_records_t *records,
                                                         const od_store_evidence_t *intended);

/* After the empty layout is verified, commit it as a fresh adopted incarnation. */
od_store_record_result_t od_store_records_initialize(od_store_records_t *records,
                                                   const od_store_evidence_t *intended,
                                                   uint64_t *nonce_out);
#endif

/* Build an implicit legacy inventory item from the existing read-only raw recovery verdict
 * and fresh independent proof. Leaves the legacy key, format and media in place. An
 * ordinary-only raw probe cannot migrate evidence into this journal. */
bool od_store_records_legacy_raw(od_store_evidence_t *out, uint8_t id,
                                const od_raw_media_t *media, od_raw_recovery_result_t inspection,
                                uint32_t layout);

/* Preserve a proven legacy store before it can become absent. This records reset inventory
 * evidence only and grants no adoption. Call with a board-approved implicit legacy binding,
 * outside inventory queries and refused commands. */
od_store_record_result_t od_store_records_remember_legacy(od_store_records_t *records,
                                                         const od_store_evidence_t *current);

/* Detect an implicit candidate with no exact durable entry at a location still
 * associated with a different medium. Such an inventory needs independent resolution. */
bool od_store_records_implicit_replacement(const od_store_records_t *records,
                                           const od_store_evidence_t *current);

/* Start after trusted physical authorization. Atomically save intent and all remembered
 * stores, together with any independently proven implicit legacy stores present now. Existing
 * unresolved entries remain reportable. Before clearing config or credentials check that
 * reset_finish has successfully made all outcomes durable. */
od_store_record_result_t od_store_records_reset_begin(od_store_records_t *records,
                                                    const od_store_evidence_t *implicit,
                                                    size_t count);
od_store_record_result_t od_store_records_reset_finish(od_store_records_t *records,
                                                     uint64_t epoch);

od_store_record_result_t od_store_records_report(const od_store_records_t *records,
                                                od_store_record_report_t *out);
od_store_record_result_t od_store_records_report_entry(const od_store_records_t *records,
                                                      uint64_t epoch, uint16_t index,
                                                      od_store_record_item_t *out);

typedef enum {
    OD_STORE_RESET_MATCH_UNKNOWN,
    OD_STORE_RESET_MATCH_FOREIGN,
    OD_STORE_RESET_MATCH_MEDIUM,
    OD_STORE_RESET_MATCH_EXACT
} od_store_reset_match_t;

/* Distinguish a known foreign medium from original media with changed bounds. */
od_store_reset_match_t od_store_records_reset_match(const od_store_records_t *records,
                                                   uint64_t epoch, uint16_t index,
                                                   const od_store_evidence_t *current);

/* Compare independently re-proven bounds and identity, which may be observed at a new
 * location. Prior layout bytes may have been erased. This returns no saved addresses.
 * Callers still need fresh physical authorization and must hold live proof across I/O. */
bool od_store_records_reset_matches(const od_store_records_t *records, uint64_t epoch,
                                   uint16_t index, const od_store_evidence_t *current);

/* Publish a reset result. VERIFIED requires independently re-proven current identity and
 * bounds plus the caller's successful full scrub verification. Retry must be chosen after
 * new exact-entry physical authorization, including for an unfinished entry after reboot. */
od_store_record_result_t od_store_records_reset_record(od_store_records_t *records,
                                                     uint64_t epoch, uint16_t index,
                                                     uint8_t outcome, bool retry,
                                                     const od_store_evidence_t *verified);

/* Called after exact-entry trusted physical confirmation and independent proof that the
 * original medium is irretrievably missing. Record the loss before releasing active space.
 * The retired identity is still checked on every subsequent access. */
od_store_record_result_t od_store_records_retire(od_store_records_t *records, uint64_t epoch,
                                               uint16_t index, bool physical_confirmation,
                                               bool irretrievably_missing);

#ifdef __cplusplus
}
#endif

#endif /* OD_STORE_RECORDS */
#endif /* OD_STORE_RECORDS_H */
