#include "od_check.h"

#include "od_action.h"
#include "od_action_app.h"
#include "od_cfg_index.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_flash_app.h"
#include "od_hal_crypto.h"
#include "od_reply.h"
#include "od_shuffle.h"
#include "od_slideshow.h"
#include "od_slideshow_sources.h"
#include "od_store_display.h"
#include "od_xfer_app.h"
#include "opendisplay_structs.h"

#include <limits.h>
#include <string.h>

enum { MODULE = 7u, CARRIER = 2u, SOCKET = 0xfeu, MINUTE_MS = 60000u };
#define NEXT OD_ACTION_EFF_DISPLAY_NEXT
#define PREV OD_ACTION_EFF_DISPLAY_PREV
#define SHUFFLE OD_ACTION_EFF_DISPLAY_SHUFFLE

static const od_store_binding_t s_bindings[] = {
    {.id = MODULE, .kind = OD_STORE_KIND_SPI_NOR, .chip_select = 1u, .length = 0x200000u},
    {.id = CARRIER, .kind = OD_STORE_KIND_SPI_NOR, .route = 1u, .chip_select = 2u,
     .length = 0x400000u},
    {.id = SOCKET, .kind = OD_STORE_KIND_SD, .chip_select = 3u},
};

typedef struct {
    uint32_t digest;
    uint32_t fingerprint;
    uint8_t passes;  /* Zero for a free slot. */
    uint8_t availability;
    uint8_t check_error;
    bool unreadable;
    bool bad;
    uint8_t reads;
    uint8_t bad_at;      /* Nonzero: only the read with this ordinal reports BAD. */
} image_t;

typedef struct {
    od_store_inventory_snapshot_t snapshot;
    uint64_t incarnation;
    image_t images[OD_FLASH_SLOT_COUNT_MAX];
    unsigned opens;
    uint8_t check_error;
    uint8_t open_error;
    unsigned good_opens;  /* Nonzero: after this many, open_error comes, or without it no read works. */
} medium_t;

static od_store_registry_t s_registry;
static od_slideshow_preference_t s_preference;
static medium_t s_media[sizeof s_bindings / sizeof s_bindings[0]];
static medium_t *s_open;
static const medium_t *s_prepared;
static unsigned s_draws, s_probes, s_reads, s_failed_reads;
static bool s_fail_draw, s_legacy_awake, s_display_busy;
static uint8_t s_preference_error;
static uint32_t s_now;
static uint64_t s_boot_proof;
static od_store_ref_t s_last_draw;

static medium_t *medium(uint8_t id)
{
    for (size_t i = 0u; i < sizeof s_bindings / sizeof s_bindings[0]; ++i) {
        if (s_bindings[i].id == id) {
            return &s_media[i];
        }
    }
    CHECK(false);
    return &s_media[0];
}

static void put(uint8_t id, uint8_t slot, uint32_t digest)
{
    medium(id)->images[slot] = (image_t){.digest = digest, .passes = 1u};
}

const od_store_registry_t *od_store_inventory_app_registry(void) { return &s_registry; }

uint8_t od_store_inventory_app_cached_snapshot(const od_store_binding_t *binding,
                                               od_store_inventory_snapshot_t *out)
{
    *out = medium(binding->id)->snapshot;
    return 0u;
}

uint8_t od_store_inventory_app_snapshot(const od_store_binding_t *binding,
                                       od_store_inventory_snapshot_t *out)
{
    ++s_probes;
    return od_store_inventory_app_cached_snapshot(binding, out);
}

uint8_t od_store_inventory_app_open(const od_store_binding_t *binding, uint64_t proof)
{
    CHECK(s_open == NULL && !s_legacy_awake);
    medium_t *m = medium(binding->id);
    ++m->opens;
    if (m->open_error != 0u && m->opens > m->good_opens) {
        return m->open_error;
    }
    if (proof == 0u || proof != m->snapshot.proof) {
        return OD_ERR_STORE_STALE;
    }
    s_open = m;
    return 0u;
}

uint64_t od_slideshow_app_incarnation(const od_store_binding_t *binding, uint64_t proof)
{
    CHECK(s_open == medium(binding->id) && proof == s_open->snapshot.proof);
    return s_open->incarnation;
}

uint8_t od_store_inventory_app_close(void)
{
    CHECK(s_open != NULL && s_prepared == NULL);
    s_open = NULL;
    return 0u;
}

static const image_t *visit(uint8_t index)
{
    CHECK(s_open != NULL && index < s_open->snapshot.slot_count);
    ++s_reads;
    image_t *image = &s_open->images[index];
    image->bad = image->bad_at != 0u && ++image->reads == image->bad_at;
    if (image->unreadable || (s_open->good_opens != 0u && s_open->opens > s_open->good_opens)) {
        ++s_failed_reads;
        return NULL;
    }
    return image;
}

bool od_store_inventory_app_slot(uint8_t index, od_store_slot_t *out)
{
    const image_t *image = visit(index);
    if (image == NULL) {
        return false;
    }
    *out = (od_store_slot_t){.state = image->bad ? OD_SLOT_BAD :
                                      image->passes != 0u ? OD_SLOT_VALID : OD_SLOT_FREE,
                             .digest = image->digest, .pass_count = image->passes};
    return true;
}

static void write32(uint8_t *out, uint32_t v)
{
    for (unsigned i = 0u; i < 4u; ++i) {
        out[i] = (uint8_t)(v >> (8u * i));
    }
}

bool od_store_inventory_app_detail(uint8_t index, uint8_t out[OD_STORE_INDEX_DETAIL_SIZE])
{
    const image_t *image = visit(index);
    if (image == NULL) {
        return false;
    }
    memset(out, 0, OD_STORE_INDEX_DETAIL_SIZE);
    out[0] = index;
    out[1] = image->bad ? OD_SLOT_BAD : image->passes != 0u ? OD_SLOT_VALID : OD_SLOT_FREE;
    out[2] = image->passes > 1u ? OD_STORE_DISPLAY_HEAD : OD_STORE_DISPLAY_ORDINARY;
    out[3] = index;
    out[5] = image->passes;
    out[7] = image->availability;
    write32(out + 8u, image->digest);
    write32(out + 12u, image->fingerprint);
    return true;
}

bool od_store_display_app_legacy_pending(void) { return false; }
bool od_store_display_app_busy(void) { return s_display_busy; }
uint8_t od_store_display_app_check(const od_store_display_identity_t *image)
{
    CHECK(s_open == medium(image->ref.store_id));
    return s_open->check_error != 0u ? s_open->check_error : s_open->images[image->ref.slot].check_error;
}

bool od_store_display_app_prepare(const od_store_display_identity_t *image)
{
    CHECK(s_open == medium(image->ref.store_id) && s_prepared == NULL);
    s_prepared = s_open;
    return true;
}

bool od_store_display_app_draw_pass(const od_store_display_identity_t *image, uint8_t pass)
{
    CHECK(s_prepared == medium(image->ref.store_id));
    CHECK(pass < s_prepared->images[image->ref.slot].passes);
    od_store_display_identity_t glass;
    CHECK(!od_store_display_glass(&glass));
    s_last_draw = image->ref;
    ++s_draws;
    return !s_fail_draw;
}

void od_store_display_app_finish(void)
{
    CHECK(s_prepared == s_open);
    s_prepared = NULL;
}

uint8_t od_slideshow_sources_get(od_slideshow_preference_t *out)
{
    *out = s_preference;
    return s_preference_error;
}

static void set_preference(od_slideshow_preference_t next)
{
    const od_slideshow_preference_t previous = s_preference;
    s_preference = next;
    od_slideshow_sources_app_changed(&previous, &next);
}

uint16_t od_txq_depth(void) { return 0u; }
uint32_t od_xfer_app_now_ms(void) { return s_now; }
void od_xfer_app_set_displayed_etag(uint32_t etag) { CHECK(etag == 0u); }
bool od_xfer_active(void) { return false; }
bool od_store_storing(void) { return false; }

static bool s_legacy_queued, s_legacy_arm_awake;
static uint8_t s_legacy_slot;
static od_store_info_t s_legacy_info;
static bool s_erase_fail;
static unsigned s_erases;
const od_store_info_t *od_store_status(void) { return &s_legacy_info; }
void od_flash_store_wake(void) { CHECK(!s_legacy_awake); s_legacy_awake = true; }
void od_flash_store_sleep(void) { CHECK(s_legacy_awake); s_legacy_awake = false; }
uint8_t od_store_playable(od_mut_span_t mask)
{
    CHECK(s_legacy_awake);
    memset(mask.p, 0, mask.n);
    for (uint8_t slot = 0u; slot < s_legacy_info.slot_count; ++slot) {
        if (medium(MODULE)->images[slot].passes != 0u) {
            mask.p[slot >> 3u] |= (uint8_t)(1u << (slot & 7u));
        }
    }
    return s_legacy_info.slot_count;
}
bool od_store_slot(uint8_t index, od_store_slot_t *out)
{
    CHECK(s_legacy_awake && index < s_legacy_info.slot_count);
    const image_t *image = &medium(MODULE)->images[index];
    *out = (od_store_slot_t){.state = image->passes != 0u ? OD_SLOT_VALID : OD_SLOT_FREE,
                             .digest = image->digest, .pass_count = image->passes};
    return true;
}
bool od_display_from_slot_arm(uint8_t slot)
{
    s_legacy_queued = true;
    s_legacy_arm_awake = s_legacy_awake;
    s_legacy_slot = slot;
    return true;
}

#if OD_CAP_GROUP_SELECTION
bool od_slideshow_app_scan(od_mut_span_t mask, uint8_t *count)
{
    *count = od_store_playable(mask);
    return true;
}

od_slideshow_result_t od_slideshow_app_queue(uint8_t index)
{
    CHECK(s_legacy_awake);
    return od_display_from_slot_arm(index) ? OD_SLIDESHOW_QUEUED : OD_SLIDESHOW_STOP;
}
#endif

bool od_store_erase(uint8_t index)
{
    CHECK(s_legacy_awake && index < s_legacy_info.slot_count);
    ++s_erases;
    if (!s_erase_fail) {
        medium(MODULE)->images[index].passes = 0u;
    }
    return !s_erase_fail;
}
bool od_store_erase_all(void)
{
    CHECK(s_legacy_awake);
    memset(medium(MODULE)->images, 0, sizeof medium(MODULE)->images);
    ++s_erases;
    return true;
}

od_txq_status_t od_reply(od_tx_reservation_t *reservation, const od_reply_t *owner,
                         const uint8_t *frame, uint16_t len)
{
    (void)reservation;
    (void)owner;
    if (len >= 2u && frame[1] == (uint8_t)CMD_FLASH_DISPLAY) {
        CHECK(len == 3u && frame[0] == RESP_ACK && frame[2] == s_legacy_slot);
        CHECK(!s_legacy_awake);
    } else {
        CHECK(len >= 2u && frame[1] == (uint8_t)CMD_FLASH_ERASE);
    }
    return OD_TXQ_OK;
}

