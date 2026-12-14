/* nordic_ab_record: the store evidence and slideshow preference objects on the nRF52840's
 * od_records partition (od_hal_nvs_records.c over od_ab_record.c), against a NOR fake of the
 * partition that can cut power inside any program or erase, fail reads, and flip bits.
 *
 * After every cut the object must read as exactly the old record or exactly the new one (or, for
 * erase, the old one or durable absence), and the next replace must succeed. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/storage/flash_map.h>

#include "od_ab_record.h"
#include "od_check.h"
#include "od_config_store.h"
#include "od_hal_nvs.h"

#define PART_SIZE 0x4000u
#define COPY      0x1000u

static uint8_t flash[PART_SIZE];
static unsigned ops;     /* programs and erases since the counter was reset */
static long cut_at = -1; /* the op that is cut part way; every later op fails until reboot */
static bool dead;
static bool fail_reads;
static bool silent_programs; /* programs report success and change nothing */
static bool silent_erases;   /* erases report success and change nothing */
static long fail_reads_from = -1; /* reads fail once this many programs and erases have run */
static long misreport_at = -1;    /* this program or erase lands whole, then reports failure */
static long refuse_at = -1;       /* this program changes nothing and reports failure */
static bool opened;

static void reboot(void)
{
    dead = false;
    cut_at = -1;
    ops = 0u;
    fail_reads = false;
    silent_programs = false;
    silent_erases = false;
    fail_reads_from = -1;
    misreport_at = -1;
    refuse_at = -1;
}

static void wipe(void)
{
    memset(flash, 0xFF, sizeof flash);
    reboot();
}

/* An op that is cut lands half of its bytes: a program ANDs in its first half. An erase that is cut
 * leaves each bit as it was or set, as torn_mode says (torn_erase()). */
static bool begin_op(void)
{
    if (dead) {
        return false;
    }
    if (cut_at >= 0 && (long)ops == cut_at) {
        dead = true;
        ++ops;
        return false;
    }
    ++ops;
    return true;
}

int flash_area_open(uint8_t id, const struct flash_area **fa)
{
    static const struct flash_area area = { 7u };
    CHECK(id == 7u);
    opened = true;
    *fa = &area;
    return 0;
}

int flash_area_read(const struct flash_area *fa, off_t off, void *dst, size_t len)
{
    (void)fa;
    if (dead || fail_reads || (fail_reads_from >= 0 && (long)ops >= fail_reads_from) || off < 0 ||
        (size_t)off + len > PART_SIZE) {
        return -5;
    }
    memcpy(dst, flash + off, len);
    return 0;
}

int flash_area_write(const struct flash_area *fa, off_t off, const void *src, size_t len)
{
    const uint8_t *s = src;
    (void)fa;
    CHECK(off >= 0 && (size_t)off + len <= PART_SIZE && off % 4 == 0 && len % 4 == 0u);
    const bool was_dead = dead;
    const bool whole = begin_op();
    const bool refused = whole && (long)ops - 1 == refuse_at;
    const size_t n = silent_programs || refused ? 0u : whole ? len : (!was_dead ? len / 2u : 0u);
    for (size_t i = 0u; i < n; ++i) {
        flash[off + (off_t)i] &= s[i];
    }
    return whole && !refused && (long)ops - 1 != misreport_at ? 0 : -5;
}

/* How a cut erase leaves its range: */
enum {
    TORN_FIRST_HALF = 0, /* the first half FF, the rest as it was */
    TORN_LAST_HALF,      /* the second half FF (the trailer first), the rest as it was */
    TORN_MOSTLY,         /* each bit set with probability 7/8 */
    TORN_HALF_BITS,      /* each bit set with probability 1/2 */
    TORN_TRAILER,        /* body bytes 8..48 FF, the magic 0x7FFFFFFF, the rest as it was */
    TORN_MODES
};
static unsigned torn_mode;
static uint32_t torn_seed = 1u;

static uint8_t torn_bits(void)
{
    torn_seed ^= torn_seed << 13;
    torn_seed ^= torn_seed >> 17;
    torn_seed ^= torn_seed << 5;
    return (uint8_t)(torn_seed >> 9);
}

