#include "od_store_records.h"

#if OD_STORE_RECORDS

#include <string.h>

#include "od_config_store.h"
#include "od_flash_nor.h"
#include "od_hal_nvs.h"
#include "opendisplay_protocol.h"

enum {
    VERSION = 1,
    HEADER_SIZE = 20,
    H_VERSION = 4,
    H_FLAGS = 5,
    H_COUNT = 6,
    H_RESERVED = 7,
    H_EPOCH = 8,
    H_CRC = 16,

    HAS_REPORT = 0x04,
    IN_PROGRESS = OD_STORE_REPORT_IN_PROGRESS,

    ENTRY_SIZE = 48,
    E_ID = 0,
    E_BACKEND = 1,
    E_OUTCOME = 2,
    E_RESERVED = 3,
    E_IDENTITY = 4,
    E_CAPACITY = 20,
    E_START = 28,
    E_LENGTH = 32,
    E_LAYOUT = 36,
    E_NONCE = 40,

    OWNED = 0xff
};

_Static_assert(H_CRC + 4 == HEADER_SIZE, "store records header size");
_Static_assert(E_NONCE + 8 == ENTRY_SIZE, "store record entry size");
_Static_assert(HEADER_SIZE + ENTRY_SIZE * OD_STORE_RECORD_MAX == OD_STORE_RECORD_BYTES,
               "store record workspace size");
_Static_assert(OD_STORE_RECORD_ACTIVE_MAX <= OD_STORE_RECORD_MAX && OD_STORE_RECORD_MAX <= 255u,
               "store record counts");

/* Version 1 persists these numeric values. Reordering outcomes also changes the ranges
 * used to distinguish pending and failed attempts. */
_Static_assert(OD_STORE_REPORT_INCOMPLETE == 0x01u && IN_PROGRESS == 0x02u &&
               HAS_REPORT == 0x04u, "store record flags are distinct fixed bits");
_Static_assert(OD_STORE_BACKEND_RAW == 0x01u && OD_STORE_BACKEND_SD == 0x02u &&
               OD_STORE_LIST_END == 0xffu, "store record location and backend codes");
_Static_assert(OD_STORE_RESET_VERIFIED == 0x00u && OD_STORE_RESET_PENDING == 0x01u &&
               OD_STORE_RESET_ABSENT == 0x02u && OD_STORE_RESET_UNPROVEN == 0x03u &&
               OD_STORE_RESET_IO == 0x04u && OD_STORE_RESET_METADATA == 0x05u &&
               OD_STORE_RESET_RETIRED_UNSANITIZED == 0x06u &&
               OD_STORE_RESET_VERIFIED_AFTER_INCOMPLETE == 0x07u,
               "store record outcome codes and ordering");

static const uint8_t magic[] = {'O', 'S', 'I', 'R'};

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get64(const uint8_t *p)
{
    return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32);
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put64(uint8_t *p, uint64_t value)
{
    put32(p, (uint32_t)value);
    put32(p + 4, (uint32_t)(value >> 32));
}

static bool filled(const uint8_t *bytes, size_t len, uint8_t value)
{
    for (size_t i = 0; i < len; ++i) {
        if (bytes[i] != value) {
            return false;
        }
    }
    return true;
}

static bool valid_identity(const uint8_t *bytes)
{
    return !filled(bytes, OD_STORE_RECORD_ID_SIZE, 0u) &&
           !filled(bytes, OD_STORE_RECORD_ID_SIZE, 0xffu);
}

static bool valid_backend(uint8_t backend)
{
    return backend == OD_STORE_BACKEND_RAW ||
           (!OD_STORE_SD_EXCLUDED && backend == OD_STORE_BACKEND_SD);
}

static bool valid_bounds(uint8_t backend, uint64_t capacity, uint32_t start, uint32_t length)
{
    if (capacity == 0u) {
        return false;
    }
    if (backend == OD_STORE_BACKEND_SD) {
        return start == 0u && length == 0u;
    }
    return length != 0u && start % OD_NOR_SECTOR_SIZE == 0u &&
           length % OD_NOR_SECTOR_SIZE == 0u && length <= UINT32_MAX - start &&
           (uint64_t)start + length <= capacity;
}

