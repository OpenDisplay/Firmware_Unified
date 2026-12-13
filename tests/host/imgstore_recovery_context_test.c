#include "od_check.h"
#include "od_config_store.h"
#include "od_flash_nor.h"
#include "od_raw_recovery.h"
#include "od_slot_hint.h"

#include <string.h>

enum {
    SECTOR = OD_NOR_SECTOR_SIZE,
    LEGACY_ROUTE = 2,
    KEY_ORIGINAL = 48,
    KEY_INTENDED = KEY_ORIGINAL + OD_RAW_SUPERBLOCK_SIZE,
    KEY_CRC = KEY_INTENDED + OD_RAW_SUPERBLOCK_SIZE,
};

typedef struct {
    uint8_t bytes[5u * SECTOR];
    uint8_t key[OD_RAW_RECOVERY_KEY_SIZE];
    od_raw_media_t media;
    od_raw_config_t config;
    bool locked;
    bool key_present;
    bool refuse_clear;
    bool refuse_read;
    unsigned acquisitions;
    unsigned clears;
    unsigned erases;
    bool leave_dirty;
    bool lose_continuity;
} fake_store_t;

static fake_store_t stores[3];
static unsigned hint_clears, hint_unbinds;
static bool hint_clear_fails;

bool od_slot_hint_clear(void)
{
    ++hint_clears;
    return !hint_clear_fails;
}

void od_slot_hint_bind(const od_slot_hint_identity_t *identity, uint32_t generation)
{
    CHECK(identity == NULL && generation == 0u);
    ++hint_unbinds;
}

static void put32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static void setup(fake_store_t *store, uint8_t serial, uint32_t start, uint8_t count,
                  uint32_t stride, uint32_t config_crc, bool published)
{
    store->media = (od_raw_media_t){
        .proof = OD_RAW_MEDIA_IDENTIFIED, .board = {0x11u}, .serial = {serial},
        .medium = 1u, .start = start, .length = SECTOR + count * stride,
        .capacity = sizeof store->bytes, .continuity = 1u,
    };
    store->config = (od_raw_config_t){
        .generation = 1u, .legacy_crc = config_crc, .checked_crc = config_crc,
        .executor_crc = config_crc, .stride = stride, .count = count,
    };
    memset(store->bytes, 0xff, sizeof store->bytes);
    store->bytes[sizeof store->bytes - 1u] = serial;

    /* Seed an interrupted publish record using the existing persistent layout. */
    uint8_t *key = store->key;
    memcpy(key, "ODRK", 4u);
    key[4] = 1u;
    key[5] = 2u;
    key[6] = store->media.medium;
    memcpy(key + 8u, store->media.board, OD_RAW_ID_SIZE);
    memcpy(key + 24u, store->media.serial, OD_RAW_ID_SIZE);
    put32(key + 40u, store->media.start);
    put32(key + 44u, store->media.length);
    memset(key + KEY_ORIGINAL, 0xff, OD_RAW_SUPERBLOCK_SIZE);
    uint8_t *header = key + KEY_INTENDED;
    memcpy(header, "IDIS", 4u);
    header[4] = 2u;
    header[5] = count;
    put32(header + 8u, stride);
    put32(header + 12u, config_crc);
    put32(key + KEY_CRC, od_config_store_crc32(key, KEY_CRC));
    store->key_present = true;
    if (published) {
        memcpy(store->bytes + start, header, OD_RAW_SUPERBLOCK_SIZE);
        store->bytes[start + SECTOR] = serial;
    }
}

static fake_store_t *owned(uint8_t route)
{
    if (route < sizeof stores / sizeof stores[0] && stores[route].locked) return &stores[route];
    CHECK(false);
    return NULL;
}

bool od_raw_ctx_app_acquire(uint8_t route)
{
    if (route >= sizeof stores / sizeof stores[0]) return false;
    for (unsigned i = 0; i < sizeof stores / sizeof stores[0]; ++i) {
        if (stores[i].locked) return false;
    }
    stores[route].locked = true;
    ++stores[route].acquisitions;
    return true;
}

