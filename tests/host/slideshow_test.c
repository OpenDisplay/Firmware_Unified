#include "od_check.h"
#include "od_flash_app.h"
#include "od_hal_crypto.h"
#include "od_shuffle.h"
#include "od_slideshow.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#include <string.h>

#ifndef OD_SLIDESHOW_HISTORY
#define OD_SLIDESHOW_HISTORY 8u
#endif

#define NEXT OD_ACTION_EFF_DISPLAY_NEXT
#define SHUFFLE OD_ACTION_EFF_DISPLAY_SHUFFLE
#define PREV OD_ACTION_EFF_DISPLAY_PREV

static od_store_info_t s_store;
static uint8_t s_mask[OD_SHUFFLE_BYTES(OD_STORE_SLOT_MAX)];
static uint8_t s_bad, s_queued, s_candidate;
static bool s_transfer, s_transaction, s_busy, s_refuse, s_awake, s_rng_fails;
static unsigned s_scans, s_reads, s_attempts;
static uint32_t s_random = 1u;
#if OD_CAP_GROUP_SELECTION
static bool s_skips[OD_STORE_SLOT_MAX], s_scan_fail;
static uint8_t s_order[OD_STORE_SLOT_MAX], s_stop_slot;
static unsigned s_rng_calls, s_fail_rng_at;
#endif


bool od_xfer_active(void) { return s_transfer; }
bool od_store_storing(void) { return s_transaction; }
bool od_action_app_display_busy(void) { return s_busy; }
const od_store_info_t *od_store_status(void) { return &s_store; }

void od_flash_store_wake(void)
{
    CHECK(!s_awake);
    s_awake = true;
}
void od_flash_store_sleep(void)
{
    CHECK(s_awake);
    s_awake = false;
}

static bool in_mask(uint8_t slot)
{
    return (s_mask[slot >> 3] & (1u << (slot & 7u))) != 0u;
}

uint8_t od_store_playable(od_mut_span_t mask)
{
    CHECK(s_awake && !s_transfer && !s_transaction);
    ++s_scans;
    if (!s_store.mounted) {
        return 0u;
    }
    CHECK(mask.n == sizeof s_mask);
    memcpy(mask.p, s_mask, sizeof s_mask);
    return s_store.slot_count;
}

bool od_store_slot(uint8_t index, od_store_slot_t *out)
{
    CHECK(s_awake && !s_transfer && !s_transaction && s_store.mounted);
    CHECK(index < s_store.slot_count);
    if (index >= s_store.slot_count) {
        return false;
    }
    ++s_reads;
    out->state = index == s_bad ? OD_SLOT_BAD : in_mask(index) ? OD_SLOT_VALID : OD_SLOT_FREE;
    out->digest = index;
    od_slideshow_observe_slot(index, out);
    return true;
}

bool od_display_from_slot_arm(uint8_t index)
{
    CHECK(s_awake && index < s_store.slot_count && index != s_bad && in_mask(index));
    s_candidate = index;
    ++s_attempts;
    if (s_refuse) {
        return false;
    }
    s_queued = index;
    return true;
}

#if OD_CAP_GROUP_SELECTION
bool od_slideshow_app_scan(od_mut_span_t mask, uint8_t *count)
{
    *count = od_store_playable(mask);
    return !s_scan_fail;
}

od_slideshow_result_t od_slideshow_app_queue(uint8_t index)
{
    od_store_slot_t slot = {0};
    if (!od_store_slot(index, &slot)) {
        return OD_SLIDESHOW_STOP;
    }
    if (s_attempts < sizeof s_order) {
        s_order[s_attempts] = index;
    }
    if (slot.state != OD_SLOT_VALID || s_skips[index]) {
        ++s_attempts;
        return OD_SLIDESHOW_SKIP;
    }
    if (index == s_stop_slot) {
        ++s_attempts;
        return OD_SLIDESHOW_STOP;
    }
    return od_display_from_slot_arm(index) ? OD_SLIDESHOW_QUEUED : OD_SLIDESHOW_STOP;
}
#endif

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    CHECK(len == sizeof s_random);
#if OD_CAP_GROUP_SELECTION
    if (++s_rng_calls == s_fail_rng_at) {
        return OD_HAL_CRYPTO_ERROR;
    }
