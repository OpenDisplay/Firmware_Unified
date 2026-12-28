/* nordic_idle_link: a host that stays connected to a Nordic display and sends nothing loses the
 * link after two minutes. The production command pipe and what opendisplay_ble.c does with the
 * link, over a stand-in for the Bluetooth stack. */
#include "od_check.h"

#include "od_ble_claim.h"
#include "od_boot_render_gate.h"
#include "od_claim_app.h"
#include "od_cmd_config.h"
#include "od_config_read.h"
#include "od_core.h"
#include "od_dispatch.h"
#include "od_health_app.h"
#include "od_log.h"
#include "od_rxq_app.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_smp_lock.h"
#include "od_txq.h"
#include "opendisplay_ble.h"
#include "opendisplay_buzzer.h"
#include "opendisplay_led.h"
#include "opendisplay_pipe.h"

#include <zephyr/kernel.h>

/* ---- the Bluetooth stack ---- */

#define ARG_UNUSED(arg) ((void)(arg))
#define K_MSEC(ms) (ms)
#define BT_HCI_ERR_REMOTE_USER_TERM_CONN 0x13
struct bt_conn { bool open; };
static struct bt_conn stack_links[2], *stack_link = stack_links;
static unsigned closes;   /* how often the loop asked for the end of the link that is up */
static struct bt_conn *bt_conn_ref(struct bt_conn *conn) { return conn; }
static void bt_conn_unref(struct bt_conn *conn) { (void)conn; }
static int bt_conn_disconnect(struct bt_conn *conn, uint8_t reason)
{
    if (!conn->open) return -1;
    CHECK(conn == stack_link && reason == BT_HCI_ERR_REMOTE_USER_TERM_CONN);
    ++closes;
    return 0;
}

enum mgmt_cb_return { MGMT_CB_OK, MGMT_CB_ERROR_RC };
enum { MGMT_EVT_OP_CMD_RECV = 1, MGMT_EVT_OP_CMD_DONE = 2, MGMT_EVT_OP_OS_MGMT_RESET = 4 };
enum { MGMT_ERR_EBUSY = 10, MGMT_ERR_EACCESSDENIED };
static bool s_ota_unlocked;
bool od_sec2_dfu_needs_unlock(void) { return false; }
enum od_sec2_state od_sec2_state(void) { return OD_SEC2_UNCLAIMED; }

/* ---- the Bluetooth threads: they can run at every one of these points, unless locked out ---- */

static void (*other_thread)(void);
static unsigned other_thread_at, sched_locks;
static bool sched_locked;

static void thread_switch(void)
{
    if (!sched_locked && other_thread != NULL && other_thread_at-- == 0u) {
        void (*const run)(void) = other_thread;

        other_thread = NULL;
        run();
    }
}

static void k_sched_lock(void) { thread_switch(); sched_locked = true; ++sched_locks; }
static void k_sched_unlock(void) { sched_locked = false; thread_switch(); }
static uint32_t load(const uint32_t *p) { const uint32_t v = *p; thread_switch(); return v; }
#define __atomic_load_n(p, order) load(p)

/* ---- the rest of the loop ---- */

uint32_t fake_k_uptime_ms;
uint32_t k_uptime_get_32(void) { thread_switch(); return fake_k_uptime_ms; }
uint64_t od_claim_app_now_ms(void) { return fake_k_uptime_ms; }
static void k_sleep(int ms) { (void)ms; }
void NVIC_SystemReset(void) { CHECK(false); }