static bool valid_evidence(const od_store_evidence_t *current)
{
    return current != NULL && current->proven && current->id != OD_STORE_LIST_END &&
           valid_backend(current->backend) && valid_identity(current->identity) &&
           valid_bounds(current->backend, current->capacity, current->start, current->length);
}

bool od_store_records_evidence_valid(const od_store_evidence_t *current)
{
    return valid_evidence(current);
}

static bool unresolved(uint8_t outcome)
{
    return outcome >= OD_STORE_RESET_PENDING && outcome <= OD_STORE_RESET_METADATA;
}

static bool active(uint8_t outcome)
{
    return outcome == OWNED || unresolved(outcome);
}

static const uint8_t *entry_at(const od_store_records_t *records, size_t i)
{
    return records->bytes + HEADER_SIZE + ENTRY_SIZE * i;
}

static uint8_t *edit_entry(od_store_records_t *records, size_t i)
{
    return records->bytes + HEADER_SIZE + ENTRY_SIZE * i;
}

static size_t record_size(const od_store_records_t *records)
{
    return HEADER_SIZE + ENTRY_SIZE * records->bytes[H_COUNT];
}

static uint32_t checksum(const od_store_records_t *records)
{
    uint32_t crc = od_config_store_crc32_update(0u, records->bytes, H_CRC);

    return od_config_store_crc32_update(crc, entry_at(records, 0), record_size(records) -
                                        HEADER_SIZE);
}

static bool valid_entry(const uint8_t *entry, uint64_t epoch)
{
    const uint8_t outcome = entry[E_OUTCOME];

    if (entry[E_ID] == OD_STORE_LIST_END || !valid_backend(entry[E_BACKEND]) ||
        entry[E_RESERVED] != 0u) {
        return false;
    }
    if (active(outcome)) {
        return valid_identity(entry + E_IDENTITY) &&
               valid_bounds(entry[E_BACKEND], get64(entry + E_CAPACITY),
                            get32(entry + E_START), get32(entry + E_LENGTH)) &&
               get64(entry + E_NONCE) <= epoch;
    }
    if (outcome == OD_STORE_RESET_RETIRED_UNSANITIZED) {
        return valid_identity(entry + E_IDENTITY) &&
               filled(entry + E_CAPACITY, ENTRY_SIZE - E_CAPACITY, 0u);
    }
    return (outcome == OD_STORE_RESET_VERIFIED ||
            outcome == OD_STORE_RESET_VERIFIED_AFTER_INCOMPLETE) &&
           filled(entry + E_IDENTITY, ENTRY_SIZE - E_IDENTITY, 0u);
}

static bool valid_record(const od_store_records_t *records, size_t len)
{
    const uint8_t *header = records->bytes;
    const uint8_t flags = header[H_FLAGS];
    const uint64_t epoch = get64(header + H_EPOCH);
    size_t owned = 0u;

    if (memcmp(header, magic, sizeof magic) != 0 || header[H_VERSION] != VERSION ||
        header[H_RESERVED] != 0u || header[H_COUNT] > OD_STORE_RECORD_MAX ||
        len != record_size(records) || epoch == 0u || (flags & ~(HAS_REPORT | IN_PROGRESS)) ||
        ((flags & IN_PROGRESS) && !(flags & HAS_REPORT)) ||
        checksum(records) != get32(header + H_CRC)) {
        return false;
    }
    for (size_t i = 0; i < header[H_COUNT]; ++i) {
        const uint8_t *entry = entry_at(records, i);
        const uint8_t outcome = entry[E_OUTCOME];

        if (!valid_entry(entry, epoch) || (outcome != OWNED && !(flags & HAS_REPORT)) ||
            (outcome == OD_STORE_RESET_PENDING && !(flags & IN_PROGRESS))) {
            return false;
        }
        owned += active(outcome);
    }
    return owned <= OD_STORE_RECORD_ACTIVE_MAX;
}

od_store_record_result_t od_store_records_load(od_store_records_t *records)
{
    uint32_t size;
    records->loaded = false;
    const int rc = od_hal_nvs_store_size(&size);

    if (rc == OD_HAL_NVS_ENOENT) {
        memset(records->bytes, 0, sizeof records->bytes);
        memcpy(records->bytes, magic, sizeof magic);
        records->bytes[H_VERSION] = VERSION;
    } else {
        if (rc != OD_HAL_NVS_OK) {
            return OD_STORE_RECORD_IO;
        }
        if (size < HEADER_SIZE || size > sizeof records->bytes) {
            return OD_STORE_RECORD_RECOVERY;
        }
        if (od_hal_nvs_store_read(0u, records->bytes, size) != OD_HAL_NVS_OK) {
            return OD_STORE_RECORD_IO;
        }
        if (!valid_record(records, size)) {
            return OD_STORE_RECORD_RECOVERY;
        }
    }
    records->loaded = true;
    return OD_STORE_RECORD_OK;
}

