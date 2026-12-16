#include "od_ble_claim_service.h"
#include "od_claim_app.h"
#include "od_ble_claim_epd.h"
#include "od_config_store.h"
#include "../../targets/efr32bg22-slc/od_bg22_teardown.h"
#include "od_sec2_app.h"
#include "od_sec2.h"
#include "od_dispatch.h"
#include "od_xfer.h"
#include "od_hal_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "Claim service check failed at line %d: %s\n", __LINE__, #expr); \
    exit(EXIT_FAILURE); \
} } while (0)

struct vector {
    const char *uid, *H, *D, *digits, *y, *w, *pA, *pB, *Ke, *AAD, *cA, *cB;
    const char *J, *owner, *kc, *kr, *U, *V;
    uint32_t T, remaining_ms;
    uint16_t draw_ms, S;
    uint8_t a;
};
#include "claim_vectors.inc"

static void decode(uint8_t *out, size_t n, const char *hex)
{
    CHECK(strlen(hex) == n * 2);
    for (size_t i = 0; i < n; ++i)
        CHECK(sscanf(hex + i * 2, "%2hhx", out + i) == 1);
}

static void match(const uint8_t *out, size_t n, const char *hex)
{
    uint8_t expected[65];
    CHECK(n <= sizeof expected);
    decode(expected, n, hex);
    CHECK(memcmp(out, expected, n) == 0);
}

static struct od_bc_service service;
static struct od_bc_peer peer = { .link = { 55, 7 } };
static struct od_bc_snapshot panel = {
    .configured = true, .drawable = true, .draw_max_ms = 60000, .cleanup_ms = 2000
};
static uint64_t now = UINT64_C(5000000000);
static uint32_t instance = 7;
static bool busy, retry, draining, session, transfer;
static unsigned drain_ms;
static unsigned fail_entropy;
static unsigned capacity = 82;
static unsigned draws, codes, stores, rebases;
static const struct od_bc_controller *reserved;
static bool held, updating, update_hold;
bool od_claim_app_update_hold(bool on)
{
    if (on && updating) return false;
    update_hold = on;
    return true;
}
void od_config_store_claim_hold(bool on) { held = on; }
void od_claim_app_panel_snapshot(struct od_bc_snapshot *s)
{
    CHECK(!s->busy && !s->locked && !s->claimed);
    s->drawable = panel.drawable;
    s->configured = panel.configured;
}
void od_claim_app_reserve(const struct od_bc_controller *c)
{
    CHECK(c ? c == &service.controller && c->active && !reserved : reserved && !reserved->active);
    reserved = c;
}
static enum od_sec2_state owner_state;
enum od_sec2_state od_sec2_state(void) { return owner_state; }
bool od_claim_app_reserved(const struct od_bc_controller *c)
{
    return reserved == c && held && update_hold;
}
void od_claim_app_rebase(uint32_t id, uint64_t released)
{
    CHECK(reserved && id == instance && released == now);
    ++rebases;
}
static uint8_t scratch[sizeof(struct od_claim_scratch) + 32], sent[66], last;

static uint8_t sec2[82];
od_mut_span_t od_dispatch_claim_buffer(void) { return od_mut_span_make(sec2, capacity); }
uint64_t od_claim_app_now_ms(void) { return now; }
uint32_t od_claim_app_link_id(bool verify) { CHECK(verify); return instance; }
bool od_sec2_session_live(const od_reply_t *rp) { CHECK(!rp); return session; }
bool od_xfer_active(void) { return transfer; }
bool od_claim_app_workspace_busy(void) { return busy; }
uint8_t *od_claim_app_workspace(uint32_t *cap)
{
    *cap = sizeof scratch - 1;
    return scratch + 1;
}
void od_sec2_app_uid(uint8_t uid[8]) { decode(uid, 8, vectors[0].uid); }

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    if (len == fail_entropy) return OD_HAL_CRYPTO_ERROR;
    if (len == 16) decode(buf, len, vectors[0].D);
    else if (len == 3) memcpy(buf, "\x00\x12\x79", 3);
    else {
        CHECK(len == 32 && draws < 3);
        decode(buf, len, vectors[draws++].y);
    }
    return OD_HAL_CRYPTO_OK;
}

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    return (origin == OD_ORIGIN_BLE || origin == OD_ORIGIN_LAN_TLS) && tag == 55;
}

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag, const uint8_t *f, uint16_t n)
{
    CHECK(od_hal_radio_tag_is_live(origin, tag) && n >= 10 && n <= 20);
    if (retry) return OD_RADIO_RETRY;
    CHECK(!f[0] && f[1] == 0x59);
    if (f[2] == 0x89)
        CHECK(n == 11 && f[3] == 128 && !memcmp(f + 4, "\x78\x56\x34\x12\0\0", 6));
    unsigned off = (f[3] & 127) * 10;
    CHECK(off + n - 10 <= sizeof sent);
    memcpy(sent + off, f + 10, n - 10);
    last = f[2];
    return OD_RADIO_SENT;
}

