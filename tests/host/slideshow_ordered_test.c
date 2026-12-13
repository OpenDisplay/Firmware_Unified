#include "od_check.h"

#include "od_action.h"
#include "od_action_app.h"
#include "od_cfg_index.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_flash_app.h"
#include "od_hal_crypto.h"
#include "od_reply.h"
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
} image_t;

typedef struct {
    od_store_inventory_snapshot_t snapshot;
    uint64_t incarnation;
    image_t images[OD_FLASH_SLOT_COUNT_MAX];
    unsigned opens;
    uint8_t check_error;
    uint8_t open_error;
} medium_t;

static od_store_registry_t s_registry;
static od_slideshow_preference_t s_preference;
static medium_t s_media[sizeof s_bindings / sizeof s_bindings[0]];
static medium_t *s_open;
static const medium_t *s_prepared;
static unsigned s_draws, s_probes;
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
    if (m->open_error != 0u) {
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
    return &s_open->images[index];
}

bool od_store_inventory_app_slot(uint8_t index, od_store_slot_t *out)
{
    const image_t *image = visit(index);
    *out = (od_store_slot_t){.state = image->passes != 0u ? OD_SLOT_VALID : OD_SLOT_FREE,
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
    memset(out, 0, OD_STORE_INDEX_DETAIL_SIZE);
    out[0] = index;
    out[1] = image->passes != 0u ? OD_SLOT_VALID : OD_SLOT_FREE;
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
    return s_open->check_error;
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

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    (void)buf;
    (void)len;
    CHECK(false);
    return OD_HAL_CRYPTO_ERROR;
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
    CASE("a transient fault during NEXT stops the step and preserves the accepted navigation");
    start(ordered);
    put(MODULE, 0u, 1u);
    put(CARRIER, 0u, 2u);
    step(NEXT, MODULE, 0u);
    medium(SOCKET)->open_error = OD_ERR_STORE_IO;
    CHECK(!od_slideshow_step(NEXT) && !od_store_display_pending());
    CHECK(medium(SOCKET)->opens == 1u && medium(CARRIER)->opens == 0u);
    expect_ref(status().cursor, MODULE, 0u);
    expect_ref(status().glass, MODULE, 0u);
    medium(SOCKET)->open_error = 0u;
    step(NEXT, CARRIER, 0u);

    CASE("a stale cached source stops the step, and a later NEXT reaches the peer");
    start(ordered);
    put(MODULE, 0u, 1u);
    put(CARRIER, 0u, 2u);
    step(NEXT, MODULE, 0u);
    medium(SOCKET)->open_error = OD_ERR_STORE_STALE;
    CHECK(!od_slideshow_step(NEXT) && !od_store_display_pending());
    CHECK(medium(SOCKET)->opens == 1u && medium(CARRIER)->opens == 0u);
    expect_ref(status().cursor, MODULE, 0u);
    expect_ref(status().glass, MODULE, 0u);
    step(NEXT, CARRIER, 0u);
    CHECK(medium(SOCKET)->opens == 1u);
    ++medium(SOCKET)->snapshot.proof;
    medium(SOCKET)->open_error = 0u;
    put(SOCKET, 0u, 3u);
    step(NEXT, MODULE, 0u);
    step(NEXT, SOCKET, 0u);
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
    snapshot->state = OD_STORE_STATE_QUARANTINED;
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

int main(void)
{
    test_walk();
    test_walk_faults();
    test_capacity();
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
    return OD_CHECK_REPORT("ordered slideshow");
}