#endif
    if (s_rng_fails) {
        return OD_HAL_CRYPTO_ERROR;
    }
    s_random = s_random * 1664525u + 1013904223u;
    memcpy(buf, &s_random, len);
    return OD_HAL_CRYPTO_OK;
}

static void add_slot(uint8_t slot)
{
    s_mask[slot >> 3] |= (uint8_t)(1u << (slot & 7u));
}

static void start(void)
{
    od_slideshow_reset();
    s_store.mounted = true;
    s_store.slot_count = OD_STORE_SLOT_MAX;
    s_bad = OD_SLIDESHOW_NONE;
    s_transfer = s_transaction = s_busy = s_refuse = false;
    s_scans = s_reads = s_attempts = 0u;
#if OD_CAP_GROUP_SELECTION
    s_stop_slot = OD_SLIDESHOW_NONE;
    s_scan_fail = false;
    s_rng_calls = s_fail_rng_at = 0u;
    memset(s_skips, 0, sizeof s_skips);
#endif
    memset(s_mask, 0, sizeof s_mask);
}

static void step(uint8_t effect, uint8_t expected)
{
    s_queued = OD_SLIDESHOW_NONE;
    s_candidate = OD_SLIDESHOW_NONE;
    CHECK(od_slideshow_step(effect) == (expected != OD_SLIDESHOW_NONE));
    CHECK(s_queued == expected);
    if (expected != OD_SLIDESHOW_NONE) {
        CHECK(od_slideshow_cursor() == expected);
    }
    CHECK(!s_awake);
}

static void test_next_and_prev(void)
{
    CASE("NEXT wraps, validates a stale playable bit and reaches the last slot");
    start();
    add_slot(2u);
    add_slot(3u);
    add_slot(5u);
    add_slot(6u);
    s_bad = 3u;
    step(NEXT, 2u);
    step(NEXT, 5u);
    step(NEXT, 6u);
    step(NEXT, 2u);
    add_slot(OD_STORE_SLOT_MAX - 1u);
    od_slideshow_restore(6u);
    step(NEXT, OD_STORE_SLOT_MAX - 1u);
    step(NEXT, 2u);

    CASE("PREV skips unplayable history and forgets the current position on acceptance");
    s_mask[0] &= (uint8_t)~(1u << 3u);
    od_slideshow_restore(OD_SLIDESHOW_NONE);
    step(NEXT, 2u);
    step(PREV, OD_SLIDESHOW_NONE);
    step(NEXT, 5u);
    step(NEXT, 6u);
    s_bad = 5u;
#if OD_SLIDESHOW_HISTORY > 2
    step(PREV, 2u);
    step(NEXT, 6u);
    step(PREV, 2u);
#else
    step(PREV, OD_SLIDESHOW_NONE);
    s_bad = 3u;
    step(PREV, 5u);
#endif
    step(PREV, OD_SLIDESHOW_NONE);

    CASE("PREV has bounded history and an explicit repeat adds no entry");
    start();
    const uint8_t newest = OD_SLIDESHOW_HISTORY % OD_STORE_SLOT_MAX;
    for (uint8_t i = 0; i <= OD_SLIDESHOW_HISTORY; ++i) {
        const uint8_t slot = i % OD_STORE_SLOT_MAX;
        add_slot(slot);
        od_slideshow_note_slot(slot);
    }
    od_slideshow_note_slot(newest);
    s_refuse = true;
    step(PREV, OD_SLIDESHOW_NONE);
    CHECK(od_slideshow_cursor() == newest);
    s_refuse = false;
    for (uint8_t i = OD_SLIDESHOW_HISTORY - 1u; i != 0u; --i) {
        step(PREV, i);
    }
    step(PREV, OD_SLIDESHOW_NONE);
}

#if OD_STORE_SLOT_MAX < OD_FLASH_SLOT_COUNT_MAX
static void test_slot_cap(void)
{
    CASE("store cap excludes every higher slot from restores and picks");
    start();
    add_slot(OD_STORE_SLOT_MAX - 1u);
    for (unsigned slot = OD_STORE_SLOT_MAX; slot < OD_FLASH_SLOT_COUNT_MAX; ++slot) {
        od_slideshow_restore((uint8_t)slot);
        CHECK(od_slideshow_cursor() == OD_SLIDESHOW_NONE);
        step(NEXT, OD_STORE_SLOT_MAX - 1u);
        step(SHUFFLE, OD_STORE_SLOT_MAX - 1u);
    }
}
#endif