static unsigned teardown;
static bool polled;
bool od_claim_app_teardown_pending(void)
{
    return od_bg22_teardown_pending(teardown == 1, teardown == 2, teardown == 3);
}

bool od_claim_app_panel_poll(uint64_t gen, enum od_bc_panel_job job, bool *ok, uint64_t *completed)
{
    CHECK(gen == service.controller.generation && job == service.panel);
    if (!polled) return false;
    polled = false;
    *ok = true;
    *completed = now;
    return true;
}

bool od_claim_app_panel_start(uint64_t gen, enum od_bc_panel_job job, uint32_t code,
                              uint64_t deadline)
{
    struct od_bc_controller *c = &service.controller;
    CHECK(deadline == (job >= OD_BC_RESTORE ? c->challenge.cleanup_until :
                        c->challenge.admitted + c->draw_max_ms));
    CHECK(gen == service.controller.generation);
    if (job == OD_BC_CODE) {
        CHECK(code == 4729);
        ++codes;
    }
    return true;
}

bool od_claim_app_panel_drain(uint64_t gen, enum od_bc_panel_job job, bool cancel)
{
    CHECK(gen == service.controller.generation && job == service.panel);
    CHECK(cancel || service.panel_reported);
    if (draining) return false;
    now += drain_ms;
    return true;
}

void od_bc_storage_pump(struct od_bc_controller *c) { CHECK(c == &service.controller); }

void od_bc_store_owner(struct od_bc_controller *c, const uint8_t owner[16])
{
    CHECK(c == &service.controller);
    match(owner, 16, vectors[2].owner);
    ++stores;
}

static void pump(void) { od_bc_pump(&service, panel); }

static void submit(unsigned kind, uint16_t id, const uint8_t *p, unsigned n)
{
    uint8_t f[20] = {0, 0x59, kind, 0, 0x78, 0x56, 0x34, 0x12, id, id >> 8};
    unsigned i = 0;
    do {
        unsigned take = n > 10 ? 10 : n;
        f[3] = i++ | (n <= 10 ? 128 : 0);
        if (take) {
            memcpy(f + 10, p, take);
            p += take;
        }
        const od_reply_t rp = {OD_ORIGIN_BLE, peer.link.handle};
        od_frame_outcome_t outcome;
        CHECK(od_bc_route(&service, &peer, panel, &rp, od_span_make(f, 10 + take), &outcome));
        CHECK(outcome == OD_FRAME_AUTH_CONTROL);
        n -= take;
    } while (n);
}

static void start(void)
{
    uint8_t body[10] = {1, 1};
    decode(body + 2, 8, vectors[0].H);
    peer.start_high = 0;
    submit(2, 0, body, 10);
    pump();
}

static void complete(enum od_bc_panel_job job, bool ok)
{
    CHECK(service.panel == job);
    od_bc_panel_done(&service, service.controller.generation, job, ok, now);
    pump();
}

static void expired_reservation(const od_reply_t *rp, od_span_t hello)
{
    struct od_bc_service saved = service;
    uint64_t before = now;
    pump();
    CHECK(service.tx.offset == 30);
    retry = true;
    submit(7, 0, NULL, 0);
    pump();
    CHECK(service.readiness);
    now += 2001;
    retry = false;
    pump();
    CHECK(last == 0x89 && sent[0] == 1 && service.panel == OD_BC_RESTORE);
    CHECK(!od_bc_permit(&service, rp, instance, hello));
    last = 0;
    pump();
    CHECK(!last && !service.tx.kind);
    submit(7, 0, NULL, 0);
    pump();
    CHECK(last == 0x89 && sent[0] == 1);
    struct od_bc_peer waiting = {.link = peer.link, .update = 2};
    struct od_bc_snapshot owned = panel;
    owned.claimed = true;
    od_bc_recovery_update(&service, &waiting, owned);
    pump();
    CHECK(last == 0x8c && sent[3] == 1);
    complete(OD_BC_RESTORE, true);
    CHECK(od_bc_permit(&service, rp, instance, hello));
    service = saved;
    reserved = &service.controller;
    now = before;
}

