#include "od_slot_hint.h"
#if OD_SLOT_HINT_PERSIST
#include "drive_fixture.h"
#endif
#include "od_check.h"

#include <string.h>

static const od_slot_hint_identity_t identity = {
    .board = {1u}, .serial = {2u}, .start = 0x2000u, .length = 0x10000u,
    .config_crc = 0x10203040u, .medium = 3u,
#if OD_SLOT_HINT_PERSIST
    .owner = {4u},
#endif
};

#if OD_SLOT_HINT_PERSIST
#include "od_config_store.h"

static uint8_t saved[OD_SLOT_HINT_RECORD_BYTES];
static bool present, fail_write, fail_readback, fail_read;
static unsigned optional_writes, required_writes;

od_slot_hint_read_t od_slot_hint_app_read(od_mut_span_t out)
{
    CHECK(out.n == sizeof saved);
    if (fail_read) {
        return OD_SLOT_HINT_IO;
    }
    if (!present) {
        return OD_SLOT_HINT_EMPTY;
    }
    memcpy(out.p, saved, sizeof saved);
    return OD_SLOT_HINT_RECORD;
}

bool od_slot_hint_app_replace(od_span_t data, bool required)
{
    CHECK(data.n == 0u || data.n == sizeof saved);
    if (required) {
        ++required_writes;
    } else {
        ++optional_writes;
    }
    if (fail_write) {
        return false;
    }
    present = data.n != 0u;
    if (present) {
        memcpy(saved, data.p, sizeof saved);
    }
    fail_read = fail_readback;
    return true;
}

static void put_le32(uint8_t *out, uint32_t value)
{
    for (unsigned i = 0u; i < 4u; ++i) {
        out[i] = (uint8_t)(value >> (8u * i));
    }
}

static void seed_record(bool corrupted, bool foreign_owner)
{
    memset(saved, 0, sizeof saved);
    saved[0] = 2u;
    saved[1] = identity.medium;
    saved[2] = 1u;
    saved[3] = OD_SLOT_HINT_ENTRIES;
    memcpy(saved + 4u, identity.board, sizeof identity.board);
    memcpy(saved + 20u, identity.serial, sizeof identity.serial);
    put_le32(saved + 36u, identity.start);
    put_le32(saved + 40u, identity.length);
    put_le32(saved + 44u, identity.config_crc);
    memcpy(saved + 48u, identity.owner, sizeof identity.owner);
    saved[48u] ^= foreign_owner;
    memset(saved + 64u, 0xff, OD_SLOT_HINT_ENTRIES);
    saved[64u] = 7u; /* Zero D and K are both valid. */
    put_le32(saved + sizeof saved - 4u, od_config_store_crc32(saved, sizeof saved - 4u));
    saved[sizeof saved - 1u] ^= corrupted;
    present = true;
}

static void test_persistence(void)
{
    CASE("the first change can persist once and eviction cannot rewrite the durable record");
    od_slot_hint_record(1u, 1u, 1u);
    CHECK(od_slot_hint_flush() && present && optional_writes == 1u);
    CHECK(od_slot_hint_flush() && optional_writes == 1u);
    for (uint8_t h = 2u; h <= OD_SLOT_HINT_ENTRIES + 1u; ++h) {
        od_slot_hint_record(h, h, h);
        CHECK(!od_slot_hint_flush());
    }
    CHECK(optional_writes == 1u && !od_slot_hint_contains(1u, 1u, 1u));

    CASE("before mutating the evicted head the older durable hint still needs clearing");
    const unsigned required = required_writes;
    CHECK(od_slot_hint_invalidate(2u, 1u) && present && required_writes == required);
    fail_write = true;
    CHECK(!od_slot_hint_invalidate(1u, 1u) && present && required_writes == required + 1u);
    fail_write = false;
    fail_readback = true;
    CHECK(!od_slot_hint_invalidate(1u, 1u) && required_writes == required + 2u);
    fail_read = fail_readback = false;
    CHECK(od_slot_hint_invalidate(1u, 1u) && !present && required_writes == required + 2u);
    CHECK(od_slot_hint_contains(OD_SLOT_HINT_ENTRIES + 1u, OD_SLOT_HINT_ENTRIES + 1u,
                                OD_SLOT_HINT_ENTRIES + 1u));

    CASE("optional and required persistence failures leave the RAM hint active for this boot");
    fail_write = true;
    CHECK(!od_slot_hint_flush() && !present);
    CHECK(od_slot_hint_contains(3u, 3u, 3u));
    fail_write = false;
    CHECK(od_slot_hint_flush() && present);
    fail_write = true;
    CHECK(!od_slot_hint_retire(3u, 3u, 3u) && od_slot_hint_contains(3u, 3u, 3u));
    fail_write = false;
    CHECK(od_slot_hint_retire(3u, 3u, 3u) && !od_slot_hint_contains(3u, 3u, 3u));
    CHECK(!present);
    CHECK(od_slot_hint_clear());
}