static void test_panel_identity(void)
{
    CASE("known lone slot skips, while incomplete refresh, erase and media change allow redraw");
    start();
    add_slot(5u);
    step(NEXT, 5u);
    od_slideshow_note_refresh(true, 5u, 0u);
    step(PREV, OD_SLIDESHOW_NONE);

    /* The raw header may legitimately contain CRC 0. A matching remount keeps it. */
    od_store_slot_t info = { .state = OD_SLOT_VALID, .digest = 0u };
    od_slideshow_observe_slot(5u, &info);
    step(NEXT, OD_SLIDESHOW_NONE);
    step(SHUFFLE, OD_SLIDESHOW_NONE);
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
    step(NEXT, 5u);
    od_slideshow_note_refresh(true, 5u, 0u);
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
    step(SHUFFLE, 5u);

    od_slideshow_note_refresh(true, 5u, 0u);
    ++info.digest;
    od_slideshow_observe_slot(5u, &info);
    step(NEXT, 5u);
    od_slideshow_note_refresh(true, 5u, info.digest);
    od_slideshow_slot_changed(5u);
    step(SHUFFLE, 5u);
    od_slideshow_note_refresh(true, 5u, 0u);
    od_slideshow_observe_slot(5u, NULL);
    step(NEXT, 5u);
    od_slideshow_note_refresh(true, 5u, 0u);
    od_slideshow_media_changed();
    CHECK(od_slideshow_cursor() == 5u);
    step(SHUFFLE, 5u);

    CASE("a restored cursor keeps NEXT position, with fresh round, history and panel identity");
    od_slideshow_restore(5u);
    step(PREV, OD_SLIDESHOW_NONE);
    step(NEXT, 5u);
    od_slideshow_restore(5u);
    step(SHUFFLE, 5u);
    add_slot(6u);
    od_slideshow_restore(5u);
    step(NEXT, 6u);
    step(PREV, OD_SLIDESHOW_NONE);
    od_slideshow_restore(5u);
    od_slideshow_note_slot(5u);
    step(NEXT, 6u);
    step(PREV, 5u);
}

