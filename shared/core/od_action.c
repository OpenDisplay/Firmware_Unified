/* od_action.c -- see od_action.h. */
#include "od_action.h"

#include <limits.h>
#include <string.h>

#include "od_action_app.h"
#include "od_caps.h"
#include "od_cfg_index.h"
#include "od_log.h"
#include "od_slideshow.h"

static od_action_stats_t s_stats;

enum {
    TIMER_ARMED,
    TIMER_HELD,
    TIMER_DRAW,
};

#define TIMER_MINUTE_MS 60000u

/* The entry currently running. Offsets into the packet body, not a copy: the table
 * stays in flash and is read a step at a time. */
static struct {
    uint32_t next_ms;
    uint32_t timer_start_ms;
    uint16_t entry_off;     /* body offset of the entry header */
    uint16_t timer_minutes;
    uint8_t  step;
    uint8_t  step_count;
    uint8_t  timer_state;
    bool     running : 1;
    bool     has_temp_entries : 1;
    bool     timer_slide_seen : 1;
    bool     timer_slide_next : 1;
} s_run;

/* Set by od_action_trigger, consumed by the service tick. Kept as a pending
 * request rather than started immediately because a trigger can arrive from a
 * GPIO edge, and starting an effect there would run panel or LED work inside an
 * interrupt-adjacent path. */
typedef struct {
    uint8_t trigger;       /* OD_TRIG_NONE means the slot is empty */
    uint16_t arg;
} action_event_t;

static action_event_t s_held;
static bool s_claim_mode;
#if OD_CAP_WAKE_ACTION
/* A slot request can outlive the sequence that queued it. */
static bool s_wake_slot;
#endif

static void timer_restart(uint32_t now_ms)
{
    s_run.timer_state = TIMER_ARMED;
    s_run.timer_start_ms = now_ms;
}

void od_action_slot_done(uint32_t now_ms)
{
#if OD_CAP_WAKE_ACTION
    s_wake_slot = false;
#endif
    if (s_run.timer_state == TIMER_DRAW) {
        timer_restart(now_ms);
    }
}

/* All work invalidated here shares the publishing lock. The runner and the
 * display queue are otherwise owned by the main loop. */
static void invalidate(bool reset_slideshow)
{
    s_held.trigger = OD_TRIG_NONE;
    s_run.running = false;
#if OD_CAP_WAKE_ACTION
    s_wake_slot = false;
#endif
    od_action_app_invalidate(reset_slideshow);
}

#if OD_CAP_WAKE_ACTION
bool od_action_cancel_wake(void)
{
    const uint32_t key = od_action_app_lock();
    if (s_held.trigger == OD_ACTION_TRIG_WAKE) {
        s_held.trigger = OD_TRIG_NONE;
    }
    if (s_run.running && s_stats.last_trigger == OD_ACTION_TRIG_WAKE) {
        s_run.running = false;
    }
    const bool canceled_slot = s_wake_slot;
    if (canceled_slot) {
        s_wake_slot = false;
        od_action_app_invalidate(false);
    }
    od_action_app_unlock(key);
    return canceled_slot;
}
#endif

void od_action_set_claim_mode(bool active, uint32_t now_ms)
{
    const uint32_t key = od_action_app_lock();
    if (active && !s_claim_mode) {
        invalidate(false);
        if (s_run.timer_state != TIMER_ARMED) {
            timer_restart(now_ms);
        }
    }
    s_claim_mode = active;
    od_action_app_unlock(key);
}

static bool event_held(void)
{
    const uint32_t key = od_action_app_lock();
    const bool held = s_held.trigger != OD_TRIG_NONE;
    od_action_app_unlock(key);
    return held;
}

bool od_action_busy(void)
{
    return s_run.running || event_held() || od_action_app_display_busy();
}

static action_event_t take_event(void)
{
    const uint32_t key = od_action_app_lock();
    const action_event_t event = s_held;
    s_held.trigger = OD_TRIG_NONE;
    od_action_app_unlock(key);
    return event;
}