static void test_evicted_recheck(void)
{
    CASE("a verified repair durably retires an exact hint even after RAM eviction");
    od_slot_hint_record(1u, 0x91u, 0x83u);
    CHECK(od_slot_hint_flush() && present);
    for (uint8_t h = 2u; h <= OD_SLOT_HINT_ENTRIES + 1u; ++h) {
        od_slot_hint_record(h, h, h);
    }
    CHECK(!od_slot_hint_contains(1u, 0x91u, 0x83u));
    const unsigned required = required_writes;
    CHECK(od_slot_hint_retire(1u, 0x91u, 0x84u) && present && required_writes == required);
    fail_write = true;
    CHECK(!od_slot_hint_retire(1u, 0x91u, 0x83u) && present && required_writes == required + 1u);
    fail_write = false;
    CHECK(od_slot_hint_retire(1u, 0x91u, 0x83u) && !present && required_writes == required + 2u);
    CHECK(od_slot_hint_contains(2u, 2u, 2u));
    CHECK(od_slot_hint_clear());
}

static void test_recheck_cache_miss(void)
{
    CASE("a verified image with no RAM hint bypasses unreadable, corrupt or stale persistence");
    fail_write = true;
    const unsigned required = required_writes;
    seed_record(false, false);
    fail_read = true;
    CHECK(od_slot_hint_retire(7u, 0u, 0u) && present && required_writes == required);
    fail_read = false;
    seed_record(true, false);
    CHECK(od_slot_hint_retire(7u, 0u, 0u) && present && required_writes == required);
    seed_record(false, true);
    CHECK(od_slot_hint_retire(7u, 0u, 0u) && present && required_writes == required);

    CASE("the same persistence failure still blocks mutation or retirement of a known hint");
    fail_read = true;
    CHECK(!od_slot_hint_invalidate(7u, 1u) && present && required_writes == required + 1u);
    od_slot_hint_record(7u, 0u, 0u);
    CHECK(!od_slot_hint_retire(7u, 0u, 0u) && present && required_writes == required + 2u);
    CHECK(od_slot_hint_contains(7u, 0u, 0u));
    fail_read = fail_write = false;
    CHECK(od_slot_hint_clear() && !present);
}