static void torn_erase(uint8_t *p, size_t len)
{
    switch (torn_mode) {
    case TORN_FIRST_HALF: memset(p, 0xFF, len / 2u); break;
    case TORN_LAST_HALF: memset(p + len / 2u, 0xFF, len - len / 2u); break;
    case TORN_MOSTLY:
    case TORN_HALF_BITS:
        for (size_t i = 0u; i < len; ++i) {
            p[i] |= torn_mode == TORN_HALF_BITS ? torn_bits()
                                                : (uint8_t)(torn_bits() | torn_bits() | torn_bits());
        }
        break;
    default:
        for (size_t c = 0u; c < len; c += COPY) {
            memset(p + c + 8u, 0xFF, 40u);
            memset(p + c + COPY - 4u, 0xFF, 3u);
            p[c + COPY - 1u] |= 0x7Fu;
        }
        break;
    }
}

int flash_area_erase(const struct flash_area *fa, off_t off, size_t len)
{
    (void)fa;
    CHECK(off >= 0 && off % COPY == 0 && len % COPY == 0u && (size_t)off + len <= PART_SIZE);
    const bool was_dead = dead;
    const bool whole = begin_op();
    if (silent_erases) {
        /* reports success, changes nothing */
    } else if (whole) {
        memset(flash + off, 0xFF, len);
    } else if (!was_dead) {
        torn_erase(flash + off, len);
    }
    return whole && (long)ops - 1 != misreport_at ? 0 : -5;
}

static void fill(uint8_t *p, size_t n, uint8_t seed)
{
    for (size_t i = 0u; i < n; ++i) {
        p[i] = (uint8_t)(seed + i * 7u);
    }
}

/* The evidence object reads back exactly `want` (n bytes), or is absent when want is NULL. */
static bool evidence_is(const uint8_t *want, uint32_t n)
{
    uint8_t got[4096];
    uint32_t len = 0xFFFFFFFFu;
    const int rc = od_hal_nvs_store_size(&len);
    if (want == NULL) {
        return rc == OD_HAL_NVS_ENOENT && od_hal_nvs_store_read(0u, got, 1u) == OD_HAL_NVS_ENOENT;
    }
    return rc == OD_HAL_NVS_OK && len == n && od_hal_nvs_store_read(0u, got, n) == OD_HAL_NVS_OK &&
           memcmp(got, want, n) == 0;
}

static void test_empty_and_basic(void)
{
    uint8_t a[596], b[600], got[600];
    uint32_t len;

    CASE("an erased partition is durable absence");
    wipe();
    CHECK(evidence_is(NULL, 0u));
    CHECK(od_hal_nvs_slideshow_read(got, 8u) == OD_HAL_NVS_ENOENT);
    CHECK(od_hal_nvs_slideshow_erase() == OD_HAL_NVS_OK && ops == 0u);

    CASE("replace and read back, offsets and bounds");
    fill(a, sizeof a, 1u);
    fill(b, sizeof b, 9u);
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    CHECK(evidence_is(a, sizeof a));
    CHECK(od_hal_nvs_store_read(500u, got, 96u) == OD_HAL_NVS_OK && memcmp(got, a + 500, 96u) == 0);
    CHECK(od_hal_nvs_store_read(500u, got, 97u) == OD_HAL_NVS_E2BIG);
    CHECK(od_hal_nvs_store_read(597u, got, 0u) == OD_HAL_NVS_E2BIG);
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK && evidence_is(b, sizeof b));
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK && evidence_is(a, sizeof a));
    CHECK(od_hal_nvs_store_write(a, 0u) == OD_HAL_NVS_OK && od_hal_nvs_store_size(&len) == OD_HAL_NVS_OK &&
          len == 0u);

    CASE("the evidence and the preference are independent objects");
    CHECK(od_hal_nvs_store_write(b, 37u) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_slideshow_write(a, 13u) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_slideshow_read(got, 13u) == OD_HAL_NVS_OK && memcmp(got, a, 13u) == 0);
    CHECK(od_hal_nvs_slideshow_read(got, 12u) == OD_HAL_NVS_E2BIG);
    CHECK(od_hal_nvs_slideshow_read(got, 14u) == OD_HAL_NVS_E2BIG);
    CHECK(evidence_is(b, 37u));
    CHECK(od_hal_nvs_slideshow_erase() == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_slideshow_read(got, 13u) == OD_HAL_NVS_ENOENT);
    CHECK(evidence_is(b, 37u));
    CHECK(od_hal_nvs_store_write(a, 21u) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_slideshow_read(got, 13u) == OD_HAL_NVS_ENOENT);

    CASE("a body larger than one copy is refused without a write");
    {
        static uint8_t big[COPY];
        const unsigned before = ops;
        CHECK(od_hal_nvs_store_write(big, COPY - OD_AB_TRAILER_SIZE - OD_AB_STATUS_SIZE - OD_AB_MARK_SIZE + 1u) == OD_HAL_NVS_E2BIG);
        CHECK(ops == before && evidence_is(a, 21u));
        CHECK(od_hal_nvs_store_write(big, COPY - OD_AB_TRAILER_SIZE - OD_AB_STATUS_SIZE - OD_AB_MARK_SIZE) == OD_HAL_NVS_OK);
    }
    CHECK(opened);
}

