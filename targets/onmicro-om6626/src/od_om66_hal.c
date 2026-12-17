/* Board bring-up, the log UART, time and the hardware watchdog. */
#include "od_om66_sdk.h"
#include "od_om66_target.h"
#include "od_om66_flash.h"
#include "od_om66_mac.h"
#include "od_om66_store.h"

#include "od_hal_log.h"
#include "od_hal_reset.h"
#include "od_hal_time.h"

#include <stdbool.h>
#include <string.h>

/* The log UART is the ROM ISP's: GPIO5 TX (the board's "PIO7_TX" pad), GPIO6 RX. */
#define OD_OM66_LOG_PAD     5
#define OD_OM66_LOG_BAUD    115200u
#define OD_OM66_LOG_TMO_MS  100u
/* The SlideTag's panel lines (the stock firmware's epd_gpio_init table). They are left as reset
 * put them, not pulled: a pull on the panel's power-enable or reset line is a state the stock
 * firmware never puts the panel in. */
#define OD_OM66_PANEL_PIN_MASK ((1u << 9) | (1u << 10) | (1u << 16) | (1u << 17) | (1u << 18) | (1u << 19))
/* Long enough for a full-screen Spectra 6 refresh between two feeds of the main loop. */
#define OD_OM66_WDT_MS      30000u

static bool s_log_open;

void od_om66_hal_boot(void)
{
    static const pin_config_t pins[] = {
        {OD_OM66_LOG_PAD, {PINMUX_PAD5_UART1_TX_CFG}, PMU_PIN_MODE_PP, PMU_PIN_DRIVER_CURRENT_NORMAL},
    };

    drv_pmu_dcdc_enable(true);
    drv_pmu_select_32k(PMU_32K_SEL_RC);
    /* Unused pins held in a defined state, as the vendor EVB does; the panel lines excepted. */
    drv_pmu_pin_mode_set(PMU_PIN_ALL_MASK & ~OD_OM66_PANEL_PIN_MASK, PMU_PIN_MODE_PU);
    drv_pmu_pin_driven_current_set(PMU_PIN_ALL_MASK, PMU_PIN_DRIVER_CURRENT_NORMAL);
    drv_pin_init(pins, sizeof(pins) / sizeof(pins[0]));
    /* The panel and button pins are driven through the GPIO block's registers directly
     * (od_om66_display.c), so its clock is enabled here, as drv_gpio_init would. */
    (void)drv_gpio_control(OM_GPIO0, GPIO_CONTROL_CLK_ENABLE, NULL);

    /* The cycle counter times od_hal_delay_us. */
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0u;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    drv_wdt_init(OD_OM66_WDT_MS);
}

void od_om66_feed_watchdog(void)
{
    drv_wdt_keep_alive();
}

/* ------------------------------------------------------------------------------- time --- */

/* The PMU timer runs at 32768 Hz and wraps after about 36 h; the 64-bit sum below survives the
 * wrap as long as it is read more often than that, which the main loop guarantees. */
uint32_t od_hal_uptime_ms(void)
{
    static uint32_t last;
    static uint64_t ticks;
    uint32_t now;

    OM_CRITICAL_BEGIN();
    now = drv_pmu_timer_cnt_get();
    ticks += (uint32_t)(now - last);
    last = now;
    OM_CRITICAL_END();
    return (uint32_t)((ticks * 125u) >> 12);
}

void od_hal_delay_us(uint32_t us)
{
    const uint32_t start = DWT->CYCCNT;
    const uint32_t cycles = us * (SystemCoreClock / 1000000u);

    while ((uint32_t)(DWT->CYCCNT - start) < cycles) {
    }
}

/* -------------------------------------------------------------------------------- log --- */

void od_hal_log_open(void)
{
    usart_config_t cfg = {
        .baudrate     = OD_OM66_LOG_BAUD,
        .flow_control = USART_FLOW_CONTROL_NONE,
        .data_bit     = USART_DATA_BIT_8,
        .stop_bit     = USART_STOP_BIT_1,
        .parity       = USART_PARITY_NONE,
    };

    if (!s_log_open) {
        s_log_open = drv_usart_init(OM_USART1, &cfg) == OM_ERROR_OK;
    }
}

