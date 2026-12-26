/* Time, reset cause, planned reboot, the public address and the MSD sensor inputs. */
#include "od_rtk_flash.h"
#include "od_rtk_ota.h"
#include "od_rtk_target.h"

#include "od_config_store.h"
#include "od_hal_reset.h"
#include "od_hal_time.h"

#include "adc_lib.h"
#include "os_sched.h"
#include "platform_utils.h"
#include "rtl876x_adc.h"
#include "rtl876x_rcc.h"
#include "rtl876x_wdg.h"

#include <string.h>

/* ---- time: the OS tick, in milliseconds since boot ---- */

uint32_t od_hal_uptime_ms(void)
{
    return (uint32_t)os_sys_time_get();
}

void od_hal_delay_us(uint32_t us)
{
    platform_delay_us(us);
}

/* ---- reset cause and retained RAM ----
 * Two witnesses. The hardware's: the SDK's pre_main() reads the watchdog-reset record in the AON
 * domain, which only a hardware reset (power applied, brown-out, chip enable) clears, and
 * reset_reason_get() then answers RESET_REASON_HW; a software or watchdog reset answers its
 * T_SW_RESET_REASON. And a record in RAM the startup code does not clear (the linker script's
 * RETAINED section), which survives any reset that keeps power.
 *  - POWER_ON, the one cause the claim and factory-reset power-cycle gestures count, needs both:
 *    a hardware reset and the RAM record gone. A hardware reset that kept RAM is OTHER.
 *  - SOFTWARE: od_hal_reset_reboot()'s reason with its planned flag in the kept record.
 *  - WATCHDOG: the watchdog's reason. Everything else is OTHER, which counts toward nothing.
 * The 16 retained bytes carry their own CRC; od_hal_reset.h permits them to be lost. */

#define RETAINED_MAGIC   0x4F44524Bu /* "KRDO" */
#define RETAINED_PLANNED 0x01u

struct od_rtk_retained {
    uint32_t magic;
    uint32_t magic_inv;
    uint32_t flags;
    uint32_t rec_valid;
    uint8_t  rec[OD_HAL_RETAINED_LEN];
    uint32_t rec_crc;
    /* An install request from the updater for the next boot (od_rtk_install.c). */
    uint32_t inst_magic;
    uint32_t inst_len;
    uint8_t  inst_sha[32];
    uint32_t inst_crc;
};

static struct od_rtk_retained s_ret __attribute__((section(".od_retained")));
static uint32_t s_cause;

static uint32_t rec_crc(void)
{
    return od_config_store_crc32_update(s_ret.rec_valid, s_ret.rec, sizeof s_ret.rec);
}

void od_rtk_hal_boot(void)
{
    const bool kept = s_ret.magic == RETAINED_MAGIC && s_ret.magic_inv == ~RETAINED_MAGIC;
    const T_SW_RESET_REASON hw = reset_reason_get();

    if (hw == RESET_REASON_HW) {
        s_cause = kept ? OD_HAL_RESET_OTHER : OD_HAL_RESET_POWER_ON;
    } else if (hw == UPPER_CMD_RESET && kept && (s_ret.flags & RETAINED_PLANNED) != 0u) {
        s_cause = OD_HAL_RESET_SOFTWARE;
    } else if (hw == RESET_REASON_WDG_TIMEOUT) {
        s_cause = OD_HAL_RESET_WATCHDOG;
    } else {
        s_cause = OD_HAL_RESET_OTHER;
    }
    if (!kept) {
        memset(&s_ret, 0, sizeof s_ret);
        s_ret.magic = RETAINED_MAGIC;
        s_ret.magic_inv = ~RETAINED_MAGIC;
    }
    s_ret.flags = 0u;
}

uint32_t od_hal_reset_cause(void)
{
    return s_cause != 0u ? s_cause : OD_HAL_RESET_OTHER;
}


bool od_hal_retained_read(uint8_t buf[OD_HAL_RETAINED_LEN])
{
    if (s_ret.rec_valid != 1u || s_ret.rec_crc != rec_crc()) {
        return false;
    }
    memcpy(buf, s_ret.rec, OD_HAL_RETAINED_LEN);
    return true;
}

bool od_hal_retained_write(const uint8_t buf[OD_HAL_RETAINED_LEN])
{
    memcpy(s_ret.rec, buf, OD_HAL_RETAINED_LEN);
    s_ret.rec_valid = 1u;
    s_ret.rec_crc = rec_crc();
    return true;
}

void od_hal_retained_clear(void)
{
    memset(s_ret.rec, 0, sizeof s_ret.rec);
    s_ret.rec_valid = 0u;
    s_ret.rec_crc = 0u;
}

/* od_rtk_ota.h hooks. */
uint8_t od_rtk_ota_app_boot_cause(void)
{
    return s_cause == OD_HAL_RESET_POWER_ON ? 0u : s_cause == OD_HAL_RESET_SOFTWARE ? 1u : 2u;
}

#define INSTALL_MAGIC 0x4C534E49u /* "INSL" */

static uint32_t inst_crc(void)
{
    return od_config_store_crc32_update(s_ret.inst_len, s_ret.inst_sha, sizeof s_ret.inst_sha);
}

/* The request lives in the retained record, which the reset keeps; a power cut loses it, and the
 * staged image then simply stays staged. */