/* Use elapsed time because a 65535-minute interval exceeds INT32_MAX. */
static uint32_t timer_period_remaining(uint32_t now_ms)
{
    if (s_run.timer_minutes == 0u || s_run.timer_state != TIMER_ARMED) {
        return OD_ACTION_IDLE;
    }
    const uint32_t period = s_run.timer_minutes * TIMER_MINUTE_MS;
    const uint32_t elapsed = now_ms - s_run.timer_start_ms;
    return elapsed < period ? period - elapsed : 0u;
}

bool od_action_waiting_for_slide(uint32_t now_ms)
{
    return s_run.running && s_run.timer_slide_next && s_run.timer_state == TIMER_ARMED &&
           timer_period_remaining(now_ms) != 0u && !od_action_app_display_busy();
}

/* A running TIMER uses the period for its own steps and must not post another event. */
static uint32_t timer_event_remaining(uint32_t now_ms)
{
    return s_run.running && s_stats.last_trigger == OD_TRIG_TIMER ?
           OD_ACTION_IDLE : timer_period_remaining(now_ms);
}

static void timer_poll(uint32_t now_ms)
{
    if (s_run.timer_state != TIMER_HELD && timer_event_remaining(now_ms) != 0u) {
        return;
    }
    const bool can_start = !s_run.running && !od_action_app_display_busy();
    const uint32_t key = od_action_app_lock();
    if (s_run.timer_state == TIMER_HELD) {
        /* A newer event may have replaced the held expiry. */
        if (s_held.trigger != OD_TRIG_TIMER) {
            timer_restart(now_ms);
        }
    } else if (!can_start || s_held.trigger == OD_TRIG_NONE) {
        /* Let a ready event start first. The overdue TIMER can post on the next pass. */
        s_held = (action_event_t){ .trigger = OD_TRIG_TIMER, .arg = s_run.timer_minutes };
        s_run.timer_state = TIMER_HELD;
    }
    od_action_app_unlock(key);
}

static const od_cfg_entry_t *table(void)
{
    return od_cfg_find(OD_PKT_ACTION_TABLE, 0u);
}

/* The one entry walk every reader shares, so the validator and the runner cannot disagree
 * about which entries exist. Reads the header at `off` into h. Returns entry_len, the step to
 * the next entry, or 0 when the walk ends (no room for a header, or an entry_len that is
 * shorter than a header or runs past the packet: nothing after it can be located). *ok is
 * false for an entry that can be stepped over but must not run: entry_len disagreeing with
 * step_count, or more than OD_ACTION_MAX_STEPS steps. */
static uint8_t entry_at(const od_cfg_entry_t *e, uint16_t off, uint8_t *h, bool *ok)
{
    if ((uint32_t)off + OD_ACTION_ENTRY_HDR > e->len ||
        od_cfg_read(e, off, h, OD_ACTION_ENTRY_HDR) != OD_ACTION_ENTRY_HDR) {
        return 0u;
    }
    if (h[0] < OD_ACTION_ENTRY_HDR || (uint32_t)off + h[0] > e->len) {
        return 0u;
    }
    *ok = h[0] == OD_ACTION_ENTRY_HDR + (uint16_t)h[5] * OD_ACTION_STEP_LEN &&
          h[5] <= OD_ACTION_MAX_STEPS;
    return h[0];
}

static bool effect_known(uint8_t e)
{
    switch (e) {
    case OD_EFF_NONE:
    case OD_EFF_LED:
    case OD_EFF_LED_STOP:
        return true;
    case OD_EFF_DISPLAY_SLOT:
        return OD_CAP_IMGSTORE != 0;   /* no image store, no slot to show */
    case OD_ACTION_EFF_DISPLAY_NEXT:
    case OD_ACTION_EFF_DISPLAY_SHUFFLE:
    case OD_ACTION_EFF_DISPLAY_PREV:
        return OD_CAP_SLIDESHOW != 0;
    case OD_EFF_BUZZER:
        return od_action_app_has_buzzer();
    default:
        return false;
    }
}

static bool temp_trigger(uint8_t t)
{
    return t == OD_TRIG_TEMP_ENTER || t == OD_TRIG_TEMP_EXIT;
}

/* For a structurally valid entry, even a disabled action takes a slot if it has steps. */
static bool uses_temp_slot(const uint8_t *h)
{
    return h[5] != 0u && temp_trigger(h[1]);
}