int main(void)
{
    struct od_bc_controller *c = &service.controller;
    od_reply_t rp = {.origin = OD_ORIGIN_BLE, .tag = 55};
    uint8_t hello[] = {0, 0x56, 1, 0};
    od_span_t frame = od_span_make(hello, sizeof hello);
    uint8_t discover[] = {0, 0x59, 1, 128, 1, 0, 0, 0, 0, 0, 1, 1};
    od_span_t request = od_span_make(discover, sizeof discover);
    CHECK(od_bc_receive(&service, &peer, OD_ORIGIN_LAN_TLS, peer.link, panel, request));
    CHECK(last == 0x8f && sent[1] == 3 && !peer.discover_high);
    session = true;
    CHECK(od_bc_receive(&service, &peer, OD_ORIGIN_BLE, peer.link, panel, request));
    CHECK(!peer.discover_high);
    session = false;
    panel.recovering = true;
    CHECK(od_bc_receive(&service, &peer, OD_ORIGIN_BLE, peer.link, panel, request));
    pump();
    pump();
    CHECK(last == 0x81 && sent[10] == OD_BC_CHECKING && peer.update == 1);
    CHECK(od_bc_rechecked(c, c->generation, c->recheck_id, true, false, now));
    panel.recovering = false;
    od_bc_recovery_update(&service, &peer, panel);
    pump();
    CHECK(last == 0x8c && !peer.update && sent[0] == OD_BC_ELIGIBLE);
    for (teardown = 3; teardown; --teardown) {
        start();
        CHECK(last == 0x83 && sent[0] == OD_BC_BUSY && !c->active && !reserved);
    }
    CHECK(od_bg22_may_teardown(true, false, NULL));
    CHECK(od_bg22_may_teardown(false, true, NULL));
    CHECK(!od_bg22_may_teardown(false, false, NULL));
    busy = true;
    start();
    CHECK(last == 0x83 && sent[0] == OD_BC_BUSY && !c->active);
    busy = false;
    capacity = 81;
    start();
    CHECK(last == 0x83 && sent[0] == OD_BC_BUSY && !c->active);
    capacity = 82;
    transfer = true;
    start();
    CHECK(last == 0x83 && sent[0] == OD_BC_BUSY && !c->active);
    transfer = false;
    updating = true;
    start();
    CHECK(last == 0x83 && sent[0] == OD_BC_BUSY && !c->active && !update_hold);
    updating = false;
    start();
    CHECK(last == 0x82 && c->active);
    CHECK(reserved == c && held && update_hold && od_bc_pinned(&service, peer.link));
    od_frame_outcome_t outcome;
    od_reply_t stale = {OD_ORIGIN_BLE, 54};
    CHECK(od_bc_route(&service, &peer, panel, &stale, request, &outcome));
    CHECK(outcome == OD_FRAME_STALE_TAG && peer.link.handle == 55);
    od_reply_t lan = {OD_ORIGIN_LAN_TLS, 55};
    CHECK(od_bc_route(&service, &peer, panel, &lan, frame, &outcome));
    CHECK(outcome == OD_FRAME_REJECTED_FRAME);
    CHECK(!od_bg22_may_teardown(true, false, reserved));
    CHECK(!od_bg22_may_teardown(false, true, reserved));
    CHECK(od_bc_holds_link(c, 55, 7, now + 300001));
    CHECK(!od_bc_holds_link(c, 55, 7, now + 358000));
    CHECK(!od_bc_holds_link(c, 55, 8, now));
    CHECK(!od_bc_holds_link(c, 56, 7, now));
    CHECK(!od_bc_permit(&service, &rp, instance, frame));
    uint8_t config[] = {0, 0x41};
    rp.origin = OD_ORIGIN_LAN_TLS;
    CHECK(!od_bc_permit(&service, &rp, instance, od_span_make(config, sizeof config)));
    rp.origin = OD_ORIGIN_BLE;
    pump();
    draining = true;
    complete(OD_BC_CLEAR, true);
    CHECK(!codes && service.panel == OD_BC_CLEAR);
    od_bc_panel_done(&service, c->generation, OD_BC_CLEAR, false, now);
    draining = false;
    pump();
    CHECK(codes == 1 && service.panel == OD_BC_CODE);
    od_bc_panel_done(&service, c->generation + 1, OD_BC_CODE, true, now);
    pump();
    CHECK(last == 0x82 && service.panel == OD_BC_CODE);
    retry = polled = true;
    pump();
    CHECK(!polled && service.panel == OD_BC_IDLE);
    CHECK(!service.remaining);
    now += 679;
    retry = false;
    pump();
    pump();
    CHECK(last == 0x84 && service.remaining == vectors[0].remaining_ms);
    match(sent, 16, vectors[0].D);
    uint8_t body[65];
    for (unsigned i = 0; i < 3; ++i) {
        const struct vector *v = vectors + i;
        decode(body, 65, v->pA);
        submit(3, v->S, body, 65);
        for (unsigned j = 0; j < 10; ++j) pump();
        CHECK(last == 0x85 && sent[0] == i + 1);
        match(sent + 1, 65, v->pB);
        decode(body, 32, v->cA);
        if (i < 2) body[0] ^= 1;
        submit(4, v->S, body, 32);
        if (i < 2) {
            retry = true;
            pump();
            CHECK(c->challenge.phase == OD_BC_RETRY_PENDING);
            retry = false;
            pump();
            CHECK(last == 0x87 && sent[1] == 2 - i && c->challenge.phase == OD_BC_WAITING);
        } else {
            for (unsigned j = 0; j < 4; ++j) pump();
            CHECK(last == 0x86);
            match(sent + 1, 32, v->cB);
        }
    }
    CHECK(codes == 1 && stores == 0);
    body[0] = 3;
    body[1] = 1;
    decode(body + 2, 32, vectors[2].U);
    struct od_bc_service before_commit = service;
    uint8_t before_scratch[sizeof scratch];
    memcpy(before_scratch, scratch, sizeof scratch);
    for (unsigned fault = 0; fault < 3; ++fault) {
        owner_state = fault == 0 ? OD_SEC2_LOCKED : fault == 1 ? OD_SEC2_CLAIMED : OD_SEC2_UNCLAIMED;
        held = fault != 2;
        submit(6, vectors[2].S, body, 34);
        CHECK(!stores && c->challenge.phase == OD_BC_CLEANUP);
        CHECK(od_bc_take_end(c).cause == OD_BC_INVALID_COMMIT);
        service = before_commit;
        memcpy(scratch, before_scratch, sizeof scratch);
    }
    held = true;
    submit(6, vectors[2].S, body, 34);
    CHECK(stores == 1 && od_bc_storage(c, c->generation, true, true, now));
    submit(7, 0, NULL, 0);
    pump();
    CHECK(last == 0x89 && sent[0] == 3 && service.tx.offset == 0);
    retry = true;
    pump();
    submit(7, 0, NULL, 0);
    pump();
    retry = false;
    last = 0;
    pump();
    CHECK(last == 0x89 && sent[0] == 3 && service.tx.offset == 0);
    pump();
    CHECK(last == 0x88 && service.tx.offset == 10 && !c->challenge.partial);
    match(service.tx.payload + 2, 32, vectors[2].V);
    submit(7, 0, NULL, 0);
    pump();
    CHECK(last == 0x89 && sent[0] == 3 && service.tx.offset == 10);
    pump();
    CHECK(last == 0x88 && service.tx.offset == 20);
    match(service.tx.payload + 2, 32, vectors[2].V);
    expired_reservation(&rp, frame);
    submit(7, 0, NULL, 0);
    memset(sec2, 0x55, sizeof sec2);
    CHECK(!od_bc_permit(&service, &rp, 8, frame));
    CHECK(od_bc_permit(&service, &rp, 7, frame) && !service.tx.kind && !service.readiness);
    pump();
    CHECK(!service.panel && !od_bc_permit(&service, &rp, 7, frame));
    hello[3] = 1;
    CHECK(od_bc_permit(&service, &rp, 7, frame));
    CHECK(!od_bc_permit(&service, &rp, 8, frame));
    CHECK(od_bc_verified(c, peer.link, c->generation, true, now));
    pump();
    complete(OD_BC_RESTORE, true);
    CHECK(!c->active && !reserved && rebases == 1);
    for (unsigned i = 0; i < sizeof sec2; ++i) CHECK(sec2[i] == 0x55);
    start();
    pump();
    draining = true;
    submit(5, 0, NULL, 0);
    pump();
    CHECK(c->active && last == 0x8a && service.panel == OD_BC_CLEAR);
    now += 1000;
    draining = false;
    pump();
    CHECK(service.panel == OD_BC_RESTORE && !service.redraw_late && service.redraw_started);
    complete(OD_BC_RESTORE, false);
    CHECK(service.redraws == 2);
    od_bc_panel_done(&service, c->generation, OD_BC_RESTORE, true, now);
    pump();
    CHECK(c->active && service.panel == OD_BC_RESTORE_RETRY);
    retry = true;
    complete(OD_BC_RESTORE_RETRY, false);
    CHECK(!c->active && last == 0x8a);
    retry = false;
    pump();
    CHECK(last == 0x8b);
    for (fail_entropy = 16; fail_entropy; fail_entropy = fail_entropy == 16 ? 3 : 0) {
        now += 1000000;
        retry = true;
        start();
        CHECK(service.panel == OD_BC_RESTORE);
        now += panel.cleanup_ms;
        pump();
        CHECK(!c->active && !service.panel);
        retry = false;
        pump();
        CHECK(last == 0x8a && sent[0] == 4);
        pump();
        CHECK(last == 0x8b);
    }
    now += 1000000;
    start();
    retry = true;
    submit(5, 0, NULL, 0);
    pump();
    complete(OD_BC_RESTORE, true);
    CHECK(!c->active);
    retry = false;
    session = true;
    pump();
    session = false;
    pump();
    CHECK(last == 0x82 && !service.tx.kind);
    for (unsigned failed = 0; failed < 2; ++failed) {
        now += 1000000;
        start();
        submit(5, 0, NULL, 0);
        retry = !failed;
        pump();
        retry = true;
        complete(OD_BC_RESTORE, !failed);
        if (failed) complete(OD_BC_RESTORE_RETRY, false);
        CHECK(!c->active && service.tx.kind == (failed ? 0x8b : 0x8a));
        pump();
        CHECK(!service.tx.kind && !service.failure_pending);
        if (failed) {
            peer.update = 3;
            od_bc_recovery_update(&service, &peer, panel);
            retry = false;
            pump();
            CHECK(!peer.update && last == 0x8c);
        } else {
            discover[4] = 2;
            CHECK(od_bc_receive(&service, &peer, OD_ORIGIN_BLE, peer.link, panel, request));
            retry = false;
            pump();
            pump();
            CHECK(last == 0x81 && peer.discover_high == 2);
        }
    }
    for (unsigned lost = 0; lost < 2; ++lost) {
        now += 1000000;
        start();
        retry = true;
        submit(5, 0, NULL, 0);
        pump();
        complete(OD_BC_RESTORE, true);
        CHECK(!c->active);
        retry = false;
        instance += lost;
        pump();
        CHECK(!service.tx.kind);
        if (lost) CHECK(last == 0x82);
        else CHECK(last == 0x8a && sent[0] == 6);
        peer.link.instance = instance;
    }
    /* Expire before the pump, then inside a successful drain after its first tick. */
    for (unsigned delay = 0; delay <= 2; delay += 2) {
        now += 1000000;
        start();
        pump();
        complete(OD_BC_CLEAR, true);
        draining = true;
        complete(OD_BC_CODE, true);
        CHECK(service.panel == OD_BC_CODE && last == 0x82);
        now = c->challenge.admitted + panel.draw_max_ms + 1 - delay;
        draining = false;
        drain_ms = delay;
        pump();
        drain_ms = 0;
        CHECK(last == 0x8a && sent[0] == OD_BC_DRAW_FAILED && service.panel == OD_BC_RESTORE);
        CHECK(!service.readiness && !service.remaining);
        complete(OD_BC_RESTORE, true);
    }
    now += 1000000;
    start();
    pump();
    ++instance;
    draining = true;
    pump();
    now += 1001;
    pump();
    CHECK(c->challenge.lost && service.panel == OD_BC_CLEAR && reserved == c);
    CHECK(service.redraw_late && !service.redraw_started);
    draining = false;
    pump();
    CHECK(service.panel == OD_BC_RESTORE && service.redraw_late);
    complete(OD_BC_RESTORE, true);
    /* A stale queued Start carries the original connection instance. */
    uint8_t stale_start[20] = {0, 0x59, 2, 128, 3, 0, 0, 0, 0, 0, 1, 1};
    peer.start_high = 0;
    CHECK(od_bc_receive(&service, &peer, OD_ORIGIN_BLE, peer.link, panel,
                        od_span_make(stale_start, sizeof stale_start)));
    CHECK(!c->active && !held && !update_hold && stores == 1 && rebases == 1);
    return 0;
}