static void test_shuffle(void)
{
    CASE("SHUFFLE queues each of three slots once per round without adjacent repeats");
    start();
    for (uint8_t slot = 0u; slot < 3u; ++slot) {
        add_slot(slot);
    }
    uint8_t last = OD_SLIDESHOW_NONE;
    for (unsigned round = 0u; round < 200u; ++round) {
        unsigned seen = 0u;
        for (unsigned i = 0u; i < 3u; ++i) {
            s_queued = OD_SLIDESHOW_NONE;
            od_slideshow_step(SHUFFLE);
            CHECK(s_queued < 3u && s_queued != last && (seen & (1u << s_queued)) == 0u);
            if (s_queued >= 3u) {
                return;
            }
            seen |= 1u << s_queued;
            last = s_queued;
            od_slideshow_note_refresh(true, last, last);
        }
        CHECK(seen == 7u);
    }

    CASE("refused pick and refused rollover leave the cursor and round unchanged");
    start();
    add_slot(0u);
    add_slot(1u);
    od_slideshow_restore(0u);
    s_refuse = true;
    s_random = 0u;
    step(SHUFFLE, OD_SLIDESHOW_NONE);
    s_refuse = false;
    s_random = 0u;
    step(SHUFFLE, 0u);

    od_slideshow_reset();
    step(NEXT, 0u);
    od_slideshow_note_refresh(true, 0u, 0u);
    step(SHUFFLE, 1u);
    od_slideshow_note_slot(0u);
    od_slideshow_note_refresh(true, 0u, 0u);
    s_refuse = true;
    step(SHUFFLE, OD_SLIDESHOW_NONE);
    CHECK(od_slideshow_cursor() == 0u);
    s_refuse = false;
    od_slideshow_media_changed();
    step(SHUFFLE, 0u);  /* Slot 1 is still marked from the previous round. */

    CASE("NEXT and DISPLAY_SLOT leave a slot unpicked when SHUFFLE rolls over");
    start();
    add_slot(2u);
    step(SHUFFLE, 2u);
    add_slot(0u);
    add_slot(1u);
    step(NEXT, 0u);
    od_slideshow_note_refresh(true, 0u, 0u);
    step(SHUFFLE, 1u);
    od_slideshow_note_slot(0u);
    od_slideshow_note_refresh(true, 0u, 0u);
    s_refuse = true;
    s_random = 0u;
    step(SHUFFLE, OD_SLIDESHOW_NONE);
    CHECK(s_candidate == 1u && od_slideshow_cursor() == 0u);
    s_refuse = false;
    s_random = 0u;
    step(SHUFFLE, 1u);
    od_slideshow_note_slot(0u);
    od_slideshow_note_refresh(true, 0u, 0u);
    s_random = 0u;
    step(SHUFFLE, 2u);
    od_slideshow_note_refresh(true, 2u, 2u);
    step(SHUFFLE, 0u);

    CASE("a stale SHUFFLE candidate is discarded before queueing");
    start();
    add_slot(0u);
    add_slot(1u);
    s_bad = 0u;
    s_random = 0u;
    step(SHUFFLE, 1u);

    CASE("an erased cursor becomes a visit again only on acceptance");
    start();
    add_slot(0u);
    add_slot(1u);
    od_slideshow_note_slot(0u);
    od_slideshow_note_slot(1u);
    od_slideshow_slot_erased(1u);
    step(PREV, 0u);
    step(NEXT, 1u);
    step(PREV, 0u);
    od_slideshow_slot_erased(0u);
    od_slideshow_note_slot(0u);
    step(NEXT, 1u);
    step(PREV, 0u);

    CASE("an erased and refilled slot is neither a PREV target nor already shown to SHUFFLE");
    start();
    add_slot(1u);
    add_slot(4u);
    step(NEXT, 1u);
    od_slideshow_note_refresh(true, 1u, 1u);
    step(NEXT, 4u);
    od_slideshow_note_refresh(true, 4u, 4u);
    od_slideshow_slot_erased(1u);
    step(PREV, OD_SLIDESHOW_NONE);
    CHECK(od_slideshow_cursor() == 4u);
    /* With the panel unknown, a rollover could pick either slot; the refilled one is still owed
     * to this round, so every seed picks it. */
    for (uint32_t seed = 0u; seed < 16u; ++seed) {
        start();
        add_slot(1u);
        add_slot(4u);
        s_random = seed;
        s_queued = OD_SLIDESHOW_NONE;
        CHECK(od_slideshow_step(SHUFFLE));
        const uint8_t first = s_queued;
        CHECK(first == 1u || first == 4u);
        step(SHUFFLE, first == 1u ? 4u : 1u);
        od_slideshow_slot_erased(first);
        step(SHUFFLE, first);
    }

#if defined(OD_SLIDESHOW_STORAGE) && OD_SLIDESHOW_HISTORY > 3
    CASE("an erased cursor keeps its position across sleep without duplicating history");
    start();
    add_slot(0u);
    add_slot(1u);
    add_slot(2u);
    od_slideshow_note_slot(0u);
    od_slideshow_note_slot(2u);
    od_slideshow_note_slot(1u);
    od_slideshow_slot_erased(1u);
    CHECK(od_slideshow_validate_retained() && od_slideshow_cursor() == 1u);
    step(NEXT, 2u);
    CHECK(od_slideshow_validate_retained());
    step(PREV, 0u);

    CASE("an erased slot leaves valid retained history: no repeats and no current slot");
    start();
    const uint8_t repeat[] = {0u, 1u, 0u, 2u};
    for (size_t i = 0u; i < sizeof repeat; ++i) {
        od_slideshow_note_slot(repeat[i]);
    }
    od_slideshow_slot_erased(1u);
    CHECK(od_slideshow_validate_retained() && od_slideshow_cursor() == 2u);
    const uint8_t current[] = {1u, 2u};
    for (size_t i = 0u; i < sizeof current; ++i) {
        od_slideshow_note_slot(current[i]);
    }
    od_slideshow_slot_erased(1u);
    CHECK(od_slideshow_validate_retained() && od_slideshow_cursor() == 2u);
#endif

#if OD_SLIDESHOW_HISTORY > 3
    CASE("PREV follows accepted SHUFFLE order after media change without clearing the round");
    start();
    uint8_t sequence[4];
    for (uint8_t i = 0; i < 4u; ++i) {
        add_slot(i);
        s_queued = OD_SLIDESHOW_NONE;
        od_slideshow_step(SHUFFLE);
        CHECK(s_queued < 4u);
        sequence[i] = s_queued;
    }
    od_slideshow_media_changed();
    for (unsigned i = 3u; i != 0u; --i) {
        step(PREV, sequence[i - 1u]);
    }
    step(PREV, OD_SLIDESHOW_NONE);
#endif
}

