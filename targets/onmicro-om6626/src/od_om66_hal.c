/* Board bring-up, the log UART, time and the hardware watchdog. */
#include "od_om66_sdk.h"
#include "od_om66_target.h"
#include "od_om66_cpft.h"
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

/* PMU USER_RETENTION: bit 0 is set while a boot screen or a stored slot renders, so a boot after a
 * render that reset the chip can tell. It is not known to survive a watchdog reset, which counts
 * as such a render. */
#define RETN_RENDERING 0x0001u
static bool s_render_died;

_Static_assert(sizeof(drv_adc_calib_t) == 6u, "CPFT eFuse-style block");
_Static_assert(sizeof(drv_adc_flash_calib_t) == sizeof(((struct od_om66_adc_cal *)0)->flash), "CPFT table");
_Static_assert(sizeof(drv_adc_flash_calib_ex_t) == sizeof(((struct od_om66_adc_cal *)0)->vbat), "CPFT VBAT");
_Static_assert(sizeof(drv_adc_flash_calib_ex_2_t) == sizeof(((struct od_om66_adc_cal *)0)->ex2), "CPFT ex2");
_Static_assert(sizeof(drv_adc_flash_calib_ex_3_t) == sizeof(((struct od_om66_adc_cal *)0)->ex3), "CPFT ex3");

/* The CPFT values of one SlideTag, for a tag whose own sector cannot be read. With none the
 * temperature channel reads about -273 C, the SDK's 60 s repair retunes the RF for that cold, and
 * the tag is not seen advertising, so it could not take an update. The KDCO values are not
 * borrowed: 6 steps off also takes the tag off the air, so they stay -1 and drv_calib_rf()
 * measures them on the chip. */
static const struct od_om66_adc_cal s_adc_fallback = {
    .efuse = {0x0000u, 0x0000u, 0x0000u},
    .has_flash = true,
    .flash = {0x84, 0x1f, 0x42, 0xff, 0x79, 0xd1, 0x3c, 0x21, 0xa7, 0xfe, 0x01, 0xfc, 0xc5, 0x1e,
              0x45, 0xfe, 0x5b, 0xfe},
    .has_vbat = true,
    .vbat = {0xe2, 0x84},
    .has_ex2 = true,
    .ex2 = {0x48, 0x12, 0xf3, 0x36},
    .has_ex3 = true,
    .ex3 = {0x61, 0x12, 0x92, 0x36, 0x56, 0x00, 0x49, 0x00},
};
static const struct od_om66_trim s_trim_fallback = {
    .trim_vref = 9, .pfd_ldo = 2, .pa_ldo = 5, .dig_ldo = 6, .dcdc_vout = 9, .vco_ldo = 6,
    .buff_ldo = 4, .rc32m = -1, .ana_ldo = 2, .vco_cur = 0, .kdco_lut_1m = -1, .kdco_lut_2m = -1,
    .con_bias_idac_pll = 43,
};

/* The ADC's factory gain and offset (od_om66_cpft.h), or s_adc_fallback. */
static void adc_load_calibration(void)
{
    uint8_t raw[OD_OM66_CPFT_READ];
    static struct od_om66_adc_cal cal;
    drv_adc_cpft_calib_t p;

    od_om66_flash_read(OD_OM66_CPFT_ADDR, raw, sizeof raw);
    if (!od_om66_cpft_adc_cal(raw, sizeof raw, &cal) || (!cal.has_flash && cal.efuse[0] == 0u)) {
        cal = s_adc_fallback;
    }
    memset(&p, 0, sizeof p);
    p.efuse = (const drv_adc_calib_t *)(const void *)cal.efuse;
    p.flash = cal.has_flash ? (const drv_adc_flash_calib_t *)(const void *)cal.flash : NULL;
    p.flash_ex = cal.has_vbat ? (const drv_adc_flash_calib_ex_t *)(const void *)cal.vbat : NULL;
    p.flash_ex_2 = cal.has_ex2 ? (const drv_adc_flash_calib_ex_2_t *)(const void *)cal.ex2 : NULL;
    p.flash_ex_3 = cal.has_ex3 ? (const drv_adc_flash_calib_ex_3_t *)(const void *)cal.ex3 : NULL;
    (void)drv_adc_control(ADC_CONTROL_SET_PARAM, &p);
}