/* Cut power at every program and erase of one replace, from each starting history. */
static void test_cut_replace(void)
{
    uint8_t a[596], b[596];
    fill(a, sizeof a, 3u);
    fill(b, sizeof b, 77u);

    for (torn_mode = 0u; torn_mode < TORN_MODES; ++torn_mode) {
    for (unsigned history = 0u; history < 3u; ++history) {
        for (long cut = 0;; ++cut) {
            wipe();
            /* 0: nothing stored; 1: A in one copy; 2: A newest with an older record behind it. */
            if (history == 2u) {
                CHECK(od_hal_nvs_store_write(b, 100u) == OD_HAL_NVS_OK);
            }
            if (history >= 1u) {
                CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
            }
            ops = 0u;
            cut_at = cut;
            const int rc = od_hal_nvs_store_write(b, sizeof b);
            const bool was_cut = dead;
            reboot();
            CASE("a cut replace leaves the old record or the new one");
            const bool old_ok = history == 0u ? evidence_is(NULL, 0u) : evidence_is(a, sizeof a);
            const bool new_ok = evidence_is(b, sizeof b);
            CHECK(old_ok || new_ok);
            CHECK(rc == OD_HAL_NVS_OK || was_cut);
            if (rc == OD_HAL_NVS_OK) {
                CHECK(new_ok);
            }
            CASE("the replace after a cut succeeds");
            CHECK(od_hal_nvs_store_write(a, 64u) == OD_HAL_NVS_OK && evidence_is(a, 64u));
            CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK && evidence_is(b, sizeof b));
            if (!was_cut) {
                break;
            }
        }
    }
    }
    torn_mode = TORN_FIRST_HALF;
}

static void test_cut_erase(void)
{
    uint8_t a[40], b[40], got[40];
    fill(a, sizeof a, 5u);
    fill(b, sizeof b, 50u);

    for (torn_mode = 0u; torn_mode < TORN_MODES; ++torn_mode) {
    for (long cut = 0;; ++cut) {
        wipe();
        CHECK(od_hal_nvs_slideshow_write(b, sizeof b) == OD_HAL_NVS_OK);
        CHECK(od_hal_nvs_slideshow_write(a, sizeof a) == OD_HAL_NVS_OK);
        ops = 0u;
        cut_at = cut;
        const int rc = od_hal_nvs_slideshow_erase();
        const bool was_cut = dead;
        reboot();
        CASE("a cut erase leaves the newest record, absence or EIO, never the older one");
        const int r = od_hal_nvs_slideshow_read(got, sizeof got);
        CHECK(r == OD_HAL_NVS_ENOENT || r == OD_HAL_NVS_EIO ||
              (r == OD_HAL_NVS_OK && memcmp(got, a, sizeof a) == 0));
        CHECK(rc == OD_HAL_NVS_OK || was_cut);
        if (rc == OD_HAL_NVS_OK) {
            CHECK(r == OD_HAL_NVS_ENOENT);
        }
        CHECK(od_hal_nvs_slideshow_erase() == OD_HAL_NVS_OK);
        CHECK(od_hal_nvs_slideshow_read(got, sizeof got) == OD_HAL_NVS_ENOENT);
        if (!was_cut) {
            break;
        }
    }
    }
    torn_mode = TORN_FIRST_HALF;
}

/* Two committed copies, then a replace whose erase of the older copy is cut with that copy's
 * magic left 0x7FFFFFFF over a partly erased body: the newer record still reads. */