static struct { bool faulted; } s_adv;
static int s_adv_watch;
#define OD_ADV_WATCH_RESET_MS 0u
static bool od_adv_watch_step(int *w, void *adv, uint32_t now)
{ (void)w; (void)adv; (void)now; return false; }
static bool ble_service_advertising(bool allowed) { return allowed; }
static bool od_claim_mode_before_reboot(void) { return true; }
static void smp_lock_service(void) { }
static void od_settings_reconcile(void) { }
static void opendisplay_button_process(void) { }
static void opendisplay_touch_process(void) { }
static void opendisplay_nfc_process(void) { }
void opendisplay_sensor_npm1300_poll(void) { }
static void (*in_display_service)(void);
static void opendisplay_display_service(void)
{
    if (in_display_service != NULL) in_display_service();
    in_display_service = NULL;
}
void opendisplay_ble_advertising_tick(void) { }
void opendisplay_led_process(void) { }
int opendisplay_led_stop(uint8_t instance, bool given) { (void)instance; (void)given; return 0; }
void opendisplay_buzzer_process(void) { }
void opendisplay_buzzer_stop(void) { }
void od_health_app_link_opened(void) { }
void od_health_app_link_closed(void) { }
void od_health_app_tick(void) { }
static void od_adv_app_boost(void) { }
static void opendisplay_idle_wake(void) { }
static void request_fast_link(struct bt_conn *conn) { (void)conn; }
static bool opendisplay_cs_config_enabled(const void *cfg) { (void)cfg; return false; }
static void opendisplay_cs_on_connected(struct bt_conn *conn) { (void)conn; }
static void opendisplay_cs_on_disconnected(struct bt_conn *conn) { (void)conn; }
static bool boot_screen_drawing;
bool od_boot_render_gate_busy(void) { thread_switch(); return boot_screen_drawing; }

void od_core_reset(void) { }
void od_core_revoke_producers(void) { }
void od_cmd_config_reset(void) { }
uint16_t od_txq_process(void) { return 0u; }
od_txq_status_t od_config_read_pump(void) { return OD_TXQ_OK; }
void od_sec2_pump(void) { }
bool od_rxq_app_encryption_enabled(void) { return false; }
bool od_rxq_app_quiet(uint16_t cmd) { (void)cmd; return false; }
static od_frame_outcome_t outcome;
od_frame_outcome_t od_dispatch_frame(const od_reply_t *rp, od_span_t frame)
{ (void)rp; (void)frame; return outcome; }

static struct bt_conn *s_conn;
static int s_od_global_config;
static uint8_t s_reboot_flag;
static uint32_t s_link_opens, s_link_closes, s_active_at;
static volatile uint8_t s_adv_ended_pending, s_adv_txp_pending;
static bool s_boot_screen_deferred, s_config_changed;
static uint32_t s_unlock_pending;
static int s_boot_display_work;
static struct { int work; } s_dfu_work;
static int k_work_busy_get(const int *work) { return *work; }
static unsigned partial_drops;
static void smp_drop_partial(void) { CHECK(s_conn != NULL); ++partial_drops; }
#include "nordic_idle_link.inc"

/* ---- the cases ---- */

static void pass_after(uint32_t ms)
{
    fake_k_uptime_ms += ms;
    opendisplay_ble_process();
}

static void write_frame(void)
{
    static const uint8_t frame[] = { 0x00u, 0x70u };

    CHECK(opendisplay_pipe_on_write(frame, sizeof frame, od_pipe_conn_gen()));
}

static void frame_after(uint32_t ms, od_frame_outcome_t result)
{
    outcome = result;
    fake_k_uptime_ms += ms;
    write_frame();
    opendisplay_ble_process();
}

static void host_leaves(void)
{
    if (s_conn != NULL) {
        stack_link->open = false;
        disconnected(stack_link, 0x13u);
    }
}

static void host_connects(void)
{
    stack_link = stack_link == stack_links ? stack_links + 1 : stack_links;
    stack_link->open = true;
    closes = 0u;
    connected(stack_link, 0u);
}

static void host_changes(void)
{
    host_leaves();
    host_connects();
}

static void open_link(void)
{
    host_leaves();
    opendisplay_ble_process();
    closes = 0u;
    host_connects();
    opendisplay_ble_process();
}

static void write_frame_in_last_ms(void)
{
    write_frame();
    ++fake_k_uptime_ms;
}

/* The pass before the limit has served the pipe when a frame arrives and the limit passes. */
static void frame_in_last_ms(od_frame_outcome_t result)
{
    open_link();
    outcome = result;
    in_display_service = write_frame_in_last_ms;
    pass_after(OD_BLE_IDLE_TIMEOUT_MS - 1u);
    pass_after(0u);
}