void od_raw_ctx_app_release(uint8_t route)
{
    fake_store_t *store = owned(route);
    if (store != NULL) store->locked = false;
}

od_raw_media_t od_raw_ctx_app_probe(uint8_t route)
{
    const fake_store_t *store = owned(route);
    return store != NULL ? store->media : (od_raw_media_t){0};
}

bool od_raw_ctx_app_config(uint8_t route, od_raw_config_t *out)
{
    const fake_store_t *store = owned(route);
    if (store == NULL) return false;
    *out = store->config;
    return true;
}

od_raw_key_state_t od_raw_ctx_app_key_read(uint8_t route, od_mut_span_t bytes)
{
    const fake_store_t *store = owned(route);
    if (store == NULL || bytes.n != sizeof store->key || store->refuse_read) return OD_RAW_KEY_IO;
    if (!store->key_present) return OD_RAW_KEY_CLEAN;
    memcpy(bytes.p, store->key, bytes.n);
    return OD_RAW_KEY_PRESENT;
}

bool od_raw_ctx_app_key_clear(uint8_t route)
{
    fake_store_t *store = owned(route);
    if (store == NULL) return false;
    ++store->clears;
    if (store->refuse_clear) return false;
    store->key_present = false;
    return true;
}

bool od_raw_ctx_app_read(uint8_t route, uint32_t address, od_mut_span_t bytes)
{
    const fake_store_t *store = owned(route);
    if (store == NULL || address < store->media.start) return false;
    const uint32_t offset = address - store->media.start;
    if (offset > store->media.length || bytes.n > store->media.length - offset) return false;
    memcpy(bytes.p, store->bytes + address, bytes.n);
    return true;
}

bool od_raw_ctx_app_erase_sector(uint8_t route, uint32_t address)
{
    fake_store_t *store = owned(route);
    if (store == NULL || address < store->media.start ||
        address >= store->media.start + store->media.length || address % SECTOR != 0u) {
        CHECK(false);
        return false;
    }
    ++store->erases;
    if (!store->leave_dirty || address != store->media.start + SECTOR) {
        memset(store->bytes + address, 0xff, SECTOR);
    }
    if (store->lose_continuity) ++store->media.continuity;
    return true;
}

void od_raw_ctx_app_service(uint8_t route)
{
    (void)owned(route);
}

bool od_raw_app_acquire(void) { return od_raw_ctx_app_acquire(LEGACY_ROUTE); }
void od_raw_app_release(void) { od_raw_ctx_app_release(LEGACY_ROUTE); }
od_raw_media_t od_raw_app_probe(void) { return od_raw_ctx_app_probe(LEGACY_ROUTE); }
bool od_raw_app_config(od_raw_config_t *out) { return od_raw_ctx_app_config(LEGACY_ROUTE, out); }
od_raw_key_state_t od_raw_app_key_read(od_mut_span_t bytes)
{
    return od_raw_ctx_app_key_read(LEGACY_ROUTE, bytes);
}
bool od_raw_app_key_clear(void) { return od_raw_ctx_app_key_clear(LEGACY_ROUTE); }
bool od_raw_app_read(uint32_t address, od_mut_span_t bytes)
{
    return od_raw_ctx_app_read(LEGACY_ROUTE, address, bytes);
}
bool od_raw_app_key_replace(od_span_t bytes) { (void)bytes; CHECK(false); return false; }
void od_raw_app_warn_reset_key_replace(bool foreign) { (void)foreign; CHECK(false); }
bool od_raw_app_erase_sector(uint32_t address)
{
    return od_raw_ctx_app_erase_sector(LEGACY_ROUTE, address);
}
bool od_raw_app_program_page(uint32_t address, od_span_t bytes)
{
    (void)address;
    (void)bytes;
    CHECK(false);
    return false;
}
void od_raw_app_service(void) { od_raw_ctx_app_service(LEGACY_ROUTE); }

