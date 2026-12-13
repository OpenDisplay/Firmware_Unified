#include "od_slideshow.h"

#if OD_CAP_SLIDESHOW
#include <string.h>

#include "od_action_app.h"
#include "od_flash_app.h"
#include "od_hal_crypto.h"
#include "od_shuffle.h"
#include "od_spi_raw_app.h"
#include "od_store_display.h"
#include "od_xfer.h"
#include "opendisplay_protocol.h"
#include "opendisplay_structs.h"

#ifndef OD_SLIDESHOW_HISTORY
#define OD_SLIDESHOW_HISTORY 8u
#endif

_Static_assert(OD_SLIDESHOW_HISTORY >= 2u && OD_SLIDESHOW_HISTORY <= 255u,
               "Slideshow history must remember the current and at least one earlier slot");

#ifdef OD_SLIDESHOW_STORAGE
#define OD_SLIDESHOW_RETAINED
typedef uint8_t panel_known_t; /* Retained bytes can have values other than 0 and 1. */
#else
#define OD_SLIDESHOW_STORAGE
typedef bool panel_known_t;
#endif
OD_SLIDESHOW_STORAGE static uint8_t s_shown[OD_SHUFFLE_BYTES(OD_STORE_SLOT_MAX)];
OD_SLIDESHOW_STORAGE static uint8_t s_history[OD_SLIDESHOW_HISTORY - 1u];
OD_SLIDESHOW_STORAGE static uint8_t s_depth;
OD_SLIDESHOW_STORAGE static uint8_t s_cursor = OD_SLIDESHOW_NONE;
OD_SLIDESHOW_STORAGE static panel_known_t s_panel_known;
#if OD_CAP_GROUP_SELECTION
OD_SLIDESHOW_STORAGE static od_slideshow_identity_t s_panel_identity;
#ifdef OD_SLIDESHOW_RETAINED
#define OD_SLIDESHOW_RETAINED_LAYOUT UINT32_C(0x4f445301)
OD_SLIDESHOW_STORAGE static volatile uint32_t s_retained_layout = OD_SLIDESHOW_RETAINED_LAYOUT;
#endif

static bool identity_valid(const od_slideshow_identity_t *identity)
{
    return identity != NULL && (identity->role == OD_SLIDESHOW_ROLE_HEAD ||
           (identity->role == OD_SLIDESHOW_ROLE_ORDINARY && identity->fingerprint == 0u));
}
#else
OD_SLIDESHOW_STORAGE static uint32_t s_panel_digest;
#endif

void od_slideshow_reset(void)
{
    s_cursor = OD_SLIDESHOW_NONE;
    s_depth = 0u;
    s_panel_known = false;
#if OD_CAP_GROUP_SELECTION && defined(OD_SLIDESHOW_RETAINED)
    s_retained_layout = OD_SLIDESHOW_RETAINED_LAYOUT;
#endif
    memset(s_shown, 0, sizeof s_shown);
}

#ifdef OD_SLIDESHOW_RETAINED
static bool retained_valid(void)
{
#if OD_CAP_GROUP_SELECTION
    if (s_retained_layout != OD_SLIDESHOW_RETAINED_LAYOUT ||
        (s_panel_known && !identity_valid(&s_panel_identity))) {
        return false;
    }
#endif
    if (s_depth > sizeof s_history || s_panel_known > 1u ||
        (s_cursor != OD_SLIDESHOW_NONE && s_cursor >= OD_STORE_SLOT_MAX)) {
        return false;
    }
    if (s_cursor == OD_SLIDESHOW_NONE) {
        if (s_depth != 0u || s_panel_known != 0u) return false;
        for (size_t i = 0u; i < sizeof s_shown; ++i) {
            if (s_shown[i] != 0u) return false;
        }
    }
    if (OD_STORE_SLOT_MAX % 8u != 0u &&
        s_shown[sizeof s_shown - 1u] >> (OD_STORE_SLOT_MAX % 8u) != 0u) {
        return false;
    }
    /* The history tracks transitions. Consecutive slots are always distinct. */
    uint8_t next = s_cursor;
    for (uint8_t i = s_depth; i != 0u; --i) {
        const uint8_t slot = s_history[i - 1u];
        if (slot >= OD_STORE_SLOT_MAX || slot == next) return false;
        next = slot;
    }
    return true;
}