static void update_command(void)
{
    int32_t rc;
    uint16_t group;
    bool abort_more;

    CHECK(smp_guard(MGMT_EVT_OP_CMD_RECV, MGMT_CB_OK, &rc, &group, &abort_more, NULL, 0u) == MGMT_CB_OK);
    (void)smp_guard(MGMT_EVT_OP_CMD_DONE, MGMT_CB_OK, &rc, &group, &abort_more, NULL, 0u);
}

/* One pass, with `thread` running at its `at`th point. False when the pass has no such point. */
static bool pass_with(void (*thread)(void), unsigned at)
{
    other_thread = thread;
    other_thread_at = at;
    sched_locks = 0u;
    opendisplay_ble_process();
    const bool ran = other_thread == NULL;
    other_thread = NULL;
    return ran;
}

static unsigned locks_before_update;
static void late_update_command(void)
{
    locks_before_update = sched_locks;
    update_command();
}

/* The link is `used_ms` past its last sign of use: it has the rest of the two minutes left. */
static void check_closes_at_limit(uint32_t used_ms)
{
    pass_after(OD_BLE_IDLE_TIMEOUT_MS - 1u - used_ms);
    CHECK(closes == 0u);
    pass_after(1u);
    CHECK(closes == 1u);
}

/* Each of these outlives the frame that began it, and must be over before a claim takes the display. */
static void check_teardown(void)
{
    CHECK(!od_claim_app_teardown_pending());
#define PENDING_WHILE(set, clear) set; CHECK(od_claim_app_teardown_pending()); clear; CHECK(!od_claim_app_teardown_pending())
    PENDING_WHILE(s_boot_screen_deferred = true, s_boot_screen_deferred = false);
    PENDING_WHILE(s_boot_display_work = 1, s_boot_display_work = 0);
    PENDING_WHILE(s_config_changed = true, s_config_changed = false);
    PENDING_WHILE(s_ota_unlocked = true, s_ota_unlocked = false);
    PENDING_WHILE(s_dfu_work.work = 1, s_dfu_work.work = 0);
    PENDING_WHILE(s_unlock_pending = 1u, s_unlock_pending = 0u);
    PENDING_WHILE(CHECK(od_smp_transition(OD_SMP_IDLE, OD_SMP_COMMAND)),
                  CHECK(od_smp_transition(OD_SMP_COMMAND, OD_SMP_IDLE)));
#undef PENDING_WHILE
}