/* Atomic replace can report failure with either version visible. Invalidate the workspace
 * until a fresh load. Check the exact bytes without allocating a second full record. */
static od_store_record_result_t publish(od_store_records_t *records)
{
    uint8_t check[ENTRY_SIZE];
    uint32_t size;
    const uint32_t len = (uint32_t)record_size(records);

    records->loaded = false;
    put64(records->bytes + H_EPOCH, get64(records->bytes + H_EPOCH) + 1u);
    put32(records->bytes + H_CRC, checksum(records));
    if (od_hal_nvs_store_write(records->bytes, len) != OD_HAL_NVS_OK ||
        od_hal_nvs_store_size(&size) != OD_HAL_NVS_OK || size != len) {
        return OD_STORE_RECORD_IO;
    }
    for (uint32_t off = 0; off < size; off += sizeof check) {
        const uint32_t chunk = size - off < sizeof check ? size - off : sizeof check;
        if (od_hal_nvs_store_read(off, check, chunk) != OD_HAL_NVS_OK ||
            memcmp(check, records->bytes + off, chunk) != 0) {
            return OD_STORE_RECORD_IO;
        }
    }
    records->loaded = true;
    return OD_STORE_RECORD_OK;
}

static bool same_medium(const uint8_t *entry, const od_store_evidence_t *current)
{
    return entry[E_BACKEND] == current->backend &&
           memcmp(entry + E_IDENTITY, current->identity, OD_STORE_RECORD_ID_SIZE) == 0;
}

static bool same_bounds(const uint8_t *entry, const od_store_evidence_t *current)
{
    return get64(entry + E_CAPACITY) == current->capacity &&
           get32(entry + E_START) == current->start && get32(entry + E_LENGTH) == current->length;
}

static bool overlaps(const uint8_t *entry, const od_store_evidence_t *current)
{
    const uint32_t start = get32(entry + E_START);
    const uint32_t length = get32(entry + E_LENGTH);

    return current->backend == OD_STORE_BACKEND_SD ||
           (start < current->start + current->length && current->start < start + length);
}

/* The identity scope follows the medium. Even a different location cannot rule out a match
 * when its adapter is unable to prove a stable identity. With any_layout, this medium's entry
 * at the same location and bounds matches whatever layout it records. */
static od_store_record_access_t lookup(const od_store_records_t *records,
                                      const od_store_evidence_t *current, bool any_layout,
                                      size_t *found)
{
    *found = OD_STORE_RECORD_MAX;
    if (!records->loaded || current == NULL || !valid_backend(current->backend) ||
        (records->bytes[H_FLAGS] & IN_PROGRESS)) {
        return OD_STORE_RECORD_BLOCKED;
    }

    const bool proven = valid_evidence(current);
    for (size_t i = 0; i < records->bytes[H_COUNT]; ++i) {
        const uint8_t *entry = entry_at(records, i);
        const uint8_t outcome = entry[E_OUTCOME];

        if ((!active(outcome) && outcome != OD_STORE_RESET_RETIRED_UNSANITIZED) ||
            entry[E_BACKEND] != current->backend) {
            continue;
        }
        if (!proven) {
            return OD_STORE_RECORD_BLOCKED;
        }
        if (!same_medium(entry, current)) {
            continue;
        }
        if (outcome != OWNED || get64(entry + E_CAPACITY) != current->capacity) {
            return OD_STORE_RECORD_BLOCKED;
        }
        if (entry[E_ID] != current->id && !overlaps(entry, current)) {
            continue;
        }
        if (entry[E_ID] != current->id || !same_bounds(entry, current) ||
            (!any_layout &&
             (!current->compatible || get32(entry + E_LAYOUT) != current->layout)) ||
            *found != OD_STORE_RECORD_MAX) {
            return OD_STORE_RECORD_BLOCKED;
        }
        *found = i;
    }
    return *found != OD_STORE_RECORD_MAX && get64(entry_at(records, *found) + E_NONCE) != 0u
           ? OD_STORE_RECORD_ADOPTED : OD_STORE_RECORD_UNADOPTED;
}

