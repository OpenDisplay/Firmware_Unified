#include "od_slideshow_sources.h"

#if OD_STORE_SLIDESHOW
#include "od_hal_nvs.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_sec2_kdf.h"

#include <stddef.h>
#include <string.h>

enum {
    /* Authenticated with the owner's key. Read only while claimed. */
    RECORD_OWNED = 1u,
    /* Set on an unclaimed display. The tag uses a public key, so it detects damage and proves no
     * author. Read only while unclaimed, and only in the unclaimed period that wrote it: the tag
     * covers the key generation, which every claim and unclaim advances. */
    RECORD_UNOWNED = 2u,
    ORIGIN_UNOWNED = 0u,
    TAG_SIZE = 16u,
};
_Static_assert(ORIGIN_UNOWNED != OD_SEC2_ORIGIN_CLAIMED && ORIGIN_UNOWNED != OD_SEC2_ORIGIN_LEGACY,
               "Unowned record origin");

typedef struct {
    uint8_t version;
    od_slideshow_preference_t preference;
    uint8_t tags[2][TAG_SIZE];
} record_t;

static const od_slideshow_preference_t legacy = { .mode = OD_SLIDESHOW_MODE_LEGACY };

_Static_assert(OD_STORE_SLIDESHOW_CAPACITY > 0u &&
               OD_STORE_SLIDESHOW_CAPACITY <= OD_SLIDESHOW_SOURCE_MAX,
               "Ordered source capacity out of range");
_Static_assert(sizeof(record_t) == 43u, "Slideshow preference storage layout");

static od_span_t signed_bytes(const record_t *record)
{
    return od_span_make((const uint8_t *)record, offsetof(record_t, tags));
}

bool od_slideshow_sources_tag(const uint8_t key[16], uint8_t origin, uint16_t gen,
                              od_span_t payload, uint8_t out[16])
{
    uint8_t context[OD_SEC2_UID_LEN + 3u + offsetof(record_t, tags)];
    if (payload.n != offsetof(record_t, tags)) {
        return false;
    }
    od_sec2_app_uid(context);
    context[OD_SEC2_UID_LEN] = origin;
    context[OD_SEC2_UID_LEN + 1u] = (uint8_t)gen;
    context[OD_SEC2_UID_LEN + 2u] = (uint8_t)(gen >> 8);
    memcpy(context + OD_SEC2_UID_LEN + 3u, payload.p, payload.n);
    return od_sec2_kdf(key, "OD2/slide-src", context, sizeof context, out) == OD_HAL_CRYPTO_OK;
}

bool od_slideshow_sources_unowned_tag(uint16_t gen, od_span_t payload, uint8_t out[16])
{
    static const uint8_t public_key[16];
    return od_slideshow_sources_tag(public_key, ORIGIN_UNOWNED, gen, payload, out);
}

/* Read a well-formed record of this version. A zero result with a zero record->version means
 * there is none. */
static uint8_t read_record(uint8_t version, record_t *record)
{
    const int rc = od_hal_nvs_slideshow_read(record, sizeof *record);
    if (rc != OD_HAL_NVS_OK && rc != OD_HAL_NVS_ENOENT && rc != OD_HAL_NVS_E2BIG) {
        return OD_ERR_STORE_IO;
    }
    if (rc != OD_HAL_NVS_OK || record->version != version ||
        !od_slideshow_sources_valid(&record->preference)) {
        record->version = 0u;
    }
    return 0u;
}

static uint8_t load(record_t *record, od_slideshow_preference_t *out)
{
    *out = legacy;
    if (od_sec2_owner_pending()) {
        /* Whether the unowned order still applies is not known until the claim settles. */
        return OD_ERR_STORE_IO;
    }
    if (od_sec2_state() == OD_SEC2_LOCKED) {
        return 0u;
    }

    const uint8_t err = read_record(od_sec2_state() == OD_SEC2_CLAIMED ? RECORD_OWNED
                                                                        : RECORD_UNOWNED, record);
    if (err != 0u || record->version == 0u) {
        return err;
    }

    uint8_t tag[TAG_SIZE];
    if (!od_sec2_slideshow_authenticator(signed_bytes(record), tag)) {
        return OD_ERR_STORE_IO;
    }
    if (memcmp(tag, record->tags[0], sizeof tag) == 0 ||
        memcmp(tag, record->tags[1], sizeof tag) == 0) {
        *out = record->preference;
    }
    return 0u;
}

uint8_t od_slideshow_sources_get(od_slideshow_preference_t *out)
{
    record_t record;
    return load(&record, out);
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

    record_t record = { .version = od_sec2_state() == OD_SEC2_CLAIMED ? RECORD_OWNED : RECORD_UNOWNED };
    record.preference.mode = next->mode;
    record.preference.count = next->count;
    memcpy(record.preference.ids, next->ids, next->count);
    if (!od_sec2_slideshow_authenticator(signed_bytes(&record), record.tags[0])) {
        return OD_ERR_STORE_IO;
    }
    memcpy(record.tags[1], record.tags[0], TAG_SIZE);
    if (od_hal_nvs_slideshow_write(&record, sizeof record) != OD_HAL_NVS_OK) {
        return OD_ERR_STORE_IO;
    }
    od_slideshow_sources_app_changed(&previous, next);
    return 0u;
}

bool od_slideshow_sources_prepare_rotation(const uint8_t next_key[16], uint16_t next_gen)
{
    record_t record;
    od_slideshow_preference_t preference;
    if (load(&record, &preference) != 0u) {
        return false;
    }
    if (preference.mode == OD_SLIDESHOW_MODE_LEGACY) {
        return true;
    }

    const od_span_t payload = signed_bytes(&record);
    return od_sec2_slideshow_authenticator(payload, record.tags[0]) &&
           od_slideshow_sources_tag(next_key, OD_SEC2_ORIGIN_CLAIMED, next_gen,
                                    payload, record.tags[1]) &&
           od_hal_nvs_slideshow_write(&record, sizeof record) == OD_HAL_NVS_OK;
}

bool od_slideshow_sources_clear(void)
{
    return od_hal_nvs_slideshow_erase() == OD_HAL_NVS_OK;
}

void od_slideshow_sources_claimed(uint16_t unowned_gen)
{
    record_t record;
    uint8_t tag[TAG_SIZE];
    /* The record stays until the owner sets an order or unclaims: its version keeps it unread while
     * claimed and its generation keeps it unread afterwards. */
    if (read_record(RECORD_UNOWNED, &record) != 0u) {
        od_slideshow_sources_app_changed(NULL, &legacy);
    } else if (record.version != 0u &&
               od_slideshow_sources_unowned_tag(unowned_gen, signed_bytes(&record), tag) &&
               memcmp(tag, record.tags[0], sizeof tag) == 0) {
        od_slideshow_sources_app_changed(&record.preference, &legacy);
    }
}

void od_slideshow_sources_unclaim(void)
{
    od_slideshow_preference_t previous;
    /* Delayed release has already retired the key needed to read the old preference. */
    const bool known = od_sec2_state() == OD_SEC2_CLAIMED &&
                       od_slideshow_sources_get(&previous) == 0u;

    /* Key removal makes any surviving copy unusable by a later claim. */
    (void)od_slideshow_sources_clear();
    if (!known || previous.mode != OD_SLIDESHOW_MODE_LEGACY) {
        od_slideshow_sources_app_changed(known ? &previous : NULL, &legacy);
    }
}
#endif
