#include "od_log.h"

#if OD_SLIDE_DEBUG
#include "od_action.h"
#include "od_hal_time.h"
#include "od_store_esp.h"
#include "opendisplay_structs.h"

namespace {
struct Timeline {
    const char *what, *trigger, *source, *inserted;
    unsigned start, press, step, queue, t1;
    unsigned elapsed[SLIDE_FS + 1];
    unsigned mounts, headers, bytes, probe;
    bool probed, refreshed, drawn;
};

// Admission can fail while an earlier request still owns the queue.
Timeline current, pending;
bool searching, drawing, probing;
unsigned edge, actionEdge, since, mountSince, probeSince;
uint8_t trigger;
od_slide_stage_t stage, mountStage;

struct Finished {
    Timeline record;
    const char *result;
};
Finished finished[4];
unsigned count, lost;

void save(const Timeline &record, const char *result)
{
    if (count < sizeof finished / sizeof finished[0]) finished[count++] = {record, result};
    else ++lost;
}

void print(const Timeline &r, const char *result)
{
    const unsigned *t = r.elapsed;
    unsigned rest = r.t1 - r.press - r.step - r.queue - r.probe;
    for (int i = SLIDE_SNAPSHOT; i < SLIDE_REFRESH; ++i) rest -= t[i];
    od_log_debug("slide: what=%s trigger=%s source=%s result=%s t1=%u press=%u step=%u scan=%u find=%u queue=%u"
                 " snapshot=%u open=%u load=%u recheck=%u cardwait=%u power=%u init=%u send=%u refresh=%u"
                 " mounts=%u mount=%u bus=%u cardinit=%u identity=%u fs=%u headers=%u bytes=%u inserted=%s"
                 " probe=%s probe_ms=%u rest=%u lost=%u",
                 r.what, r.trigger, r.source, result, r.t1, r.press, r.step, t[SLIDE_SCAN], t[SLIDE_FIND], r.queue,
                 t[SLIDE_SNAPSHOT], t[SLIDE_OPEN], t[SLIDE_LOAD], t[SLIDE_RECHECK], t[SLIDE_CARDWAIT],
                 t[SLIDE_POWER], t[SLIDE_INIT], t[SLIDE_SEND], t[SLIDE_REFRESH], r.mounts,
                 t[SLIDE_BUS] + t[SLIDE_CARD_INIT] + t[SLIDE_IDENTITY] + t[SLIDE_FS], t[SLIDE_BUS],
                 t[SLIDE_CARD_INIT], t[SLIDE_IDENTITY], t[SLIDE_FS], r.headers, r.bytes, r.inserted,
                 r.probed ? "yes" : "no", r.probe, rest, lost);
}

void begin(uint8_t effect, uint8_t cause)
{
    current = {};
    current.what = effect == OD_ACTION_EFF_DISPLAY_NEXT ? "NEXT" :
                   effect == OD_ACTION_EFF_DISPLAY_PREV ? "PREV" :
                   effect == OD_ACTION_EFF_DISPLAY_SHUFFLE ? "SHUFFLE" : "other";
    current.trigger = cause == OD_TRIG_BUTTON_PRESS ? "button" : cause == OD_TRIG_TIMER ? "timer" :
                      cause == OD_ACTION_TRIG_WAKE ? "wake" : cause == OD_TRIG_HOST ? "host" : "other";
    current.source = current.inserted = "unknown";
    current.start = since = od_hal_uptime_ms();
    if (cause == OD_TRIG_BUTTON_PRESS) current.press = since - actionEdge;
    stage = SLIDE_IDLE;
    searching = true;
}
}

void od_slide_button(uint32_t ms) { edge = ms; }

// A later press may arrive while a multi-step action is still running.
void od_slide_action(uint8_t cause)
{
    trigger = cause;
    actionEdge = edge;
}

void od_slide_begin(uint8_t effect) { begin(effect, trigger); }
void od_slide_host() { begin(0, OD_TRIG_HOST); }

void od_slide_source(uint8_t store)
{
    current.source = store == OD_STORE_ESP_SOCKET_ID ? "card" : "flash";
}

void od_slide_queue(int accepted)
{
    const unsigned now = od_hal_uptime_ms();
    searching = false;
    current.step = now - current.start - current.probe;
    if (accepted) {
        od_slide_drop();
        pending = current;
    } else {
        current.t1 = now - current.start + current.press;
        save(current, "nothing_queued");
    }
}

// Invalidation can hold the action lock. Leave UART work to the loop.
void od_slide_drop()
{
    if (!pending.what) return;
    pending.queue = od_hal_uptime_ms() - pending.start - pending.step - pending.probe;
    pending.t1 = pending.press + pending.step + pending.probe + pending.queue;
    save(pending, "no_refresh");
    pending = {};
}

void od_slide_flush()
{
    if (!count || searching || drawing || pending.what) return;
    for (unsigned i = 0; i < count; ++i) {
        print(finished[i].record, finished[i].result);
        lost = 0;
    }
    count = 0;
}

void od_slide_service()
{
    if (!pending.what) return;
    current = pending;
    pending = {};
    drawing = true;
    since = od_hal_uptime_ms();
    current.queue = since - current.start - current.step - current.probe;
    stage = SLIDE_SNAPSHOT;
}

void od_slide_stage(od_slide_stage_t next)
{
    if (probing || (!drawing && !(searching && next <= SLIDE_FIND))) return;
    const unsigned now = od_hal_uptime_ms();
    current.elapsed[stage] += now - since;
    since = now;
    stage = next;
    if (next == SLIDE_REFRESH) {
        current.refreshed = true;
        current.t1 = now - current.start + current.press;
    }
}

void od_slide_refreshed(int ok)
{
    if (!drawing || stage != SLIDE_REFRESH) return;
    od_slide_stage(SLIDE_IDLE);
    current.drawn = ok;
}

void od_slide_finish()
{
    if (!drawing) return;
    od_slide_stage(SLIDE_IDLE);
    drawing = false;
    if (!current.refreshed) current.t1 = since - current.start + current.press;
    save(current, current.drawn ? "drawn" : "no_refresh");
}

// Suspend the enclosing stage for the probe's independent panel session.
void od_slide_probe(int running)
{
    if (!searching && !drawing) return;
    probing = running;
    if (running) {
        current.probed = true;
        probeSince = od_hal_uptime_ms();
    } else {
        const unsigned duration = od_hal_uptime_ms() - probeSince;
        current.probe += duration;
        since += duration;
    }
}

void od_slide_mount(od_slide_stage_t next)
{
    if (!searching && !drawing) return;
    const unsigned now = od_hal_uptime_ms();
    if (next == SLIDE_BUS) ++current.mounts;
    else current.elapsed[mountStage] += now - mountSince;
    mountSince = now;
    mountStage = next;
}

void od_slide_header() { if (searching || drawing) ++current.headers; }
void od_slide_payload(uint32_t bytes) { current.bytes = bytes; }
void od_slide_inserted(int present)
{
    if (searching || drawing) current.inserted = present ? "yes" : "no";
}
#endif