od_store_record_access_t od_store_records_lookup(const od_store_records_t *records,
                                                const od_store_evidence_t *current,
                                                uint64_t *nonce_out)
{
    size_t found;
    const od_store_record_access_t access = lookup(records, current, false, &found);

    if (nonce_out != NULL) {
        *nonce_out = access == OD_STORE_RECORD_ADOPTED ?
                     get64(entry_at(records, found) + E_NONCE) : 0u;
    }
    return access;
}

static size_t active_count(const od_store_records_t *records)
{
    size_t count = 0u;

    for (size_t i = 0; i < records->bytes[H_COUNT]; ++i) {
        count += active(entry_at(records, i)[E_OUTCOME]);
    }
    return count;
}

static void set_entry(uint8_t *entry, const od_store_evidence_t *current, uint8_t outcome,
                      uint64_t nonce)
{
    entry[E_ID] = current->id;
    entry[E_BACKEND] = current->backend;
    entry[E_OUTCOME] = outcome;
    entry[E_RESERVED] = 0u;
    memcpy(entry + E_IDENTITY, current->identity, OD_STORE_RECORD_ID_SIZE);
    put64(entry + E_CAPACITY, current->capacity);
    put32(entry + E_START, current->start);
    put32(entry + E_LENGTH, current->length);
    put32(entry + E_LAYOUT, current->layout);
    put64(entry + E_NONCE, nonce);
}

static od_store_record_result_t room(const od_store_records_t *records, size_t found)
{
    if (get64(records->bytes + H_EPOCH) == UINT64_MAX ||
        (found == OD_STORE_RECORD_MAX &&
         (records->bytes[H_COUNT] == OD_STORE_RECORD_MAX ||
          active_count(records) == OD_STORE_RECORD_ACTIVE_MAX))) {
        return OD_STORE_RECORD_CAPACITY;
    }
    return OD_STORE_RECORD_OK;
}

static od_store_record_result_t remember_check(const od_store_records_t *records,
                                               const od_store_evidence_t *current, bool adopt,
                                               size_t *found)
{
    const od_store_record_access_t access = lookup(records, current, false, found);
    if (access == OD_STORE_RECORD_BLOCKED) {
        return OD_STORE_RECORD_RECOVERY;
    }
    if (!valid_evidence(current) || !current->compatible) {
        return OD_STORE_RECORD_UNPROVEN;
    }
    if (access == OD_STORE_RECORD_ADOPTED || (!adopt && *found != OD_STORE_RECORD_MAX)) {
        return adopt ? OD_STORE_RECORD_CONFLICT : OD_STORE_RECORD_OK;
    }
    return room(records, *found);
}

od_store_record_result_t od_store_records_adopt_check(const od_store_records_t *records,
                                                    const od_store_evidence_t *current)
{
    size_t found;
    return remember_check(records, current, true, &found);
}

static od_store_record_result_t remember(od_store_records_t *records,
                                         const od_store_evidence_t *current, bool adopt,
                                         uint64_t *nonce_out)
{
    if (nonce_out != NULL) {
        *nonce_out = 0u;
    }
    size_t found;
    const od_store_record_result_t check = remember_check(records, current, adopt, &found);
    if (check != OD_STORE_RECORD_OK || (!adopt && found != OD_STORE_RECORD_MAX)) {
        return check;
    }
    if (found == OD_STORE_RECORD_MAX) {
        found = records->bytes[H_COUNT]++;
    }
    const uint64_t nonce = adopt ? get64(records->bytes + H_EPOCH) + 1u : 0u;
    set_entry(edit_entry(records, found), current, OWNED, nonce);
    const od_store_record_result_t rc = publish(records);
    if (rc == OD_STORE_RECORD_OK && nonce_out != NULL) {
        *nonce_out = nonce;
    }
    return rc;
}

od_store_record_result_t od_store_records_adopt(od_store_records_t *records,
                                              const od_store_evidence_t *current,
                                              uint64_t *nonce_out)
{
    return remember(records, current, true, nonce_out);
}

