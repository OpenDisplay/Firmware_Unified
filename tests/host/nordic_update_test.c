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
enum { BOOT_SWAP_TYPE_NONE = 1, BOOT_SWAP_TYPE_TEST, BOOT_SWAP_TYPE_PERM, BOOT_SWAP_TYPE_REVERT };

struct bt_conn { int unused; };
struct k_work { int unused; };
struct flash_area { size_t fa_size; };

static enum od_sec2_state state;
enum od_sec2_state od_sec2_state(void) { return state; }
bool od_sec2_dfu_needs_unlock(void) { return state != OD_SEC2_UNCLAIMED; }

static bool registered = true;
static int smp_bt_register(void) { registered = true; return 0; }
static int smp_bt_unregister(void) { registered = false; return 0; }

static int swap_type = BOOT_SWAP_TYPE_NONE, flash_error;
static unsigned erases;
static const struct flash_area slot1 = { 0x70000 };
static int mcuboot_swap_type(void) { return swap_type; }
static uint8_t flash_img_get_upload_slot(void) { return 1; }
static int flash_area_open(uint8_t id, const struct flash_area **area)
{
    CHECK(id == 1);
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
static void opendisplay_ble_stamp_activity(void) { }

static struct bt_conn link, *s_conn = &link;
static bool s_ota_unlocked, s_update_hold, s_smp_visible = true;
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

    CASE("a claim: no service, no command, and an image marked for the next boot is not started");
    for (int type = BOOT_SWAP_TYPE_TEST; type <= BOOT_SWAP_TYPE_PERM; ++type) {
        erases = 0;
        swap_type = type;
        CHECK(od_claim_app_update_hold(true));
        CHECK(!registered && command() == MGMT_ERR_EBUSY);
        CHECK(erases == 1 && swap_type == BOOT_SWAP_TYPE_NONE);
        CHECK(od_claim_app_update_hold(false) && registered);
    }

    CASE("a mark that cannot be removed keeps the claim out");
    swap_type = BOOT_SWAP_TYPE_TEST;
    flash_error = -EIO;
    CHECK(!od_claim_app_update_hold(true));
    flash_error = 0;
    smp_lock_service();
    CHECK(registered && command() == 0);

    CASE("an image on trial keeps its way back");
    erases = 0;
    swap_type = BOOT_SWAP_TYPE_REVERT;
    CHECK(od_claim_app_update_hold(true) && erases == 0);

    CASE("claimed: the service stays away, and a peer that still has it is refused");
    state = OD_SEC2_CLAIMED;
    CHECK(od_claim_app_update_hold(false) && !registered);
    CHECK(command() == MGMT_ERR_EACCESSDENIED);

    CASE("claimed: ENTER_DFU opens it for the next connection only");
    dfu_work_handler(NULL);
    CHECK(registered && command() == 0);
    ++s_link_closes;
    ++s_link_opens;
    smp_lock_service();
    CHECK(registered);
    ++s_link_closes;
    smp_lock_service();
    CHECK(!registered && command() == MGMT_ERR_EACCESSDENIED);

    CASE("the state changes without a claim: the service follows");
    state = OD_SEC2_UNCLAIMED;
    smp_lock_service();
    CHECK(registered && command() == 0);
    return OD_CHECK_REPORT("nordic_update");
}
