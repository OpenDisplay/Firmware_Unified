/* nordic_sec2_app_test.c -- targets/nordic-zephyr/src/od_sec2_app.c, the PRODUCTION file,
 * against fake Zephyr seams.
 *
 * THE UID IS WIRE-VISIBLE. It is the KDF context of every SEC2 key, so which bytes and in what
 * order decides which device a host thinks it is talking to; a change here strands every claimed
 * device. SECURITY_V2 4.3 fixes it as the first eight bytes hwinfo writes, in buffer order. The
 * expectations are hand-written, not taken from the code.
 */

#include "od_ble_claim.h"
#include "od_claim_app.h"
#include "od_hal_radio.h"
#include "opendisplay_ble.h"
#include "opendisplay_pipe.h"
#include <errno.h>
#include "od_sec2_app.h"
#include "od_sec2_wire.h"

#include "od_config.h"
#include "opendisplay_structs.h"
#include "zephyr/drivers/hwinfo.h"
#include "zephyr/kernel.h"

#include <stdio.h>
#include <string.h>

static unsigned g_checks;
static unsigned g_failures;
static const char *g_case = "(none)";

#define CHECK(cond)                                                            \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            ++g_failures;                                                      \
            printf("FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, g_case, #cond); \
        }                                                                      \
    } while (0)

#define CASE(name) (g_case = (name))

/* --------------------------------------------------------------------------------- the fakes --- */

static uint8_t g_hw_id[8];
static size_t  g_hw_len = 8u;
static int     g_hw_rc;              /* negative to make hwinfo fail */

int hwinfo_get_device_id(uint8_t *buffer, size_t length)
{
    size_t n = (g_hw_len < length) ? g_hw_len : length;

    if (g_hw_rc < 0) {
        return g_hw_rc;
    }
    if (buffer != NULL && n != 0u) {
        memcpy(buffer, g_hw_id, n);
    }
    return (int)n;
}

uint32_t fake_k_uptime_ms;
uint32_t k_uptime_get_32(void) { return fake_k_uptime_ms; }

static struct SecurityConfig g_sec_cfg;
static const struct SecurityConfig *g_sec_ptr;
static struct od_config g_cfg;

const struct SecurityConfig *od_get_parsed_security(void) { return g_sec_ptr; }
const struct od_config *opendisplay_get_global_config(void) { return &g_cfg; }
const struct od_config *od_ident_app_config(void) { return &g_cfg; }

/* od_advert_state.c also holds od_advert_device_state_now(); its security inputs are not what
 * this suite tests, so they are stubbed rather than pulling od_sec2 and its HALs in. */
bool od_claim_mode_active(void) { return false; }
bool od_sec2_needs_session(void) { return false; }

/* The APP_EPD config index is not compiled here: "has drive data" is scripted. */
static bool g_drive_data = true;
bool od_cfg_has_drive_data(uint8_t instance, uint8_t color_scheme)
{
    (void)instance;
    (void)color_scheme;
    return g_drive_data;
}

/* ----------------------------------------------------------------------------------- cases --- */

static void test_uid(void)
{
    static const uint8_t ID[8] = { 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80 };
    uint8_t uid[8];

    CASE("the uid is hwinfo's eight bytes, in buffer order");
    memcpy(g_hw_id, ID, 8u);
    g_hw_len = 8u;
    g_hw_rc = 0;
    od_sec2_app_uid(uid);
    CHECK(memcmp(uid, ID, 8u) == 0);

    CASE("a driver that writes fewer bytes leaves zeros, not stack residue");
    g_hw_len = 6u;
    memset(uid, 0x5A, sizeof uid);
    od_sec2_app_uid(uid);
    CHECK(memcmp(uid, ID, 6u) == 0 && uid[6] == 0u && uid[7] == 0u);

    CASE("a failing hwinfo yields the zero uid");
    g_hw_rc = -5;
    memset(uid, 0x5A, sizeof uid);
    od_sec2_app_uid(uid);
    CHECK(uid[0] == 0u && uid[3] == 0u && uid[7] == 0u);
    g_hw_rc = 0;
}

static void test_dflags_and_seams(void)
{
    CASE("no config: no flags");
    memset(&g_cfg, 0, sizeof g_cfg);
    g_sec_ptr = NULL;
    CHECK(od_sec2_app_dflags() == 0u);

    CASE("a loaded config with a panel: HAS_PANEL");
    g_cfg.loaded = true;
    g_cfg.display_count = 1u;
    CHECK(od_sec2_app_dflags() == OD_SEC2_DFLAG_HAS_PANEL);

    CASE("a display without drive packets (needs migration): no HAS_PANEL (SECURITY_V2 5.3.2)");
    g_drive_data = false;
    CHECK(od_sec2_app_dflags() == 0u);
    g_drive_data = true;

    CASE("the reset-pin flag: HAS_RESET_PIN");
    memset(&g_sec_cfg, 0, sizeof g_sec_cfg);
    g_sec_cfg.flags = OD_SECURITY_FLAG_RESET_PIN_ENABLED;
    g_sec_ptr = &g_sec_cfg;
    CHECK(od_sec2_app_dflags() == (OD_SEC2_DFLAG_HAS_PANEL | OD_SEC2_DFLAG_HAS_RESET_PIN));
    CHECK(od_sec2_app_security() == &g_sec_cfg);

    CASE("the clock is the kernel uptime");
    fake_k_uptime_ms = 0xFFFFFFFFu;
    CHECK(od_sec2_app_now_ms() == 0xFFFFFFFFu);
}

/* od_sec2_app_display_busy()'s two predicates live in files this suite does not compile. */
bool od_xfer_active(void) { return false; }
bool od_display_active(void) { return false; }

static uint32_t tag = 3, instance = 7;
static uint16_t mtu;
static unsigned locked, sends;
static int result;
static bool delayed, reset, disconnect;
static uint64_t now;
static struct od_bc_controller claim;
static struct k_work *queued;

uint32_t od_pipe_conn_gen(void) { return tag; }
uint32_t od_claim_app_link_id(bool verify) { (void)verify; return instance; }
uint64_t od_claim_app_now_ms(void) { return now; }
bool od_claim_app_teardown_pending(void) { return reset; }
const struct od_bc_controller *opendisplay_ble_reservation(void)
{
    return claim.active ? &claim : NULL;
}
uint16_t opendisplay_ble_pipe_mtu(uint32_t id) { return id == tag ? mtu : 0; }
void k_sched_lock(void) { ++locked; }
void k_sched_unlock(void) { --locked; }
int k_work_submit(struct k_work *job)
{
    if (disconnect) ++tag;
    if (delayed) queued = job;
    else job->run(job);
    return 1;
}
int opendisplay_ble_pipe_notify(const uint8_t *data, uint16_t len)
{
    CHECK(locked && data && len == 22);
    ++sends;
    return result;
}

static od_radio_result_t send_reply(void)
{
    uint8_t frame[22] = {0};
    return od_hal_radio_send(OD_ORIGIN_BLE, tag, frame, sizeof frame);
}

static void test_transport(void)
{
    CASE("only a subscribed current bearer supplies ATT capacity");
    const uint16_t sizes[] = {0, 23, 88, 89, 103, 104, 256};
    const uint16_t limits[] = {0, 20, 85, 86, 100, 101, 244};
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; ++i) {
        mtu = sizes[i];
        struct od_sec2_link link = od_sec2_app_link(tag);
        CHECK(link.mtu == mtu && link.write == limits[i] && link.notify == limits[i]);
        CHECK(!od_sec2_app_link(tag + 1).notify);
    }
    CASE("ordinary login and retry classification");
    mtu = 89;
    CHECK(send_reply() == OD_RADIO_SENT);
    result = -ENOMEM;
    CHECK(send_reply() == OD_RADIO_RETRY);
    result = -EIO;
    CHECK(send_reply() == OD_RADIO_ERROR);
    result = 0;
    CASE("a withdrawn offer cannot send when the workqueue catches up");
    delayed = true;
    CHECK(send_reply() == OD_RADIO_RETRY && od_claim_app_released(tag));
    delayed = false;
    queued->run(queued);
    CHECK(sends == 3);
    CASE("recheck expiry, link, teardown and capacity in the worker");
    claim.active = true;
    claim.owner = (struct od_bc_link){tag, instance};
    claim.challenge.admitted = UINT32_MAX;
    now = claim.challenge.admitted + 179999;
    mtu = 104;
    CHECK(send_reply() == OD_RADIO_SENT && od_claim_app_released(tag));
    ++now;
    CHECK(send_reply() == OD_RADIO_ERROR);
    --now;
    reset = true;
    CHECK(send_reply() == OD_RADIO_ERROR);
    reset = false;
    mtu = 103;
    CHECK(send_reply() == OD_RADIO_ERROR);
    mtu = 0;
    CHECK(send_reply() == OD_RADIO_ERROR);
    mtu = 104;
    ++instance;
    CHECK(send_reply() == OD_RADIO_ERROR);
    --instance;
    disconnect = true;
    CHECK(send_reply() == OD_RADIO_GONE);
    CHECK(sends == 4 && !locked);
    CASE("post-handoff session is independent of the claim clock");
    disconnect = false;
    claim.challenge.phase = OD_BC_CLEANUP;
    ++now;
    CHECK(send_reply() == OD_RADIO_SENT);
}

int main(void)
{
    test_transport();
    test_uid();
    test_dflags_and_seams();
    printf("nordic_sec2_app: %u checks, %u failures\n", g_checks, g_failures);
    return (g_failures == 0u) ? 0 : 1;
}