/* Scripted values first, then a fixed xorshift sequence. */
static uint32_t s_script[8];
static unsigned s_script_head, s_script_tail, s_randoms;
static uint32_t s_prng = 1u;

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    CHECK(len == sizeof(uint32_t));
    uint32_t value;
    if (s_script_head != s_script_tail) {
        value = s_script[s_script_head++ % (sizeof s_script / sizeof s_script[0])];
    } else {
        s_prng ^= s_prng << 13;
        s_prng ^= s_prng >> 17;
        s_prng ^= s_prng << 5;
        value = s_prng;
    }
    ++s_randoms;
    memcpy(buf, &value, sizeof value);
    return OD_HAL_CRYPTO_OK;
}

static void script(uint32_t value)
{
    CHECK(s_script_tail - s_script_head < sizeof s_script / sizeof s_script[0]);
    s_script[s_script_tail++ % (sizeof s_script / sizeof s_script[0])] = value;
}

/* The largest random value that multiply-shift maps to rank r of n. Its low product word is at
 * least 2^32 - n, so rejection never refuses it. */
static void script_rank(uint16_t r, uint16_t n)
{
    CHECK(r < n);
    script((uint32_t)(((((uint64_t)r + 1u) << 32) - 1u) / n));
}

static uint8_t s_actions[OD_ACTION_ENTRY_HDR + OD_ACTION_STEP_LEN];
static const od_cfg_entry_t s_action_table = {.type = OD_PKT_ACTION_TABLE, .len = sizeof s_actions};
static bool s_has_action;

const od_cfg_entry_t *od_cfg_find(uint8_t type, uint8_t nth)
{
    return s_has_action && type == OD_PKT_ACTION_TABLE && nth == 0u ? &s_action_table : NULL;
}

uint32_t od_cfg_read(const od_cfg_entry_t *entry, uint16_t off, uint8_t *dst, uint16_t len)
{
    CHECK(entry == &s_action_table && off + len <= sizeof s_actions);
    memcpy(dst, s_actions + off, len);
    return len;
}

bool od_action_app_display_slot(uint8_t slot) { return od_display_from_slot_arm(slot); }
bool od_action_app_display_busy(void) { return od_store_display_pending() || s_legacy_queued; }
uint32_t od_action_app_lock(void) { return 0u; }
void od_action_app_unlock(uint32_t key) { (void)key; }
void od_action_app_led(uint8_t colour, uint8_t brightness) { (void)colour; (void)brightness; }
void od_action_app_led_stop(void) { }
void od_action_app_buzzer(uint8_t melody) { (void)melody; }
bool od_action_app_has_buzzer(void) { return false; }
bool od_action_app_has_nfc_field(void) { return false; }
int8_t od_action_app_temperature_c(void) { return INT8_MIN; }
void od_action_app_invalidate(bool reset_slideshow)
{
    od_store_display_drop();
    if (reset_slideshow) {
        od_slideshow_reset();
    }
}

static void start(od_slideshow_preference_t preference)
{
    s_has_action = false;
    s_now = 0u;
    od_action_reload(s_now);
    od_store_display_forget_glass();
    od_slideshow_reset();
    memset(s_media, 0, sizeof s_media);
    s_boot_proof += 100u;
    for (size_t i = 0u; i < sizeof s_media / sizeof s_media[0]; ++i) {
        s_media[i].incarnation = i + 90u;
        s_media[i].snapshot = (od_store_inventory_snapshot_t){
            .proof = s_boot_proof + i + 1u, .state = OD_STORE_STATE_AVAILABLE, .slot_count = 8u,
            .flags = OD_STORE_FLAG_ADOPTED | OD_STORE_FLAG_DISPLAY | OD_STORE_FLAG_SLOT_LIST,
        };
    }
    medium(CARRIER)->snapshot.flags |= OD_STORE_FLAG_SLOT_DETAIL;
    CHECK(od_store_registry_init(&s_registry, s_bindings,
                                 sizeof s_bindings / sizeof s_bindings[0], MODULE));
    s_draws = s_erases = s_probes = 0u;
    s_script_head = s_script_tail = s_randoms = 0u;
    s_preference_error = 0u;
    s_erase_fail = false;
    s_fail_draw = s_legacy_queued = s_display_busy = false;
    s_legacy_info = (od_store_info_t){.mounted = true, .slot_count = 8u};
    set_preference(preference);
}

static const od_slideshow_preference_t ordered = {
    .mode = OD_SLIDESHOW_MODE_ORDERED, .count = 3u, .ids = {MODULE, SOCKET, CARRIER},
};

static od_slideshow_status_t status(void)
{
    od_slideshow_status_t out = {0};
    CHECK(od_slideshow_sources_app_snapshot(&out) == 0u);
    return out;
}

static void expect_ref(od_slideshow_ref_t image, uint8_t id, uint8_t slot)
{
    CHECK(image.proof == medium(id)->snapshot.proof);
    CHECK(image.ref.store_id == id && image.ref.slot == slot);
    CHECK(image.digest == medium(id)->images[slot].digest);
}

static void step(uint8_t effect, uint8_t id, uint8_t slot)
{
    const unsigned probes = s_probes;
    CHECK(od_slideshow_step(effect));
    CHECK(od_store_display_pending() && s_open == NULL);
    expect_ref(status().cursor, id, slot);
    CHECK(s_probes == probes);
    CHECK(od_store_display_service());
    CHECK(!od_store_display_pending() && !s_legacy_queued && s_open == NULL);
    CHECK(s_last_draw.store_id == id && s_last_draw.slot == slot);
    expect_ref(status().glass, id, slot);
}

static void test_walk(void)
{
    CASE("NEXT follows configured source order, wraps, and distinguishes equal slots and digests");
    start(ordered);
    medium(SOCKET)->snapshot.state = OD_STORE_STATE_ABSENT;
    medium(SOCKET)->snapshot.proof = 0u;
    put(SOCKET, 0u, 0x99u);
    put(MODULE, 2u, 0u);
    put(MODULE, 5u, 0x10u);
    put(CARRIER, 2u, 0x10u);
    medium(CARRIER)->images[2].availability = 3u;
    put(CARRIER, 5u, 0x10u);
    put(CARRIER, 7u, 0x20u);
    medium(CARRIER)->images[7].passes = 2u;
    medium(CARRIER)->images[7].fingerprint = 0x1234u;
    step(NEXT, MODULE, 2u);
    step(NEXT, MODULE, 5u);
    step(NEXT, CARRIER, 5u);
    const unsigned draws = s_draws;
    step(NEXT, CARRIER, 7u);
    CHECK(s_draws == draws + 2u);
    CHECK(status().glass.fingerprint == 0x1234u && status().glass.role == OD_SLIDESHOW_REF_HEAD);
    step(NEXT, MODULE, 2u);
    CHECK(medium(SOCKET)->opens == 0u);

    CASE("PREV returns across stores and truncates through the accepted image");
    step(PREV, CARRIER, 7u);
    step(PREV, CARRIER, 5u);
    step(PREV, MODULE, 5u);
    step(NEXT, CARRIER, 5u);
    step(PREV, MODULE, 5u);
    step(PREV, MODULE, 2u);
    CHECK(!od_slideshow_step(PREV));
}

static void test_walk_faults(void)
{
    CASE("NEXT passes over a source that fails, and plays it once it answers again");
    start(ordered);
    put(MODULE, 0u, 1u);
    put(SOCKET, 0u, 3u);
    put(CARRIER, 0u, 2u);
    step(NEXT, MODULE, 0u);
    medium(SOCKET)->open_error = OD_ERR_STORE_IO;
    step(NEXT, CARRIER, 0u);
    CHECK(medium(SOCKET)->opens == 1u);
    medium(SOCKET)->open_error = 0u;
    step(NEXT, MODULE, 0u);
    step(NEXT, SOCKET, 0u);

    CASE("a stale cached source is passed over and not opened again before it has a new proof");
    start(ordered);
    put(MODULE, 0u, 1u);
    put(CARRIER, 0u, 2u);
    step(NEXT, MODULE, 0u);
    medium(SOCKET)->open_error = OD_ERR_STORE_STALE;
    step(NEXT, CARRIER, 0u);
    step(NEXT, MODULE, 0u);
    step(NEXT, CARRIER, 0u);
    CHECK(medium(SOCKET)->opens == 1u);
    ++medium(SOCKET)->snapshot.proof;
    medium(SOCKET)->open_error = 0u;
    put(SOCKET, 0u, 3u);
    step(NEXT, MODULE, 0u);
    step(NEXT, SOCKET, 0u);

    CASE("a busy source refuses NEXT and preserves the accepted navigation");
    medium(CARRIER)->open_error = OD_ERR_STORE_BUSY;
    CHECK(!od_slideshow_step(NEXT) && !od_store_display_pending());
    expect_ref(status().cursor, SOCKET, 0u);
    expect_ref(status().glass, SOCKET, 0u);
    medium(CARRIER)->open_error = 0u;
    step(NEXT, CARRIER, 0u);
}

static void test_capacity(void)
{
    CASE("NEXT reaches the end of a 367-slot walk and skips an on-glass lone image");
    start(ordered);
    medium(MODULE)->snapshot.slot_count = 127u;
    medium(CARRIER)->snapshot.slot_count = 240u;
    medium(SOCKET)->snapshot.flags &= (uint16_t)~OD_STORE_FLAG_ADOPTED;
    put(SOCKET, 0u, 0u);
    put(CARRIER, 239u, 0u);
    step(NEXT, CARRIER, 239u);
    const unsigned draws = s_draws;
    CHECK(!od_slideshow_step(NEXT));
    CHECK(medium(SOCKET)->opens == 0u && s_open == NULL && s_draws == draws);
    expect_ref(status().cursor, CARRIER, 239u);
    expect_ref(status().glass, CARRIER, 239u);
    put(MODULE, 0u, 0u);
    step(NEXT, MODULE, 0u);
}