static bool trigger_known(uint8_t t)
{
    if (temp_trigger(t)) {
        return od_action_app_temperature_c() != INT8_MIN;
    }
    if (t == OD_TRIG_NFC_FIELD) {
        return od_action_app_has_nfc_field();
    }
    /* BUTTON_LONG is defined but no target emits it yet: report it inactive, not active. */
    return t == OD_TRIG_TIMER || (OD_CAP_WAKE_ACTION && t == OD_ACTION_TRIG_WAKE) ||
           (t >= OD_TRIG_BOOT && t <= OD_TRIG_HOST && t != OD_TRIG_BUTTON_LONG);
}

/* Temperature edge state, ONE PAIR OF BITS PER TEMPERATURE ENTRY (by its ordinal among the
 * temperature entries), because each entry carries its own window.
 *
 * `known` starts clear so the first sample sets a baseline instead of firing: a device booting
 * inside its window has not entered it, and one booting outside has not left it. Without that
 * a reboot would fire every temperature action once.
 *
 * HYSTERESIS. An entry is entered at the configured edges (lo <= t <= hi) but left only once t
 * is more than OD_ACTION_TEMP_HYST_C outside them. The die reading dithers by about +/-2 C, so
 * a bare comparison turns one slow crossing into a burst of alternating ENTER/EXIT edges, each
 * of which can be a panel refresh. The band sits on the exit side so ENTER still fires exactly
 * at the edge the host configured. Entries past OD_ACTION_TEMP_MAX never fire. */
#define TEMP_POLL_MS          2000u
#define OD_ACTION_TEMP_HYST_C 3
#define OD_ACTION_TEMP_MAX    16u
static struct {
    uint16_t known;
    uint16_t inside;
    uint32_t last_poll_ms;
} s_temp;

/* Inside after sample `t`, given the previous state. */
static bool temp_inside(int8_t t, uint16_t arg, bool was_inside)
{
    const int lo = (int8_t)(arg & 0xFFu);
    const int hi = (int8_t)((arg >> 8) & 0xFFu);
    const int band = was_inside ? OD_ACTION_TEMP_HYST_C : 0;
    return (int)t >= lo - band && (int)t <= hi + band;
}

/* Poll every temperature entry and fire the ones whose window this sample just crossed. */
static void temp_poll(uint32_t now_ms)
{
    if (now_ms - s_temp.last_poll_ms < TEMP_POLL_MS) {
        return;
    }
    s_temp.last_poll_ms = now_ms;

    const int8_t t = od_action_app_temperature_c();
    if (t == INT8_MIN) {
        return;
    }
    s_stats.last_temp_c = t;

    const od_cfg_entry_t *e = table();
    if (e == NULL) {
        return;
    }
    uint16_t off = 0u;
    uint8_t n = 0u;
    uint8_t len;
    uint8_t h[OD_ACTION_ENTRY_HDR];
    bool ok = false;
    while (n < OD_ACTION_TEMP_MAX && (len = entry_at(e, off, h, &ok)) != 0u) {
        const uint8_t trig = h[1];
        if (ok && uses_temp_slot(h)) {
            const uint16_t bit = (uint16_t)(1u << n);
            const uint16_t arg = (uint16_t)(h[2] | ((uint16_t)h[3] << 8));
            const bool was_in = (s_temp.inside & bit) != 0u;
            const bool now_in = temp_inside(t, arg, was_in);

            if ((s_temp.known & bit) != 0u && now_in != was_in && (h[4] & 0x01u) != 0u
                && now_in == (trig == OD_TRIG_TEMP_ENTER)) {
                od_action_trigger(trig, arg);
            }
            s_temp.known |= bit;
            s_temp.inside = now_in ? (uint16_t)(s_temp.inside | bit)
                                   : (uint16_t)(s_temp.inside & (uint16_t)~bit);
            n++;
        }
        off = (uint16_t)(off + len);
    }
}

/* Walk the table once, counting. Also the validator: a fault found here drops one
 * entry, never the table, so one bad entry cannot silence the rest -- unless its entry_len
 * cannot be trusted to find the next one (entry_at), which ends the walk. */