bool od_hal_log_is_open(void)
{
    return s_log_open;
}

void od_hal_log_write(char *record, size_t len)
{
    if (s_log_open && len != 0u) {
        (void)drv_usart_write(OM_USART1, (const uint8_t *)record, (uint16_t)len, OD_OM66_LOG_TMO_MS);
    }
}

/* drv_usart_write returns once the last byte is in the shift register. */
void od_hal_log_flush(void)
{
}

/* No persistent cycle counter on this target yet: every boot logs as cycle 0. */
uint32_t od_hal_log_cycle_count(void)
{
    return 0u;
}

/* ------------------------------------------------------------------------------ reset --- */

/* The cause of this boot, read once. The claim gesture counts only boots a person caused, so a
 * software reset (od_hal_reset_reboot sets the PMU's soft-reset flag through drv_pmu_cpu_reset)
 * is checked first and cleared: the SDK's drv_pmu_reboot_reason() does not look at that flag
 * and would report the reboot as a power-on. */
uint32_t od_hal_reset_cause(void)
{
    static uint32_t s_cause;

    if (s_cause != 0u) {
        return s_cause;
    }
    if ((OM_PMU->SW_STATUS & PMU_SW_STATUS_REBOOT_FROM_SOFT_RESET_MASK) != 0u) {
        REGW0(&OM_PMU->SW_STATUS, PMU_SW_STATUS_REBOOT_FROM_SOFT_RESET_MASK);
        s_cause = OD_HAL_RESET_SOFTWARE;
        return s_cause;
    }
    switch (drv_pmu_reboot_reason()) {
    case PMU_REBOOT_FROM_POWER_ON:         s_cause = OD_HAL_RESET_POWER_ON;   break;
    case PMU_REBOOT_FROM_WDT:              s_cause = OD_HAL_RESET_WATCHDOG;   break;
    case PMU_REBOOT_FROM_IFLASH_LOW_V:     s_cause = OD_HAL_RESET_BROWNOUT;   break;
    case PMU_REBOOT_FROM_ULTRA_DEEP_SLEEP: s_cause = OD_HAL_RESET_SLEEP_WAKE; break;
    case PMU_REBOOT_FROM_USER:             s_cause = OD_HAL_RESET_SOFTWARE;   break;
    default:                               s_cause = OD_HAL_RESET_OTHER;      break;
    }
    return s_cause;
}

/* No RAM is known to survive a reset here untouched by the ROM boot; the claim-mode record then
 * simply does not continue across a planned reboot (od_hal_reset.h permits this). */
bool od_hal_retained_read(uint8_t buf[OD_HAL_RETAINED_LEN])
{
    (void)buf;
    return false;
}

bool od_hal_retained_write(const uint8_t buf[OD_HAL_RETAINED_LEN])
{
    (void)buf;
    return false;
}

void od_hal_retained_clear(void)
{
}

void od_hal_reset_reboot(void)
{
    drv_pmu_cpu_reset();
    for (;;) {
    }
}

/* -------------------------------------------------------------------------------- MAC --- */

void od_om66_mac(uint8_t mac[6])
{
    static uint8_t conf[OD_OM66_SECTOR];
    uint32_t r;

    od_om66_flash_read(OD_OM66_CONF_ADDR, conf, sizeof conf);
    if (od_om66_mac_from_conf(conf, sizeof conf, mac) || od_om66_store_mac_read(mac)) {
        return;
    }
    r = drv_rng_get();
    memcpy(mac, &r, 4u);
    r = drv_rng_get();
    mac[4] = (uint8_t)r;
    mac[5] = (uint8_t)((r >> 8) | 0xC0u); /* random static: the two top bits set */
    (void)od_om66_store_mac_write(mac);
}