static void test_next_glass(void)
{
    CASE("NEXT forgets a freed glass slot without advancing the cursor or losing history");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(CARRIER, 1u, 2u);
    step(NEXT, MODULE, 1u);
    step(NEXT, CARRIER, 1u);
    medium(MODULE)->snapshot.state = OD_STORE_STATE_ABSENT;
    medium(CARRIER)->images[1].passes = 0u;
    CHECK(!od_slideshow_step(NEXT) && !od_store_display_pending());
    CHECK(status().glass.proof == 0u);
    expect_ref(status().cursor, CARRIER, 1u);
    medium(MODULE)->snapshot.state = OD_STORE_STATE_AVAILABLE;
    step(PREV, MODULE, 1u);

    CASE("NEXT forgets the old digest before a queued replacement can be canceled");
    start(ordered);
    put(MODULE, 1u, 1u);
    step(NEXT, MODULE, 1u);
    put(MODULE, 1u, 2u);
    CHECK(od_slideshow_step(NEXT) && od_store_display_pending());
    expect_ref(status().cursor, MODULE, 1u);
    CHECK(status().glass.proof == 0u);
    od_action_reload(++s_now);
    CHECK(!od_store_display_pending() && status().glass.proof == 0u);
    step(NEXT, MODULE, 1u);

    CASE("NEXT keeps matching glass until its slot becomes unreadable");
    CHECK(!od_slideshow_step(NEXT));
    expect_ref(status().glass, MODULE, 1u);
    medium(MODULE)->images[1].unreadable = true;
    CHECK(!od_slideshow_step(NEXT) && !od_store_display_pending());
    CHECK(status().glass.proof == 0u);
    expect_ref(status().cursor, MODULE, 1u);

    CASE("NEXT ignores another proof and forgets a single BAD observation on the original");
    start(ordered);
    put(MODULE, 1u, 1u);
    step(NEXT, MODULE, 1u);
    medium(MODULE)->snapshot.proof++;
    medium(MODULE)->images[1].unreadable = true;
    CHECK(!od_slideshow_step(NEXT));
    medium(MODULE)->snapshot.proof--;
    expect_ref(status().glass, MODULE, 1u);
    medium(MODULE)->images[1].unreadable = false;
    medium(MODULE)->images[1].bad_at = 1u;
    CHECK(!od_slideshow_step(NEXT) && !od_store_display_pending());
    CHECK(status().glass.proof == 0u && medium(MODULE)->images[1].reads == 1u);

    CASE("NEXT stops at the same index on a peer without observing the glass slot");
    start(ordered);
    medium(SOCKET)->snapshot.proof = medium(MODULE)->snapshot.proof;
    put(MODULE, 1u, 1u);
    put(SOCKET, 1u, 2u);
    step(NEXT, MODULE, 1u);
    medium(MODULE)->images[1].unreadable = true;
    CHECK(od_slideshow_step(NEXT));
    expect_ref(status().cursor, SOCKET, 1u);
    expect_ref(status().glass, MODULE, 1u);

    CASE("NEXT checks identity even for a temporarily unavailable group");
    start(ordered);
    put(CARRIER, 5u, 3u);
    image_t *head = &medium(CARRIER)->images[5];
    head->passes = 2u;
    head->fingerprint = 0x55u;
    step(NEXT, CARRIER, 5u);
    head->availability = 3u;
    CHECK(!od_slideshow_step(NEXT));
    expect_ref(status().glass, CARRIER, 5u);
    head->fingerprint++;
    CHECK(!od_slideshow_step(NEXT) && !od_store_display_pending());
    CHECK(status().glass.proof == 0u);
}

static void test_history(void)
{
    CASE("PREV drops the oldest entries and skips stale proof and changed image identity");
    start(ordered);
    for (uint8_t slot = 0u; slot < 8u; ++slot) {
        put(MODULE, slot, slot);
        step(NEXT, MODULE, slot);
    }
    put(CARRIER, 0u, 0u);
    put(CARRIER, 1u, 1u);
    step(NEXT, CARRIER, 0u);
    step(NEXT, CARRIER, 1u);
    /* Replace the medium with the same slots and digests. */
    medium(CARRIER)->snapshot.proof += 10u;
    od_slideshow_status_t stale = status();
    CHECK(stale.cursor.proof == 0u && stale.glass.proof == 0u);
    /* Rewriting only one slot of the unaffected medium still invalidates that image. */
    ++medium(MODULE)->images[7].digest;
    step(PREV, MODULE, 6u);
    for (uint8_t slot = 6u; slot > 2u; --slot) {
        step(PREV, MODULE, slot - 1u);
    }
    CHECK(!od_slideshow_step(PREV));
    expect_ref(status().cursor, MODULE, 2u);
}

static void test_retained(void)
{
    CASE("retained qualified cursor, glass, and history rebind to fresh live proofs");
    start(ordered);
    put(MODULE, 0u, 0u);
    put(MODULE, 1u, 1u);
    put(CARRIER, 0u, 0u);
    put(CARRIER, 1u, 1u);
    medium(CARRIER)->images[1].passes = 2u;
    medium(CARRIER)->images[1].fingerprint = 0x2222u;
    step(NEXT, MODULE, 0u);
    step(NEXT, MODULE, 1u);
    step(NEXT, CARRIER, 0u);
    step(NEXT, CARRIER, 1u);
    od_slideshow_retained_t record = {0};
    const unsigned opens = medium(MODULE)->opens + medium(CARRIER)->opens;
    const unsigned probes = s_probes;
    CHECK(od_slideshow_save_qualified(&record));
    CHECK(opens == medium(MODULE)->opens + medium(CARRIER)->opens && probes == s_probes);

    od_slideshow_reset();
    medium(MODULE)->snapshot.proof += 10u;
    medium(CARRIER)->snapshot.proof += 10u;
    CHECK(od_slideshow_restore_qualified(&record));
    expect_ref(status().cursor, CARRIER, 1u);
    expect_ref(status().glass, CARRIER, 1u);
    step(PREV, CARRIER, 0u);
    step(PREV, MODULE, 1u);

    CASE("replacement with identical image metadata discards only its retained entries");
    od_slideshow_reset();
    ++medium(CARRIER)->snapshot.proof;
    ++medium(CARRIER)->incarnation;
    CHECK(od_slideshow_restore_qualified(&record));
    CHECK(status().cursor.proof == 0u && status().glass.proof == 0u);
    step(PREV, MODULE, 1u);
    step(PREV, MODULE, 0u);
    CHECK(!od_slideshow_step(PREV));

    CASE("overwriting one retained slot does not discard other slots of that incarnation");
    od_slideshow_reset();
    --medium(CARRIER)->incarnation;
    ++medium(MODULE)->images[1].digest;
    CHECK(od_slideshow_restore_qualified(&record));
    expect_ref(status().cursor, CARRIER, 1u);
    step(PREV, CARRIER, 0u);
    step(PREV, MODULE, 0u);
    CHECK(!od_slideshow_step(PREV));

    CASE("a changed group fingerprint rejects retained glass even if its digest matches");
    od_slideshow_reset();
    ++medium(CARRIER)->images[1].fingerprint;
    CHECK(od_slideshow_restore_qualified(&record));
    CHECK(status().cursor.proof == 0u && status().glass.proof == 0u);
    step(PREV, CARRIER, 0u);
    CHECK(od_slideshow_step(NEXT) && od_store_display_pending());
    CHECK(!od_slideshow_restore_qualified(&record) && od_store_display_pending());
    expect_ref(status().cursor, CARRIER, 1u);
    CHECK(od_store_display_service());
}

static void test_refusal(void)
{
    CASE("refusal on the first eligible candidate preserves cursor, history, and glass");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(MODULE, 2u, 2u);
    put(MODULE, 3u, 3u);
    put(CARRIER, 0u, 0u);
    step(NEXT, MODULE, 1u);
    step(NEXT, MODULE, 2u);
    step(NEXT, MODULE, 3u);
    medium(CARRIER)->check_error = OD_ERR_STORE_BUSY;
    CHECK(!od_slideshow_step(NEXT));
    expect_ref(status().cursor, MODULE, 3u);
    expect_ref(status().glass, MODULE, 3u);
    medium(MODULE)->check_error = OD_ERR_STORE_BUSY;
    CHECK(!od_slideshow_step(PREV));
    CHECK(!od_store_display_pending() && s_open == NULL);
    medium(MODULE)->check_error = 0u;
    step(PREV, MODULE, 2u);
    step(PREV, MODULE, 1u);

    CASE("an empty walk queues nothing and retains the previously accepted identity");
    medium(MODULE)->images[1].passes = 0u;
    medium(MODULE)->images[2].passes = 0u;
    medium(MODULE)->images[3].passes = 0u;
    medium(CARRIER)->images[0].passes = 0u;
    CHECK(!od_slideshow_step(NEXT) && !od_store_display_pending());
    CHECK(!od_slideshow_step(PREV));
    CHECK(s_open == NULL);
}

static void test_preference(void)
{
    CASE("identical CONFIG keeps history, and reorder preserves eligible history and glass");
    start(ordered);
    put(MODULE, 0u, 0u);
    put(MODULE, 1u, 1u);
    put(CARRIER, 0u, 0u);
    put(CARRIER, 1u, 1u);
    step(NEXT, MODULE, 0u);
    step(NEXT, MODULE, 1u);
    step(NEXT, CARRIER, 0u);
    set_preference(ordered);
    step(PREV, MODULE, 1u);
    const od_slideshow_preference_t reorder = {
        .mode = OD_SLIDESHOW_MODE_ORDERED, .count = 2u, .ids = {CARRIER, MODULE},
    };
    set_preference(reorder);
    expect_ref(status().cursor, MODULE, 1u);
    expect_ref(status().glass, MODULE, 1u);
    step(PREV, MODULE, 0u);
    step(NEXT, MODULE, 1u);
    step(NEXT, CARRIER, 0u);
    const od_slideshow_preference_t carrier_only = {
        .mode = OD_SLIDESHOW_MODE_ORDERED, .count = 1u, .ids = {CARRIER},
    };
    set_preference(carrier_only);
    CHECK(!od_slideshow_step(PREV));
    step(NEXT, CARRIER, 1u);

    CASE("legacy projection discards other stores, and unproven legacy draw starts ordered fresh");
    set_preference((od_slideshow_preference_t){.mode = OD_SLIDESHOW_MODE_LEGACY});
    CHECK(!od_slideshow_step(PREV));
    CHECK(od_slideshow_step(NEXT) && s_legacy_queued && s_legacy_slot == 0u);
    s_legacy_queued = false;
    medium(MODULE)->snapshot.flags &= (uint16_t)~OD_STORE_FLAG_ADOPTED;
    set_preference(ordered);
    CHECK(status().cursor.proof == 0u && status().glass.proof == 0u);
    step(NEXT, CARRIER, 0u);
}