#if OD_CAP_STORE_INITIALIZE
/* An entry at this location other than the intended layout unadopted is retired before any
 * erase, which costs one publication more than the final commit. */
static bool needs_retire(const od_store_records_t *records, size_t found,
                         const od_store_evidence_t *intended)
{
    if (found == OD_STORE_RECORD_MAX) {
        return false;
    }
    const uint8_t *entry = entry_at(records, found);
    return get64(entry + E_NONCE) != 0u || get32(entry + E_LAYOUT) != intended->layout;
}

/* Admits every publication still ahead in the sequence. Each step re-runs this on the record
 * the previous step published, and the retirement leaves exactly the budget the final commit
 * needs, so no step after the first erase can refuse what admission accepted. */
static od_store_record_result_t initialize_check(const od_store_records_t *records,
                                                 const od_store_evidence_t *intended,
                                                 size_t *found)
{
    if (lookup(records, intended, true, found) == OD_STORE_RECORD_BLOCKED) {
        return OD_STORE_RECORD_RECOVERY;
    }
    if (!valid_evidence(intended) || !intended->compatible ||
        intended->backend != OD_STORE_BACKEND_RAW) {
        return OD_STORE_RECORD_UNPROVEN;
    }
    const uint64_t publications = needs_retire(records, *found, intended) ? 2u : 1u;
    if (UINT64_MAX - get64(records->bytes + H_EPOCH) < publications) {
        return OD_STORE_RECORD_CAPACITY;
    }
    return room(records, *found);
}

od_store_record_result_t od_store_records_initialize_check(const od_store_records_t *records,
                                                         const od_store_evidence_t *intended,
                                                         uint32_t *retire_bytes,
                                                         uint32_t *commit_bytes)
{
    size_t found;
    const od_store_record_result_t check = initialize_check(records, intended, &found);
    *retire_bytes = needs_retire(records, found, intended) ? (uint32_t)record_size(records) : 0u;
    *commit_bytes = (uint32_t)(record_size(records) +
                               (found == OD_STORE_RECORD_MAX ? ENTRY_SIZE : 0u));
    return check;
}

od_store_record_result_t od_store_records_initialize_begin(od_store_records_t *records,
                                                         const od_store_evidence_t *intended)
{
    size_t found;
    const od_store_record_result_t check = initialize_check(records, intended, &found);
    if (check != OD_STORE_RECORD_OK || !needs_retire(records, found, intended)) {
        return check;
    }
    set_entry(edit_entry(records, found), intended, OWNED, 0u);
    return publish(records);
}

od_store_record_result_t od_store_records_initialize(od_store_records_t *records,
                                                   const od_store_evidence_t *intended,
                                                   uint64_t *nonce_out)
{
    *nonce_out = 0u;
    size_t found;
    const od_store_record_result_t check = initialize_check(records, intended, &found);
    if (check != OD_STORE_RECORD_OK) {
        return check;
    }
    if (found == OD_STORE_RECORD_MAX) {
        found = records->bytes[H_COUNT]++;
    }
    const uint64_t nonce = get64(records->bytes + H_EPOCH) + 1u;
    set_entry(edit_entry(records, found), intended, OWNED, nonce);
    const od_store_record_result_t rc = publish(records);
    if (rc == OD_STORE_RECORD_OK) {
        *nonce_out = nonce;
    }
    return rc;
}
#endif

bool od_store_records_legacy_raw(od_store_evidence_t *out, uint8_t id,
                                const od_raw_media_t *media, od_raw_recovery_result_t inspection,
                                uint32_t layout)
{
    memset(out, 0, sizeof *out);
    if (media == NULL || media->proof != OD_RAW_MEDIA_IDENTIFIED || media->medium == 0u ||
        media->continuity == 0u || !valid_identity(media->board) || inspection.ordinary_only ||
        (inspection.status != OD_RAW_MOUNT_WRITABLE &&
         inspection.status != OD_RAW_MOUNT_READ_ONLY)) {
        return false;
    }
    od_store_evidence_t evidence = {
        .capacity = media->capacity, .start = media->start, .length = media->length,
        .layout = layout, .id = id, .backend = OD_STORE_BACKEND_RAW,
        .proven = true, .compatible = true
    };
    memcpy(evidence.identity, media->serial, sizeof evidence.identity);
    if (!valid_evidence(&evidence)) {
        return false;
    }
    *out = evidence;
    return true;
}

