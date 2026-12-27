/* od_shuffle.h -- shuffle over a set of image indices, kept as a "shown this round" bitmask.
 *
 * WHAT IT GIVES. Every playable index is returned once, in random order, before any is returned
 * again. Independent uniform picks do not have that property: over 20 images they need about 72
 * picks to cover the set, and on a display that changes hourly an image can go unseen for days.
 *
 * THE ONLY STATE IS THE MASK. No order is stored -- each pick chooses uniformly among playable
 * indices whose bit is clear and sets the bit. That is one bit per index, which is what lets the
 * state sit in the few bytes of memory a target keeps across deep sleep, next to the cursor.
 *
 * THE CALLER OWNS BOTH BUFFERS. `shown` lives wherever survives the target's sleep (RTC memory,
 * retained RAM, a backup register); this module never allocates and holds nothing static. The
 * playable set is passed in on every call as a second bitmask of the same size, so it is always
 * current: an index added mid-round has a clear bit and is picked this round, a removed one is
 * simply never a candidate, and a stale `shown` bit for a non-playable index is ignored.
 *
 * NO RANDOM SOURCE IN HERE. Each pick takes one 32-bit random value from the caller, which keeps
 * this header free of shared/hal and makes every outcome reproducible in a host test.
 *
 * Plain non-repeating random is the same call with a zeroed scratch mask: nothing is "shown", so
 * the pick is uniform over the playable set minus `current`.
 *
 * C99, header-only, usable from C++ translation units.
 */
#ifndef OD_SHUFFLE_H
#define OD_SHUFFLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* "No index": returned when nothing is playable, and passed as `current` when nothing is shown. */
#define OD_SHUFFLE_NONE 0xFFFFu

/* Bytes of mask needed for `nbits` indices. Index i is bit (i & 7) of byte (i >> 3). */
#define OD_SHUFFLE_BYTES(nbits) (((size_t)(nbits) + 7u) / 8u)

typedef struct {
    uint8_t *shown;  /* OD_SHUFFLE_BYTES(nbits) bytes, caller-owned, survives sleep */
    uint16_t nbits;  /* indices 0 .. nbits-1; at most 0xFFFF, so OD_SHUFFLE_NONE is never valid */
} od_shuffle_t;

static inline bool od_shuffle_ok(const od_shuffle_t *sh)
{
    return sh != NULL && sh->shown != NULL && sh->nbits != 0u && sh->nbits != OD_SHUFFLE_NONE;
}

/* Start a new round: nothing has been shown. */
static inline void od_shuffle_reset(od_shuffle_t *sh)
{
    size_t i;

    if (!od_shuffle_ok(sh)) {
        return;
    }
    for (i = 0u; i < OD_SHUFFLE_BYTES(sh->nbits); ++i) {
        sh->shown[i] = 0u;
    }
}

/* Record `index` as picked this round, so the shuffle does not return it again until the next
 * round. od_shuffle_next() records its own picks; an image shown by another route is not a pick
 * and is not recorded. Out-of-range indices are ignored. */
static inline void od_shuffle_mark(od_shuffle_t *sh, uint16_t index)
{
    if (od_shuffle_ok(sh) && index < sh->nbits) {
        sh->shown[index >> 3] |= (uint8_t)(1u << (index & 7u));
    }
}

/* Forget that `index` was shown: its slot or file has been rewritten, so it is a new image. */
static inline void od_shuffle_unmark(od_shuffle_t *sh, uint16_t index)
{
    if (od_shuffle_ok(sh) && index < sh->nbits) {
        sh->shown[index >> 3] &= (uint8_t)~(1u << (index & 7u));
    }
}

static inline bool od_shuffle_is_shown(const od_shuffle_t *sh, uint16_t index)
{
    return od_shuffle_ok(sh) && index < sh->nbits &&
           (sh->shown[index >> 3] & (uint8_t)(1u << (index & 7u))) != 0u;
}

/* Candidate bits in byte `i`: playable, not yet shown unless `ignore_shown`, never `exclude`.
 * Bits at or beyond nbits in the last byte are masked off, so a caller's unused tail bits in
 * either buffer cannot become indices. */
static inline uint8_t od_shuffle__cand(const od_shuffle_t *sh, const uint8_t *playable, size_t i,
                                       bool ignore_shown, uint16_t exclude)
{
    uint8_t c = playable[i];
    const size_t last = OD_SHUFFLE_BYTES(sh->nbits) - 1u;

    if (!ignore_shown) {
        c &= (uint8_t)~sh->shown[i];
    }
    if (i == last && (sh->nbits & 7u) != 0u) {
        c &= (uint8_t)((1u << (sh->nbits & 7u)) - 1u);
    }
    if (exclude != OD_SHUFFLE_NONE && (size_t)(exclude >> 3) == i) {
        c &= (uint8_t)~(1u << (exclude & 7u));
    }
    return c;
}

