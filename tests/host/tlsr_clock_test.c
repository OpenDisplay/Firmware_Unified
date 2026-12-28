/* tlsr_clock_test.c -- the millisecond clock over the SDK's 32-bit timer, which runs at 16 MHz and
 * starts again at 0 every 268 s (targets/telink-tlsr/src/od_tlsr_hal.c). */
#include <stdint.h>

/* What od_tlsr_hal.c takes from the SDK. */
#define OD_TLSR_SDK_H
typedef unsigned GPIO_PinTypeDef;
enum { DEEP_ANA_REG1, sys_tick_per_us = 16 };
uint32_t clock_time(void);
void sleep_us(uint32_t us);
void wd_clear(void);
uint8_t analog_read(uint8_t reg);
void analog_write(uint8_t reg, uint8_t value);
void start_reboot(void);
void flash_read_uid(unsigned char idcmd, unsigned char *buf);
void generateRandomNum(int len, unsigned char *data);
void adc_init(void);
void adc_vbat_init(GPIO_PinTypeDef pin);
void adc_power_on_sar_adc(int on);
unsigned adc_sample_and_get_result(void);
void gpio_set_output_en(GPIO_PinTypeDef pin, unsigned on);
void gpio_set_input_en(GPIO_PinTypeDef pin, unsigned on);

#include "../../targets/telink-tlsr/src/od_tlsr_hal.c"

#include "od_check.h"

static uint64_t ticks = 0xFFFF1234u;

uint32_t clock_time(void) { return (uint32_t)ticks; }
uint8_t analog_read(uint8_t reg) { (void)reg; return 0u; }
void analog_write(uint8_t reg, uint8_t value) { (void)reg; (void)value; }

int main(void)
{
    const uint64_t boot = ticks;
    const uint64_t days_50 = 50u * 86400000ull;
    uint64_t ms;

    CASE("from 0 at boot, whatever the timer reads");
    od_tlsr_hal_boot();
    CHECK(od_hal_uptime_ms() == 0u);

    CASE("no part of a millisecond is lost between two readings");
    for (uint32_t i = 0u; i < 100000u; ++i) {
        ticks += i * 7919u % 40000u;
        CHECK(od_claim_app_now_ms() == (ticks - boot) / 16000u);
    }

    CASE("readings up to a turn of the timer apart, until the 32-bit time has started again too");
    do {
        ticks += 0xFFFFFFFFu - 16000u;
        ms = (ticks - boot) / 16000u;
        CHECK(od_claim_app_now_ms() == ms);
        CHECK(od_hal_uptime_ms() == (uint32_t)ms);
    } while (ms < days_50);
    return OD_CHECK_REPORT("tlsr_clock");
}