od_store_record_result_t od_store_records_remember_legacy(od_store_records_t *records,
                                                         const od_store_evidence_t *current)
{
    return remember(records, current, false, NULL);
}

bool od_store_records_implicit_replacement(const od_store_records_t *records,
                                           const od_store_evidence_t *current)
{
    if (!records->loaded || !valid_evidence(current)) {
        return false;
    }
    bool replacement = false;
    for (size_t i = 0; i < records->bytes[H_COUNT]; ++i) {
        const uint8_t *entry = entry_at(records, i);
        if (!active(entry[E_OUTCOME])) {
            continue;
        }
        const bool same = same_medium(entry, current);
        if (same && same_bounds(entry, current)) {
            return false;
        }
        replacement |= entry[E_ID] == current->id && !same;
    }
    return replacement;
}

static od_store_record_result_t implicit_status(const od_store_records_t *records,
                                                const od_store_evidence_t *current, bool *add)
{
    *add = true;
    if (!valid_evidence(current) || !current->compatible) {
        return OD_STORE_RECORD_UNPROVEN;
    }
    for (size_t i = 0; i < records->bytes[H_COUNT]; ++i) {
        const uint8_t *entry = entry_at(records, i);
        const uint8_t outcome = entry[E_OUTCOME];

        if ((!active(outcome) && outcome != OD_STORE_RESET_RETIRED_UNSANITIZED) ||
            !same_medium(entry, current)) {
            continue;
        }
        if (outcome == OD_STORE_RESET_RETIRED_UNSANITIZED || same_bounds(entry, current)) {
            *add = false;
        } else if (get64(entry + E_CAPACITY) != current->capacity ||
                   entry[E_ID] == current->id || overlaps(entry, current)) {
            return OD_STORE_RECORD_RECOVERY;
        }
    }
    return OD_STORE_RECORD_OK;
}