static void test_busy(void)
{
    CASE("busy steps leave store metadata untouched and preserve PREV");
    start();
    add_slot(0u);
    add_slot(1u);
    od_slideshow_note_slot(0u);
    od_slideshow_note_slot(1u);
    bool *busy[] = { &s_transfer, &s_transaction, &s_busy };
    for (unsigned i = 0; i < sizeof busy / sizeof busy[0]; ++i) {
        *busy[i] = true;
        const unsigned scans = s_scans, reads = s_reads, attempts = s_attempts;
        step(NEXT, OD_SLIDESHOW_NONE);
        step(SHUFFLE, OD_SLIDESHOW_NONE);
        step(PREV, OD_SLIDESHOW_NONE);
        CHECK(s_scans == scans && s_reads == reads && s_attempts == attempts);
        CHECK(od_slideshow_cursor() == 1u);
        *busy[i] = false;
    }
    s_store.mounted = false;
    step(NEXT, OD_SLIDESHOW_NONE);
    step(SHUFFLE, OD_SLIDESHOW_NONE);
    step(PREV, OD_SLIDESHOW_NONE);
    s_store.mounted = true;
    step(PREV, 0u);
    s_rng_fails = true;
    const unsigned attempts = s_attempts;
    step(SHUFFLE, OD_SLIDESHOW_NONE);
    CHECK(s_attempts == attempts && od_slideshow_cursor() == 0u);
    s_rng_fails = false;
    memset(s_mask, 0, sizeof s_mask);
    step(NEXT, OD_SLIDESHOW_NONE);
    step(SHUFFLE, OD_SLIDESHOW_NONE);
}

