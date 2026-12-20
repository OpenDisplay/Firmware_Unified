/* shuffle_test.c -- host tests for od_shuffle, the bitmask shuffle over image indices.
 *
 * The property under test is the one a viewer notices: every playable image appears once per
 * round, and the image on the glass is never the next one shown. Both are checked across many
 * random streams, because a shuffle that is right for one seed and wrong for another looks
 * correct in any single run.
 */
#include "od_shuffle.h"

#include <stdio.h>
#include <string.h>

static unsigned g_checks;
static unsigned g_failures;
static const char *g_case = "(none)";

#define CHECK(cond)                                                             \
    do {                                                                        \
        ++g_checks;                                                             \
        if (!(cond)) {                                                          \
            ++g_failures;                                                       \
            printf("FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, g_case, #cond);  \
        }                                                                       \
    } while (0)

#define CASE(name) (g_case = (name))

/* xorshift32: a reproducible stream, not a claim about the device's random source. */
static uint32_t g_rng;

static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static void set_bit(uint8_t *m, uint16_t i) { m[i >> 3] |= (uint8_t)(1u << (i & 7u)); }
static void clr_bit(uint8_t *m, uint16_t i) { m[i >> 3] &= (uint8_t)~(1u << (i & 7u)); }
static bool get_bit(const uint8_t *m, uint16_t i) { return (m[i >> 3] & (uint8_t)(1u << (i & 7u))) != 0u; }

static uint16_t count_bits(const uint8_t *m, uint16_t nbits)
{
    uint16_t n = 0u;
    uint16_t i;

    for (i = 0u; i < nbits; ++i) {
        n = (uint16_t)(n + (get_bit(m, i) ? 1u : 0u));
    }
    return n;
}

/* ---------------------------------------------------------------------------- degenerate --- */

static void test_degenerate(void)
{
    uint8_t shown[4] = { 0 };
    uint8_t playable[4] = { 0 };
    od_shuffle_t sh = { shown, 32u };
    od_shuffle_t bad_null = { NULL, 32u };
    od_shuffle_t bad_zero = { shown, 0u };
    od_shuffle_t bad_max = { shown, OD_SHUFFLE_NONE };
    bool nr = true;

    CASE("nothing playable returns NONE and reports no new round");
    CHECK(od_shuffle_next(&sh, playable, OD_SHUFFLE_NONE, 123u, &nr) == OD_SHUFFLE_NONE);
    CHECK(nr == false);

    CASE("malformed arguments return NONE and touch nothing");
    set_bit(playable, 3u);
    CHECK(od_shuffle_next(NULL, playable, OD_SHUFFLE_NONE, 1u, NULL) == OD_SHUFFLE_NONE);
    CHECK(od_shuffle_next(&bad_null, playable, OD_SHUFFLE_NONE, 1u, NULL) == OD_SHUFFLE_NONE);
    CHECK(od_shuffle_next(&bad_zero, playable, OD_SHUFFLE_NONE, 1u, NULL) == OD_SHUFFLE_NONE);
    CHECK(od_shuffle_next(&bad_max, playable, OD_SHUFFLE_NONE, 1u, NULL) == OD_SHUFFLE_NONE);
    CHECK(od_shuffle_next(&sh, NULL, OD_SHUFFLE_NONE, 1u, NULL) == OD_SHUFFLE_NONE);
    CHECK(count_bits(shown, 32u) == 0u);
    od_shuffle_mark(&bad_null, 1u);
    od_shuffle_reset(&bad_zero);
    CHECK(!od_shuffle_is_shown(&bad_null, 1u));

    CASE("one playable image is returned every time, even when it is current");
    CHECK(od_shuffle_next(&sh, playable, OD_SHUFFLE_NONE, 0u, NULL) == 3u);
    CHECK(od_shuffle_next(&sh, playable, 3u, 0xFFFFFFFFu, &nr) == 3u);
    CHECK(nr == true);
    CHECK(od_shuffle_next(&sh, playable, 3u, 0x80000000u, NULL) == 3u);

    CASE("mark, unmark and is_shown ignore out-of-range indices");
    od_shuffle_reset(&sh);
    od_shuffle_mark(&sh, 32u);
    od_shuffle_mark(&sh, OD_SHUFFLE_NONE);
    CHECK(count_bits(shown, 32u) == 0u);
    CHECK(!od_shuffle_is_shown(&sh, 32u));
    od_shuffle_mark(&sh, 31u);
    CHECK(od_shuffle_is_shown(&sh, 31u));
    od_shuffle_unmark(&sh, 31u);
    od_shuffle_unmark(&sh, 40u);
    CHECK(!od_shuffle_is_shown(&sh, 31u));
}

/* -------------------------------------------------------------------------------- rounds --- */

/* Sparse set inside a 32-bit mask, as a slot store with empty slots presents it. */
static const uint16_t SPARSE[] = { 0u, 1u, 4u, 7u, 8u, 9u, 15u, 16u, 22u, 30u, 31u };
#define SPARSE_N ((uint16_t)(sizeof SPARSE / sizeof SPARSE[0]))

static void test_rounds(void)
{
    uint32_t seed;

    for (seed = 1u; seed <= 500u; ++seed) {
        uint8_t shown[4] = { 0 };
        uint8_t playable[4] = { 0 };
        uint8_t seen[4];
        od_shuffle_t sh = { shown, 32u };
        uint16_t cur = OD_SHUFFLE_NONE;
        uint16_t i;
        unsigned round;

        g_rng = seed * 2654435761u;
        for (i = 0u; i < SPARSE_N; ++i) {
            set_bit(playable, SPARSE[i]);
        }

        for (round = 0u; round < 4u; ++round) {
            memset(seen, 0, sizeof seen);
            for (i = 0u; i < SPARSE_N; ++i) {
                bool nr = false;
                const uint16_t prev = cur;

                cur = od_shuffle_next(&sh, playable, cur, rnd(), &nr);

                CASE("a pick is always a playable index");
                CHECK(cur < 32u && get_bit(playable, cur));
                CASE("no index repeats inside a round");
                CHECK(cur >= 32u || !get_bit(seen, cur));
                CASE("the image on the glass is never the next pick");
                CHECK(cur != prev);
                CASE("new_round is reported on the first pick of a later round only");
                CHECK(nr == (round > 0u && i == 0u));
                if (cur < 32u) {
                    set_bit(seen, cur);
                }
            }
            CASE("a round covers the whole playable set");
            CHECK(memcmp(seen, playable, sizeof seen) == 0);
        }
    }
}

static void test_distribution(void)
{
    unsigned first[32] = { 0 };
    unsigned perms[6] = { 0 };
    uint32_t seed;
    uint16_t i;

    g_rng = 0xC0FFEEu;
    for (seed = 0u; seed < 11000u; ++seed) {
        uint8_t shown[4] = { 0 };
        uint8_t playable[4] = { 0 };
        od_shuffle_t sh = { shown, 32u };

        for (i = 0u; i < SPARSE_N; ++i) {
            set_bit(playable, SPARSE[i]);
        }
        ++first[od_shuffle_next(&sh, playable, OD_SHUFFLE_NONE, rnd(), NULL)];
    }
    CASE("the first pick is spread over the whole set (1000 expected each)");
    for (i = 0u; i < SPARSE_N; ++i) {
        CHECK(first[SPARSE[i]] > 850u && first[SPARSE[i]] < 1150u);
    }

    for (seed = 0u; seed < 6000u; ++seed) {
        uint8_t shown[1] = { 0 };
        const uint8_t playable[1] = { 0x07u };
        od_shuffle_t sh = { shown, 3u };
        const uint16_t a = od_shuffle_next(&sh, playable, OD_SHUFFLE_NONE, rnd(), NULL);
        const uint16_t b = od_shuffle_next(&sh, playable, a, rnd(), NULL);

        ++perms[a * 2u + (b > (uint16_t)(3u - a - b) ? 1u : 0u)];
    }
    CASE("all six orders of three images occur, about equally (1000 expected each)");
    for (i = 0u; i < 6u; ++i) {
        CHECK(perms[i] > 850u && perms[i] < 1150u);
    }

    CASE("the extremes of rnd select the first and last candidate");
    {
        uint8_t shown[4] = { 0 };
        uint8_t playable[4] = { 0 };
        od_shuffle_t sh = { shown, 32u };

        for (i = 0u; i < SPARSE_N; ++i) {
            set_bit(playable, SPARSE[i]);
        }
        CHECK(od_shuffle_next(&sh, playable, OD_SHUFFLE_NONE, 0u, NULL) == 0u);
        od_shuffle_reset(&sh);
        CHECK(od_shuffle_next(&sh, playable, OD_SHUFFLE_NONE, 0xFFFFFFFFu, NULL) == 31u);
    }
}

/* ----------------------------------------------------------------------- changing the set --- */

static void test_set_changes(void)
{
    uint32_t seed;

    for (seed = 1u; seed <= 200u; ++seed) {
        uint8_t shown[1] = { 0 };
        uint8_t playable[1] = { 0x0Fu }; /* 0..3 */
        od_shuffle_t sh = { shown, 8u };
        uint16_t cur;
        uint16_t a;
        uint16_t b;
        bool nr;

        g_rng = seed * 40503u + 7u;

        CASE("an image added mid-round is shown before the round ends");
        cur = od_shuffle_next(&sh, playable, OD_SHUFFLE_NONE, rnd(), NULL);
        cur = od_shuffle_next(&sh, playable, cur, rnd(), NULL);
        set_bit(playable, 6u);
        {
            bool saw6 = false;
            unsigned k;

            for (k = 0u; k < 3u; ++k) {
                cur = od_shuffle_next(&sh, playable, cur, rnd(), &nr);
                CHECK(nr == false);
                saw6 = saw6 || cur == 6u;
            }
            CHECK(saw6);
        }

        CASE("a removed image is never picked again, and its stale shown bit is ignored");
        od_shuffle_reset(&sh);
        playable[0] = 0x0Fu;
        a = od_shuffle_next(&sh, playable, OD_SHUFFLE_NONE, rnd(), NULL);
        clr_bit(playable, a);
        {
            unsigned k;

            cur = a;
            for (k = 0u; k < 12u; ++k) {
                cur = od_shuffle_next(&sh, playable, cur, rnd(), NULL);
                CHECK(cur != a && cur < 4u);
            }
        }

        CASE("an image stepped to by hand is not shuffled back in this round");
        od_shuffle_reset(&sh);
        playable[0] = 0x0Fu;
        od_shuffle_mark(&sh, 2u);
        a = od_shuffle_next(&sh, playable, 2u, rnd(), NULL);
        b = od_shuffle_next(&sh, playable, a, rnd(), NULL);
        cur = od_shuffle_next(&sh, playable, b, rnd(), &nr);
        CHECK(a != 2u && b != 2u && cur != 2u && nr == false);
        cur = od_shuffle_next(&sh, playable, cur, rnd(), &nr);
        CHECK(nr == true);

        CASE("an unmarked current is skipped, not counted: the round still picks it later");
        od_shuffle_reset(&sh);
        {
            uint8_t seen[1] = { 0 };
            unsigned k;

            cur = 1u;
            for (k = 0u; k < 4u; ++k) {
                const uint16_t prev = cur;

                cur = od_shuffle_next(&sh, playable, cur, rnd(), &nr);
                CHECK(cur != prev && cur < 4u && !get_bit(seen, cur) && nr == false);
                if (cur < 4u) {
                    set_bit(seen, cur);
                }
            }
            CHECK(seen[0] == 0x0Fu);
            cur = od_shuffle_next(&sh, playable, cur, rnd(), &nr);
            CHECK(nr == true);
        }

        CASE("an image shown by NEXT before SHUFFLE is still picked in that round");
        {
            uint8_t three[1] = { 0x07u }; /* 0..2; NEXT put 0 on the glass */
            uint8_t seen[1] = { 0 };
            unsigned k;

            od_shuffle_reset(&sh);
            cur = 0u;
            for (k = 0u; k < 3u; ++k) {
                cur = od_shuffle_next(&sh, three, cur, rnd(), &nr);
                CHECK(nr == false && cur < 3u);
                if (cur < 3u) {
                    set_bit(seen, cur);
                }
            }
            CHECK(seen[0] == 0x07u);
        }

        CASE("a rewritten slot is new again after unmark");
        od_shuffle_reset(&sh);
        a = od_shuffle_next(&sh, playable, OD_SHUFFLE_NONE, rnd(), NULL);
        b = od_shuffle_next(&sh, playable, a, rnd(), NULL);
        od_shuffle_unmark(&sh, a);
        {
            bool again = false;
            unsigned k;

            cur = b;
            for (k = 0u; k < 3u; ++k) {
                cur = od_shuffle_next(&sh, playable, cur, rnd(), &nr);
                CHECK(nr == false);
                again = again || cur == a;
            }
            CHECK(again);
        }

        CASE("a zeroed scratch mask gives plain random that never repeats current");
        {
            unsigned k;

            cur = 0u;
            for (k = 0u; k < 20u; ++k) {
                uint8_t scratch[1] = { 0 };
                od_shuffle_t plain = { scratch, 8u };
                const uint16_t prev = cur;

                cur = od_shuffle_next(&plain, playable, cur, rnd(), NULL);
                CHECK(cur != prev && cur < 4u);
            }
        }
    }
}

/* ------------------------------------------------------------------------------ mask edges --- */

static void test_mask_edges(void)
{
    CASE("bits at or beyond nbits are never indices, in either buffer");
    {
        uint8_t shown[2] = { 0x00u, 0xF8u };    /* stale bits above nbits */
        const uint8_t playable[2] = { 0xFFu, 0xFFu };
        od_shuffle_t sh = { shown, 11u };
        uint8_t seen[2] = { 0 };
        uint16_t cur = OD_SHUFFLE_NONE;
        unsigned k;

        g_rng = 99u;
        for (k = 0u; k < 11u; ++k) {
            cur = od_shuffle_next(&sh, playable, cur, rnd(), NULL);
            CHECK(cur < 11u);
            if (cur < 11u) {
                CHECK(!get_bit(seen, cur));
                set_bit(seen, cur);
            }
        }
        CHECK(count_bits(seen, 16u) == 11u);
    }

    CASE("a 256-bit mask runs full rounds over every index");
    {
        uint8_t shown[OD_SHUFFLE_BYTES(256u)];
        uint8_t playable[OD_SHUFFLE_BYTES(256u)];
        uint8_t seen[OD_SHUFFLE_BYTES(256u)];
        od_shuffle_t sh = { shown, 256u };
        uint16_t cur = OD_SHUFFLE_NONE;
        unsigned round;
        unsigned k;

        memset(shown, 0, sizeof shown);
        memset(playable, 0xFF, sizeof playable);
        g_rng = 4242u;
        for (round = 0u; round < 3u; ++round) {
            memset(seen, 0, sizeof seen);
            for (k = 0u; k < 256u; ++k) {
                const uint16_t prev = cur;

                cur = od_shuffle_next(&sh, playable, cur, rnd(), NULL);
                CHECK(cur < 256u && cur != prev && !get_bit(seen, cur));
                if (cur < 256u) {
                    set_bit(seen, cur);
                }
            }
            CHECK(count_bits(seen, 256u) == 256u);
        }
    }

    CASE("the mask is the whole state: a copy resumes the same round");
    {
        uint8_t shown[4] = { 0 };
        uint8_t copy[4];
        uint8_t playable[4] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu };
        od_shuffle_t sh = { shown, 32u };
        od_shuffle_t woke = { copy, 32u };
        uint16_t cur = OD_SHUFFLE_NONE;
        unsigned k;

        g_rng = 7u;
        for (k = 0u; k < 20u; ++k) {
            cur = od_shuffle_next(&sh, playable, cur, rnd(), NULL);
        }
        memcpy(copy, shown, sizeof copy);
        for (k = 0u; k < 12u; ++k) {
            bool nr = true;

            cur = od_shuffle_next(&woke, playable, cur, rnd(), &nr);
            CHECK(nr == false && !get_bit(shown, cur));
        }
        CHECK(count_bits(copy, 32u) == 32u);
    }

    CASE("OD_SHUFFLE_BYTES rounds up");
    CHECK(OD_SHUFFLE_BYTES(1u) == 1u && OD_SHUFFLE_BYTES(8u) == 1u && OD_SHUFFLE_BYTES(9u) == 2u);
    CHECK(OD_SHUFFLE_BYTES(32u) == 4u && OD_SHUFFLE_BYTES(256u) == 32u);
}

/* od_shuffle_rank maps rank k from the values r in [lo(k), lo(k+1)), lo(k) = ceil(k 2^32 / n).
 * Across that interval the low product word r n - k 2^32 starts below n and grows by n, so only
 * lo(k) can fall under the threshold 2^32 mod n < n. Probing lo(k) and lo(k)+1 therefore counts
 * each rank's accepted values exactly, without enumerating 2^32 inputs. */
static uint64_t rank_lo(uint64_t k, uint16_t n) { return ((k << 32) + n - 1u) / n; }

static void test_rank_exact(void)
{
    static const uint16_t sizes[] = {1u, 2u, 3u, 5u, 7u, 127u, 128u, 129u, 255u, 256u, 257u,
                                     367u, 480u, 720u, 1023u, 1024u, 1025u, 1920u, 65535u};
    for (size_t i = 0u; i < sizeof sizes / sizeof sizes[0]; ++i) {
        const uint16_t n = sizes[i];
        const uint64_t per_rank = (UINT64_C(1) << 32) / n;
        uint64_t rejected = 0u;
        bool uneven_without_rejection = false;
        CASE("every rank below n has exactly floor(2^32 / n) accepted random values");
        for (uint16_t k = 0u; k < n; ++k) {
            const uint64_t lo = rank_lo(k, n);
            const uint64_t hi = rank_lo((uint64_t)k + 1u, n);
            uint16_t rank = UINT16_MAX;
            const bool first = od_shuffle_rank((uint32_t)lo, n, &rank);
            CHECK(!first || rank == k);
            rank = UINT16_MAX;
            CHECK(hi - lo < 2u || (od_shuffle_rank((uint32_t)(lo + 1u), n, &rank) && rank == k));
            rank = UINT16_MAX;
            CHECK(od_shuffle_rank((uint32_t)(hi - 1u), n, &rank) && rank == k);
            if (k != 0u) {
                CHECK(!od_shuffle_rank((uint32_t)(lo - 1u), n, &rank) || rank == k - 1u);
            }
            rejected += first ? 0u : 1u;
            CHECK(hi - lo - (first ? 0u : 1u) == per_rank);
            uneven_without_rejection |= hi - lo != per_rank;
        }
        CASE("rejection removes exactly 2^32 mod n values, which plain multiply-shift misplaces");
        CHECK(rejected == (UINT64_C(1) << 32) % n);
        CHECK(uneven_without_rejection == (rejected != 0u));
    }

    CASE("rank threshold at its boundary, and n == 0 refused");
    uint16_t rank = UINT16_MAX;
    CHECK(!od_shuffle_rank(0u, 3u, &rank) && rank == UINT16_MAX);  /* low word 0 < 2^32 mod 3 = 1 */
    CHECK(od_shuffle_rank(1u, 3u, &rank) && rank == 0u);
    CHECK(od_shuffle_rank(0u, 1024u, &rank) && rank == 0u);        /* 2^32 mod 1024 = 0 */
    CHECK(!od_shuffle_rank(UINT32_MAX, 0u, &rank));
}

int main(void)
{
    test_degenerate();
    test_rounds();
    test_distribution();
    test_set_changes();
    test_mask_edges();
    test_rank_exact();

    printf("shuffle: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