bool od_slideshow_validate_retained(void)
{
    const bool valid = retained_valid();
    if (!valid) od_slideshow_reset();
    return valid;
}
#endif

uint8_t od_slideshow_cursor(void)
{
    return s_cursor;
}

uint8_t od_slideshow_panel_slot(void)
{
    return s_panel_known ? s_cursor : OD_SLIDESHOW_NONE;
}

void od_slideshow_restore(uint8_t cursor)
{
    od_slideshow_reset();
    if (cursor < OD_STORE_SLOT_MAX) {
        s_cursor = cursor;
    }
}

void od_slideshow_note_slot(uint8_t slot)
{
    if (s_cursor == slot) {
        return;
    }
    if (s_cursor != OD_SLIDESHOW_NONE) {
        if (s_depth == sizeof s_history) {
            memmove(s_history, s_history + 1u, sizeof s_history - 1u);
            --s_depth;
        }
        s_history[s_depth++] = s_cursor;
    }
    s_cursor = slot;
    s_panel_known = false;
}

#if OD_CAP_GROUP_SELECTION
void od_slideshow_note_identity(uint8_t slot, const od_slideshow_identity_t *identity)
{
#if OD_CAP_STORE_DISPLAY
    od_store_display_forget_glass();
#endif
    s_panel_known = slot < OD_STORE_SLOT_MAX && slot == s_cursor && identity_valid(identity);
    if (s_panel_known) {
        s_panel_identity = *identity;
    }
}

void od_slideshow_observe_identity(uint8_t slot, const od_slideshow_identity_t *identity)
{
    if (s_panel_known && slot == s_cursor &&
        (!identity_valid(identity) || identity->role != s_panel_identity.role ||
         identity->digest != s_panel_identity.digest ||
         identity->fingerprint != s_panel_identity.fingerprint)) {
        s_panel_known = false;
    }
}

void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest)
{
    const od_slideshow_identity_t identity = {.role = OD_SLIDESHOW_ROLE_ORDINARY, .digest = digest};
    od_slideshow_note_identity(slot, from_slot ? &identity : NULL);
}

void od_slideshow_observe_slot(uint8_t slot, const od_store_slot_t *metadata)
{
    if (metadata == NULL || metadata->state != OD_SLOT_VALID) {
        od_slideshow_observe_identity(slot, NULL);
    } else {
        const od_slideshow_identity_t identity = {
            .role = OD_SLIDESHOW_ROLE_ORDINARY, .digest = metadata->digest,
        };
        od_slideshow_observe_identity(slot, &identity);
    }
}
#else
void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest)
{
#if OD_CAP_STORE_DISPLAY
    od_store_display_forget_glass();
#endif
    s_panel_known = from_slot && slot < OD_STORE_SLOT_MAX && slot == s_cursor;
    if (s_panel_known) {
        s_panel_digest = digest;
    }
}

void od_slideshow_observe_slot(uint8_t slot, const od_store_slot_t *metadata)
{
    if (s_panel_known && slot == s_cursor &&
        (metadata == NULL || metadata->state != OD_SLOT_VALID ||
         metadata->digest != s_panel_digest)) {
        s_panel_known = false;
    }
}
#endif

void od_slideshow_slot_changed(uint8_t slot)
{
    if (slot == s_cursor) {
        s_panel_known = false;
    }
}

void od_slideshow_media_changed(void)
{
    s_panel_known = false;
}

#if !OD_CAP_GROUP_SELECTION
static bool playable(uint8_t slot)
{
    od_store_slot_t metadata;
    return od_store_slot(slot, &metadata) && metadata.state == OD_SLOT_VALID;
}
#endif

static bool step_prev(void)
{
    for (uint8_t depth = s_depth; depth != 0u;) {
        const uint8_t slot = s_history[--depth];
#if OD_CAP_GROUP_SELECTION
        if (slot == s_cursor) {
            continue;
        }
        const od_slideshow_result_t result = od_slideshow_app_queue(slot);
        if (result == OD_SLIDESHOW_SKIP) {
            continue;
        }
        if (result != OD_SLIDESHOW_QUEUED) {
            return false;
        }
#else
        if (slot == s_cursor || !playable(slot)) {
            continue;
        }
        if (!od_display_from_slot_arm(slot)) {
            return false;
        }
#endif
        s_depth = depth;
        s_cursor = slot;
        s_panel_known = false;
        return true;
    }
    return false;
}