/* The PMU and radio factory trims (od_om66_cpft.h), as stock R30's drv_cpft_init() applies
 * them, or s_trim_fallback when the sector cannot be read. Must run before
 * drv_rf_init(), which reads vco_cur and the KDCO tables; the LDO trims go straight into their
 * registers. The RC32M tune is left to the SDK's own calibration. */
static void trim_load_calibration(void)
{
    uint8_t raw[OD_OM66_CPFT_READ];
    struct od_om66_trim tr;
    int v;

    od_om66_flash_read(OD_OM66_CPFT_ADDR, raw, sizeof raw);
    if (!od_om66_cpft_trim(raw, sizeof raw, &tr)) {
        tr = s_trim_fallback;
    }
    drv_calib_repair_env.trim_vref = tr.trim_vref;
    drv_calib_repair_env.dig_ldo = tr.dig_ldo;
    drv_calib_repair_env.pa_ldo = tr.pa_ldo;
    drv_calib_repair_env.dcdc_vout = tr.dcdc_vout;
    drv_calib_repair_env.pfd_ldo = tr.pfd_ldo;
    drv_calib_repair_env.vco_ldo = tr.vco_ldo;
    drv_calib_repair_env.buff_ldo = tr.buff_ldo;
    if (tr.ana_ldo >= 0) {
        drv_calib_repair_env.ana_ldo = tr.ana_ldo;
    }
    drv_calib_repair_env.vco_cur = tr.vco_cur;
    if (tr.kdco_lut_1m >= 0) {
        drv_calib_repair_env.kdco_lut_1m = tr.kdco_lut_1m;
        drv_calib_repair_env.kdco_lut_2m = tr.kdco_lut_2m;
        drv_calib_repair_env.con_bias_idac_pll = tr.con_bias_idac_pll;
    } else {
        /* drv_calib_rf() measures the KDCO but then writes the PLL bias from this field, and
         * its unset -1 would become 0. */
        drv_calib_repair_env.con_bias_idac_pll = s_trim_fallback.con_bias_idac_pll;
    }

    REGSW(&OM_PMU->TRIM_SET, MASK_STEP(PMU_TRIM_SET_PMU_TRIM_VREF, tr.trim_vref), true, 10);
    REGW(&OM_PMU->ANA_REG, MASK_1REG(PMU_ANA_REG_PA_LDO_TRIM, tr.pa_ldo));
    REGW(&OM_PMU->ANA_PD_1, MASK_1REG(PMU_ANA_PD_1_DCDC_VOUT, tr.dcdc_vout));
    REGW(&OM_DAIF->PLL_CTRL0, MASK_3REG(DAIF_CTRL_LDO_PFD, tr.pfd_ldo, DAIF_CTRL_LDO_BUF, tr.buff_ldo,
                                        DAIF_CTRL_LDO_VCO, tr.vco_ldo));
    v = tr.dig_ldo - 1;
    v = v < 0 ? 0 : v > 15 ? 15 : v;
    REGSW(&OM_PMU->ANA_REG, MASK_STEP(PMU_ANA_REG_PMU_DIG_LDO_TRIM, v), true, 10);
    REGW(&OM_PMU->ANA_PD, MASK_1REG(PMU_ANA_PD_PMU_LDO_ANA1P2_TRIM, drv_calib_repair_env.ana_ldo));
}

void od_om66_hal_boot(void)
{
    static const pin_config_t pins[] = {
        {OD_OM66_LOG_PAD, {PINMUX_PAD5_UART1_TX_CFG}, PMU_PIN_MODE_PP, PMU_PIN_DRIVER_CURRENT_NORMAL},
    };

    s_render_died = (drv_pmu_retention_reg_get() & RETN_RENDERING) != 0u ||
                    od_hal_reset_cause() == OD_HAL_RESET_WATCHDOG;
    drv_pmu_retention_reg_set((uint16_t)(drv_pmu_retention_reg_get() & ~RETN_RENDERING));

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

    adc_load_calibration();
    trim_load_calibration();
    drv_wdt_init(OD_OM66_WDT_MS);
}

