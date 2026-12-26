/* Boot and the app task, after the SDK's peripheral sample: GAP and the GATT service are set up
 * before the scheduler starts; the one app task starts the upper stack and then handles its
 * messages and the OpenDisplay pumps. No SMP. */
#include "od_rtk_ble.h"
#include "od_rtk_crypto_backend.h"
#include "od_rtk_flash.h"
#include "od_rtk_log.h"
#include "od_rtk_ota.h"
#include "od_rtk_power.h"
#include "od_rtk_store.h"
#include "od_rtk_target.h"

#include "od_boot_app.h"
#include "od_cfg_index.h"
#include "od_claim_app.h"
#include "od_claim_mode.h"
#include "od_hal_reset.h"
#include "od_hal_time.h"
#include "od_led.h"
#include "od_sec2.h"
#include "od_sec2_app.h"

#include "app_msg.h"
#include "gap.h"
#include "gap_le.h"
#include "os_msg.h"
#include "os_sched.h"
#include "os_task.h"
#include "test_mode.h"

#define APP_TASK_PRIORITY   1
/* Bytes, from the heap. Stack callbacks, dispatch, the SEC2 handlers and vsnprintf all run on
 * this stack; 8 KB is what the reference firmware on this tag runs with. */
#define APP_TASK_STACK_SIZE (8u * 1024u)

#define LOOP_CLAIM_MS 1000u

#define MAX_NUMBER_OF_GAP_MESSAGE   0x20
#define MAX_NUMBER_OF_IO_MESSAGE    0x20
#define MAX_NUMBER_OF_EVENT_MESSAGE (MAX_NUMBER_OF_GAP_MESSAGE + MAX_NUMBER_OF_IO_MESSAGE)

/* An event of this target's own on the event queue: wakes the app task for a loop pass. */
#define EVENT_OD_KICK 0x80u

static void *s_app_task;
static void *s_evt_queue;
static void *s_io_queue;

void od_rtk_app_kick(void)
{
    uint8_t event = EVENT_OD_KICK;

    if (s_evt_queue != NULL) {
        (void)os_msg_send(s_evt_queue, &event, 0);
    }
}

static void od_boot(void)
{
    struct od_security_boot_report rep;
    bool loaded;

    od_rtk_hal_boot();
    od_rtk_log("od: reset cause 0x%03lX, vbat %u mV, die %d C\n",
               (unsigned long)od_hal_reset_cause(), (unsigned)od_rtk_battery_mv(),
               (int)od_rtk_chip_temperature_c());
    od_rtk_flash_report();
    od_rtk_store_report();
    loaded = od_rtk_config_load();
    {
        const int rc = od_rtk_random_boot();

        if (rc == OD_RTK_RNG_NO_TRNG) {
            od_rtk_log("od: rng unavailable: the TRNG failed its start-up test\n");
        } else if (rc == OD_RTK_RNG_STORE_REFUSED) {
            od_rtk_log("od: rng seeded (TRNG start-up test passed), the store refused the new seed\n");
        } else {
            od_rtk_log("od: rng seeded (TRNG start-up test passed), seed persisted\n");
        }
    }
    od_security_boot(od_sec2_app_security(), loaded, false, &rep);
    (void)rep;
    (void)od_cfg_index_build();
    od_rtk_display_init();
    od_rtk_led_init();
    od_rtk_board_idle_init();
    od_rtk_display_request_boot();
}

static void handle_io_msg(T_IO_MSG *msg)
{
    if (msg->type == IO_MSG_TYPE_BT_STATUS) {
        od_rtk_ble_handle_gap_msg(msg);
    }
}

