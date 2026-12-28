/* nordic_update: an unclaimed Nordic display takes an update from anyone in range, a claimed one
 * only after ENTER_DFU. The production functions of opendisplay_ble.c over a stand-in for MCUmgr,
 * MCUboot and the Bluetooth stack. */
#include "od_check.h"

#include "od_claim_app.h"
#include "od_log.h"
#include "od_sec2.h"
#include "od_smp_lock.h"

#include <errno.h>
#include <string.h>

#define CONFIG_MCUMGR_TRANSPORT_BT_DYNAMIC_SVC_REGISTRATION 1
#define CONFIG_BOOTLOADER_MCUBOOT 1
#define ARG_UNUSED(arg) ((void)(arg))
#define BT_HCI_ERR_REMOTE_USER_TERM_CONN 0x13

enum mgmt_cb_return { MGMT_CB_OK, MGMT_CB_ERROR_RC };
enum { MGMT_EVT_OP_CMD_RECV = 1, MGMT_EVT_OP_CMD_DONE = 2, MGMT_EVT_OP_OS_MGMT_RESET = 4 };
enum { MGMT_ERR_EBUSY = 10, MGMT_ERR_EACCESSDENIED };
enum { BOOT_SWAP_TYPE_NONE = 1, BOOT_SWAP_TYPE_TEST, BOOT_SWAP_TYPE_PERM, BOOT_SWAP_TYPE_REVERT, BOOT_SWAP_TYPE_FAIL,
       BOOT_SWAP_TYPE_PANIC = 0xff };

struct bt_conn { int unused; };
struct k_work { int unused; };
struct flash_area { size_t fa_size; };

static enum od_sec2_state state;
enum od_sec2_state od_sec2_state(void) { return state; }
static bool erasure_owed;
static bool claim_comes, claim_got_in;   /* the loop thread runs in the middle of the permission check */
bool od_sec2_dfu_needs_unlock(void)
{
    if (claim_comes) {
        claim_comes = false;
        claim_got_in = od_claim_app_update_hold(true);
    }
    return state != OD_SEC2_UNCLAIMED || erasure_owed;
}

static bool registered = true;
static int table_error;
static int smp_bt_register(void) { if (!table_error) registered = true; return table_error; }
static int smp_bt_unregister(void) { if (!table_error) registered = false; return table_error; }

/* What MCUmgr keeps between two commands: the upload it would continue, and half a packet. */
static bool upload_begun, half_packet, sched_locked;
static void img_mgmt_reset_upload(void) { upload_begun = false; }
static void k_sched_lock(void) { sched_locked = true; }
static void k_sched_unlock(void) { sched_locked = false; }
struct bt_gatt_attr { void *user_data; };
struct bt_gatt_ccc_managed_user_data { void (*cfg_changed)(const struct bt_gatt_attr *attr, uint16_t value); };
static void ccc_changed(const struct bt_gatt_attr *attr, uint16_t value);
static struct bt_gatt_ccc_managed_user_data smp_ccc = { ccc_changed };
static const struct bt_gatt_attr smp_attrs[] = { { NULL }, { &smp_ccc } };
static void ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
    CHECK(attr == &smp_attrs[1] && value == 0 && sched_locked);
    half_packet = false;
}
#define SMP_BT_CHR_UUID_VAL 0
#define BT_UUID_DECLARE_128(uuid) NULL
static const struct bt_gatt_attr *bt_gatt_find_by_uuid(const struct bt_gatt_attr *from, uint16_t n, const void *uuid)
{
    CHECK(from == NULL && n == 0 && uuid == NULL);
    return registered ? &smp_attrs[0] : NULL;
}

static int swap_type = BOOT_SWAP_TYPE_NONE, flash_error, open_error;
static unsigned erases;
static const struct flash_area slot1 = { 0x70000 };
static int mcuboot_swap_type(void) { return swap_type; }
static uint8_t flash_img_get_upload_slot(void) { return 1; }
static int flash_area_open(uint8_t id, const struct flash_area **area)
{
    CHECK(id == 1);
    if (open_error) return open_error;
    *area = &slot1;
    return 0;
}
static void flash_area_close(const struct flash_area *area) { CHECK(area == &slot1); }
static int flash_area_flatten(const struct flash_area *area, size_t off, size_t len)
{
    CHECK(area == &slot1 && off + len == slot1.fa_size && len == 4096);
    if (flash_error) return flash_error;
    ++erases;
    swap_type = BOOT_SWAP_TYPE_NONE;
    return 0;
}

