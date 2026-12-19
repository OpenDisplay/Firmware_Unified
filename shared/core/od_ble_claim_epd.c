#include "od_ble_claim_epd.h"
#include "od_claim_app.h"

#include <string.h>

#if OD_CLAIM_NATIVE_PANEL
#define od_claim_app_panel_start od_claim_epd_start
#define od_claim_app_panel_poll od_claim_epd_poll
#define od_claim_app_panel_drain od_claim_epd_drain
#endif

#if OD_CLAIM_ONE_SHOT
#include "od_config_store.h"

/* The whole screen is drawn inside one poll. Cancellation, link loss and the deadline are
 * noticed only before it starts or after od_claim_app_draw() returns. */
static struct {
    enum od_bc_panel_job job;
    uint64_t generation, deadline;
    uint32_t code;
    bool retired;
} panel;

static bool matches(uint64_t generation, enum od_bc_panel_job job)
{
    return panel.job && generation == panel.generation && job == panel.job;
}

bool od_claim_app_panel_start(uint64_t generation, enum od_bc_panel_job job, uint32_t code,
                              uint64_t deadline)
{
    struct od_bc_snapshot s = {0};
    if (panel.job || !generation || job < OD_BC_CLEAR || job > OD_BC_RESTORE_RETRY ||
        code > 999999 || od_claim_app_now_ms() >= deadline) return false;
    od_claim_app_panel_snapshot(&s);
    if (s.busy || !s.drawable) return false;
    od_config_store_hold_writes(true);
    panel.generation = generation;
    panel.job = job;
    panel.code = code;
    panel.deadline = deadline;
    panel.retired = false;
    return true;
}

static void wipe(void)
{
    struct od_boot_bufs bufs;
    bool busy, native;
    (void)od_claim_app_screen(&bufs, &busy, &native);
    memset(bufs.row, 0, bufs.row_len);
    panel.code = 0;
}

bool od_claim_app_panel_poll(uint64_t generation, enum od_bc_panel_job job,
                             bool *ok, uint64_t *completed)
{
    if (!matches(generation, job) || panel.retired) return false;
    const enum od_setup_screen kind = job == OD_BC_CLEAR ? OD_SETUP_SCREEN_BLANK :
                                      job == OD_BC_CODE ? OD_SETUP_SCREEN_CODE :
                                                          OD_SETUP_SCREEN_NAME;
    *ok = od_claim_app_now_ms() < panel.deadline && od_claim_app_draw(kind, panel.code);
    *completed = od_claim_app_now_ms();
    *ok = *ok && *completed < panel.deadline;
    wipe();
    panel.retired = true;
    /* A pass clears the hold when it ends. A draw refused before its pass does not. */
    od_config_store_hold_writes(false);
    return true;
}

bool od_claim_app_panel_drain(uint64_t generation, enum od_bc_panel_job job, bool cancel)
{
    if (!matches(generation, job) || (!panel.retired && !cancel)) return false;
    if (!panel.retired) {
        wipe();
        od_config_store_hold_writes(false);
    }
    panel.job = OD_BC_IDLE;
    return true;
}
#else
enum step { BEGIN, IMAGE, TAIL, SLEEP, RETIRE };

static struct {
    od_epd_t *epd;
    enum od_bc_panel_job job;
    uint64_t generation, deadline;
    enum step step;
    uint8_t pass;
    bool waiting, aborted, retired;
} panel;

static bool matches(uint64_t generation, enum od_bc_panel_job job)
{
    return panel.epd && generation == panel.generation && job == panel.job;
}

bool od_claim_app_panel_start(uint64_t generation, enum od_bc_panel_job job, uint32_t code,
                              uint64_t deadline)
{
    /* Reserve three 10 ms reset edges plus scheduling and power-down time.
     * A cleanup retry must not start inside the isolation interval. */
    const uint32_t isolation_ms = 100;
    if (panel.epd || !generation || !job || od_claim_app_now_ms() + isolation_ms >= deadline)
        return false;
    panel.epd = od_claim_epd_prepare(job, code);
    if (!panel.epd) return false;
    panel.generation = generation;
    panel.job = job;
    panel.deadline = deadline - (panel.epd->desc->busy_usable ? isolation_ms : 0);
    panel.step = BEGIN;
    panel.pass = 0;
    panel.waiting = panel.aborted = panel.retired = false;
    return true;
}

static void stop(void)
{
    if (!panel.aborted) {
        (void)od_epd_async_cancel(panel.epd);
        panel.aborted = true;
        panel.step = RETIRE;
    }
}