static void reload(bool reset_slideshow, uint32_t now_ms)
{
    const uint32_t key = od_action_app_lock();
#if OD_STORE_ORDERED_NAV
    reset_slideshow = reset_slideshow && od_slideshow_legacy_mode();
#endif
    invalidate(reset_slideshow);
    timer_restart(now_ms);
    s_run.timer_minutes = 0u;
    od_action_app_unlock(key);

    const od_cfg_entry_t *e = table();
    memset(&s_stats, 0, sizeof s_stats);
    s_temp.known = 0u;
    s_temp.inside = 0u;
    s_temp.last_poll_ms = now_ms - TEMP_POLL_MS;
    s_run.has_temp_entries = false;

    if (e == NULL) {
        return;
    }
    /* Only the first 0xB2 is run (od_cfg_find nth 0). More than one is almost always a host
     * that appended a table instead of replacing it, so count them where ACTION_INFO can
     * report it rather than shadowing the rest silently. */
    while (s_stats.tables < 0xFFu && od_cfg_find(OD_PKT_ACTION_TABLE, s_stats.tables) != NULL) {
        s_stats.tables++;
    }
    uint16_t off = 0u;
    uint16_t temp_entries = 0u;
    bool timer_selected = false;
    for (;;) {
        uint8_t h[OD_ACTION_ENTRY_HDR] = { 0 };
        bool ok = false;
        const uint8_t len = entry_at(e, off, h, &ok);
        const uint8_t trig = h[1];
        const uint8_t steps = h[5];

        if (len == 0u || !ok) {
            if (len != 0u || (uint32_t)off + OD_ACTION_ENTRY_HDR <= e->len) {
                od_log_warn("action: malformed entry at +%u (len %u, steps %u)",
                            (unsigned)off, (unsigned)h[0], (unsigned)steps);
                s_stats.rejected++;
            }
            if (len == 0u) {
                break;
            }
            off = (uint16_t)(off + len);
            continue;
        }
        s_stats.entries++;
        bool within_temp_limit = true;
        if (uses_temp_slot(h)) {
            within_temp_limit = temp_entries < OD_ACTION_TEMP_MAX;
            temp_entries++;
            s_run.has_temp_entries |= (h[4] & 0x01u) != 0u;
        }
        /* A selected zero period disables TIMER even if a later entry has a period. */
        if (!timer_selected && trig == OD_TRIG_TIMER && steps != 0u && (h[4] & 0x01u) != 0u) {
            s_run.timer_minutes = (uint16_t)(h[2] | ((uint16_t)h[3] << 8));
            timer_selected = true;
        }

        bool runnable = within_temp_limit && trigger_known(trig);
        for (uint8_t i = 0; i < steps && runnable; i++) {
            uint8_t st[OD_ACTION_STEP_LEN];
            if (od_cfg_read(e, (uint16_t)(off + OD_ACTION_ENTRY_HDR +
                                          (uint16_t)i * OD_ACTION_STEP_LEN),
                            st, sizeof st) != sizeof st) {
                runnable = false;
                break;
            }
            if (!effect_known(st[0])) {
                runnable = false;
            }
        }
        if (runnable) {
            s_stats.active++;
        } else {
            /* Kept, not dropped. A firmware update that learns this effect should
             * start running it without the host rewriting the config. */
            s_stats.inactive++;
        }
        off = (uint16_t)(off + len);
    }

    od_log_info("action: %u entries, %u active, %u inactive, %u rejected",
                (unsigned)s_stats.entries, (unsigned)s_stats.active,
                (unsigned)s_stats.inactive, (unsigned)s_stats.rejected);
}

void od_action_reload(uint32_t now_ms) { reload(true, now_ms); }
void od_action_reload_retained(uint32_t now_ms) { reload(false, now_ms); }

const od_action_stats_t *od_action_stats(void) { return &s_stats; }

void od_action_trigger(uint8_t trigger, uint16_t arg)
{
    if (trigger == OD_TRIG_NONE || trigger == OD_TRIG_TIMER) {
        return;
    }
    const uint32_t key = od_action_app_lock();
    if (!s_claim_mode) {
        s_held = (action_event_t){ .trigger = trigger, .arg = arg };
    }
    od_action_app_unlock(key);
}