static unsigned drops;
static int bt_conn_disconnect(struct bt_conn *conn, int reason) { (void)conn; (void)reason; ++drops; return 0; }
static uint32_t k_uptime_get_32(void) { return 1000; }
static unsigned stamps;
static void opendisplay_ble_stamp_activity(void) { ++stamps; }

static struct bt_conn link, *s_conn = &link;
static bool s_ota_unlocked, s_smp_visible = true;
static uint32_t s_link_opens = 1, s_link_closes, s_unlock_opens;
static volatile uint8_t s_unlock_pending;
static struct od_smp_lock s_smp_lock;

#include "nordic_update.inc"

/* One SMP command as the worker runs it. 0: it reached its handler. */
static int command(void)
{
    int32_t rc = 0;
    uint16_t group = 0;
    bool more = false;

    (void)smp_guard(MGMT_EVT_OP_CMD_RECV, MGMT_CB_OK, &rc, &group, &more, NULL, 0);
    (void)smp_guard(MGMT_EVT_OP_CMD_DONE, MGMT_CB_OK, &rc, &group, &more, NULL, 0);
    return rc;
}

int main(void)
{
    CASE("unclaimed: the service is there and its commands run, ENTER_DFU leaves no unlock");
    od_smp_sync();
    CHECK(registered && command() == 0);
    dfu_work_handler(NULL);
    CHECK(drops == 1 && !s_ota_unlocked && !s_unlock_pending);

    CASE("a claim: no command, and an image marked for the next boot is not started");
    for (int type = BOOT_SWAP_TYPE_TEST; type <= BOOT_SWAP_TYPE_PERM; ++type) {
        erases = 0;
        swap_type = type;
        CHECK(od_claim_app_update_hold(true));
        CHECK(command() == MGMT_ERR_EBUSY && command() == MGMT_ERR_EBUSY);   /* a refused one frees nothing */
        CHECK(erases == 1 && swap_type == BOOT_SWAP_TYPE_NONE);
        CHECK(od_claim_app_update_hold(false) && command() == 0);
    }

    CASE("a claim drops the upload and the half packet of whoever was there before");
    upload_begun = half_packet = true;
    CHECK(od_claim_app_update_hold(true) && !upload_begun && !half_packet && !sched_locked);
    CHECK(od_claim_app_update_hold(false));

    CASE("a mark that cannot be removed keeps the claim out");
    swap_type = BOOT_SWAP_TYPE_TEST;
    flash_error = -EIO;
    CHECK(!od_claim_app_update_hold(true) && command() == 0);
    flash_error = 0;
    open_error = -ENODEV;
    CHECK(!od_claim_app_update_hold(true) && command() == 0);
    open_error = 0;

    CASE("so does a mark that cannot be read");
    static const int unread[] = { -EIO, BOOT_SWAP_TYPE_FAIL, BOOT_SWAP_TYPE_PANIC };
    for (unsigned i = 0; i < sizeof unread / sizeof unread[0]; ++i) {
        swap_type = unread[i];
        CHECK(!od_claim_app_update_hold(true) && command() == 0);
    }

    CASE("an image on trial keeps its way back");
    erases = 0;
    swap_type = BOOT_SWAP_TYPE_REVERT;
    CHECK(od_claim_app_update_hold(true) && erases == 0);
    CHECK(od_claim_app_update_hold(false));

    CASE("a command that runs keeps the claim out, also one that starts at the same moment");
    int32_t rc = 0;
    uint16_t group = 0;
    bool more = false;
    claim_comes = upload_begun = half_packet = true;
    CHECK(smp_guard(MGMT_EVT_OP_CMD_RECV, MGMT_CB_OK, &rc, &group, &more, NULL, 0) == MGMT_CB_OK);
    CHECK(!claim_comes && !claim_got_in && !od_claim_app_update_hold(true));
    CHECK(upload_begun && half_packet);   /* the loop must not wait for the upload's mutex */
    (void)smp_guard(MGMT_EVT_OP_CMD_DONE, MGMT_CB_OK, &rc, &group, &more, NULL, 0);
    CHECK(od_claim_app_update_hold(true) && od_claim_app_update_hold(false));

    CASE("a restart that is refused does not keep the claim out for good");
    CHECK(smp_guard(MGMT_EVT_OP_CMD_RECV, MGMT_CB_OK, &rc, &group, &more, NULL, 0) == MGMT_CB_OK);
    state = OD_SEC2_CLAIMED;
    CHECK(smp_guard(MGMT_EVT_OP_OS_MGMT_RESET, MGMT_CB_OK, &rc, &group, &more, NULL, 0) == MGMT_CB_ERROR_RC);
    CHECK(rc == MGMT_ERR_EACCESSDENIED);
    (void)smp_guard(MGMT_EVT_OP_CMD_DONE, MGMT_CB_OK, &rc, &group, &more, NULL, 0);
    state = OD_SEC2_UNCLAIMED;

    CASE("a restart that is under way keeps the claim out until it happens");
    CHECK(smp_guard(MGMT_EVT_OP_CMD_RECV, MGMT_CB_OK, &rc, &group, &more, NULL, 0) == MGMT_CB_OK);
    CHECK(smp_guard(MGMT_EVT_OP_OS_MGMT_RESET, MGMT_CB_OK, &rc, &group, &more, NULL, 0) == MGMT_CB_OK);
    (void)smp_guard(MGMT_EVT_OP_CMD_DONE, MGMT_CB_OK, &rc, &group, &more, NULL, 0);
    CHECK(od_smp_pending() && !od_claim_app_update_hold(true) && command() == MGMT_ERR_EBUSY);
    CHECK(od_smp_transition(OD_SMP_RESET, OD_SMP_IDLE));   /* the display is up again */

    CASE("claimed: the table stays as it is for the link that claimed, but no command runs");
    CHECK(!od_smp_update_running(2000u + OD_SMP_QUIET_MS));   /* the commands above are long ago */
    CHECK(od_claim_app_update_hold(true));
    smp_lock_service();
    CHECK(registered && command() == MGMT_ERR_EBUSY);
    state = OD_SEC2_CLAIMED;
    CHECK(od_claim_app_update_hold(false));
    smp_lock_service();
    stamps = 0;
    CHECK(registered && command() == MGMT_ERR_EACCESSDENIED && stamps == 0);   /* no activity */
    CHECK(!od_smp_update_running(k_uptime_get_32()));                          /* and no update */

    CASE("the service goes when that link does, and is tried again if that fails");
    s_conn = NULL;
    table_error = -EIO;
    smp_lock_service();
    CHECK(registered && command() == MGMT_ERR_EACCESSDENIED);
    table_error = 0;
    smp_lock_service();
    CHECK(!registered && command() == MGMT_ERR_EACCESSDENIED);
    smp_drop_partial();   /* a link that ends while the service is hidden */
    s_conn = &link;

    CASE("claimed: ENTER_DFU opens it for the next connection only");
    dfu_work_handler(NULL);
    CHECK(registered && command() == 0 && stamps == 2);

    CASE("the unlock ends with a release or a lock on the same link");
    state = OD_SEC2_LOCKED;
    CHECK(command() == MGMT_ERR_EACCESSDENIED);
    state = OD_SEC2_UNCLAIMED;
    erasure_owed = true;
    CHECK(command() == MGMT_ERR_EACCESSDENIED);
    erasure_owed = false;
    state = OD_SEC2_CLAIMED;
    CHECK(command() == 0);

    CASE("it lasts for one connection");
    ++s_link_closes;
    ++s_link_opens;
    smp_lock_service();
    CHECK(registered);
    ++s_link_closes;
    s_conn = NULL;
    smp_lock_service();
    CHECK(!registered && command() == MGMT_ERR_EACCESSDENIED);

    CASE("the state changes without a claim: the service follows");
    state = OD_SEC2_UNCLAIMED;
    smp_lock_service();
    CHECK(registered && command() == 0);
    return OD_CHECK_REPORT("nordic_update");
}