/* ---- board idle states (SlideTag T015D004): what the firmware does not use must not draw ---- */

static void idle_out(uint8_t pin, bool high)
{
    const pin_config_t cfg[] = {
        { pin, { PINMUX_GPIO_MODE_CFG }, PMU_PIN_MODE_PP, PMU_PIN_DRIVER_CURRENT_NORMAL },
    };

    drv_pin_init(cfg, 1u);
    (&OM_GPIO0->MASK_0_7[0] + (uint32_t)(pin >> 3) * 0x100u)[1u << (pin & 7u)] = high ? ~0u : 0u;
    OM_GPIO0->OUTENSET = 1u << pin;
}

static void idle_in(uint8_t pin, pmu_pin_mode_t pull)
{
    const pin_config_t cfg[] = {
        { pin, { PINMUX_GPIO_MODE_CFG }, pull, PMU_PIN_DRIVER_CURRENT_NORMAL },
    };

    OM_GPIO0->OUTENCLR = 1u << pin;
    drv_pin_init(cfg, 1u);
}

/* The external 1 MiB SPI flash (CS 2, SCK 3, MOSI 1, MISO 0) is not used by this firmware. It
 * powers up in standby; B9 puts it into deep power-down, as the stock firmware does. The bus
 * is then parked: CS high, clock and data low, the released MISO held by a pull-down. */
static void ext_flash_power_down(void)
{
    uint8_t cmd = 0xB9u;

    idle_out(2u, true);
    idle_out(3u, false);
    idle_out(1u, false);
    idle_in(0u, PMU_PIN_MODE_PD);
    od_hal_delay_us(200u);
    idle_out(2u, false);
    for (unsigned i = 0u; i < 8u; ++i, cmd = (uint8_t)(cmd << 1)) {
        idle_out(1u, (cmd & 0x80u) != 0u);
        od_hal_delay_us(2u);
        idle_out(3u, true);
        od_hal_delay_us(2u);
        idle_out(3u, false);
    }
    idle_out(2u, true);
    idle_out(1u, false);
}

/* After od_om66_hal_boot. Buzzer driver off, LEDs off (active low), the four pads of unknown
 * wiring as plain pulled-up GPIO inputs (their reset pinmux is not GPIO, and that alone cost
 * about 190 uA on the bench), external flash asleep. */