/* Find the first enabled entry matching a trigger. Returns its body offset, or
 * -1. Re-read every time rather than cached: the enable bit is live, so a config
 * write takes effect on the next trigger without a reload race. */
static int32_t find_entry(uint8_t trigger, uint16_t arg, uint8_t *steps_out)
{
    const od_cfg_entry_t *e = table();
    if (e == NULL) {
        return -1;
    }
    uint16_t off = 0u;
    uint8_t len;
    uint8_t h[OD_ACTION_ENTRY_HDR];
    bool ok = false;
    while ((len = entry_at(e, off, h, &ok)) != 0u) {
        const uint16_t targ = (uint16_t)(h[2] | ((uint16_t)h[3] << 8));
        const bool enabled = (h[4] & 0x01u) != 0u;

        /* arg 0 on the entry means "any". A BUTTON_PRESS arg is a pin MASK, so it matches
         * any button in it; every other trigger matches its arg exactly. */
        const bool arg_ok = targ == arg || (trigger != OD_TRIG_TIMER && targ == 0u)
                            || (trigger == OD_TRIG_BUTTON_PRESS && (targ & arg) != 0u);
        if (ok && h[5] != 0u && enabled && h[1] == trigger && arg_ok) {
            *steps_out = h[5];
            return (int32_t)off;
        }
        off = (uint16_t)(off + len);
    }
    return -1;
}

static bool is_display_effect(uint8_t effect)
{
    return (OD_CAP_IMGSTORE && effect == OD_EFF_DISPLAY_SLOT) ||
           (OD_CAP_SLIDESHOW && (effect == OD_ACTION_EFF_DISPLAY_NEXT ||
                                effect == OD_ACTION_EFF_DISPLAY_SHUFFLE ||
                                effect == OD_ACTION_EFF_DISPLAY_PREV));
}

static uint16_t step_offset(void)
{
    return (uint16_t)(s_run.entry_off + OD_ACTION_ENTRY_HDR +
                      (uint16_t)s_run.step * OD_ACTION_STEP_LEN);
}

static bool prepare_next_step(const od_cfg_entry_t *e)
{
    if (!s_run.timer_slide_seen) {
        return true;
    }
    /* Read the effect once so both wake calculations can use it without reading flash. */
    uint8_t effect;
    if (od_cfg_read(e, step_offset(), &effect, sizeof effect) != sizeof effect) {
        return false;
    }
    s_run.timer_slide_next = is_display_effect(effect);
    return true;
}

static void run_step(const od_cfg_entry_t *e, uint32_t now_ms)
{
    uint8_t st[OD_ACTION_STEP_LEN];

    if (od_cfg_read(e, step_offset(), st, sizeof st) != sizeof st) {
        s_run.running = false;
        return;
    }
    const uint8_t effect = effect_known(st[0]) ? st[0] : OD_EFF_NONE;
    bool queued = false;
    OD_SLIDE_IF(is_display_effect(effect), begin(effect));
    switch (effect) {
    case OD_EFF_LED:          od_action_app_led(st[1], st[2]); break;
    case OD_EFF_LED_STOP:     od_action_app_led_stop();        break;
    case OD_EFF_DISPLAY_SLOT:
        queued = od_action_app_display_slot(st[1]);
#if OD_CAP_SLIDESHOW
        if (queued) {
            od_slideshow_note_slot(st[1]);
        }
#endif
        break;
#if OD_CAP_SLIDESHOW
    case OD_ACTION_EFF_DISPLAY_NEXT:
    case OD_ACTION_EFF_DISPLAY_SHUFFLE:
    case OD_ACTION_EFF_DISPLAY_PREV:
        queued = od_slideshow_step(st[0]);
        break;
#endif
    case OD_EFF_BUZZER:       od_action_app_buzzer(st[1]);     break;
    default: break;           /* OD_EFF_NONE, and anything unknown: delay only */
    }
    OD_SLIDE_IF(is_display_effect(effect), queue(queued));
#if OD_CAP_WAKE_ACTION
    if (queued) {
        s_wake_slot = s_stats.last_trigger == OD_ACTION_TRIG_WAKE;
    }
#endif
    if (s_stats.last_trigger == OD_TRIG_TIMER) {
        s_run.timer_slide_seen |= is_display_effect(effect);
        if (queued) {
            s_run.timer_state = TIMER_DRAW;
        } else if (s_run.timer_state != TIMER_DRAW) {
            timer_restart(now_ms);
        }
    }
    /* 10 ms per unit. The delay applies AFTER the effect, so a one-step entry
     * with a non-zero delay still returns promptly and does not pin the loop. */
    s_run.next_ms = now_ms + ((uint32_t)st[3] * 10u);
}

