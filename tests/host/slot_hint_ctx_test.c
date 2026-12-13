#include "od_slot_hint.h"
#if OD_SLOT_HINT_PERSIST
#include "drive_fixture.h"

#include <string.h>
#endif
#include "od_check.h"

enum { ROUTE_A = 0, ROUTE_B = UINT8_MAX, HEAD = 7 };

static const od_slot_hint_identity_t identity = {
    .board = {1u}, .serial = {2u}, .start = 0x2000u, .length = 0x10000u,
    .config_crc = 0x10203040u, .medium = 3u,
#if OD_SLOT_HINT_PERSIST
    .owner = {4u},
#endif
};

#if OD_SLOT_HINT_PERSIST
struct hint_record {
    uint8_t bytes[OD_SLOT_HINT_RECORD_BYTES];
    bool present;
    bool fail_replace;
};

static struct hint_record saved_a, saved_b, saved_legacy;

static od_slot_hint_read_t read_record(const struct hint_record *saved, od_mut_span_t out)
{
    CHECK(out.n == sizeof saved->bytes);
    if (!saved->present) {
        return OD_SLOT_HINT_EMPTY;
    }
    memcpy(out.p, saved->bytes, sizeof saved->bytes);
    return OD_SLOT_HINT_RECORD;
}

static bool replace_record(struct hint_record *saved, od_span_t data, bool required)
{
    CHECK(required ? data.n == 0u : data.n == sizeof saved->bytes);
    if (saved->fail_replace) {
        return false;
    }
    saved->present = !required;
    if (saved->present) {
        memcpy(saved->bytes, data.p, sizeof saved->bytes);
    }
    return true;
}

static struct hint_record *routed_record(uint8_t route)
{
    CHECK(route == ROUTE_A || route == ROUTE_B);
    return route == ROUTE_A ? &saved_a : &saved_b;
}

od_slot_hint_read_t od_slot_hint_ctx_app_read(uint8_t route, od_mut_span_t out)
{
    return read_record(routed_record(route), out);
}

bool od_slot_hint_ctx_app_replace(uint8_t route, od_span_t data, bool required)
{
    return replace_record(routed_record(route), data, required);
}

od_slot_hint_read_t od_slot_hint_app_read(od_mut_span_t out)
{
    return read_record(&saved_legacy, out);
}

bool od_slot_hint_app_replace(od_span_t data, bool required)
{
    return replace_record(&saved_legacy, data, required);
}
#endif

int main(void)
{
    od_slot_hint_ctx_t a, b;

    CASE("the same head and identity can hold different hints in two contexts and the legacy cache");
    od_slot_hint_ctx_init(&a, ROUTE_A);
    od_slot_hint_ctx_init(&b, ROUTE_B);
    od_slot_hint_ctx_bind(&a, &identity, 2u);
    od_slot_hint_ctx_bind(&b, &identity, 2u);
    od_slot_hint_bind(&identity, 2u);
    od_slot_hint_ctx_record(&a, HEAD, 11u, 1u);
    od_slot_hint_ctx_record(&b, HEAD, 22u, 2u);
    od_slot_hint_record(HEAD, 33u, 3u);
    CHECK(od_slot_hint_ctx_contains(&a, HEAD, 11u, 1u));
    CHECK(od_slot_hint_ctx_contains(&b, HEAD, 22u, 2u));
    CHECK(!od_slot_hint_ctx_contains(&a, HEAD, 22u, 2u));
    CHECK(!od_slot_hint_ctx_contains(&b, HEAD, 33u, 3u));
    CHECK(od_slot_hint_contains(HEAD, 33u, 3u));
    CHECK(!od_slot_hint_contains(HEAD, 11u, 1u));
    CHECK(od_slot_hint_ctx_flush(&b));
    CHECK(od_slot_hint_flush());
    CHECK(od_slot_hint_ctx_flush(&a));

#if OD_SLOT_HINT_PERSIST
    CASE("reinitialized contexts restore the record for their own stable route");
    CHECK(saved_a.present && saved_b.present && saved_legacy.present);
    od_slot_hint_ctx_init(&b, ROUTE_B);
    od_slot_hint_ctx_init(&a, ROUTE_A);
    od_slot_hint_ctx_bind(&b, &identity, 2u);
    od_slot_hint_ctx_bind(&a, &identity, 2u);
    CHECK(od_slot_hint_ctx_contains(&a, HEAD, 11u, 1u));
    CHECK(od_slot_hint_ctx_contains(&b, HEAD, 22u, 2u));
    CHECK(!od_slot_hint_ctx_contains(&a, HEAD, 22u, 2u));
    CHECK(!od_slot_hint_ctx_contains(&b, HEAD, 11u, 1u));
#endif

    CASE("a generation change retires only the affected context");
    od_slot_hint_ctx_bind(&a, &identity, 3u);
    CHECK(!od_slot_hint_ctx_contains(&a, HEAD, 11u, 1u));
    CHECK(od_slot_hint_ctx_contains(&b, HEAD, 22u, 2u));
    CHECK(od_slot_hint_contains(HEAD, 33u, 3u));
#if OD_SLOT_HINT_PERSIST
    CHECK(!saved_a.present && saved_b.present && saved_legacy.present);
    saved_b.fail_replace = true;
    CHECK(!od_slot_hint_ctx_retire(&b, HEAD, 22u, 2u));
    CHECK(od_slot_hint_ctx_contains(&b, HEAD, 22u, 2u));
    CHECK(saved_b.present);
    saved_b.fail_replace = false;
#endif

    CASE("retiring a hint leaves the same head in its peer and in the legacy cache");
    od_slot_hint_ctx_record(&a, HEAD, 44u, 4u);
    CHECK(od_slot_hint_ctx_flush(&a));
    CHECK(od_slot_hint_ctx_retire(&b, HEAD, 22u, 2u));
    CHECK(!od_slot_hint_ctx_contains(&b, HEAD, 22u, 2u));
    CHECK(od_slot_hint_ctx_contains(&a, HEAD, 44u, 4u));
    CHECK(od_slot_hint_contains(HEAD, 33u, 3u));
#if OD_SLOT_HINT_PERSIST
    CHECK(saved_a.present && !saved_b.present && saved_legacy.present);
#endif

    CHECK(od_slot_hint_ctx_invalidate(&a, HEAD, 1u));
    CHECK(!od_slot_hint_ctx_contains(&a, HEAD, 44u, 4u));
    CHECK(od_slot_hint_ctx_clear(&b));
    CHECK(od_slot_hint_contains(HEAD, 33u, 3u));
#if OD_SLOT_HINT_PERSIST
    CHECK(!saved_a.present && !saved_b.present && saved_legacy.present);
#endif
    return OD_CHECK_REPORT("slot_hint_ctx");
}