static int advance(void)
{
    od_epd_t *e = panel.epd;
    if (panel.waiting) return od_epd_async_poll(e, (uint32_t)od_claim_app_now_ms());
    switch (panel.step) {
    case BEGIN: {
#if OD_CLAIM_TARGET_PANEL
        int rc = od_claim_app_power_poll();
        if (rc == OD_EPD_RC_WAIT) return OD_EPD_RC_OK;
        if (rc != OD_EPD_RC_OK) return rc;
#endif
        panel.step = IMAGE;
        return od_epd_async_begin(e, panel.pass);
    }
    case IMAGE:
        switch (od_claim_epd_emit(e, panel.pass)) {
        case OD_CLAIM_MORE: return OD_EPD_RC_OK;
        case OD_CLAIM_NEXT_PLANE: return od_epd_async_advance(e, true);
        case OD_CLAIM_END_PASS:
            panel.step = TAIL;
            return od_epd_async_advance(e, false);
        default: return OD_EPD_RC_IO;
        }
    case TAIL:
        if (++panel.pass < e->active.passes) {
            panel.step = BEGIN;
            return OD_EPD_RC_OK;
        }
        panel.step = SLEEP;
        return od_epd_async_sleep(e);
    case SLEEP:
        panel.step = RETIRE;
        return OD_EPD_RC_OK;
    default: return OD_EPD_RC_STATE;
    }
}

bool od_claim_app_panel_poll(uint64_t generation, enum od_bc_panel_job job,
                             bool *ok, uint64_t *completed)
{
    if (!matches(generation, job) || panel.retired) return false;
    if (od_claim_app_now_ms() >= panel.deadline) stop();
    if (panel.step != RETIRE) {
        int rc = advance();
        if (rc == OD_EPD_RC_WAIT && !panel.epd->wait_armed)
            rc = od_epd_async_poll(panel.epd, (uint32_t)od_claim_app_now_ms());
        panel.waiting = rc == OD_EPD_RC_WAIT;
        if (rc < 0) stop();
        if (panel.step != RETIRE) return false;
    }
    *ok = false;
    *completed = od_claim_app_now_ms();
    if (!od_claim_epd_retired(panel.aborted, panel.deadline, ok, completed)) return false;
    panel.retired = true;
    *ok = *ok && !panel.aborted;
    return true;
}

bool od_claim_app_panel_drain(uint64_t generation, enum od_bc_panel_job job, bool cancel)
{
    if (!matches(generation, job)) return false;
    if (!panel.retired) {
        if (!cancel) return false;
        stop();
        bool ok;
        uint64_t completed;
        if (!od_claim_epd_retired(true, panel.deadline, &ok, &completed)) return false;
    }
    panel.epd = NULL;
    return true;
}
#endif

bool od_claim_epd_check(od_epd_t *epd, const struct DisplayConfig *d, uint8_t parts,
                        unsigned settle_ms, uint32_t *drain_ms)
{
    const od_panel_desc_t *desc = epd->desc;
    const od_epd_mode_t *mode = &epd->active;
    uint32_t waits, drain;
    /* Two complete passes must fit for clear/code and restore/retry.
     * Reject impossible fixed waits before debit. Target qualification must
     * still cover bus, scheduler, BUSY, and worker latency within the cap. */
    if (!od_epd_async_timing(epd, parts, d->frame_split == OD_FRAME_SPLIT_HALVES, &waits, &drain) ||
        2 * (waits + settle_ms) + drain >= 60000 || (!desc->busy_usable && !drain)) return false;
    if (drain_ms) *drain_ms = drain;
    return (!desc->busy_usable || d->busy_pin != 0xff) &&
           desc->width == d->pixel_width && desc->height == d->pixel_height &&
           desc->colour_scheme == d->color_scheme && mode->passes == 1 &&
           (mode->color_scheme == 0xff || mode->color_scheme == d->color_scheme) &&
           od_epd_check_pass(epd, 0) == OD_EPD_RC_OK;
}

#if !OD_CLAIM_ONE_SHOT
bool od_claim_epd_isolated(od_epd_t *e, struct od_claim_epd_guard *guard, bool aborting,
                           uint64_t deadline, bool *ok, uint64_t *completed)
{
    /* Writes are synchronous. Deselect before polling or resetting, including
     * on boards whose panel supply cannot be switched independently. */
    if (!od_epd_async_release_cs()) aborting = true;
    if (od_epd_is_busy(e)) {
        uint64_t now = od_claim_app_now_ms();
        /* Leave room for reset and the first redraw within the one-second
         * cancellation budget. A stuck input cannot certify completion. */
        if (aborting && !guard->drain_until) guard->drain_until = now + 500;
        if (now < deadline && (!aborting || now < guard->drain_until)) return false;
        e->io->reset(10);
        aborting = true;
    }
    if (aborting && !e->desc->busy_usable && e->io_started) {
        uint64_t now = od_claim_app_now_ms();
        if (!guard->drain_until) guard->drain_until = now + guard->drain_ms;
        if (now < guard->drain_until) return false;
    }
    *completed = od_claim_app_now_ms();
    *ok = !aborting && !e->bus_faulted && !(e->io->faulted && e->io->faulted());
    return true;
}
#endif