#if OD_CAP_GROUP_SELECTION
static void test_group_next(void)
{
    CASE("NEXT skips one cold head and reaches the next ordinary slot");
    start();
    add_slot(0u);
    add_slot(1u);
    add_slot(4u);
    od_slideshow_restore(0u);
    od_slideshow_note_refresh(true, 0u, 0u);
    s_skips[1] = true;
    step(NEXT, 4u);
    CHECK(s_attempts == 2u && s_order[0] == 1u && s_order[1] == 4u);
    CHECK(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    step(NEXT, 0u);
    s_skips[1] = false;
    step(NEXT, 1u);

    CASE("all candidates are tried once and no cursor state moves");
    start();
    memset(s_mask, 0xff, sizeof s_mask);
    memset(s_skips, true, sizeof s_skips);
    od_slideshow_restore(1u);
    step(NEXT, OD_SLIDESHOW_NONE);
    CHECK(s_attempts == OD_STORE_SLOT_MAX && od_slideshow_cursor() == 1u);
    for (unsigned i = 0u; i < OD_STORE_SLOT_MAX; ++i) {
        CHECK(s_order[i] == (i + 2u) % OD_STORE_SLOT_MAX);
    }
    CHECK(od_slideshow_validate_retained());

    CASE("a scan or queue STOP preserves cursor, history and known panel");
    start();
    add_slot(0u);
    add_slot(1u);
    add_slot(2u);
    od_slideshow_note_slot(0u);
    od_slideshow_note_slot(2u);
    od_slideshow_note_refresh(true, 2u, 2u);
    s_scan_fail = true;
    step(NEXT, OD_SLIDESHOW_NONE);
    CHECK(s_attempts == 0u && od_slideshow_panel_slot() == 2u);
    s_scan_fail = false;
    s_skips[0] = true;
    s_stop_slot = 1u;
    step(NEXT, OD_SLIDESHOW_NONE);
    CHECK(s_attempts == 2u && s_order[0] == 0u && s_order[1] == 1u);
    CHECK(od_slideshow_cursor() == 2u && od_slideshow_panel_slot() == 2u);
    s_skips[0] = false;
    step(PREV, 0u);
}

static void test_group_prev(void)
{
    CASE("PREV truncates through the accepted pick after skipping newer history");
    start();
    for (uint8_t slot = 0u; slot < 4u; ++slot) {
        add_slot(slot);
        od_slideshow_note_slot(slot);
    }
    s_skips[2] = true;
    s_stop_slot = 1u;
    step(PREV, OD_SLIDESHOW_NONE);
    CHECK(s_attempts == 2u && s_order[0] == 2u && s_order[1] == 1u);
    CHECK(od_slideshow_cursor() == 3u);
    s_stop_slot = OD_SLIDESHOW_NONE;
    step(PREV, 1u);
    CHECK(s_order[2] == 2u && s_order[3] == 1u);
    step(PREV, 0u);
    step(PREV, OD_SLIDESHOW_NONE);
    CHECK(s_attempts == 5u);
    s_skips[2] = false;
    step(NEXT, 1u);
    step(NEXT, 2u);

    CASE("an all-SKIP PREV preserves the full history for the next trigger");
    start();
    for (uint8_t slot = 0u; slot < 5u; ++slot) {
        add_slot(slot);
        od_slideshow_note_slot(slot);
        s_skips[slot] = true;
    }
    step(PREV, OD_SLIDESHOW_NONE);
    CHECK(s_attempts == 4u && od_slideshow_cursor() == 4u);
    s_skips[3] = false;
    step(PREV, 3u);
    CHECK(s_attempts == 5u);
}

static void test_group_shuffle(void)
{
    CASE("SHUFFLE rolls over when the only unshown head skips");
    start();
    add_slot(0u);
    add_slot(1u);
    s_random = 0u;
    step(SHUFFLE, 0u);
    od_slideshow_note_refresh(true, 0u, 0u);
    step(SHUFFLE, 1u);
    od_slideshow_note_refresh(true, 1u, 1u);
    add_slot(2u);
    s_skips[2] = true;
    const unsigned random_before = s_rng_calls;
    step(SHUFFLE, 0u);
    CHECK(s_attempts == 4u && s_order[2] == 2u && s_order[3] == 0u);
    CHECK(s_rng_calls == random_before + 2u);
    CHECK(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    s_skips[2] = false;
    s_mask[0] &= (uint8_t)~(1u << 1u);
    step(SHUFFLE, 2u);

    CASE("RNG failure after a skipped candidate ends that step");
    start();
    add_slot(0u);
    add_slot(1u);
    od_slideshow_restore(7u);
    s_random = 0u;
    s_skips[0] = true;
    s_fail_rng_at = s_rng_calls + 2u;
    step(SHUFFLE, OD_SLIDESHOW_NONE);
    CHECK(s_attempts == 1u && s_order[0] == 0u && od_slideshow_cursor() == 7u);
    s_fail_rng_at = 0u;
    s_skips[0] = false;
    s_random = 0u;
    step(SHUFFLE, 0u);
}

static void test_group_identity(void)
{
    od_slideshow_identity_t head = {.digest = 0x11223344u, .fingerprint = 0x55aau,
                                    .role = OD_SLIDESHOW_ROLE_HEAD};

    CASE("retained known identity compares both role and K after equal D");
    start();
    add_slot(2u);
    od_slideshow_restore(2u);
    od_slideshow_note_identity(2u, &head);
    CHECK(od_slideshow_validate_retained() && od_slideshow_panel_slot() == 2u);
    od_slideshow_observe_identity(2u, &head);
    CHECK(od_slideshow_panel_slot() == 2u);
    ++head.fingerprint;
    od_slideshow_observe_identity(2u, &head);
    CHECK(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE && od_slideshow_cursor() == 2u);
    step(NEXT, 2u);
    head.fingerprint = 0u;
    od_slideshow_note_identity(2u, &head);
    head.role = OD_SLIDESHOW_ROLE_ORDINARY;
    od_slideshow_observe_identity(2u, &head);
    CHECK(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE && od_slideshow_cursor() == 2u);
}
#endif

int main(void)
{
    test_next_and_prev();
#if OD_STORE_SLOT_MAX < OD_FLASH_SLOT_COUNT_MAX
    test_slot_cap();
#endif
    test_panel_identity();
    test_shuffle();
    test_busy();
#if OD_CAP_GROUP_SELECTION
    test_group_next();
    test_group_prev();
    test_group_shuffle();
    test_group_identity();
#endif
    return OD_CHECK_REPORT("slideshow");
}