static void test_torn_erase_beside_record(void)
{
    const od_ab_media_t evidence = { 0u, COPY, 4u };
    uint8_t r1[100], r2[100], r3[100];
    uint32_t len;
    bool initialized;

    fill(r1, sizeof r1, 1u);
    fill(r2, sizeof r2, 2u);
    fill(r3, sizeof r3, 3u);
    CASE("an erase of the replaced copy cut with every magic bit set leaves the newest record");
    wipe();
    CHECK(od_hal_nvs_store_write(r1, sizeof r1) == OD_HAL_NVS_OK); /* copy 0 */
    CHECK(od_hal_nvs_store_write(r2, sizeof r2) == OD_HAL_NVS_OK); /* copy 1 */
    torn_mode = TORN_TRAILER;
    ops = 0u;
    cut_at = 3; /* copy 1 marked replacing, copy 0 given up (magic, check), then its erase */
    CHECK(od_hal_nvs_store_write(r3, sizeof r3) == OD_HAL_NVS_EIO);
    reboot();
    torn_mode = TORN_FIRST_HALF;
    CHECK(flash[COPY - 1u] == 0x7Fu && flash[COPY - 2u] == 0xFFu);
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_OK && len == sizeof r2);
    CHECK(evidence_is(r2, sizeof r2));
    ops = 0u;
    CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_OK && !initialized && ops == 0u);
    CASE("the same, with a programmed bit of the replace-begun word lost");
    flash[2u * COPY - OD_AB_TRAILER_SIZE - OD_AB_STATUS_SIZE] |= 0x01u;
    CHECK(evidence_is(r2, sizeof r2));
    CASE("the next replace goes through");
    CHECK(od_hal_nvs_store_write(r3, sizeof r3) == OD_HAL_NVS_OK && evidence_is(r3, sizeof r3));
    CHECK(od_hal_nvs_store_write(r1, sizeof r1) == OD_HAL_NVS_OK && evidence_is(r1, sizeof r1));

    CASE("a replace that committed and finished: a corrupt newer copy is EIO, not the older");
    flash[COPY + OD_AB_MARK_SIZE] ^= 0x01u; /* r1 lives in copy 1 */
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);

    CASE("a replace-begun mark whose program was cut still guards the next replace's erase");
    wipe();
    CHECK(od_hal_nvs_store_write(r1, sizeof r1) == OD_HAL_NVS_OK); /* copy 0 */
    CHECK(od_hal_nvs_store_write(r2, sizeof r2) == OD_HAL_NVS_OK); /* copy 1 */
    ops = 0u;
    cut_at = 0; /* copy 1's mark, half programmed */
    CHECK(od_hal_nvs_store_write(r3, sizeof r3) == OD_HAL_NVS_EIO);
    reboot();
    CHECK(evidence_is(r2, sizeof r2));
    torn_mode = TORN_TRAILER;
    ops = 0u;
    cut_at = 2; /* the mark already set, copy 0 given up (magic, check), then its erase */
    CHECK(od_hal_nvs_store_write(r3, sizeof r3) == OD_HAL_NVS_EIO);
    reboot();
    torn_mode = TORN_FIRST_HALF;
    CHECK(evidence_is(r2, sizeof r2));
    CASE("a replace-begun mark that loses a programmed bit still guards");
    flash[2u * COPY - OD_AB_TRAILER_SIZE - OD_AB_STATUS_SIZE] |= 0x01u;
    CHECK(evidence_is(r2, sizeof r2));

    CASE("a replace-begun mark the part refuses stops the replace before the other copy");
    wipe();
    CHECK(od_hal_nvs_store_write(r1, sizeof r1) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_store_write(r2, sizeof r2) == OD_HAL_NVS_OK);
    ops = 0u;
    refuse_at = 0;
    CHECK(od_hal_nvs_store_write(r3, sizeof r3) == OD_HAL_NVS_EIO && ops == 1u);
    reboot();
    CHECK(evidence_is(r2, sizeof r2));

    CASE("a committed copy that lost its marker is never residue, whatever is beside it");
    wipe();
    CHECK(od_hal_nvs_store_write(r1, sizeof r1) == OD_HAL_NVS_OK); /* copy 0 */
    memset(flash, 0x00, OD_AB_MARK_SIZE);
    memset(flash + COPY, 0x5A, COPY);
    memset(flash + 2u * COPY - 4u, 0x7F, 4u); /* copy 1 reads corrupt, unmarked */
    ops = 0u;
    CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_EIO && !initialized && ops == 0u);
}