static uint16_t pick_next(const uint8_t *mask, uint8_t count, uint16_t panel)
{
    unsigned first = s_cursor < count ? s_cursor + 1u : 0u;
    if (first == count) {
        first = 0u;
    }
    for (unsigned n = 0u; n < count; ++n) {
        const unsigned slot = first + n < count ? first + n : first + n - count;
        if (slot != panel && (mask[slot >> 3] & (1u << (slot & 7u))) != 0u) {
            return (uint16_t)slot;
        }
    }
    return OD_SHUFFLE_NONE;
}

bool od_slideshow_step(uint8_t effect)
{
#if OD_CAP_GROUP_SELECTION
    uint8_t mask[sizeof s_shown] = {0};
#else
    uint8_t mask[sizeof s_shown];
#endif
    uint8_t scratch[sizeof s_shown];
    const bool shuffle = effect == OD_ACTION_EFF_DISPLAY_SHUFFLE;
    uint32_t random = 0u;
    bool queued = false;

    if (od_xfer_active() || od_store_storing() || od_action_app_display_busy()) {
        return false;
    }
#if OD_CAP_SPI_RAW
    if (opendisplay_display_spi_raw_is_open()) {
        return false;
    }
#endif
#if OD_STORE_REPORT_BACKEND
    od_flash_store_wake();
#endif
    if (!od_store_status()->mounted) {
        od_slideshow_media_changed();
#if OD_STORE_REPORT_BACKEND
        od_flash_store_sleep();
#endif
        return false;
    }
#if !OD_STORE_REPORT_BACKEND
    od_flash_store_wake();
#endif
    if (effect == OD_ACTION_EFF_DISPLAY_PREV) {
        queued = step_prev();
        goto cleanup;
    }
#if OD_CAP_GROUP_SELECTION
    uint8_t count = 0u;
    if (!od_slideshow_app_scan(od_mut_span_make(mask, sizeof mask), &count) ||
        count > OD_STORE_SLOT_MAX) {
        goto cleanup;
    }
    if (s_cursor >= count) {
        s_panel_known = false;
    }
    for (uint8_t attempted = 0u; attempted < count; ++attempted) {
#else
    const uint8_t count = od_store_playable(od_mut_span_make(mask, sizeof mask));
    if (shuffle && count != 0u &&
        od_hal_crypto_random((uint8_t *)&random, sizeof random) != OD_HAL_CRYPTO_OK) {
        goto cleanup;
    }
    for (;;) {
#endif
        const uint16_t panel = s_panel_known ? s_cursor : OD_SHUFFLE_NONE;
        uint16_t pick;
        if (shuffle) {
#if OD_CAP_GROUP_SELECTION
            if (pick_next(mask, count, panel) == OD_SHUFFLE_NONE ||
                od_hal_crypto_random((uint8_t *)&random, sizeof random) != OD_HAL_CRYPTO_OK) {
                break;
            }
#endif
            memcpy(scratch, s_shown, sizeof scratch);
            od_shuffle_t round = { scratch, count };
            bool rollover;
            pick = od_shuffle_next(&round, mask, panel, random, &rollover);
            if (rollover) {
                /* A new round also forgets slots outside the mounted store. */
                memset(scratch + OD_SHUFFLE_BYTES(count), 0,
                       sizeof scratch - OD_SHUFFLE_BYTES(count));
            }
        } else {
            pick = pick_next(mask, count, panel);
        }
        if (pick == OD_SHUFFLE_NONE || pick == panel) {
            break;
        }
#if OD_CAP_GROUP_SELECTION
        const od_slideshow_result_t result = od_slideshow_app_queue((uint8_t)pick);
        if (result == OD_SLIDESHOW_SKIP) {
            mask[pick >> 3] &= (uint8_t)~(1u << (pick & 7u));
            continue;
        }
        queued = result == OD_SLIDESHOW_QUEUED;
#else
        if (!playable((uint8_t)pick)) {
            mask[pick >> 3] &= (uint8_t)~(1u << (pick & 7u));
            continue;
        }
        queued = od_display_from_slot_arm((uint8_t)pick);
#endif
        if (queued) {
            od_slideshow_note_slot((uint8_t)pick);
            if (shuffle) {
                memcpy(s_shown, scratch, sizeof s_shown);
            }
        }
        break;
    }

cleanup:
    od_flash_store_sleep();
    return queued;
}
#endif