static void test_proven_scrub(void)
{
    CASE("reset scrubs and verifies every byte inside the approved region");
    const od_raw_recovery_ctx_t ctx = {.route = 0u};
    fake_store_t *store = &stores[ctx.route];
    *store = (fake_store_t){0};
    setup(store, 0x40u, SECTOR, 1u, 2u * SECTOR, 0x12345678u, true);
    memset(store->bytes, 0x39, sizeof store->bytes);
    const od_raw_media_t proof = store->media;
    CHECK(od_raw_ctx_app_acquire(ctx.route));
    CHECK(od_raw_recovery_scrub_proven(&ctx, &proof) == OD_RAW_SCRUB_DONE);
    CHECK(store->erases == 3u && !store->key_present && store->locked);
    bool full_blank = true;
    for (size_t i = 0; i < sizeof store->bytes; ++i) {
        const uint8_t expected = i < SECTOR || i >= 4u * SECTOR ? 0x39u : 0xffu;
        if (store->bytes[i] != expected) full_blank = false;
    }
    CHECK(full_blank);
    od_raw_ctx_app_release(ctx.route);

    CASE("a successful erase status cannot hide a dirty byte");
    memset(store->bytes + SECTOR, 0x42, 3u * SECTOR);
    store->erases = 0u;
    store->leave_dirty = true;
    CHECK(od_raw_ctx_app_acquire(ctx.route));
    CHECK(od_raw_recovery_scrub_proven(&ctx, &proof) == OD_RAW_SCRUB_INCOMPLETE);
    CHECK(store->erases == 3u);
    CHECK(store->bytes[2u * SECTOR] == 0x42u && store->bytes[3u * SECTOR] == 0xffu);
    od_raw_ctx_app_release(ctx.route);

    CASE("continuity loss stops before the next sector");
    store->erases = 0u;
    store->leave_dirty = false;
    store->lose_continuity = true;
    CHECK(od_raw_ctx_app_acquire(ctx.route));
    CHECK(od_raw_recovery_scrub_proven(&ctx, &proof) == OD_RAW_SCRUB_INCOMPLETE);
    CHECK(store->erases == 1u && store->bytes[2u * SECTOR] == 0x42u);
    CHECK(od_raw_recovery_scrub_proven(&ctx, &proof) == OD_RAW_SCRUB_INCOMPLETE);
    CHECK(store->erases == 1u);
    od_raw_ctx_app_release(ctx.route);

    CASE("the scrub preserves a foreign recovery record");
    store->lose_continuity = false;
    setup(store, 0x40u, SECTOR, 1u, 2u * SECTOR, 0x12345678u, true);
    uint8_t key[OD_RAW_RECOVERY_KEY_SIZE];
    memcpy(key, store->key, sizeof key);
    ++store->media.serial[0];
    const od_raw_media_t replacement = store->media;
    CHECK(od_raw_ctx_app_acquire(ctx.route));
    CHECK(od_raw_recovery_scrub_proven(&ctx, &replacement) == OD_RAW_SCRUB_DONE);
    CHECK(store->key_present && memcmp(key, store->key, sizeof key) == 0);
    od_raw_ctx_app_release(ctx.route);
}

static void test_proven_legacy_scrub(void)
{
    CASE("qualified legacy scrub handles recovery key and slot-hint failures after blank verification");
    fake_store_t *legacy = &stores[LEGACY_ROUTE];
    for (unsigned fault = 0u; fault < 5u; ++fault) {
        *legacy = (fake_store_t){0};
        setup(legacy, 0x30u, SECTOR, 1u, SECTOR, 0x12345678u, true);
        legacy->refuse_read = fault == 1u;
        if (fault == 2u) legacy->key[0] ^= 1u;
        legacy->refuse_clear = fault == 3u;
        hint_clear_fails = fault == 4u;
        const od_raw_media_t proof = legacy->media;
        const unsigned before = hint_clears;
        CHECK(od_raw_app_acquire());
        CHECK(od_raw_recovery_scrub_proven(NULL, &proof) ==
              (fault == 0u ? OD_RAW_SCRUB_DONE : OD_RAW_SCRUB_KEY_FAILURE));
        CHECK(legacy->erases == 2u && legacy->locked);
        CHECK(legacy->bytes[SECTOR] == 0xffu);
        CHECK(legacy->key_present == (fault >= 1u && fault <= 3u));
        CHECK(hint_clears == before + 1u && hint_unbinds == hint_clears);
        od_raw_app_release();
    }
}