static void test_corruption(void)
{
    uint8_t a[300], b[300];
    uint32_t len;
    fill(a, sizeof a, 11u);
    fill(b, sizeof b, 111u);

    CASE("a corrupt newest copy is EIO, not the older record and not absence");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK); /* copy 0 */
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK); /* copy 1, newest */
    flash[COPY + 10u] ^= 0x01u;
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);
    CHECK(od_hal_nvs_store_read(0u, a, 1u) == OD_HAL_NVS_EIO);
    CASE("a replace over a corrupt newest copy recovers");
    fill(a, sizeof a, 11u);
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK && evidence_is(a, sizeof a));

    CASE("a corrupt older copy is EIO: its sequence cannot be trusted; a replace recovers");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK);
    flash[OD_AB_MARK_SIZE + 3u] ^= 0x80u;
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK && evidence_is(a, sizeof a));
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK && evidence_is(b, sizeof b));

    CASE("a replace over two corrupt copies leaves a readable record");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK);
    flash[OD_AB_MARK_SIZE + 3u] ^= 0x80u;
    flash[COPY + OD_AB_MARK_SIZE + 3u] ^= 0x80u;
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK && evidence_is(a, sizeof a));

    CASE("a raised bit in the older copy's sequence does not select it");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK); /* copy 0, sequence 1 */
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK); /* copy 1, sequence 2 */
    flash[COPY - 12u + 3u] |= 0x80u;
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);

    CASE("two committed copies with one sequence are EIO");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    memcpy(flash + COPY, flash, COPY);
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);

    CASE("a cleared bit in the sole committed magic is EIO, not absence");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    flash[COPY - 1u] ^= 0x01u;
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);
    CHECK(od_hal_nvs_store_read(0u, a, 1u) == OD_HAL_NVS_EIO);
    fill(a, sizeof a, 11u);
    CASE("a cleared magic bit in the copy after the record is EIO, not a rollback");
    wipe();
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK); /* copy 0, sequence 3 */
    flash[COPY - 1u] ^= 0x01u;
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);

    CASE("a committed magic that loses a programmed bit is still the record, alone or newest");
    wipe();
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK); /* copy 0 */
    flash[COPY - 1u] |= 0x80u;
    CHECK(evidence_is(b, sizeof b));
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK); /* copy 1, newest */
    flash[2u * COPY - 2u] |= 0x01u;
    CHECK(evidence_is(a, sizeof a));

    CASE("an impossible length under a valid magic is EIO");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    flash[COPY - OD_AB_TRAILER_SIZE + 2u] = 0x00u; /* len byte 2 -> huge, by clearing bits only */
    flash[COPY - OD_AB_TRAILER_SIZE + 3u] = 0x01u;
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);

    CASE("foreign bytes in both copies are EIO, never absence");
    wipe();
    memset(flash, 0x5A, 2u * COPY); /* say, sectors an older firmware's settings used */
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK && evidence_is(a, sizeof a));

    CASE("foreign bytes beside an erased copy are a write that never committed");
    wipe();
    memset(flash, 0x5A, COPY);
    CHECK(evidence_is(NULL, 0u));

    CASE("a torn trailer without its magic leaves the record absent");
    wipe();
    cut_at = 3; /* erase, marker, body, then the trailer's first program is cut */
    CHECK(od_hal_nvs_store_write(a, 8u) == OD_HAL_NVS_EIO);
    reboot();
    CHECK(evidence_is(NULL, 0u));

    CASE("a program the flash acknowledges but does not keep is EIO; the old record stands");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    silent_programs = true;
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_EIO);
    silent_programs = false;
    CHECK(evidence_is(a, sizeof a));

    CASE("a consistent copy with a damaged magic and a later sequence beside the record is EIO");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK); /* copy 0, sequence 1 */
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK); /* copy 1, sequence 2 */
    {
        uint8_t *t = flash + 2u * COPY - OD_AB_TRAILER_SIZE;
        t[4] = 7u; /* sequence 7: a record newer than the next replace could have written */
        const uint32_t check = od_config_store_crc32_update(
            od_config_store_crc32_update(0u, flash + COPY + OD_AB_MARK_SIZE, sizeof b), t, 8u);
        for (unsigned i = 0u; i < 4u; ++i) {
            t[8u + i] = (uint8_t)(check >> (8u * i));
        }
        t[15] &= 0x0Fu; /* a cleared magic bit */
    }
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);

    CASE("an erase cut inside the record's decommit is EIO; a replace then numbers above it");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK); /* copy 0, sequence 3 */
    ops = 0u;
    cut_at = 2; /* the older copy given up, then the newer one's magic half zeroed */
    {
        const od_ab_media_t evidence = { 0u, COPY, 4u };
        CHECK(od_ab_erase(&evidence) == OD_HAL_NVS_EIO);
    }
    reboot();
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK && evidence_is(b, sizeof b));

    CASE("with neither copy committed, a replace overwrites foreign bytes, not proof of absence");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK); /* copy 0 */
    memset(flash + COPY - 4u, 0x00, 4u);                         /* decommitted */
    memset(flash + COPY, 0x5A, COPY);                             /* foreign */
    CHECK(evidence_is(NULL, 0u));
    ops = 0u;
    cut_at = 1; /* the erase, then the marker program cut */
    CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_EIO);
    reboot();
    CHECK(evidence_is(NULL, 0u));

    CASE("a torn write, then a committed peer whose body and magic are damaged, is not residue");
    {
        const od_ab_media_t evidence = { 0u, COPY, 4u };
        bool initialized;

        wipe();
        CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK); /* copy 0 */
        ops = 0u;
        cut_at = 3; /* copy 0 marked replacing, the erase, the marker, then the body cut */
        CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_EIO);
        reboot();
        flash[OD_AB_MARK_SIZE + 5u] ^= 0x40u;
        flash[COPY - 1u] = 0x00u;
        CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);
        ops = 0u;
        CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_EIO && !initialized && ops == 0u);

        CASE("a cut erase beside a committed copy whose body and magic are damaged is not residue");
        wipe();
        CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK); /* copy 0 */
        CHECK(od_hal_nvs_store_write(b, sizeof b) == OD_HAL_NVS_OK); /* copy 1 */
        ops = 0u;
        cut_at = 3; /* copy 1 marked replacing, copy 0 given up (magic, check), then its erase
                     * cut: copy 0's marker erased */
        CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_EIO);
        reboot();
        CHECK(evidence_is(b, sizeof b));
        flash[COPY + OD_AB_MARK_SIZE + 5u] ^= 0x40u;
        flash[2u * COPY - 1u] = 0x00u;
        CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);
        CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_EIO && !initialized && ops == 0u);
        CASE("a marker with a few lost bits still counts as written by this format");
        flash[COPY] ^= 0x21u;
        flash[COPY + 6u] ^= 0x04u;
        CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_EIO && !initialized && ops == 0u);
        CASE("a marker with many lost bits does not");
        memset(flash + COPY, 0x00, OD_AB_MARK_SIZE);
        CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_ENOENT && initialized);
    }

    for (long k = 0;; ++k) {
        CASE("a program or erase that lands but reports failure: the failure is what a read shows");
        wipe();
        CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
        ops = 0u;
        misreport_at = k;
        const int rc = od_hal_nvs_store_write(b, sizeof b);
        reboot();
        CHECK(rc == OD_HAL_NVS_OK ? evidence_is(b, sizeof b) : evidence_is(a, sizeof a));
        if (rc == OD_HAL_NVS_OK) {
            break;
        }
    }

    CASE("a replace that cannot read its record back reports failure and leaves the old record");
    wipe();
    CHECK(od_hal_nvs_slideshow_write(a, 16u) == OD_HAL_NVS_OK);
    ops = 0u;
    fail_reads_from = 3; /* after the erase, the body, and the trailer */
    CHECK(od_hal_nvs_slideshow_write(b, 16u) == OD_HAL_NVS_EIO);
    fail_reads_from = -1;
    {
        uint8_t got[16];
        CHECK(od_hal_nvs_slideshow_read(got, 16u) == OD_HAL_NVS_OK && memcmp(got, a, 16u) == 0);
    }

    CASE("an erase the flash acknowledges but does not keep is EIO");
    wipe();
    CHECK(od_hal_nvs_slideshow_write(a, 16u) == OD_HAL_NVS_OK);
    silent_erases = true;
    CHECK(od_hal_nvs_slideshow_erase() == OD_HAL_NVS_EIO);
    silent_erases = false;
    CHECK(od_hal_nvs_slideshow_erase() == OD_HAL_NVS_OK);
    {
        uint8_t got[16];
        CHECK(od_hal_nvs_slideshow_read(got, 16u) == OD_HAL_NVS_ENOENT);
    }

    CASE("a failed read is EIO, never absence");
    wipe();
    fail_reads = true;
    CHECK(od_hal_nvs_store_size(&len) == OD_HAL_NVS_EIO);
    CHECK(od_hal_nvs_store_write(a, 8u) == OD_HAL_NVS_EIO && ops == 0u);
    CHECK(od_hal_nvs_slideshow_erase() == OD_HAL_NVS_EIO && ops == 0u);
    reboot();
    CHECK(evidence_is(NULL, 0u));
}

