#include "od_slideshow_sources.h"

#if OD_STORE_SLIDESHOW
#include "od_config_store.h"
#include "od_hal_nvs.h"
#include "od_sec2.h"

#include <stddef.h>
#include <string.h>

enum {
    RECORD_VERSION = 2u,
};

/* A preference counts only in the claim or unclaimed period that saved it. The CRC detects damage
 * and proves no author. */
typedef struct {
    uint32_t periods[2];    /* differ only once a key rotation is prepared */
    uint8_t version;
    od_slideshow_preference_t preference;
    uint8_t reserved;
    uint32_t crc;
} record_t;

static const od_slideshow_preference_t legacy = { .mode = OD_SLIDESHOW_MODE_LEGACY };

_Static_assert(OD_STORE_SLIDESHOW_CAPACITY > 0u &&
               OD_STORE_SLIDESHOW_CAPACITY <= OD_SLIDESHOW_SOURCE_MAX,
               "Ordered source capacity out of range");
_Static_assert(sizeof(record_t) == 24u, "Slideshow preference storage layout");

static uint32_t record_crc(const record_t *record)
{
    return od_config_store_crc32((const uint8_t *)record, offsetof(record_t, crc));
}

/* LEGACY unless an intact record was saved in this period. */
static uint8_t load(uint32_t period, record_t *record, od_slideshow_preference_t *out)
{
    *out = legacy;
    if (period == 0u) {
        return OD_ERR_STORE_IO;
    }
    const int rc = od_hal_nvs_slideshow_read(record, sizeof *record);
    if (rc == OD_HAL_NVS_ENOENT || rc == OD_HAL_NVS_E2BIG) {
        return 0u;
    }
    if (rc != OD_HAL_NVS_OK) {
        return OD_ERR_STORE_IO;
    }
    if (record->version == RECORD_VERSION && record->crc == record_crc(record) &&
        (record->periods[0] == period || record->periods[1] == period) &&
        od_slideshow_sources_valid(&record->preference)) {
        *out = record->preference;
    }
    return 0u;
}

uint8_t od_slideshow_sources_get(od_slideshow_preference_t *out)
{
    record_t record;
    *out = legacy;
    if (od_sec2_owner_pending()) {
        /* Whether the unclaimed order still applies is not known until the claim settles. */
        return OD_ERR_STORE_IO;
    }
    if (od_sec2_state() == OD_SEC2_LOCKED) {
        return 0u;
    }
    return load(od_sec2_period(), &record, out);
}

uint8_t od_slideshow_sources_set(const od_slideshow_preference_t *next)
{
    if (!od_slideshow_sources_valid(next)) {
        return OD_ERR_STORE_MALFORMED;
    }
    if (next->count > OD_STORE_SLIDESHOW_CAPACITY) {
        return OD_ERR_STORE_CAPACITY;
    }

    od_slideshow_preference_t previous;
    const uint8_t err = od_slideshow_sources_get(&previous);
    if (err != 0u) {
        return err;
    }
    if (previous.mode == next->mode && previous.count == next->count &&
        memcmp(previous.ids, next->ids, next->count) == 0) {
        return 0u;
    }

    record_t record = { .version = RECORD_VERSION };
    record.preference.mode = next->mode;
    record.preference.count = next->count;
    memcpy(record.preference.ids, next->ids, next->count);
    record.periods[0] = record.periods[1] = od_sec2_period();
    if (record.periods[0] == 0u) {
        return OD_ERR_STORE_IO;
    }
    record.crc = record_crc(&record);
    if (od_hal_nvs_slideshow_write(&record, sizeof record) != OD_HAL_NVS_OK) {
        return OD_ERR_STORE_IO;
    }
    od_slideshow_sources_app_changed(&previous, next);
    return 0u;
}

bool od_slideshow_sources_prepare_rotation(uint32_t next_period)
{
    const uint32_t period = od_sec2_period();
    record_t record;
    od_slideshow_preference_t preference;
    if (load(period, &record, &preference) != 0u) {
        return false;
    }
    if (preference.mode == OD_SLIDESHOW_MODE_LEGACY) {
        return true;
    }
    if (next_period == 0u) {
        return false;
    }

    record.periods[0] = period;
    record.periods[1] = next_period;
    record.crc = record_crc(&record);
    return od_hal_nvs_slideshow_write(&record, sizeof record) == OD_HAL_NVS_OK;
}

bool od_slideshow_sources_clear(void)
{
    return od_hal_nvs_slideshow_erase() == OD_HAL_NVS_OK;
}

void od_slideshow_sources_claimed(uint32_t unclaimed_period)
{
    record_t record;
    od_slideshow_preference_t previous;
    const bool known = load(unclaimed_period, &record, &previous) == 0u;
    if (!known || previous.mode != OD_SLIDESHOW_MODE_LEGACY) {
        od_slideshow_sources_app_changed(known ? &previous : NULL, &legacy);
    }
}

void od_slideshow_sources_unclaim(void)
{
    od_slideshow_preference_t previous;
    /* Delayed release has already retired the key needed to read the old preference. */
    const bool known = od_sec2_state() == OD_SEC2_CLAIMED &&
                       od_slideshow_sources_get(&previous) == 0u;

    /* A copy that survives belongs to a period that has ended. */
    (void)od_slideshow_sources_clear();
    if (!known || previous.mode != OD_SLIDESHOW_MODE_LEGACY) {
        od_slideshow_sources_app_changed(known ? &previous : NULL, &legacy);
    }
}
#endif