static void test_explicit_and_stale(void)
{
    CASE("explicit qualified display accepts a socket outside the order, then NEXT starts at first");
    const od_slideshow_preference_t nor_only = {
        .mode = OD_SLIDESHOW_MODE_ORDERED, .count = 2u, .ids = {MODULE, CARRIER},
    };
    start(nor_only);
    put(MODULE, 1u, 1u);
    put(SOCKET, 0u, 0u);
    const od_store_binding_t *binding = od_store_registry_find(&s_registry, SOCKET);
    const od_store_inventory_snapshot_t *snapshot = &medium(SOCKET)->snapshot;
    od_store_display_request_t request = {0};
    CHECK(od_store_display_admit(binding, snapshot, 0u, 0u, 0u, UINT16_MAX, &request) == 0u);
    od_store_display_queue(&request);
    expect_ref(status().cursor, SOCKET, 0u);
    CHECK(od_store_display_service());
    expect_ref(status().glass, SOCKET, 0u);
    step(NEXT, MODULE, 1u);
    CHECK(!od_slideshow_step(PREV));

    CASE("a stale proof after queueing drops the draw and preserves unrelated glass");
    set_preference(ordered);
    CHECK(od_slideshow_step(NEXT) && od_store_display_pending());
    expect_ref(status().cursor, SOCKET, 0u);
    const unsigned draws = s_draws;
    ++medium(SOCKET)->snapshot.proof;
    CHECK(od_store_display_service());
    CHECK(s_draws == draws && !od_store_display_pending());
    CHECK(status().cursor.proof == 0u);
    expect_ref(status().glass, MODULE, 1u);
    step(NEXT, SOCKET, 0u);
}

static void test_admission_error_order(void)
{
    CASE("display reports a known stale proof before considering busy state");
    start(ordered);
    put(MODULE, 0u, 1u);
    const od_store_binding_t *binding = od_store_registry_find(&s_registry, MODULE);
    od_store_inventory_snapshot_t *snapshot = &medium(MODULE)->snapshot;
    od_store_display_invalidate(MODULE, snapshot->proof);
    s_display_busy = true;
    od_store_display_request_t request = {0};
    CHECK(od_store_display_admit(binding, snapshot, 0u, 1u, 0u, UINT16_MAX, &request) ==
          OD_ERR_STORE_STALE);
    snapshot->state = OD_STORE_STATE_UNKNOWN;
    CHECK(od_store_display_admit(binding, snapshot, snapshot->slot_count, 1u, 0u,
                                 UINT16_MAX, &request) == OD_ERR_STORE_STALE);
    snapshot->state = OD_STORE_STATE_AVAILABLE;
    ++snapshot->proof;
    CHECK(od_store_display_admit(binding, snapshot, 0u, 1u, 0u, UINT16_MAX, &request) ==
          OD_ERR_STORE_BUSY);
    CHECK(medium(MODULE)->opens == 0u && !od_store_display_pending());
}

static void test_mode_projection(void)
{
    CASE("mode changes preserve confirmed legacy identities and playback history");
    const od_slideshow_preference_t legacy = {.mode = OD_SLIDESHOW_MODE_LEGACY};
    start(legacy);
    put(MODULE, 0u, 9u);
    put(MODULE, 1u, 9u);
    CHECK(od_slideshow_step(NEXT) && s_legacy_queued && s_legacy_slot == 0u);
    s_legacy_queued = false;
    od_slideshow_note_refresh(true, 0u, 9u);
    CHECK(od_slideshow_step(NEXT) && s_legacy_queued && s_legacy_slot == 1u);
    s_legacy_queued = false;
    od_slideshow_note_refresh(true, 1u, 9u);

    CASE("identical LEGACY preference preserves navigation with ordered capability enabled");
    set_preference(legacy);
    CHECK(od_slideshow_cursor() == 1u && od_slideshow_panel_slot() == 1u);
    expect_ref(status().glass, MODULE, 1u);
    od_slideshow_retained_t record = {0};
    CHECK(od_slideshow_save_qualified(&record));
    ++medium(MODULE)->snapshot.proof;
    CHECK(od_slideshow_restore_qualified(&record));
    expect_ref(status().cursor, MODULE, 1u);
    expect_ref(status().glass, MODULE, 1u);

    CASE("restoring a LEGACY record in ORDERED mode preserves current qualified state");
    set_preference(ordered);
    CHECK(!od_slideshow_restore_qualified(&record));
    expect_ref(status().cursor, MODULE, 1u);
    expect_ref(status().glass, MODULE, 1u);
    step(PREV, MODULE, 0u);
    step(NEXT, MODULE, 1u);
    set_preference(legacy);
    expect_ref(status().cursor, MODULE, 1u);
    expect_ref(status().glass, MODULE, 1u);
    CHECK(od_slideshow_step(PREV) && s_legacy_queued && s_legacy_slot == 0u);
    s_legacy_queued = false;
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
    od_slideshow_note_refresh(true, 0u, 9u);

    CASE("legacy navigation continues after a transient preference read error");
    s_preference_error = OD_ERR_STORE_IO;
    CHECK(od_slideshow_step(NEXT) && s_legacy_queued && s_legacy_slot == 1u);
    s_legacy_queued = false;
    s_preference_error = 0u;

    CASE("LEGACY single and all-slot erase still operate on their own medium");
    put(CARRIER, 0u, 9u);
    const od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, NULL, 3u, false);
    const uint8_t slot = 0u;
    CHECK(od_cmd_app_flash_erase(&ctx, od_span_make(&slot, 1u)) == OD_CMD_OK);
    CHECK(medium(MODULE)->images[0].passes == 0u && medium(MODULE)->images[1].passes == 1u);
    CHECK(od_slideshow_step(NEXT) && s_legacy_queued && s_legacy_slot == 1u);
    s_legacy_queued = false;
    const uint8_t erase_all = FLASH_ERASE_ALL;
    CHECK(od_cmd_app_flash_erase(&ctx, od_span_make(&erase_all, 1u)) == OD_CMD_OK);
    CHECK(s_erases == 2u && medium(CARRIER)->images[0].passes == 1u);
    CHECK(!od_slideshow_step(NEXT) && !od_slideshow_step(PREV));

    CASE("an erased and refilled legacy slot is not a PREV target in legacy mode");
    for (uint8_t slot = 0u; slot < 3u; ++slot) {
        put(MODULE, slot, 9u);
        CHECK(od_slideshow_step(NEXT) && s_legacy_queued && s_legacy_slot == slot);
        s_legacy_queued = false;
        od_slideshow_note_refresh(true, slot, 9u);
    }
    od_slideshow_slot_erased(1u);
    CHECK(od_slideshow_step(PREV) && s_legacy_queued && s_legacy_slot == 0u);
    s_legacy_queued = false;
    od_slideshow_note_refresh(true, 0u, 9u);
    CHECK(!od_slideshow_step(PREV));

    CASE("an erased legacy slot drops the qualified history, so ordered PREV refuses");
    for (uint8_t slot = 0u; slot < 3u; ++slot) {
        put(MODULE, slot, 9u);
    }
    od_slideshow_note_slot(0u);
    od_slideshow_note_slot(1u);
    put(MODULE, 0u, 10u);
    od_slideshow_note_slot(0u);
    od_slideshow_note_slot(2u);
    od_slideshow_retained_t saved = {0};
    CHECK(od_slideshow_save_qualified(&saved) && saved.depth == 3u);
    od_slideshow_slot_erased(1u);
    CHECK(od_slideshow_save_qualified(&saved) && saved.depth == 0u);
    set_preference(ordered);
    CHECK(!od_slideshow_step(PREV));

    CASE("in legacy mode erasing an unvisited slot keeps the qualified history for ordered PREV");
    start((od_slideshow_preference_t){.mode = OD_SLIDESHOW_MODE_LEGACY});
    put(MODULE, 0u, 9u);
    put(MODULE, 1u, 9u);
    put(MODULE, 2u, 9u);
    od_slideshow_note_slot(0u);
    od_slideshow_note_slot(1u);
    od_slideshow_slot_erased(2u);
    CHECK(od_slideshow_save_qualified(&saved) && saved.depth == 1u &&
          saved.history[0].ref.slot == 0u);
    set_preference(ordered);
    step(PREV, MODULE, 0u);

    CASE("a LEGACY projection with the cursor on another store keeps the history");
    start(ordered);
    put(MODULE, 0u, 9u);
    put(MODULE, 1u, 9u);
    put(CARRIER, 0u, 9u);
    step(NEXT, MODULE, 0u);
    step(NEXT, MODULE, 1u);
    step(NEXT, CARRIER, 0u);
    set_preference((od_slideshow_preference_t){.mode = OD_SLIDESHOW_MODE_LEGACY});
    CHECK(od_slideshow_cursor() == OD_SLIDESHOW_NONE);
    CHECK(od_slideshow_validate_retained());
    CHECK(od_slideshow_step(PREV) && s_legacy_queued && s_legacy_slot == 1u);
    s_legacy_queued = false;
    CHECK(od_slideshow_validate_retained() && od_slideshow_cursor() == 1u);

    CASE("the first picture after the projection can be the last one of the history");
    start(ordered);
    put(MODULE, 0u, 9u);
    put(CARRIER, 0u, 9u);
    step(NEXT, MODULE, 0u);
    step(NEXT, CARRIER, 0u);
    put(MODULE, 1u, 9u);
    set_preference((od_slideshow_preference_t){.mode = OD_SLIDESHOW_MODE_LEGACY});
    CHECK(od_slideshow_step(NEXT) && s_legacy_queued && s_legacy_slot == 0u);
    s_legacy_queued = false;
    CHECK(od_slideshow_step(NEXT) && s_legacy_queued && s_legacy_slot == 1u);
    s_legacy_queued = false;
    CHECK(od_slideshow_validate_retained() && od_slideshow_cursor() == 1u);
    CHECK(od_slideshow_step(PREV) && s_legacy_queued && s_legacy_slot == 0u);
    s_legacy_queued = false;

    CASE("in ordered mode an erased legacy slot keeps the rest of the qualified history");
    start(ordered);
    put(MODULE, 0u, 9u);
    put(MODULE, 1u, 9u);
    put(CARRIER, 0u, 9u);
    step(NEXT, MODULE, 0u);
    step(NEXT, MODULE, 1u);
    step(NEXT, CARRIER, 0u);
    od_slideshow_slot_erased(1u);
    step(PREV, MODULE, 0u);
}

static void test_legacy_action_in_ordered(void)
{
    CASE("an adopted legacy DISPLAY_SLOT in ordered mode becomes qualified when drawn");
    start(ordered);
    put(MODULE, 2u, 9u);
    const uint8_t action[] = {sizeof s_actions, OD_TRIG_HOST, 5u, 0u, 1u, 1u,
                              OD_EFF_DISPLAY_SLOT, 2u, 0u, 0u};
    memcpy(s_actions, action, sizeof action);
    s_has_action = true;
    od_action_reload(s_now);
    od_action_trigger(OD_TRIG_HOST, 5u);
    (void)od_action_service(++s_now);
    CHECK(s_legacy_queued && s_legacy_slot == 2u && !od_store_display_pending());
    expect_ref(status().cursor, MODULE, 2u);
    CHECK(status().glass.proof == 0u);

    s_legacy_queued = false;
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
    od_slideshow_note_refresh(true, 2u, 9u);
    expect_ref(status().glass, MODULE, 2u);
    CHECK(!od_slideshow_step(NEXT));
}