void od_om66_board_idle(void)
{
    static const uint8_t unknown[] = { 8u, 14u, 15u, 20u };

    idle_out(7u, false);
    idle_out(12u, true);
    idle_out(24u, true);
    idle_out(25u, true);
    for (unsigned i = 0u; i < sizeof unknown; ++i) {
        idle_in(unknown[i], PMU_PIN_MODE_PU);
    }
    ext_flash_power_down();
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

void od_om66_render_mark(bool rendering)
{
    const uint16_t v = drv_pmu_retention_reg_get();

    drv_pmu_retention_reg_set(rendering ? (uint16_t)(v | RETN_RENDERING)
                                        : (uint16_t)(v & ~RETN_RENDERING));
}

bool od_om66_render_died(void)
{
    return s_render_died;
}

/* ------------------------------------------------------------------- battery, chip temp --- */

#define ADC_TTL_MS 60000u
/* The vendor conversion (drv_adc's temperature channel at gain 1/3, with the factory CPFT
 * calibration) needs no offset once the factory PMU trims are loaded (trim_load_calibration):
 * the 21 C it read low before came from the untrimmed reference voltage. */

/* One conversion of `channel` through the SDK's calibrated read (VBAT in mV, temperature in
 * tenths of a degree), with the settings the SDK's own calibration uses. */
static bool adc_read(uint16_t channel, int16_t *out)
{
    const drv_adc_config_t cfg = {
        .channel = channel,
        .mode = ADC_MODE_SINGLE,
        .gain = ADC_GAIN_1_3,
        .sum_num = ADC_SUM_NUM_2,
        .sampling_cycles = ADC_SAMPLING_CYCLES_128,
    };

    bool ok;

    ok = drv_adc_init(&cfg) == OM_ERROR_OK;
    ok = ok && drv_adc_read(channel, out, 1u) == OM_ERROR_OK;
    /* Back into reset with its analog clock off, as the SDK's own temperature read leaves it.
     * Left enabled, the converter is found "in use" by the SDK's 60 s calibration read, which
     * then saves and restores its registers around a sleep; the next conversion here never
     * finished (a hang until the watchdog, seen 60 s after the last battery read). */
    (void)drv_adc_control(ADC_CONTROL_DISABLE_CLOCK, NULL);
    return ok;
}

#ifdef OD_OM66_OTA
#define VBAT_TTL_MS 250u
#else
#define VBAT_TTL_MS ADC_TTL_MS
#endif
static uint16_t battery_mv_within(uint32_t ttl_ms)
{
    static uint16_t mv;
    static uint32_t at;
    static bool valid;
    const uint32_t now = od_hal_uptime_ms();
    int16_t v;

    if (!valid || (uint32_t)(now - at) >= ttl_ms) {
        mv = (adc_read(ADC_CH_VBAT, &v) && v > 0) ? (uint16_t)v : 0u;
        at = now;
        valid = true;
    }
    return mv;
}

uint16_t od_om66_battery_mv(void)
{
    return battery_mv_within(VBAT_TTL_MS);
}

/* For the advertisement, rebuilt every 10 s: a conversion keeps the chip awake for about 12 ms,
 * so the advertised value is at most ADC_TTL_MS old, like the temperature. The flash and OTA
 * supply guards keep using od_om66_battery_mv(). */
uint16_t od_om66_battery_mv_slow(void)
{
    return battery_mv_within(ADC_TTL_MS);
}

/* The last good reading; absolute zero, which no caller takes for a temperature, before one. */
float od_om66_chip_temperature_c(void)
{
    static float c = -273.0f;
    static uint32_t at;
    static bool valid;
    const uint32_t now = od_hal_uptime_ms();
    int16_t v;

    if (!valid || (uint32_t)(now - at) >= ADC_TTL_MS) {
        if (adc_read(ADC_CH_TEMPERATURE, &v)) {
            c = (float)v / 10.0f;
        }
        at = now;
        valid = true;
    }
    return c;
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
    /* The flash low-voltage flag is set at most power-ons, often with the watchdog flag, and
     * drv_pmu_reboot_reason() would name the watchdog. */
    if ((OM_PMU->SW_STATUS & PMU_SW_STATUS_REBOOT_FROM_IFLASH_LOW_V_MASK) != 0u) {
        s_cause = OD_HAL_RESET_POWER_ON_OR_BROWNOUT;
        return s_cause;
    }
    switch (drv_pmu_reboot_reason()) {
    case PMU_REBOOT_FROM_POWER_ON:         s_cause = OD_HAL_RESET_POWER_ON;   break;
    case PMU_REBOOT_FROM_WDT:              s_cause = OD_HAL_RESET_WATCHDOG;   break;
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

/* drv_rng_get() runs the 32 kHz clock from the crystal and switches it back to RC, but leaves the
 * SDK's record of it at the crystal, and the 60 s RC calibration then never runs again. */
uint32_t od_om66_rng(void)
{
    const uint32_t r = drv_rng_get();

    drv_pmu_env.clock_32k = PMU_32K_SEL_RC;
    return r;
}

/* Worked out once per boot and kept: the BLE address, the SEC2 UID and the boot screen must
 * agree even when a fallback address could not be saved. */
void od_om66_mac(uint8_t mac[6])
{
    static uint8_t s_mac[6];
    static bool s_have;
    static uint8_t conf[OD_OM66_SECTOR];
    uint32_t r;

    if (!s_have) {
        od_om66_flash_read(OD_OM66_CONF_ADDR, conf, sizeof conf);
        if (!od_om66_mac_from_conf(conf, sizeof conf, s_mac) && !od_om66_store_mac_read(s_mac)) {
            r = od_om66_rng();
            memcpy(s_mac, &r, 4u);
            r = od_om66_rng();
            s_mac[4] = (uint8_t)r;
            s_mac[5] = (uint8_t)((r >> 8) | 0xC0u); /* random static: the two top bits set */
            (void)od_om66_store_mac_write(s_mac);
        }
        s_have = true;
    }
    memcpy(mac, s_mac, sizeof s_mac);
}
