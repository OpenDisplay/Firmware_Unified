#include "od_rtk_power.h"

#include "od_rtk_log.h"
#include "od_rtk_target.h"

#include "board.h"
#include "dlps.h"
#include "rtl876x_io_dlps.h"
#include "rtl876x_pinmux.h"
#include "rtl876x_rcc.h"
#include "vector_table.h"

/* Awake after boot, so a host on the debug UART can send "ODDL" without racing the first
 * sleep. */
#define BOOT_UART_WINDOW_MS 30000u
/* A falling edge on RX wakes the chip; the byte that woke it is lost, so the host sends the line
 * again (tools: send "ODDL\n" twice, ~200 ms apart). The chip then stays awake RX_PROBE_MS, and
 * only if a byte of the download line arrives in that time does the window grow to
 * WAKE_UART_WINDOW_MS (from the last such byte, at most RX_WINDOW_MAX_MS after the wake).
 * Anything else on the line -- a cable plugged or pulled, an unpowered adapter holding it low,
 * noise -- costs RX_PROBE_MS. After RX_EMPTY_LIMIT empty wakes in a row the RX wake is left
 * disarmed for RX_BACKOFF_MS, so a line held low cannot keep the chip awake. */
#define WAKE_UART_WINDOW_MS 10000u
#define RX_PROBE_MS         1000u
#define RX_WINDOW_MAX_MS    60000u
#define RX_EMPTY_LIMIT      5u
#define RX_BACKOFF_MS       (10u * 60u * 1000u)

static volatile bool s_allow;
static volatile uint32_t s_wakes;   /* DLPS exits, counted in the exit callback */
static uint32_t s_wakes_logged;
static uint32_t s_wakes_at;
static volatile bool s_uart_woke;
static volatile bool s_rx_armable = true;   /* dlps_enter() may arm the RX wake */
static bool s_window_open = true;
static bool s_window_rx;                    /* the open window follows an RX wake */
static bool s_window_used;                  /* a download-line byte arrived in it */
static uint32_t s_window_until = BOOT_UART_WINDOW_MS;
static uint32_t s_window_limit;
static uint8_t s_empty_wakes;
static uint32_t s_backoff_until;
static bool s_backoff;

#if OD_RTK_DLPS
static PMCheckResult dlps_check(void)
{
    return s_allow ? PM_CHECK_PASS : PM_CHECK_FAIL;
}

/* The UART pads hold their levels in software mode while the block is off; RX becomes a wake
 * pad, low = a start bit. Panel, rail and LED pads are already in software mode at idle. */
static void dlps_enter(void)
{
    Pad_ControlSelectValue(UART_TX_PIN, PAD_SW_MODE);
    Pad_ControlSelectValue(UART_RX_PIN, PAD_SW_MODE);
    Pad_ClearWakeupINTPendingBit(UART_RX_PIN);
    if (s_rx_armable) {
        System_WakeUpPinEnable(UART_RX_PIN, PAD_WAKEUP_POL_LOW, PAD_WK_DEBOUNCE_DISABLE, 0);
    } else {
        System_WakeUpPinDisable(UART_RX_PIN);
    }
}

static void dlps_exit(void)
{
    s_wakes++;
    Pad_ControlSelectValue(UART_TX_PIN, PAD_PINMUX_MODE);
    Pad_ControlSelectValue(UART_RX_PIN, PAD_PINMUX_MODE);
    RCC_PeriphClockCmd(APBPeriph_UART0, APBPeriph_UART0_CLOCK, ENABLE);
#if OD_RTK_UART_DOWNLOAD
    od_rtk_log_dlps_exit();
#endif
}

static void system_isr(void)
{
    if (System_WakeUpInterruptValue(UART_RX_PIN) == SET) {
        Pad_ClearWakeupINTPendingBit(UART_RX_PIN);
        System_WakeUpPinDisable(UART_RX_PIN);
        s_uart_woke = true;
        s_allow = false;
        od_rtk_app_kick();
    }
}
#endif