static void test_legacy_command_in_ordered(void)
{
    CASE("FLASH DISPLAY releases the legacy wake before qualifying its image");
    start(ordered);
    put(MODULE, 2u, 9u);
    const od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, NULL, 3u, false);
    const uint8_t slot = 2u;
    CHECK(od_cmd_app_flash_display(&ctx, od_span_make(&slot, 1u)) == OD_CMD_OK);
    CHECK(s_legacy_queued && s_legacy_slot == slot && !s_legacy_awake);
#if OD_STORE_REPORT_BACKEND
    CHECK(s_legacy_arm_awake);
#else
    CHECK(!s_legacy_arm_awake);
#endif
    CHECK(medium(MODULE)->opens != 0u);
    expect_ref(status().cursor, MODULE, slot);
    CHECK(status().glass.proof == 0u);
    s_legacy_queued = false;
    od_slideshow_note_refresh(true, slot, 9u);
    expect_ref(status().glass, MODULE, slot);
}

#if OD_CAP_GROUP_SELECTION
static void test_group_projection(void)
{
    CASE("a qualified group head keeps legacy identity across mode projection");
    start(ordered);
    medium(MODULE)->snapshot.flags |= OD_STORE_FLAG_SLOT_DETAIL;
    put(MODULE, 0u, 9u);
    medium(MODULE)->images[0].passes = 2u;
    medium(MODULE)->images[0].fingerprint = 0x1122u;
    step(NEXT, MODULE, 0u);
    set_preference((od_slideshow_preference_t){.mode = OD_SLIDESHOW_MODE_LEGACY});
    CHECK(od_slideshow_panel_slot() == 0u);
    CHECK(status().glass.role == OD_SLIDESHOW_REF_HEAD && status().glass.fingerprint == 0x1122u);
    CHECK(!od_slideshow_step(NEXT));

    CASE("invalidating the legacy medium clears projected group glass");
    od_store_display_invalidate(MODULE, medium(MODULE)->snapshot.proof);
    ++medium(MODULE)->snapshot.proof;
    CHECK(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE && status().glass.proof == 0u);
    CHECK(od_slideshow_step(NEXT) && s_legacy_queued && s_legacy_slot == 0u);
}
#endif

static void test_invalidation(void)
{
    CASE("an uncertain legacy single erase clears only matching cursor and glass evidence");
    start(ordered);
    put(MODULE, 0u, 9u);
    put(MODULE, 1u, 9u);
    put(CARRIER, 0u, 9u);
    step(NEXT, MODULE, 0u);
    step(NEXT, MODULE, 1u);
    step(NEXT, CARRIER, 0u);
    step(NEXT, MODULE, 0u);
    const od_cmd_ctx_t ctx = od_test_cmd_ctx((od_reply_t){ OD_ORIGIN_BLE, 1u }, NULL, 3u, false);
    const uint8_t slot = 0u;
    s_erase_fail = true;
    CHECK(od_cmd_app_flash_erase(&ctx, od_span_make(&slot, 1u)) == OD_CMD_NACK);
    CHECK(s_erases == 1u);
    CHECK(status().cursor.proof == 0u && status().glass.proof == 0u);
    step(PREV, CARRIER, 0u);
    step(PREV, MODULE, 1u);

    CASE("legacy erase-all leaves peer history, playback and source membership intact");
    step(NEXT, CARRIER, 0u);
    step(NEXT, MODULE, 0u);
    step(NEXT, MODULE, 1u);
    const uint8_t erase_all = FLASH_ERASE_ALL;
    CHECK(od_cmd_app_flash_erase(&ctx, od_span_make(&erase_all, 1u)) == OD_CMD_OK);
    CHECK(s_erases == 2u);
    CHECK(status().cursor.proof == 0u && status().glass.proof == 0u);
    step(PREV, CARRIER, 0u);
    CHECK(!od_slideshow_step(PREV));
    CHECK(medium(MODULE)->images[0].passes == 0u && medium(CARRIER)->images[0].passes == 1u);
    CHECK(s_preference.mode == ordered.mode && s_preference.count == ordered.count &&
          memcmp(s_preference.ids, ordered.ids, ordered.count) == 0);

    CASE("invalidating a pending draw for removed media preserves known glass on its peer");
    put(MODULE, 0u, 9u);
    CHECK(od_slideshow_step(NEXT));
    CHECK(od_store_display_pending());
    CHECK(!od_slideshow_step(NEXT) && od_store_display_pending());
    expect_ref(status().cursor, MODULE, 0u);
    expect_ref(status().glass, CARRIER, 0u);
    od_store_display_invalidate(MODULE, medium(MODULE)->snapshot.proof);
    CHECK(!od_store_display_pending() && status().cursor.proof == 0u);
    expect_ref(status().glass, CARRIER, 0u);
}

static void test_timer(void)
{
    CASE("TIMER NEXT rearms after refusal, then waits for a qualified draw to complete");
    start(ordered);
    const uint8_t timer[] = {sizeof s_actions, OD_TRIG_TIMER, 1u, 0u, 1u, 1u, NEXT, 0u, 0u, 0u};
    memcpy(s_actions, timer, sizeof timer);
    s_has_action = true;
    od_action_reload(s_now);
    s_now = MINUTE_MS;
    CHECK(od_action_service(s_now) == MINUTE_MS);
    CHECK(od_action_stats()->fire_count == 1u && !od_store_display_pending());
    put(CARRIER, 0u, 9u);
    medium(CARRIER)->check_error = OD_ERR_STORE_BUSY;
    s_now += MINUTE_MS;
    CHECK(od_action_service(s_now) == MINUTE_MS);
    CHECK(od_action_stats()->fire_count == 2u && !od_store_display_pending());
    medium(CARRIER)->check_error = 0u;
    s_now += MINUTE_MS;
    (void)od_action_service(s_now);
    CHECK(od_action_stats()->fire_count == 3u && od_store_display_pending());
    expect_ref(status().cursor, CARRIER, 0u);
    CHECK(status().glass.proof == 0u);
    s_now += 2u * MINUTE_MS + 17u;
    (void)od_action_service(s_now);
    CHECK(od_action_stats()->fire_count == 3u && od_store_display_pending());
    CHECK(od_store_display_service());
    expect_ref(status().glass, CARRIER, 0u);
    put(MODULE, 0u, 9u);
    s_now += MINUTE_MS - 1u;
    CHECK(od_action_service(s_now) == 1u && !od_store_display_pending());
    ++s_now;
    (void)od_action_service(s_now);
    CHECK(od_action_stats()->fire_count == 4u && od_store_display_pending());
    expect_ref(status().cursor, MODULE, 0u);

    CASE("failed qualified draw completes TIMER once and preserves the accepted cursor");
    s_fail_draw = true;
    s_now += 21u;
    CHECK(od_store_display_service());
    CHECK(!od_store_display_service() && status().glass.proof == 0u);
    expect_ref(status().cursor, MODULE, 0u);
    CHECK(od_action_next_delay(s_now) == MINUTE_MS);
    s_now += MINUTE_MS;
    s_fail_draw = false;
    (void)od_action_service(s_now);
    CHECK(od_action_stats()->fire_count == 5u && od_store_display_pending());
    expect_ref(status().cursor, CARRIER, 0u);
    CHECK(od_store_display_service());
}

static void test_action_reload(void)
{
    CASE("action reload drops a queued draw and keeps ordered cursor, history and glass");
    start(ordered);
    put(MODULE, 0u, 0u);
    put(MODULE, 1u, 1u);
    put(CARRIER, 0u, 0u);
    step(NEXT, MODULE, 0u);
    step(NEXT, MODULE, 1u);
    CHECK(od_slideshow_step(NEXT) && od_store_display_pending());

    od_action_reload(++s_now);
    CHECK(!od_store_display_pending());
    expect_ref(status().cursor, CARRIER, 0u);
    expect_ref(status().glass, MODULE, 1u);
    step(PREV, MODULE, 1u);
    step(PREV, MODULE, 0u);

    CASE("PREV skips a redraw when its on-glass candidate is the only eligible image");
    step(NEXT, MODULE, 1u);
    CHECK(od_slideshow_step(NEXT));
    od_action_reload(++s_now);
    medium(MODULE)->images[0].passes = 0u;
    medium(CARRIER)->images[0].passes = 0u;
    CHECK(!od_slideshow_step(PREV) && !od_store_display_pending());
    expect_ref(status().glass, MODULE, 1u);
}

static void test_host_prev(void)
{
    CASE("HOST PREV action queues the previous qualified image on its original store");
    start(ordered);
    put(MODULE, 0u, 9u);
    put(CARRIER, 0u, 9u);
    const uint8_t action[] = {sizeof s_actions, OD_TRIG_HOST, 5u, 0u, 1u, 1u, PREV, 0u, 0u, 0u};
    memcpy(s_actions, action, sizeof action);
    s_has_action = true;
    od_action_reload(s_now);
    step(NEXT, MODULE, 0u);
    step(NEXT, CARRIER, 0u);

    od_action_trigger(OD_TRIG_HOST, 5u);
    (void)od_action_service(++s_now);
    CHECK(od_action_stats()->fire_count == 1u && od_store_display_pending());
    expect_ref(status().cursor, MODULE, 0u);
    expect_ref(status().glass, CARRIER, 0u);
    CHECK(od_store_display_service());
    expect_ref(status().glass, MODULE, 0u);
}

static od_store_ref_t shuffle(void)
{
    const unsigned probes = s_probes;
    CHECK(od_slideshow_step(SHUFFLE));
    CHECK(od_store_display_pending() && s_open == NULL && s_probes == probes);
    const od_store_ref_t ref = status().cursor.ref;
    CHECK(od_store_display_service());
    CHECK(s_last_draw.store_id == ref.store_id && s_last_draw.slot == ref.slot);
    expect_ref(status().glass, ref.store_id, ref.slot);
    return ref;
}

static void shuffle_rank(uint16_t r, uint16_t n, uint8_t id, uint8_t slot)
{
    const unsigned randoms = s_randoms;
    script_rank(r, n);
    const od_store_ref_t ref = shuffle();
    CHECK(ref.store_id == id && ref.slot == slot);
    CHECK(s_randoms == randoms + 1u);
}

static void put_ranked_images(void)
{
    put(MODULE, 1u, 0x11u);
    put(MODULE, 4u, 0x14u);
    put(SOCKET, 0u, 0x20u);
    put(SOCKET, 2u, 0x22u);
    put(SOCKET, 3u, 0x23u);
    put(SOCKET, 6u, 0x26u);
    put(SOCKET, 7u, 0x27u);
    put(CARRIER, 2u, 0x32u);
    medium(CARRIER)->images[2].availability = 3u;
    put(CARRIER, 5u, 0x35u);
    put(CARRIER, 6u, 0x36u);
    medium(CARRIER)->images[6].passes = 2u;
    medium(CARRIER)->images[6].fingerprint = 0x3636u;
}