static void app_task(void *param)
{
    uint32_t wait_ms = 0u;
    uint8_t event;

    (void)param;
    os_msg_queue_create(&s_io_queue, MAX_NUMBER_OF_IO_MESSAGE, sizeof(T_IO_MSG));
    os_msg_queue_create(&s_evt_queue, MAX_NUMBER_OF_EVENT_MESSAGE, sizeof(uint8_t));
    gap_start_bt_stack(s_evt_queue, s_io_queue, MAX_NUMBER_OF_GAP_MESSAGE);

    od_boot();
    od_rtk_log("od: app task up\n");

    for (;;) {
        const bool got = os_msg_recv(s_evt_queue, &event, wait_ms);

        /* Awake for whatever this pass does; sleep is allowed again only below. */
        od_rtk_power_allow(false);
        if (got) {
            if (event == EVENT_OD_KICK) {
                /* only the loop pass below */
            } else if (event == EVENT_IO_TO_APP) {
                T_IO_MSG io;
                if (os_msg_recv(s_io_queue, &io, 0)) {
                    handle_io_msg(&io);
                }
            } else {
                gap_handle_msg(event);
            }
        }
        (void)od_claim_app_now_ms(); /* at least once per uptime wrap */
        od_claim_mode_tick();
        wait_ms = od_rtk_ble_loop(od_hal_uptime_ms());
        od_rtk_display_service();
        {
            const uint32_t led_ms = od_rtk_led_service(od_hal_uptime_ms());
            if (led_ms < wait_ms) {
                wait_ms = led_ms;
            }
        }
        if (!od_rtk_display_idle() && wait_ms > 100u) {
            wait_ms = 100u;
        }
        /* The power-cycle count writes at T_ARM and T_CLEAR after boot, and claim mode keeps
         * its own deadlines: tick often enough for both. */
        if (od_hal_uptime_ms() < OD_CM_T_CLEAR_MS + 500u && wait_ms > 250u) {
            wait_ms = 250u;
        } else if (od_claim_mode_active() && wait_ms > LOOP_CLAIM_MS) {
            wait_ms = LOOP_CLAIM_MS;
        }
#if OD_RTK_UART_DOWNLOAD
        /* Seen within one loop pass, so at most wait_ms after the line arrives. */
        if (od_rtk_log_download_requested()) {
            od_rtk_log_enter_download();
        }
#endif
        {
            const uint32_t now = od_hal_uptime_ms();
            const bool led_idle = od_rtk_led_service(now) == OD_LED_IDLE;
            const bool uart = od_rtk_power_uart_window(now);

            od_rtk_power_log(now);
            {
                const uint32_t uart_ms = od_rtk_power_uart_wait(now);
                if (uart_ms < wait_ms) {
                    wait_ms = uart_ms;
                }
            }

            od_rtk_power_allow(od_rtk_ble_idle() && od_rtk_display_idle() && led_idle && !uart);
        }
    }
}

int main(void)
{
    /* A download session the loader did not end with its own reboot leaves the ROM's HCI-mode
     * flag set, and it survives a pin reset: clear it so the next reset boots this image. */
    const bool hci_flag = check_hci_mode_flag();

    if (hci_flag) {
        set_hci_mode_flag(false);
    }
    od_rtk_log_init();
    od_rtk_log("\nod: OpenDisplay %u.%u.%u %s (%s) fw_target 0x%02X booting\n",
               (unsigned)OD_FW_MAJOR, (unsigned)OD_FW_MINOR, (unsigned)OD_FW_PATCH, OD_BUILD_ID,
               od_boot_app_build_id(), (unsigned)OD_IDENT_TARGET);
    if (hci_flag) {
        od_rtk_log("od: cleared a leftover download-mode flag\n");
    }
    /* A staged update is installed here, before the OS and the BLE stack use the flash. */
    od_rtk_install_boot();
    le_gap_init(APP_MAX_LINKS);
    gap_lib_init();
    od_rtk_ble_init();
    od_rtk_power_init();
    os_task_create(&s_app_task, "app", app_task, NULL, APP_TASK_STACK_SIZE, APP_TASK_PRIORITY);
    os_sched_start();
    return 0;
}