void od_rtk_ota_app_install(uint32_t len, const uint8_t sha[32])
{
    s_ret.inst_len = len;
    memcpy(s_ret.inst_sha, sha, sizeof s_ret.inst_sha);
    s_ret.inst_crc = inst_crc();
    s_ret.inst_magic = INSTALL_MAGIC;
    od_hal_reset_reboot();
}

bool od_rtk_hal_install_take(uint32_t *len, uint8_t sha[32])
{
    const bool ok = s_ret.inst_magic == INSTALL_MAGIC && s_ret.inst_crc == inst_crc();

    if (ok) {
        *len = s_ret.inst_len;
        memcpy(sha, s_ret.inst_sha, sizeof s_ret.inst_sha);
    }
    s_ret.inst_magic = 0u;
    return ok;
}

/* RESET_ALL_EXCEPT_AON keeps data RAM and the record with it. */
void od_hal_reset_reboot(void)
{
    s_ret.flags |= RETAINED_PLANNED;
    WDG_SystemReset(RESET_ALL_EXCEPT_AON, UPPER_CMD_RESET);
    for (;;) {
    }
}

/* ---- the public address, as the controller reports it at stack ready ---- */

static uint8_t s_mac[6];
static bool s_mac_ready;

void od_rtk_mac_set(const uint8_t mac[6])
{
    memcpy(s_mac, mac, sizeof s_mac);
    s_mac_ready = true;
}

bool od_rtk_mac(uint8_t mac[6])
{
    if (!s_mac_ready) {
        return false;
    }
    memcpy(mac, s_mac, sizeof s_mac);
    return true;
}

/* ---- MSD inputs: the internal VBAT channel and the die thermal meter ----
 * One ADC one-shot per reading, as atc1441's battery.c does it on this tag: a full ADC init each
 * time (registers do not survive DLPS), calibration from eFuse, the hardware's auto power-up
 * delay before the conversion. App task only: the eFuse path is not ready before the
 * scheduler. The MSD asks every 10 s; the reading is reused for BATTERY_TTL_MS. */

#define BATTERY_TTL_MS (5u * 60u * 1000u)
#define SUPPLY_TTL_MS  1000u
/* A one-shot conversion takes well under 1 ms; this bounds a stuck ADC. */
#define ADC_SPIN       200000u

/* The ROM exports the thermal meter as a function pointer in RAM. */
extern int8_t (*const get_thermal_meter_celsius)(void);

static uint16_t s_batt_mv;
static uint32_t s_batt_at;
static bool s_batt_valid;

static uint16_t vbat_measure(void)
{
    ADC_InitTypeDef adc;
    ADC_ErrorStatus err = NO_ERROR;
    uint32_t spin = ADC_SPIN;
    uint16_t raw;
    float mv;

    if (!ADC_CalibrationInit()) {
        return 0u;
    }
    RCC_PeriphClockCmd(APBPeriph_ADC, APBPeriph_ADC_CLOCK, ENABLE);
    ADC_StructInit(&adc);
    adc.ADC_SchIndex[0] = INTERNAL_VBAT_MODE;
    adc.ADC_Bitmap = 0x0001;
    adc.ADC_SampleTime = 255;
    adc.ADC_PowerOnMode = ADC_POWER_ON_AUTO;
    adc.ADC_PowerAlwaysOnEn = ADC_POWER_ALWAYS_ON_DISABLE;
    ADC_Init(ADC, &adc);
    ADC_INTConfig(ADC, ADC_INT_ONE_SHOT_DONE, ENABLE);
    ADC_ClearINTPendingBit(ADC, ADC_INT_ONE_SHOT_DONE);
    ADC_Cmd(ADC, ADC_ONE_SHOT_MODE, ENABLE);
    while (ADC_GetINTStatus(ADC, ADC_INT_ONE_SHOT_DONE) == RESET) {
        if (--spin == 0u) {
            break;
        }
    }
    ADC_ClearINTPendingBit(ADC, ADC_INT_ONE_SHOT_DONE);
    ADC_INTConfig(ADC, ADC_INT_ONE_SHOT_DONE, DISABLE);
    raw = ADC_ReadRawData(ADC, 0);
    RCC_PeriphClockCmd(APBPeriph_ADC, APBPeriph_ADC_CLOCK, DISABLE);
    if (spin == 0u) {
        return 0u;
    }
    mv = ADC_GetVoltage(DIVIDE_SINGLE_MODE, (int32_t)raw, &err);
    return (err < NO_ERROR || mv <= 0.0f || mv > 6000.0f) ? 0u : (uint16_t)mv;
}

/* 0 when no reading could be taken. */
static uint16_t supply_mv(uint32_t max_age_ms)
{
    const uint32_t now = od_hal_uptime_ms();

    if (!s_batt_valid || (uint32_t)(now - s_batt_at) >= max_age_ms) {
        s_batt_mv = vbat_measure();
        s_batt_at = now;
        s_batt_valid = true;
    }
    return s_batt_mv;
}

uint16_t od_rtk_battery_mv(void)
{
    return supply_mv(BATTERY_TTL_MS);
}

bool od_rtk_flash_supply_ok(void)
{
    const uint16_t mv = supply_mv(SUPPLY_TTL_MS);

    return mv == 0u || mv >= OD_RTK_FLASH_MIN_MV;
}

float od_rtk_chip_temperature_c(void)
{
    return (float)get_thermal_meter_celsius();
}