static void test_shuffle_ranks(void)
{
    static const od_store_ref_t all[] = {
        {MODULE, 1u}, {MODULE, 4u}, {SOCKET, 0u}, {SOCKET, 2u}, {SOCKET, 3u},
        {SOCKET, 6u}, {SOCKET, 7u}, {CARRIER, 5u}, {CARRIER, 6u},
    };
    CASE("SHUFFLE maps every rank over unequal stores to its image in source and slot order");
    start(ordered);
    put_ranked_images();
    for (uint16_t r = 0u; r < 9u; ++r) {
        od_slideshow_reset();
        shuffle_rank(r, 9u, all[r].store_id, all[r].slot);
    }

    CASE("a part-played round weighs each store by its remaining images");
    od_slideshow_reset();
    shuffle_rank(0u, 9u, MODULE, 1u);
    shuffle_rank(2u, 8u, SOCKET, 2u);
    shuffle_rank(2u, 7u, SOCKET, 3u);
    shuffle_rank(2u, 6u, SOCKET, 6u);
    od_slideshow_retained_t record = {0};
    CHECK(od_slideshow_save_qualified(&record));
    /* Module has one image left, socket two and carrier two; the glass image is not a rank. */
    static const od_store_ref_t remaining[] = {
        {MODULE, 4u}, {SOCKET, 0u}, {SOCKET, 7u}, {CARRIER, 5u}, {CARRIER, 6u},
    };
    for (uint16_t r = 0u; r < 5u; ++r) {
        od_slideshow_reset();
        medium(MODULE)->snapshot.proof += 10u;
        medium(SOCKET)->snapshot.proof += 10u;
        CHECK(od_slideshow_restore_qualified(&record));
        expect_ref(status().glass, SOCKET, 6u);
        shuffle_rank(r, 5u, remaining[r].store_id, remaining[r].slot);
    }

    CASE("a replaced medium loses only its retained round");
    od_slideshow_reset();
    ++medium(SOCKET)->incarnation;
    CHECK(od_slideshow_restore_qualified(&record));
    CHECK(status().glass.proof == 0u);
    shuffle_rank(2u, 8u, SOCKET, 2u);
    --medium(SOCKET)->incarnation;

    CASE("the round rolls over after its last image and never repeats the glass image first");
    od_slideshow_reset();
    for (uint16_t n = 9u; n != 0u; --n) {
        shuffle_rank(n - 1u, n, all[n - 1u].store_id, all[n - 1u].slot);
    }
    expect_ref(status().glass, MODULE, 1u);
    shuffle_rank(0u, 8u, MODULE, 4u);
    shuffle_rank(0u, 8u, MODULE, 1u);
}

static void run_rounds(uint8_t module_slots, uint8_t socket_slots, uint8_t carrier_slots)
{
    static const uint8_t ids[] = {MODULE, SOCKET, CARRIER};
    const uint8_t slots[] = {module_slots, socket_slots, carrier_slots};
    start(ordered);
    uint16_t total = 0u;
    for (uint8_t i = 0u; i < 3u; ++i) {
        medium(ids[i])->snapshot.slot_count = slots[i] != 0u ? slots[i] : 8u;
        if (slots[i] == 0u) {
            medium(ids[i])->snapshot.state = OD_STORE_STATE_ABSENT;
            medium(ids[i])->snapshot.proof = 0u;
        }
        for (uint8_t slot = 0u; slot < slots[i]; ++slot) {
            put(ids[i], slot, (uint32_t)ids[i] << 8 | slot);
        }
        total += slots[i];
    }
    od_store_ref_t last = {0};
    for (unsigned round = 0u; round < 2u; ++round) {
        uint8_t seen[3][OD_SHUFFLE_BYTES(OD_FLASH_SLOT_COUNT_MAX)] = {{0}};
        for (uint16_t n = 0u; n < total; ++n) {
            const od_store_ref_t ref = shuffle();
            const uint8_t i = ref.store_id == MODULE ? 0u : ref.store_id == SOCKET ? 1u : 2u;
            CHECK(ref.slot < slots[i]);
            CHECK((seen[i][ref.slot >> 3] & (1u << (ref.slot & 7u))) == 0u);
            seen[i][ref.slot >> 3] |= (uint8_t)(1u << (ref.slot & 7u));
            CHECK(n != 0u || round == 0u || ref.store_id != last.store_id || ref.slot != last.slot);
            last = ref;
        }
    }
    CHECK(s_randoms == 2u * total);
}

static void test_shuffle_capacity(void)
{
    CASE("each SHUFFLE round plays all 367 images once across a module and a carrier");
    run_rounds(127u, 0u, 240u);
    CASE("each SHUFFLE round plays all 480 images once across two 240-slot stores");
    run_rounds(240u, 0u, 240u);
    CASE("each SHUFFLE round plays all 720 images once across three 240-slot stores");
    run_rounds(240u, 240u, 240u);
}

static void test_shuffle_skips(void)
{
    CASE("a candidate-specific refusal redraws over the reduced set");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(SOCKET, 0u, 2u);
    put(CARRIER, 5u, 3u);
    medium(CARRIER)->images[5].check_error = OD_ERR_STORE_CONFLICT;
    script_rank(2u, 3u);
    script_rank(1u, 2u);
    const od_store_ref_t ref = shuffle();
    CHECK(ref.store_id == SOCKET && ref.slot == 0u && s_randoms == 2u);
    CHECK(medium(CARRIER)->opens == 2u);

    CASE("a skip discards the tentative pick, and only the accepted rollover is committed");
    medium(CARRIER)->images[5].check_error = 0u;
    od_slideshow_reset();
    shuffle_rank(0u, 3u, MODULE, 1u);
    shuffle_rank(0u, 2u, SOCKET, 0u);
    medium(CARRIER)->images[5].check_error = OD_ERR_STORE_UNAVAILABLE;
    script_rank(0u, 1u);
    script_rank(0u, 1u);
    CHECK(shuffle().store_id == MODULE && s_randoms == 6u);
    medium(CARRIER)->images[5].check_error = 0u;
    shuffle_rank(0u, 2u, SOCKET, 0u);

    CASE("a stopping refusal leaves cursor, history, glass and round unchanged");
    od_slideshow_reset();
    shuffle_rank(0u, 3u, MODULE, 1u);
    shuffle_rank(0u, 2u, SOCKET, 0u);
    medium(CARRIER)->images[5].check_error = OD_ERR_STORE_BUSY;
    script_rank(0u, 1u);
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending() && s_open == NULL);
    CHECK(s_randoms == 10u);
    expect_ref(status().cursor, SOCKET, 0u);
    expect_ref(status().glass, SOCKET, 0u);
    medium(CARRIER)->images[5].check_error = 0u;
    shuffle_rank(0u, 1u, CARRIER, 5u);
    step(PREV, SOCKET, 0u);
    step(PREV, MODULE, 1u);

    CASE("refusing every candidate examines each once and queues nothing");
    od_slideshow_reset();
    shuffle_rank(0u, 3u, MODULE, 1u);
    medium(SOCKET)->images[0].check_error = OD_ERR_STORE_CONFLICT;
    medium(CARRIER)->images[5].check_error = OD_ERR_STORE_CONFLICT;
    const unsigned randoms = s_randoms;
    const unsigned opens = medium(SOCKET)->opens + medium(CARRIER)->opens;
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending() && s_open == NULL);
    CHECK(s_randoms == randoms + 2u && medium(SOCKET)->opens + medium(CARRIER)->opens == opens + 4u);
    expect_ref(status().cursor, MODULE, 1u);
    expect_ref(status().glass, MODULE, 1u);

    CASE("a lone image already on glass, or no image at all, queues nothing");
    medium(SOCKET)->images[0].passes = 0u;
    medium(CARRIER)->images[5].passes = 0u;
    const unsigned draws = s_draws;
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending());
    medium(MODULE)->images[1].passes = 0u;
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending());
    CHECK(s_randoms == randoms + 2u && s_draws == draws);
    expect_ref(status().cursor, MODULE, 1u);
}

/* From now on the store cannot be opened, or without an error none of its images can be read. */
static void fail(uint8_t id, uint8_t open_error)
{
    medium_t *m = medium(id);
    m->open_error = open_error;
    for (uint16_t slot = 0u; slot < m->snapshot.slot_count; ++slot) {
        m->images[slot].unreadable = open_error == 0u;
    }
    m->opens = s_failed_reads = 0u;
}