static void test_config_invalidation(void)
{
    const uint8_t previous[] = {1u, 2u, 3u};
    const uint8_t candidate[] = {4u, 5u, 6u};
    uint8_t workspace[OD_CONFIG_STORE_HEADER_SIZE + sizeof previous];

    CASE("failed hint invalidation refuses a config save before NVS or generation changes");
    CHECK(od_config_store_save(workspace, sizeof workspace, previous, sizeof previous) == OD_CONFIG_STORE_OK);
    const uint32_t generation = od_config_store_generation();
    const unsigned config_writes = fx_nvs_writes;
    od_slot_hint_bind(&identity, generation);
    od_slot_hint_record(3u, 1u, 2u);
    CHECK(od_slot_hint_flush() && present);
    fail_write = true;
    CHECK(od_config_store_save(workspace, sizeof workspace, candidate, sizeof candidate) == OD_CONFIG_STORE_IO);
    CHECK(fx_nvs_writes == config_writes && od_config_store_generation() == generation);
    CHECK(memcmp(fx_nvs + OD_CONFIG_STORE_HEADER_SIZE, previous, sizeof previous) == 0);

    CASE("a failed hint clear is reported even though the ownership reset erases config");
    CHECK(od_config_store_clear() == OD_CONFIG_STORE_IO);
    CHECK(!fx_nvs_present && od_config_store_generation() != generation && present);
    CHECK(!od_slot_hint_contains(3u, 1u, 2u));
    od_slot_hint_identity_t new_owner = identity;
    ++new_owner.owner[0];
    od_slot_hint_bind(&new_owner, od_config_store_generation());
    CHECK(!od_slot_hint_contains(3u, 1u, 2u));
    fail_write = false;
    CHECK(od_slot_hint_clear() && !present);
}
#endif

static void test_cache(void)
{
    CASE("FIFO evicts the oldest distinct head and compares all identity fields");
    for (uint8_t h = 0u; h < OD_SLOT_HINT_ENTRIES; ++h) {
        od_slot_hint_record(h, h, h);
    }
    od_slot_hint_record(0u, 0u, 0u);
    od_slot_hint_record(OD_SLOT_HINT_ENTRIES, 10u, 20u);
    CHECK(!od_slot_hint_contains(0u, 0u, 0u));
    CHECK(!od_slot_hint_contains(OD_SLOT_HINT_ENTRIES, 11u, 20u));
    CHECK(!od_slot_hint_contains(OD_SLOT_HINT_ENTRIES, 10u, 21u));
    CHECK(od_slot_hint_contains(OD_SLOT_HINT_ENTRIES, 10u, 20u));
    od_slot_hint_record(OD_SLOT_HINT_ENTRIES, 10u, 21u);
    CHECK(!od_slot_hint_contains(OD_SLOT_HINT_ENTRIES, 10u, 20u));
    CHECK(od_slot_hint_retire(OD_SLOT_HINT_ENTRIES, 10u, 20u));
    CHECK(od_slot_hint_contains(OD_SLOT_HINT_ENTRIES, 10u, 21u));

    CASE("config generation and physical identity changes discard old RAM evidence");
    od_slot_hint_bind(&identity, 2u);
    CHECK(od_slot_hint_contains(OD_SLOT_HINT_ENTRIES, 10u, 21u));
    od_slot_hint_bind(&identity, 4u);
    CHECK(!od_slot_hint_contains(OD_SLOT_HINT_ENTRIES, 10u, 21u));
    od_slot_hint_record(1u, 10u, 20u);
    od_slot_hint_identity_t moved = identity;
    moved.serial[0] ^= 1u;
    od_slot_hint_bind(&moved, 4u);
    CHECK(!od_slot_hint_contains(1u, 10u, 20u));
    od_slot_hint_bind(&identity, 2u);
}

int main(int argc, char **argv)
{
#if OD_SLOT_HINT_PERSIST
    const bool corrupted = argc > 1 && strcmp(argv[1], "bad-crc") == 0;

    const bool foreign_owner = argc > 1 && strcmp(argv[1], "old-owner") == 0;
    CASE("boot imports only intact records for the current owner without rewriting them");
    seed_record(corrupted, foreign_owner);
    od_slot_hint_bind(&identity, 2u);
    CHECK(od_slot_hint_contains(7u, 0u, 0u) == (!corrupted && !foreign_owner));
    CHECK(optional_writes == 0u && required_writes == 0u);
    CHECK(od_slot_hint_clear() && !present);
#else
    (void)argc;
    (void)argv;
    od_slot_hint_bind(&identity, 2u);
#endif
    test_cache();
#if OD_SLOT_HINT_PERSIST
    test_persistence();
    test_evicted_recheck();
    test_recheck_cache_miss();
    test_config_invalidation();
#endif
    return OD_CHECK_REPORT("slot_hint");
}