/* Runs first: the partition is prepared on its first access after boot. */
static void test_foreign_residue(void)
{
    const od_ab_media_t evidence = { 0u, COPY, 4u };
    uint8_t a[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    bool initialized;
    uint8_t got[8];

    CASE("foreign bytes in both copies of both objects are erased once, at first access");
    wipe();
    memset(flash, 0x5A, sizeof flash);
    CHECK(evidence_is(NULL, 0u));
    CHECK(od_hal_nvs_slideshow_read(got, sizeof got) == OD_HAL_NVS_ENOENT);
    CHECK(ops == 4u);
    for (size_t i = 0u; i < sizeof flash; ++i) {
        if (flash[i] != 0xFFu) {
            CHECK(false);
            break;
        }
    }

    CASE("preparing leaves any trace of a record alone");
    wipe();
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    memset(flash + COPY, 0x5A, COPY);
    flash[COPY - 1u] ^= 0x01u; /* the committed copy, damaged */
    ops = 0u;
    CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_EIO && !initialized && ops == 0u);
    wipe();
    memset(flash + COPY, 0x5A, COPY);
    CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_ENOENT && !initialized && ops == 0u);
    CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK);
    CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_OK && !initialized);
    CHECK(evidence_is(a, sizeof a));

    for (torn_mode = 0u; torn_mode < TORN_MODES; ++torn_mode) {
        for (long cut = 0; cut < 2; ++cut) {
            CASE("residue whose erase is cut, however it tears, is erased at the next first access");
            wipe();
            memset(flash, 0x5A, 2u * COPY);
            memset(flash + COPY - 4u, 0x7F, 4u); /* every magic bit set: reads corrupt */
            memset(flash + 2u * COPY - 4u, 0x7F, 4u);
            cut_at = cut;
            CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_EIO);
            reboot();
            const int rc = od_ab_prepare(&evidence, &initialized);
            CHECK(rc == OD_HAL_NVS_ENOENT);
            CHECK(evidence_is(NULL, 0u));
            CHECK(od_hal_nvs_store_write(a, sizeof a) == OD_HAL_NVS_OK && evidence_is(a, sizeof a));
        }
    }
    torn_mode = TORN_FIRST_HALF;

    CASE("an erase that does not take during preparing is EIO");
    wipe();
    memset(flash, 0x5A, 2u * COPY);
    silent_erases = true;
    CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_EIO && !initialized);
    silent_erases = false;
    CHECK(od_ab_prepare(&evidence, &initialized) == OD_HAL_NVS_ENOENT && initialized);
    CHECK(evidence_is(NULL, 0u));
}

static void test_media_geometry(void)
{
    const od_ab_media_t bad = { 0u, COPY, 16u };
    const od_ab_media_t odd = { 0u, COPY, 3u };
    uint32_t len;
    uint8_t x = 0u;

    CASE("a media description the format cannot hold is refused");
    wipe();
    CHECK(od_ab_capacity(&bad) == 0u && od_ab_size(&bad, &len) == OD_HAL_NVS_EIO);
    CHECK(od_ab_write(&odd, &x, 1u) == OD_HAL_NVS_EIO && ops == 0u);
    CHECK(od_ab_write(NULL, &x, 1u) == OD_HAL_NVS_EIO);
}

int main(void)
{
    test_foreign_residue();
    test_torn_erase_beside_record();
    test_empty_and_basic();
    test_cut_replace();
    test_cut_erase();
    test_corruption();
    test_media_geometry();
    return OD_CHECK_REPORT("nordic_ab_record");
}