static void test_unreadable(void)
{
    CASE("NEXT and PREV pass over an image that cannot be read, and return to it once it can");
    start(ordered);
    for (uint8_t slot = 0u; slot < 4u; ++slot) {
        put(MODULE, slot, slot);
        step(NEXT, MODULE, slot);
    }
    medium(MODULE)->images[1].unreadable = true;
    medium(MODULE)->images[2].unreadable = true;
    step(PREV, MODULE, 0u);
    step(NEXT, MODULE, 3u);
    medium(MODULE)->images[1].unreadable = false;
    step(NEXT, MODULE, 0u);
    step(NEXT, MODULE, 1u);

    CASE("SHUFFLE plays every image of the source but the one that cannot be read");
    start(ordered);
    for (uint8_t slot = 0u; slot < 4u; ++slot) {
        put(MODULE, slot, slot);
    }
    medium(MODULE)->images[1].unreadable = true;
    shuffle_rank(0u, 3u, MODULE, 0u);
    shuffle_rank(0u, 2u, MODULE, 2u);
    shuffle_rank(0u, 1u, MODULE, 3u);
    shuffle_rank(0u, 2u, MODULE, 0u);

    CASE("a source without one readable slot is given up after a few reads and the peer plays");
    start(ordered);
    medium(MODULE)->snapshot.slot_count = 240u;
    for (unsigned slot = 0u; slot < 240u; ++slot) {
        medium(MODULE)->images[slot].unreadable = true;
    }
    put(CARRIER, 0u, 1u);
    put(CARRIER, 1u, 2u);
    put(CARRIER, 2u, 3u);
    medium(SOCKET)->snapshot.state = OD_STORE_STATE_ABSENT;
    s_reads = 0u;
    step(NEXT, CARRIER, 0u);
    CHECK(s_reads < 10u);
    s_reads = 0u;
    shuffle_rank(1u, 2u, CARRIER, 2u);
    CHECK(s_reads < 20u);

    CASE("with nothing readable a step ends after a few reads and keeps what was accepted");
    for (uint8_t slot = 0u; slot < 8u; ++slot) {
        medium(CARRIER)->images[slot].unreadable = true;
    }
    for (unsigned i = 0u; i < 2u; ++i) {
        s_reads = 0u;
        CHECK(!od_slideshow_step(NEXT) && !od_slideshow_step(SHUFFLE) && !od_slideshow_step(PREV));
        CHECK(!od_store_display_pending() && s_open == NULL && s_reads < 40u);
        expect_ref(status().cursor, CARRIER, 2u);
    }

    CASE("a source that fails between the scan and the pick is given up too, and the peer plays");
    static const uint8_t failures[] = {0u, OD_ERR_STORE_IO, OD_ERR_STORE_STALE};
    for (size_t i = 0u; i < sizeof failures; ++i) {
        start(ordered);
        medium(MODULE)->snapshot.slot_count = 240u;
        for (unsigned slot = 0u; slot < 240u; ++slot) {
            put(MODULE, (uint8_t)slot, slot);
        }
        put(CARRIER, 0u, 1u);
        medium(MODULE)->open_error = failures[i];
        medium(MODULE)->good_opens = 1u;
        s_failed_reads = 0u;
        const unsigned picks = failures[i] == 0u ? 4u : 1u;
        for (unsigned pick = 0u; pick < picks; ++pick) {
            script_rank(0u, (uint16_t)(241u - pick));
        }
        const od_store_ref_t ref = shuffle();
        CHECK(ref.store_id == CARRIER && ref.slot == 0u);
        CHECK(medium(MODULE)->opens == 1u + picks && s_randoms == picks + 1u);
        CHECK(s_failed_reads == (failures[i] == 0u ? picks : 0u));
    }

    CASE("past the end, NEXT tries a source once more that has used up its limit, and no failed one");
    for (unsigned i = 0u; i < 3u; ++i) {
        start(ordered);
        medium(SOCKET)->snapshot.state = OD_STORE_STATE_ABSENT;
        medium(CARRIER)->snapshot.state = OD_STORE_STATE_ABSENT;
        medium(MODULE)->snapshot.slot_count = 240u;
        put(MODULE, 100u, 100u);
        step(NEXT, MODULE, 100u);
        for (unsigned slot = 0u; slot < 240u; ++slot) {
            put(MODULE, (uint8_t)slot, slot);
            medium(MODULE)->images[slot].unreadable = i != 0u || (slot > 100u && slot < 105u);
        }
        medium(MODULE)->open_error = i == 2u ? OD_ERR_STORE_IO : 0u;
        medium(MODULE)->opens = s_failed_reads = 0u;
        if (i == 0u) {
            step(NEXT, MODULE, 0u);
        } else {
            CHECK(!od_slideshow_step(NEXT));
        }
        CHECK(s_failed_reads == (i == 0u ? 4u : i == 1u ? 5u : 0u));
        CHECK(medium(MODULE)->opens == (i == 0u ? 3u : i == 1u ? 2u : 1u));
    }

    CASE("PREV gives a source up that fails, and goes past its images to an older one");
    for (size_t i = 0u; i < sizeof failures; ++i) {
        start(ordered);
        put(MODULE, 0u, 1u);
        step(NEXT, MODULE, 0u);
        for (uint8_t slot = 0u; slot < 6u; ++slot) {
            put(SOCKET, slot, slot);
            step(NEXT, SOCKET, slot);
        }
        put(CARRIER, 0u, 2u);
        step(NEXT, CARRIER, 0u);
        fail(SOCKET, failures[i]);
        step(PREV, MODULE, 0u);
        CHECK(medium(SOCKET)->opens == (failures[i] == 0u ? 4u : 1u));
        CHECK(s_failed_reads == (failures[i] == 0u ? 4u : 0u));
    }

    CASE("PREV counts the unreadable images of each source on its own");
    start(ordered);
    for (uint8_t slot = 0u; slot < 2u; ++slot) {
        put(SOCKET, slot, slot);
        step(NEXT, SOCKET, slot);
    }
    for (uint8_t slot = 0u; slot < 4u; ++slot) {
        put(CARRIER, slot, slot);
        step(NEXT, CARRIER, slot);
        medium(CARRIER)->images[slot].unreadable = true;
    }
    put(MODULE, 0u, 1u);
    step(NEXT, MODULE, 0u);
    medium(SOCKET)->images[1].unreadable = true;
    step(PREV, SOCKET, 0u);

    CASE("PREV does not go back to a failed source to look for a peer of the image on glass");
    for (size_t i = 0u; i < sizeof failures; ++i) {
        start(ordered);
        put(MODULE, 0u, 1u);
        put(CARRIER, 0u, 2u);
        for (uint8_t slot = 0u; slot < 5u; ++slot) {
            put(SOCKET, slot, slot);
        }
        step(NEXT, MODULE, 0u);
        for (uint8_t slot = 0u; slot < 5u; ++slot) {
            CHECK(od_slideshow_step(NEXT));
            od_store_display_drop();
        }
        fail(SOCKET, failures[i]);
        step(PREV, MODULE, 0u);
        CHECK(medium(SOCKET)->opens == (failures[i] == 0u ? 4u : 1u));
        CHECK(s_failed_reads == (failures[i] == 0u ? 4u : 0u));
    }
}

static void test_shuffle_changes(void)
{
    CASE("candidates lost mid-round end the round against the remaining set");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(SOCKET, 0u, 2u);
    put(CARRIER, 5u, 3u);
    put(CARRIER, 6u, 4u);
    shuffle_rank(0u, 4u, MODULE, 1u);
    medium(CARRIER)->images[5].passes = 0u;
    medium(SOCKET)->snapshot.state = OD_STORE_STATE_ABSENT;
    shuffle_rank(0u, 1u, CARRIER, 6u);
    shuffle_rank(0u, 1u, MODULE, 1u);
    medium(SOCKET)->snapshot.state = OD_STORE_STATE_AVAILABLE;
    shuffle_rank(0u, 2u, SOCKET, 0u);

    CASE("a rewritten slot rejoins the current round");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(CARRIER, 5u, 3u);
    put(CARRIER, 6u, 4u);
    shuffle_rank(1u, 3u, CARRIER, 5u);
    shuffle_rank(0u, 2u, MODULE, 1u);
    od_store_display_invalidate_slot(CARRIER, 0u, 5u);
    shuffle_rank(0u, 2u, CARRIER, 5u);

    CASE("identical CONFIG keeps the round, and a changed list begins a new one");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(CARRIER, 5u, 3u);
    put(CARRIER, 6u, 4u);
    shuffle_rank(1u, 3u, CARRIER, 5u);
    shuffle_rank(0u, 2u, MODULE, 1u);
    set_preference(ordered);
    shuffle_rank(0u, 1u, CARRIER, 6u);
    put(MODULE, 4u, 2u);
    shuffle_rank(0u, 1u, MODULE, 4u);
    shuffle_rank(0u, 3u, MODULE, 1u);
    shuffle_rank(1u, 3u, CARRIER, 5u);
    const od_slideshow_preference_t shorter = {
        .mode = OD_SLIDESHOW_MODE_ORDERED, .count = 2u, .ids = {MODULE, SOCKET},
    };
    set_preference(shorter);
    shuffle_rank(0u, 2u, MODULE, 1u);
}

static void test_shuffle_actions(void)
{
    CASE("HOST SHUFFLE action queues a qualified image; legacy SHUFFLE keeps its own round");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(CARRIER, 5u, 3u);
    const uint8_t action[] = {sizeof s_actions, OD_TRIG_HOST, 5u, 0u, 1u, 1u, SHUFFLE, 0u, 0u, 0u};
    memcpy(s_actions, action, sizeof action);
    s_has_action = true;
    od_action_reload(s_now);
    script_rank(1u, 2u);
    od_action_trigger(OD_TRIG_HOST, 5u);
    (void)od_action_service(++s_now);
    CHECK(od_action_stats()->fire_count == 1u && od_store_display_pending());
    expect_ref(status().cursor, CARRIER, 5u);
    CHECK(od_store_display_service());
    expect_ref(status().glass, CARRIER, 5u);

    set_preference((od_slideshow_preference_t){.mode = OD_SLIDESHOW_MODE_LEGACY});
    put(MODULE, 0u, 0u);
    put(MODULE, 2u, 2u);
    script_rank(1u, 3u);
    CHECK(od_slideshow_step(SHUFFLE) && s_legacy_queued && s_legacy_slot == 1u);
    CHECK(!od_store_display_pending());
}

static void test_press_before_restore(void)
{
    CASE("the button press that ended deep sleep waits for the restore, then steps on from there");
    start(ordered);
    for (uint8_t slot = 0u; slot < 4u; ++slot) {
        put(MODULE, slot, slot);
    }
    shuffle_rank(0u, 4u, MODULE, 0u);
    shuffle_rank(0u, 3u, MODULE, 1u);
    shuffle_rank(0u, 2u, MODULE, 2u);
    od_slideshow_retained_t record = {0};
    CHECK(od_slideshow_save_qualified(&record));

    /* Slot 3 is the next image and also the last one of the shuffle round. */
    static const struct { uint8_t effect, slot; } presses[] = {{NEXT, 3u}, {PREV, 1u}, {SHUFFLE, 3u}};
    for (size_t i = 0u; i < sizeof presses / sizeof presses[0]; ++i) {
        const uint8_t action[] = {sizeof s_actions, OD_TRIG_BUTTON_PRESS, 1u, 0u, 1u, 1u,
                                  presses[i].effect, 0u, 0u, 0u};
        memcpy(s_actions, action, sizeof action);
        s_has_action = true;
        od_action_reload(++s_now);
        od_slideshow_reset();
        ++medium(MODULE)->snapshot.proof;
        od_action_trigger(OD_TRIG_BUTTON_PRESS, 1u);
        CHECK(od_slideshow_restore_qualified(&record));
        expect_ref(status().glass, MODULE, 2u);
        (void)od_action_service(++s_now);
        CHECK(od_store_display_service());
        expect_ref(status().glass, MODULE, presses[i].slot);
    }
}