void od_rtk_power_init(void)
{
#if OD_RTK_DLPS
    (void)RamVectorTableUpdate(System_VECTORn, system_isr);
    dlps_check_cb_reg(dlps_check);
    DLPS_IORegUserDlpsEnterCb(dlps_enter);
    DLPS_IORegUserDlpsExitCb(dlps_exit);
    DLPS_IORegister();
    lps_mode_set(PLATFORM_DLPS_PFM);
    od_rtk_log("od: DLPS on, UART awake %u s after boot, %u s after an RX wake\n",
               (unsigned)(BOOT_UART_WINDOW_MS / 1000u), (unsigned)(WAKE_UART_WINDOW_MS / 1000u));
#else
    od_rtk_log("od: DLPS off\n");
#endif
}

uint32_t od_rtk_power_wakes(void)
{
    return s_wakes;
}

void od_rtk_power_allow(bool allow)
{
    s_allow = allow;
}

/* "od: dlps entered" at the first wake from DLPS, then the wake count every 10 minutes. */
#define WAKE_LOG_MS (10u * 60u * 1000u)

void od_rtk_power_log(uint32_t now_ms)
{
    const uint32_t wakes = s_wakes;

    if (s_wakes_logged == 0u && wakes != 0u) {
        od_rtk_log("od: dlps entered\n");
        s_wakes_logged = wakes;
        s_wakes_at = now_ms;
    } else if (s_wakes_logged != 0u && (uint32_t)(now_ms - s_wakes_at) >= WAKE_LOG_MS) {
        od_rtk_log("od: dlps wakes %lu in %lu s\n", (unsigned long)(wakes - s_wakes_logged),
                   (unsigned long)((now_ms - s_wakes_at) / 1000u));
        s_wakes_logged = wakes;
        s_wakes_at = now_ms;
    }
}

uint32_t od_rtk_power_uart_wait(uint32_t now_ms)
{
    if (!s_window_open) {
        return 0xFFFFFFFFu;
    }
    return (int32_t)(s_window_until - now_ms) > 0 ? s_window_until - now_ms + 1u : 1u;
}

bool od_rtk_power_uart_window(uint32_t now_ms)
{
#if !OD_RTK_UART_DOWNLOAD
    /* Nothing listens on RX without the download trigger. */
    (void)now_ms;
    s_rx_armable = false;
    return false;
#else
    if (s_uart_woke) {
        s_uart_woke = false;
        if (!s_window_open) {
            s_window_open = true;
            s_window_rx = true;
            s_window_used = false;
            s_window_until = now_ms + RX_PROBE_MS;
            s_window_limit = now_ms + RX_WINDOW_MAX_MS;
        }
    }
    if (s_window_open && od_rtk_log_rx_seen()) {
        uint32_t until = now_ms + WAKE_UART_WINDOW_MS;

        if (s_window_rx && (int32_t)(until - s_window_limit) > 0) {
            until = s_window_limit;
        }
        if ((int32_t)(until - s_window_until) > 0) {
            s_window_until = until;
        }
        s_window_used = true;
    }
    if (s_window_open && (int32_t)(now_ms - s_window_until) >= 0) {
        s_window_open = false;
        od_rtk_log_rx_reset();
        if (s_window_rx && !s_window_used) {
            if (++s_empty_wakes >= RX_EMPTY_LIMIT) {
                s_empty_wakes = 0u;
                s_backoff = true;
                s_backoff_until = now_ms + RX_BACKOFF_MS;
                od_rtk_log("od: RX wake disarmed for %u s: the line woke the chip %u times "
                           "without a download line\n", (unsigned)(RX_BACKOFF_MS / 1000u),
                           (unsigned)RX_EMPTY_LIMIT);
            }
        } else {
            s_empty_wakes = 0u;
        }
        s_window_rx = false;
    }
    if (s_backoff && (int32_t)(now_ms - s_backoff_until) >= 0) {
        s_backoff = false;
    }
    s_rx_armable = !s_backoff;
    return s_window_open;
#endif
}