int main(void)
{
    const od_raw_recovery_ctx_t a = {.route = 0u};
    const od_raw_recovery_ctx_t b = {.route = 1u};
    const od_raw_recovery_ctx_t missing = {.route = 3u};
    fake_store_t *first = &stores[a.route];
    fake_store_t *second = &stores[b.route];
    fake_store_t *legacy = &stores[LEGACY_ROUTE];
    setup(first, 0x10u, SECTOR, 1u, SECTOR, 0x12345678u, true);
    setup(second, 0x20u, 0u, 1u, 2u * SECTOR, 0x23456789u, false);
    setup(legacy, 0x30u, 0u, 2u, SECTOR, 0x3456789au, true);
    uint32_t media_crc[3];
    uint8_t second_key[OD_RAW_RECOVERY_KEY_SIZE];
    memcpy(second_key, second->key, sizeof second_key);
    for (unsigned i = 0; i < 3u; ++i) {
        media_crc[i] = od_config_store_crc32(stores[i].bytes, sizeof stores[i].bytes);
    }

    CASE("inspection reports eligible records without retiring either");
    CHECK(memcmp(first->key, second_key, sizeof second_key) != 0);
    CHECK(od_raw_recovery_ctx_inspect(&a).status == OD_RAW_RETIREMENT_REQUIRED);
    CHECK(od_raw_recovery_ctx_inspect(&b).status == OD_RAW_RETIREMENT_REQUIRED);
    CHECK(first->key_present && second->key_present && legacy->key_present);
    CHECK(first->clears == 0u && second->clears == 0u && legacy->acquisitions == 0u);
    CHECK(od_raw_recovery_ctx_inspect(NULL).status == OD_RAW_RETRY);
    CHECK(od_raw_recovery_ctx_mount(&missing).status == OD_RAW_RETRY);

    CASE("retirement is isolated to the requested store");
    CHECK(od_raw_recovery_ctx_mount(&a).status == OD_RAW_MOUNT_WRITABLE);
    CHECK(!first->key_present && first->clears == 1u);
    CHECK(second->key_present && second->clears == 0u && second->acquisitions == 1u);
    CHECK(memcmp(second->key, second_key, sizeof second_key) == 0);
    CHECK(legacy->key_present && legacy->acquisitions == 0u);

    CASE("a changed chip cannot retire the record bound to its route");
    ++second->media.serial[0];
    CHECK(od_raw_recovery_ctx_inspect(&b).status == OD_RAW_MEDIA_MISMATCH);
    CHECK(od_raw_recovery_ctx_mount(&b).status == OD_RAW_MEDIA_MISMATCH);
    CHECK(second->key_present && second->clears == 0u);
    --second->media.serial[0];

    CASE("failed retirement is retryable and a blank layout stays blank");
    second->refuse_clear = true;
    CHECK(od_raw_recovery_ctx_mount(&b).status == OD_RAW_RETRY);
    CHECK(second->key_present && second->clears == 1u);
    second->refuse_clear = false;
    CHECK(od_raw_recovery_ctx_mount(&b).status == OD_RAW_FORMAT_REQUIRED);
    CHECK(!second->key_present && second->clears == 2u);
    CHECK(first->acquisitions == 2u && first->clears == 1u);
    CHECK(legacy->key_present && legacy->acquisitions == 0u);

    CASE("legacy recovery still uses its own binding and all media bytes survive");
    CHECK(od_raw_recovery_mount().status == OD_RAW_MOUNT_WRITABLE);
    CHECK(!legacy->key_present && legacy->clears == 1u && legacy->acquisitions == 1u);
    for (unsigned i = 0; i < 3u; ++i) {
        CHECK(!stores[i].locked);
        CHECK(media_crc[i] == od_config_store_crc32(stores[i].bytes, sizeof stores[i].bytes));
    }
    test_proven_scrub();
    test_proven_legacy_scrub();
    return OD_CHECK_REPORT_NONEMPTY("raw recovery contexts", 28u);
}