od_store_record_result_t od_store_records_reset_begin(od_store_records_t *records,
                                                    const od_store_evidence_t *implicit,
                                                    size_t count)
{
    bool add[OD_STORE_RECORD_ACTIVE_MAX];
    size_t additions = 0u;
    size_t keep = 0u;

    if (!records->loaded) {
        return OD_STORE_RECORD_RECOVERY;
    }
    if ((records->bytes[H_FLAGS] & IN_PROGRESS) != 0u) {
        return OD_STORE_RECORD_CONFLICT;
    }
    /* Keep sequence space for the intent, each initial outcome and the final publication. */
    const uint64_t epoch = get64(records->bytes + H_EPOCH);
    if (count > OD_STORE_RECORD_ACTIVE_MAX || UINT64_MAX - epoch < OD_STORE_RECORD_ACTIVE_MAX + 2u) {
        return OD_STORE_RECORD_CAPACITY;
    }
    if (count != 0u && implicit == NULL) {
        return OD_STORE_RECORD_UNPROVEN;
    }
    for (size_t i = 0; i < count; ++i) {
        const od_store_evidence_t *current = &implicit[i];
        const od_store_record_result_t rc = implicit_status(records, current, &add[i]);

        if (rc != OD_STORE_RECORD_OK) {
            return rc;
        }
        for (size_t j = 0; j < i; ++j) {
            if (implicit[j].id == current->id) {
                return OD_STORE_RECORD_CONFLICT;
            }
            if (implicit[j].backend == current->backend &&
                memcmp(implicit[j].identity, current->identity, OD_STORE_RECORD_ID_SIZE) == 0 &&
                (current->backend == OD_STORE_BACKEND_SD ||
                 implicit[j].capacity != current->capacity ||
                 (implicit[j].start < current->start + current->length &&
                  current->start < implicit[j].start + implicit[j].length))) {
                return OD_STORE_RECORD_CONFLICT;
            }
        }
        additions += add[i];
    }
    for (size_t i = 0; i < records->bytes[H_COUNT]; ++i) {
        keep += entry_at(records, i)[E_OUTCOME] != OD_STORE_RESET_VERIFIED;
    }
    if (active_count(records) + additions > OD_STORE_RECORD_ACTIVE_MAX ||
        keep + additions > OD_STORE_RECORD_MAX) {
        return OD_STORE_RECORD_CAPACITY;
    }

    size_t next = 0u;
    for (size_t i = 0; i < records->bytes[H_COUNT]; ++i) {
        const uint8_t *entry = entry_at(records, i);

        if (entry[E_OUTCOME] == OD_STORE_RESET_VERIFIED) {
            continue;
        }
        uint8_t *dest = edit_entry(records, next++);
        memmove(dest, entry, ENTRY_SIZE);
        if (dest[E_OUTCOME] == OWNED) {
            dest[E_OUTCOME] = OD_STORE_RESET_PENDING;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        if (add[i]) {
            set_entry(edit_entry(records, next++), &implicit[i], OD_STORE_RESET_PENDING, 0u);
        }
    }
    records->bytes[H_COUNT] = (uint8_t)next;
    records->bytes[H_FLAGS] = HAS_REPORT | IN_PROGRESS;
    return publish(records);
}

static od_store_record_result_t check_epoch(const od_store_records_t *records, uint64_t epoch)
{
    if (!records->loaded) {
        return OD_STORE_RECORD_RECOVERY;
    }
    return epoch != 0u && (records->bytes[H_FLAGS] & HAS_REPORT) &&
           epoch == get64(records->bytes + H_EPOCH) ? OD_STORE_RECORD_OK : OD_STORE_RECORD_STALE;
}

od_store_record_result_t od_store_records_reset_finish(od_store_records_t *records,
                                                     uint64_t epoch)
{
    const od_store_record_result_t rc = check_epoch(records, epoch);
    if (rc != OD_STORE_RECORD_OK) {
        return rc;
    }
    if ((records->bytes[H_FLAGS] & IN_PROGRESS) == 0u) {
        return OD_STORE_RECORD_CONFLICT;
    }
    if (epoch == UINT64_MAX) {
        return OD_STORE_RECORD_CAPACITY;
    }
    for (size_t i = 0; i < records->bytes[H_COUNT]; ++i) {
        uint8_t *entry = edit_entry(records, i);
        if (entry[E_OUTCOME] == OD_STORE_RESET_PENDING) {
            entry[E_OUTCOME] = OD_STORE_RESET_UNPROVEN;
        }
    }
    records->bytes[H_FLAGS] = HAS_REPORT;
    return publish(records);
}

od_store_record_result_t od_store_records_report(const od_store_records_t *records,
                                                od_store_record_report_t *out)
{
    *out = (od_store_record_report_t){0};
    if (!records->loaded) {
        return OD_STORE_RECORD_RECOVERY;
    }
    if ((records->bytes[H_FLAGS] & HAS_REPORT) == 0u) {
        return OD_STORE_RECORD_OK;
    }

    out->epoch = get64(records->bytes + H_EPOCH);
    out->flags = records->bytes[H_FLAGS] & IN_PROGRESS;
    for (size_t i = 0; i < records->bytes[H_COUNT]; ++i) {
        const uint8_t outcome = entry_at(records, i)[E_OUTCOME];
        out->count += outcome != OWNED;
        if (unresolved(outcome) || outcome == OD_STORE_RESET_RETIRED_UNSANITIZED) {
            out->flags |= OD_STORE_REPORT_INCOMPLETE;
        }
    }
    return OD_STORE_RECORD_OK;
}

static size_t report_index(const od_store_records_t *records, uint16_t index)
{
    for (size_t i = 0; i < records->bytes[H_COUNT]; ++i) {
        if (entry_at(records, i)[E_OUTCOME] != OWNED) {
            if (index == 0u) {
                return i;
            }
            --index;
        }
    }
    return OD_STORE_RECORD_MAX;
}

static od_store_record_result_t check_entry(const od_store_records_t *records, uint64_t epoch,
                                            uint16_t index, size_t *position)
{
    const od_store_record_result_t rc = check_epoch(records, epoch);
    if (rc != OD_STORE_RECORD_OK) {
        return rc;
    }
    *position = report_index(records, index);
    return *position != OD_STORE_RECORD_MAX ? OD_STORE_RECORD_OK : OD_STORE_RECORD_CONFLICT;
}

od_store_record_result_t od_store_records_report_entry(const od_store_records_t *records,
                                                      uint64_t epoch, uint16_t index,
                                                      od_store_record_item_t *out)
{
    size_t position;
    *out = (od_store_record_item_t){0};
    const od_store_record_result_t rc = check_entry(records, epoch, index, &position);
    if (rc == OD_STORE_RECORD_OK) {
        const uint8_t *entry = entry_at(records, position);
        *out = (od_store_record_item_t){entry[E_ID], entry[E_BACKEND], entry[E_OUTCOME]};
    }
    return rc;
}

static bool matches(const uint8_t *entry, const od_store_evidence_t *current)
{
    return valid_evidence(current) && same_medium(entry, current) && same_bounds(entry, current);
}

od_store_reset_match_t od_store_records_reset_match(const od_store_records_t *records,
                                                   uint64_t epoch, uint16_t index,
                                                   const od_store_evidence_t *current)
{
    size_t position;
    if (check_entry(records, epoch, index, &position) != OD_STORE_RECORD_OK ||
        !valid_evidence(current)) {
        return OD_STORE_RESET_MATCH_UNKNOWN;
    }
    const uint8_t *entry = entry_at(records, position);
    if (!unresolved(entry[E_OUTCOME])) {
        return OD_STORE_RESET_MATCH_UNKNOWN;
    }
    if (!same_medium(entry, current)) {
        return OD_STORE_RESET_MATCH_FOREIGN;
    }
    return same_bounds(entry, current) ? OD_STORE_RESET_MATCH_EXACT : OD_STORE_RESET_MATCH_MEDIUM;
}

bool od_store_records_reset_matches(const od_store_records_t *records, uint64_t epoch,
                                   uint16_t index, const od_store_evidence_t *current)
{
    return epoch != UINT64_MAX &&
           od_store_records_reset_match(records, epoch, index, current) == OD_STORE_RESET_MATCH_EXACT;
}

od_store_record_result_t od_store_records_reset_record(od_store_records_t *records,
                                                     uint64_t epoch, uint16_t index,
                                                     uint8_t outcome, bool retry,
                                                     const od_store_evidence_t *verified)
{
    size_t position;
    const od_store_record_result_t rc = check_entry(records, epoch, index, &position);
    if (rc != OD_STORE_RECORD_OK) {
        return rc;
    }
    uint8_t *entry = edit_entry(records, position);
    if (!unresolved(entry[E_OUTCOME]) ||
        (!retry && (entry[E_OUTCOME] != OD_STORE_RESET_PENDING ||
                    (records->bytes[H_FLAGS] & IN_PROGRESS) == 0u))) {
        return OD_STORE_RECORD_CONFLICT;
    }
    if (outcome == OD_STORE_RESET_VERIFIED) {
        if (!matches(entry, verified)) {
            return OD_STORE_RECORD_UNPROVEN;
        }
        outcome = retry ? OD_STORE_RESET_VERIFIED_AFTER_INCOMPLETE : OD_STORE_RESET_VERIFIED;
    } else if (outcome < OD_STORE_RESET_ABSENT || outcome > OD_STORE_RESET_METADATA) {
        return OD_STORE_RECORD_CONFLICT;
    }
    if (epoch == UINT64_MAX) {
        return OD_STORE_RECORD_CAPACITY;
    }
    entry[E_OUTCOME] = outcome;
    if (!unresolved(outcome)) {
        memset(entry + E_IDENTITY, 0, ENTRY_SIZE - E_IDENTITY);
    }
    return publish(records);
}

od_store_record_result_t od_store_records_retire(od_store_records_t *records, uint64_t epoch,
                                               uint16_t index, bool physical_confirmation,
                                               bool irretrievably_missing)
{
    size_t position;
    const od_store_record_result_t rc = check_entry(records, epoch, index, &position);
    if (rc != OD_STORE_RECORD_OK) {
        return rc;
    }
    uint8_t *entry = edit_entry(records, position);
    if (!unresolved(entry[E_OUTCOME])) {
        return OD_STORE_RECORD_CONFLICT;
    }
    if (!physical_confirmation || !irretrievably_missing) {
        return OD_STORE_RECORD_UNPROVEN;
    }
    if (epoch == UINT64_MAX) {
        return OD_STORE_RECORD_CAPACITY;
    }
    entry[E_OUTCOME] = OD_STORE_RESET_RETIRED_UNSANITIZED;
    memset(entry + E_CAPACITY, 0, ENTRY_SIZE - E_CAPACITY);
    return publish(records);
}

#endif /* OD_STORE_RECORDS */