int main(void)
{
    static const od_frame_outcome_t uses[] = { OD_FRAME_ACCEPTED, OD_FRAME_HANDLER_NACK };
    static const od_frame_outcome_t polls[] = {
        OD_FRAME_DISCOVERY, OD_FRAME_UNKNOWN_OPCODE, OD_FRAME_AUTH_CONTROL, OD_FRAME_AUTH_REQUIRED,
    };

    CASE("a host that sends nothing has two minutes from connecting, however long the display is on");
    fake_k_uptime_ms = 86400000u;
    open_link();
    check_closes_at_limit(0u);

    CASE("the link is asked to close once, not on every pass until it is down");
    for (unsigned i = 0u; i < 10u; ++i) pass_after(10u);
    CHECK(closes == 1u);

    CASE("a link that ends takes its half-received SMP packet along, while the loop still sees the link");
    partial_drops = 0u;
    host_leaves();
    CHECK(partial_drops == 1u);

    CASE("what is left of the last owner keeps a claim out");
    check_teardown();

    CASE("the next host has its own two minutes");
    open_link();
    check_closes_at_limit(0u);

    CASE("nobody connected: nothing to close");
    host_leaves();
    closes = 0u;
    pass_after(10u * OD_BLE_IDLE_TIMEOUT_MS);
    CHECK(closes == 0u);

    CASE("a command starts the two minutes again, also one that is answered with an error");
    for (unsigned i = 0u; i < sizeof uses / sizeof uses[0]; ++i) {
        open_link();
        for (unsigned n = 0u; n < 5u; ++n) frame_after(OD_BLE_IDLE_TIMEOUT_MS - 1u, uses[i]);
        CHECK(closes == 0u);
        check_closes_at_limit(0u);
    }

    CASE("a host that only polls, or was never let in, loses the link");
    for (unsigned i = 0u; i < sizeof polls / sizeof polls[0]; ++i) {
        open_link();
        for (uint32_t ms = 2000u; ms < OD_BLE_IDLE_TIMEOUT_MS; ms += 2000u) frame_after(2000u, polls[i]);
        CHECK(closes == 0u);
        frame_after(2000u, polls[i]);
        CHECK(closes == 1u);
    }

    CASE("a command that arrives in the last moment, after the pipe was served, counts; a poll does not");
    for (unsigned i = 0u; i < sizeof uses / sizeof uses[0]; ++i) {
        frame_in_last_ms(uses[i]);
        CHECK(closes == 0u);
        check_closes_at_limit(0u);
    }
    for (unsigned i = 0u; i < sizeof polls / sizeof polls[0]; ++i) {
        frame_in_last_ms(polls[i]);
        CHECK(closes == 1u);
    }

    CASE("a command that waits because its answer cannot be sent does not keep the link");
    open_link();
    frame_after(1000u, OD_FRAME_DEFERRED);
    check_closes_at_limit(1000u);

    CASE("a firmware update sends no OpenDisplay command and keeps the link");
    open_link();
    for (unsigned n = 0u; n < 600u; ++n) {
        update_command();
        pass_after(1000u);
    }
    CHECK(closes == 0u);
    check_closes_at_limit(1000u);

    CASE("a claim keeps the link while its code is on the display, and two minutes after it");
    struct od_bc_controller claim = { 0 };

    open_link();
    claim.owner.instance = od_claim_app_link_id(true);
    od_claim_app_reserve(&claim);
    pass_after(5u * OD_BLE_IDLE_TIMEOUT_MS);
    od_claim_app_rebase(claim.owner.instance, fake_k_uptime_ms);
    od_claim_app_reserve(NULL);
    CHECK(closes == 0u);
    check_closes_at_limit(0u);

    CASE("the same for a claim that fails and cannot draw the picture again");
    open_link();
    claim.owner.instance = od_claim_app_link_id(true);
    od_claim_app_reserve(&claim);
    pass_after(5u * OD_BLE_IDLE_TIMEOUT_MS);
    od_claim_app_reserve(NULL);
    pass_after(0u);
    CHECK(closes == 0u);
    check_closes_at_limit(0u);

    CASE("the end of a claim gives nothing to a host that connected after its own had left");
    open_link();
    claim.owner.instance = od_claim_app_link_id(true);
    od_claim_app_reserve(&claim);
    host_changes();
    pass_after(30000u);
    od_claim_app_reserve(NULL);
    CHECK(closes == 0u);
    check_closes_at_limit(30000u);

    CASE("a start picture that is still being drawn keeps the link");
    open_link();
    boot_screen_drawing = true;
    pass_after(2u * OD_BLE_IDLE_TIMEOUT_MS);
    CHECK(closes == 0u);
    boot_screen_drawing = false;
    pass_after(0u);
    CHECK(closes == 1u);

    unsigned at;

    CASE("a host that connects while the loop looks has its own two minutes");
    for (at = 0u;; ++at) {
        host_leaves();
        pass_after(2u * OD_BLE_IDLE_TIMEOUT_MS);
        closes = 0u;
        if (!pass_with(host_connects, at)) break;
        CHECK(closes == 0u);
        check_closes_at_limit(0u);
    }
    CHECK(at != 0u);

    CASE("so has the next one, when the host before leaves at that moment");
    for (at = 0u;; ++at) {
        open_link();
        fake_k_uptime_ms += OD_BLE_IDLE_TIMEOUT_MS;
        if (!pass_with(host_changes, at)) break;
        CHECK(closes == 0u);
        check_closes_at_limit(0u);
    }
    CHECK(at != 0u);

    CASE("an update command keeps the link until the loop has decided");
    for (at = 0u;; ++at) {
        open_link();
        fake_k_uptime_ms += OD_BLE_IDLE_TIMEOUT_MS;
        if (!pass_with(late_update_command, at)) break;
        CHECK(closes == (locks_before_update != 0u));
    }
    CHECK(at != 0u);

    CASE("the clock wraps after 49.7 days");
    fake_k_uptime_ms = UINT32_MAX - 1000u;
    open_link();
    check_closes_at_limit(0u);

    return OD_CHECK_REPORT("nordic_idle_link");
}