static uint32_t step_remaining(uint32_t now_ms)
{
    const uint32_t delay = s_run.next_ms - now_ms;
    const uint32_t step_due = delay <= UINT8_MAX * 10u ? delay : 0u;
    const uint32_t slide_due = s_run.timer_slide_next ? timer_period_remaining(now_ms) : 0u;
    return slide_due > step_due ? slide_due : step_due;
}

static uint32_t service_steps(uint32_t now_ms)
{
    if (!s_run.running && !od_action_app_display_busy()) {
        const action_event_t event = take_event();
        if (s_run.timer_state == TIMER_HELD) {
            /* The expiry was consumed or replaced before take_event acquired the lock. */
            timer_restart(now_ms);
        }
        if (event.trigger != OD_TRIG_NONE) {
            uint8_t steps = 0u;
            const int32_t off = find_entry(event.trigger, event.arg, &steps);
            if (off >= 0) {
                s_run.running = true;
                s_run.entry_off = (uint16_t)off;
                s_run.step = 0u;
                s_run.step_count = steps;
                s_run.next_ms = now_ms;
                s_run.timer_slide_seen = false;
                s_run.timer_slide_next = false;
                s_stats.last_trigger = event.trigger;
                OD_SLIDE(action(event.trigger));
                s_stats.fire_count++;
            }
        }
    }

    if (!s_run.running) {
        /* Not IDLE: the temperature poll needs calling back even with nothing
         * running, or an edge is only noticed the next time something else
         * happens to wake the loop. */
        return TEMP_POLL_MS;
    }
    const uint32_t remaining = step_remaining(now_ms);
    if (remaining != 0u) {
        return remaining;
    }

    const od_cfg_entry_t *e = table();
    if (e == NULL) {
        s_run.running = false;
        return OD_ACTION_IDLE;
    }
    /* The enable bit is re-read here, not latched at trigger time: clearing it in
     * a config write must stop a sequence already in flight. */
    uint8_t h[OD_ACTION_ENTRY_HDR];
    if (od_cfg_read(e, s_run.entry_off, h, sizeof h) != sizeof h ||
        (h[4] & 0x01u) == 0u) {
        s_run.running = false;
        return OD_ACTION_IDLE;
    }

    run_step(e, now_ms);
    s_run.step++;
    if (!s_run.running || s_run.step >= s_run.step_count || !prepare_next_step(e)) {
        s_run.running = false;
        return event_held() && !od_action_app_display_busy() ? 0u : OD_ACTION_IDLE;
    }
    return step_remaining(now_ms);
}

uint32_t od_action_next_delay(uint32_t now_ms)
{
    if (s_claim_mode) {
        return OD_ACTION_IDLE;
    }
    uint32_t delay = timer_event_remaining(now_ms);
    if (s_run.has_temp_entries) {
        const uint32_t elapsed = now_ms - s_temp.last_poll_ms;
        const uint32_t poll = elapsed < TEMP_POLL_MS ? TEMP_POLL_MS - elapsed : 0u;
        if (poll < delay) {
            delay = poll;
        }
    }
    if (s_run.running) {
        const uint32_t step = step_remaining(now_ms);
        return step < delay ? step : delay;
    }
    return event_held() && !od_action_app_display_busy() ? 0u : delay;
}

uint32_t od_action_service(uint32_t now_ms)
{
    if (s_claim_mode) {
        return OD_ACTION_IDLE;
    }
    temp_poll(now_ms);
    timer_poll(now_ms);
    const uint32_t step_due = service_steps(now_ms);
    const uint32_t timer_due = timer_event_remaining(now_ms);
    return step_due < timer_due ? step_due : timer_due;
}