static inline uint16_t od_shuffle__count(const od_shuffle_t *sh, const uint8_t *playable,
                                         bool ignore_shown, uint16_t exclude)
{
    uint16_t n = 0u;
    size_t i;

    for (i = 0u; i < OD_SHUFFLE_BYTES(sh->nbits); ++i) {
        uint8_t c = od_shuffle__cand(sh, playable, i, ignore_shown, exclude);

        for (; c != 0u; c &= (uint8_t)(c - 1u)) {
            ++n;
        }
    }
    return n;
}

/* Index of the k-th candidate (k < count), in ascending index order. */
static inline uint16_t od_shuffle__select(const od_shuffle_t *sh, const uint8_t *playable,
                                          bool ignore_shown, uint16_t exclude, uint16_t k)
{
    size_t i;

    for (i = 0u; i < OD_SHUFFLE_BYTES(sh->nbits); ++i) {
        const uint8_t c = od_shuffle__cand(sh, playable, i, ignore_shown, exclude);
        unsigned bit;

        for (bit = 0u; bit < 8u; ++bit) {
            if ((c & (1u << bit)) != 0u) {
                if (k == 0u) {
                    return (uint16_t)((i << 3) | bit);
                }
                --k;
            }
        }
    }
    return OD_SHUFFLE_NONE;
}

/* Pick the next index to show, mark it shown, and return it.
 *
 *   playable   OD_SHUFFLE_BYTES(nbits) bytes: bit set = this index can be displayed now.
 *   current    the index on the glass, or OD_SHUFFLE_NONE. It is never returned while another
 *              playable index exists -- which is also what stops the last image of one round
 *              being the first of the next. It is not recorded as picked: an image put on the
 *              glass by another route (next, previous, a host command) stays in the round and
 *              is picked once it is no longer on the glass. A round ends when no playable index
 *              other than `current` is left unpicked.
 *   rnd        32 uniformly random bits.
 *   new_round  optional; set true when this pick began a new round (every playable index had
 *              been shown, so the mask was cleared first).
 *
 * Returns OD_SHUFFLE_NONE only when nothing is playable. With exactly one playable index it
 * returns that index every time, `current` included: whether to redraw is the caller's call.
 *
 * The pick maps `rnd` onto the candidate count by multiply-shift. With at most 65535 candidates
 * the bias against any one of them is under 2^-16 -- invisible in a slideshow, and it keeps a
 * division and a rejection loop off the small targets. */
static inline uint16_t od_shuffle_next(od_shuffle_t *sh, const uint8_t *playable, uint16_t current,
                                       uint32_t rnd, bool *new_round)
{
    bool fresh = false;
    uint16_t exclude = OD_SHUFFLE_NONE;
    uint16_t n;
    uint16_t pick;

    if (new_round != NULL) {
        *new_round = false;
    }
    if (!od_shuffle_ok(sh) || playable == NULL) {
        return OD_SHUFFLE_NONE;
    }

    exclude = current;
    n = od_shuffle__count(sh, playable, false, exclude);
    if (n == 0u) {
        /* Round over. The new round may start with anything but `current`, unless `current`
         * is the only playable index there is. */
        fresh = true;
        n = od_shuffle__count(sh, playable, true, exclude);
        if (n == 0u) {
            exclude = OD_SHUFFLE_NONE;
            n = od_shuffle__count(sh, playable, true, exclude);
        }
        if (n == 0u) {
            return OD_SHUFFLE_NONE;
        }
        od_shuffle_reset(sh);
    }

    pick = od_shuffle__select(sh, playable, false, exclude,
                              (uint16_t)(((uint64_t)rnd * (uint64_t)n) >> 32));
    od_shuffle_mark(sh, pick);
    if (new_round != NULL) {
        *new_round = fresh;
    }
    return pick;
}

/* Map 32 random bits to a rank below n with no bias (multiply-shift with rejection). The low
 * word of rnd * n is below 2^32 mod n for exactly that many values of rnd; rejecting them
 * leaves floor(2^32 / n) values for every rank. Returns false on rejection or n == 0; the
 * caller draws again. */
static inline bool od_shuffle_rank(uint32_t rnd, uint16_t n, uint16_t *rank)
{
    if (n == 0u) {
        return false;
    }
    const uint64_t product = (uint64_t)rnd * n;
    if ((uint32_t)product < (uint32_t)(0u - (uint32_t)n) % n) {
        return false;
    }
    *rank = (uint16_t)(product >> 32);
    return true;
}

#ifdef __cplusplus
}
#endif
#endif /* OD_SHUFFLE_H */