static void test_shuffle_evidence(void)
{
    CASE("a rejected draw is replaced by a fresh one, and running out refuses the step");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(SOCKET, 0u, 2u);
    put(CARRIER, 5u, 3u);
    script(0u); /* Low product word 0 is below 2^32 mod 3. */
    script_rank(1u, 3u);
    CHECK(shuffle().store_id == SOCKET && s_randoms == 2u);
    put(CARRIER, 6u, 4u);
    for (unsigned i = 0u; i < 4u; ++i) {
        script(0u);
    }
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending() && s_randoms == 6u);
    expect_ref(status().cursor, SOCKET, 0u);
    expect_ref(status().glass, SOCKET, 0u);
    shuffle_rank(0u, 3u, MODULE, 1u);

    CASE("SHUFFLE forgets glass whose slot was freed, and redraws a rewritten lone image");
    start(ordered);
    put(MODULE, 1u, 1u);
    shuffle_rank(0u, 1u, MODULE, 1u);
    put(MODULE, 1u, 2u);
    shuffle_rank(0u, 1u, MODULE, 1u);
    CHECK(status().glass.digest == 2u);
    medium(MODULE)->images[1].passes = 0u;
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending());
    CHECK(status().glass.proof == 0u && s_randoms == 2u);

    CASE("temporary ineligibility keeps glass evidence");
    start(ordered);
    put(CARRIER, 5u, 3u);
    shuffle_rank(0u, 1u, CARRIER, 5u);
    medium(CARRIER)->images[5].availability = 3u;
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending());
    expect_ref(status().glass, CARRIER, 5u);

    CASE("restore unmarks a shown slot that was rewritten");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(MODULE, 4u, 2u);
    put(CARRIER, 5u, 3u);
    shuffle_rank(0u, 3u, MODULE, 1u);
    shuffle_rank(1u, 2u, CARRIER, 5u);
    od_slideshow_retained_t record = {0};
    CHECK(od_slideshow_save_qualified(&record));
    put(MODULE, 1u, 9u);
    od_slideshow_reset();
    CHECK(od_slideshow_restore_qualified(&record));
    expect_ref(status().glass, CARRIER, 5u);
    shuffle_rank(0u, 2u, MODULE, 1u);
    CHECK(status().glass.digest == 9u);

    CASE("a reported rewrite followed by a pick keeps the store's round across restore");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(MODULE, 4u, 2u);
    put(CARRIER, 5u, 3u);
    put(CARRIER, 6u, 4u);
    shuffle_rank(0u, 4u, MODULE, 1u);
    shuffle_rank(0u, 3u, MODULE, 4u);
    od_store_display_invalidate_slot(MODULE, 0u, 1u);
    put(MODULE, 1u, 9u);
    shuffle_rank(1u, 3u, CARRIER, 5u);
    CHECK(od_slideshow_save_qualified(&record));
    od_slideshow_reset();
    CHECK(od_slideshow_restore_qualified(&record));
    shuffle_rank(0u, 2u, MODULE, 1u);
}

static void test_shuffle_marks(void)
{
    CASE("a silent rewrite, then another pick, then save leaves the rewritten image eligible");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(MODULE, 4u, 2u);
    put(CARRIER, 5u, 3u);
    put(CARRIER, 6u, 4u);
    shuffle_rank(0u, 4u, MODULE, 1u);
    put(MODULE, 1u, 9u);
    shuffle_rank(2u, 4u, CARRIER, 5u);
    od_slideshow_retained_t record = {0};
    CHECK(od_slideshow_save_qualified(&record));
    CHECK(record.round[0].store_id == MODULE && record.round[0].shown[1] == 0u);
    od_slideshow_reset();
    CHECK(od_slideshow_restore_qualified(&record));
    shuffle_rank(0u, 3u, MODULE, 1u);
    CHECK(status().glass.digest == 9u);

    CASE("a reported erase, then save, keeps the store's other marks");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(MODULE, 4u, 2u);
    put(CARRIER, 5u, 3u);
    put(CARRIER, 6u, 4u);
    shuffle_rank(0u, 4u, MODULE, 1u);
    shuffle_rank(0u, 3u, MODULE, 4u);
    shuffle_rank(0u, 2u, CARRIER, 5u);
    od_store_display_invalidate_slot(MODULE, 0u, 1u);
    medium(MODULE)->images[1].passes = 0u;
    CHECK(od_slideshow_save_qualified(&record));
    od_slideshow_reset();
    CHECK(od_slideshow_restore_qualified(&record));
    expect_ref(status().glass, CARRIER, 5u);
    /* One remaining image if M4 kept its mark; rank 0 of 2 would be M4 if it had not. */
    shuffle_rank(0u, 2u, CARRIER, 6u);

    CASE("swapping digests between two marked slots unmarks both");
    start(ordered);
    put(MODULE, 1u, 0x01123456u);
    put(MODULE, 4u, 0x04abcdefu);
    put(CARRIER, 5u, 3u);
    shuffle_rank(0u, 3u, MODULE, 1u);
    shuffle_rank(0u, 2u, MODULE, 4u);
    CHECK(od_slideshow_save_qualified(&record));
    medium(MODULE)->images[1].digest = 0x01abcdefu;
    medium(MODULE)->images[4].digest = 0x04123456u;
    od_slideshow_reset();
    CHECK(od_slideshow_restore_qualified(&record));
    CHECK(status().glass.proof == 0u);
    shuffle_rank(0u, 3u, MODULE, 1u);
    shuffle_rank(0u, 2u, MODULE, 4u);

    CASE("a marked slot freed before restore is unmarked, so a new upload plays this round");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(CARRIER, 5u, 3u);
    put(CARRIER, 6u, 4u);
    shuffle_rank(0u, 3u, MODULE, 1u);
    shuffle_rank(0u, 2u, CARRIER, 5u);
    CHECK(od_slideshow_save_qualified(&record));
    medium(MODULE)->images[1].passes = 0u;
    od_slideshow_reset();
    CHECK(od_slideshow_restore_qualified(&record));
    put(MODULE, 1u, 1u);
    shuffle_rank(0u, 2u, MODULE, 1u);

    CASE("unreadable glass metadata clears glass evidence and the step goes on");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(CARRIER, 5u, 3u);
    shuffle_rank(0u, 2u, MODULE, 1u);
    medium(MODULE)->images[1].unreadable = true;
    script_rank(0u, 1u);
    CHECK(od_slideshow_step(SHUFFLE) && od_store_display_pending() && s_open == NULL);
    CHECK(status().glass.proof == 0u);
    expect_ref(status().cursor, CARRIER, 5u);
}

static void test_shuffle_tentative_marks(void)
{
    CASE("an image that cannot be read keeps its mark in the committed round");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(MODULE, 4u, 2u);
    put(CARRIER, 5u, 3u);
    put(CARRIER, 6u, 4u);
    shuffle_rank(0u, 4u, MODULE, 1u);
    shuffle_rank(1u, 3u, CARRIER, 5u);
    medium(MODULE)->images[1].unreadable = true;
    shuffle_rank(1u, 2u, CARRIER, 6u);
    medium(MODULE)->images[1].unreadable = false;
    /* One remaining image while M1 keeps its mark; rank 0 of 2 would be M1 had it lost it. */
    shuffle_rank(0u, 2u, MODULE, 4u);

    CASE("a rewrite found by a refused step leaves the committed mark until a step is accepted");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(MODULE, 4u, 2u);
    put(CARRIER, 5u, 3u);
    shuffle_rank(0u, 3u, MODULE, 1u);
    shuffle_rank(1u, 2u, CARRIER, 5u);
    put(MODULE, 1u, 9u);
    medium(MODULE)->images[4].check_error = OD_ERR_STORE_BUSY;
    script_rank(1u, 2u);
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending());
    od_slideshow_retained_t record = {0};
    CHECK(od_slideshow_save_qualified(&record));
    CHECK(record.round[0].store_id == MODULE && record.round[0].shown[1] != 0u);
    medium(MODULE)->images[4].check_error = 0u;
    shuffle_rank(0u, 2u, MODULE, 1u);
    CHECK(status().glass.digest == 9u);

    CASE("a slot unreadable during restore keeps its mark and the store's other marks");
    start(ordered);
    put(MODULE, 1u, 1u);
    put(MODULE, 4u, 2u);
    put(CARRIER, 5u, 3u);
    put(CARRIER, 6u, 4u);
    shuffle_rank(0u, 4u, MODULE, 1u);
    shuffle_rank(0u, 3u, MODULE, 4u);
    shuffle_rank(0u, 2u, CARRIER, 5u);
    CHECK(od_slideshow_save_qualified(&record));
    od_slideshow_reset();
    medium(MODULE)->images[1].unreadable = true;
    CHECK(od_slideshow_restore_qualified(&record));
    medium(MODULE)->images[1].unreadable = false;
    /* C6 is the only image left; rank 0 of 2 would pick M1 or M4 had either lost its mark. */
    shuffle_rank(0u, 2u, CARRIER, 6u);
}

static void test_shuffle_glass_reads(void)
{
    CASE("a single BAD read of the glass slot clears glass evidence though later reads are valid");
    start(ordered);
    put(MODULE, 1u, 1u);
    shuffle_rank(0u, 1u, MODULE, 1u);
    medium(MODULE)->images[1].reads = 0u;
    medium(MODULE)->images[1].bad_at = 1u;
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending() && s_open == NULL);
    CHECK(status().glass.proof == 0u);
    CHECK(medium(MODULE)->images[1].reads == 1u);
    shuffle_rank(0u, 1u, MODULE, 1u);

    CASE("a named glass slot read with a changed digest while temporarily unavailable clears glass");
    start(ordered);
    put(CARRIER, 5u, 3u);
    medium(CARRIER)->images[5].passes = 2u;
    medium(CARRIER)->images[5].fingerprint = 0x55u;
    shuffle_rank(0u, 1u, CARRIER, 5u);
    medium(CARRIER)->images[5].digest = 4u;
    medium(CARRIER)->images[5].availability = 3u;
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending());
    CHECK(status().glass.proof == 0u);

    CASE("the same named glass slot, unchanged and temporarily unavailable, keeps glass");
    start(ordered);
    put(CARRIER, 5u, 3u);
    medium(CARRIER)->images[5].passes = 2u;
    medium(CARRIER)->images[5].fingerprint = 0x55u;
    shuffle_rank(0u, 1u, CARRIER, 5u);
    medium(CARRIER)->images[5].availability = 3u;
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending());
    expect_ref(status().glass, CARRIER, 5u);

    CASE("an ineligible glass head that still holds the image keeps glass evidence");
    start(ordered);
    put(CARRIER, 5u, 3u);
    medium(CARRIER)->images[5].passes = 2u;
    medium(CARRIER)->images[5].fingerprint = 0x55u;
    shuffle_rank(0u, 1u, CARRIER, 5u);
    medium(CARRIER)->images[5].availability = 8u; /* Read-only: ineligible for a group head. */
    CHECK(!od_slideshow_step(SHUFFLE) && !od_store_display_pending());
    expect_ref(status().glass, CARRIER, 5u);
}

int main(void)
{
    test_walk();
    test_walk_faults();
    test_capacity();
    test_next_glass();
    test_history();
    test_retained();
    test_refusal();
    test_preference();
    test_explicit_and_stale();
    test_admission_error_order();
    test_mode_projection();
    test_legacy_action_in_ordered();
    test_legacy_command_in_ordered();
#if OD_CAP_GROUP_SELECTION
    test_group_projection();
#endif
    test_invalidation();
    test_timer();
    test_action_reload();
    test_host_prev();
    test_shuffle_ranks();
    test_shuffle_capacity();
    test_shuffle_skips();
    test_unreadable();
    test_shuffle_changes();
    test_shuffle_actions();
    test_press_before_restore();
    test_shuffle_evidence();
    test_shuffle_marks();
    test_shuffle_tentative_marks();
    test_shuffle_glass_reads();
    return OD_CHECK_REPORT("ordered slideshow");
}
