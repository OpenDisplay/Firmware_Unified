/* nordic_battery: the enable pin of the battery divider, active high and active low. */
#include <zephyr/drivers/adc.h>
#include <zephyr/kernel.h>

#include "od_advert.h"
#include "od_check.h"
#include "od_config.h"
#include "od_gpio.h"
#include "od_pin_codec.h"
#include "od_sensor_bq27220.h"
#include "opendisplay_battery.h"
#include "opendisplay_ble.h"
#include "opendisplay_sensor_npm1300.h"

enum { SENSE = 0x12, ENABLE = 0x05 };

static struct od_config cfg;
static bool enable_high, driven, level;
static unsigned reads;
static uint32_t now;

const struct od_config *opendisplay_get_global_config(void) { return &cfg; }
bool opendisplay_sensor_npm1300_is_configured(void) { return false; }
float opendisplay_sensor_npm1300_voltage_volts(void) { return -1.0f; }
bool od_sensor_bq27220_is_configured(const struct od_config *c) { (void)c; return false; }
float od_sensor_bq27220_voltage_volts(void) { return -1.0f; }
uint16_t od_advert_battery_10mv_from_mv(uint16_t mv) { return mv / 10u; }

uint32_t k_uptime_get_32(void) { return now; }
void k_msleep(int32_t ms) { now += (uint32_t)ms; }

bool od_pin_decode(uint8_t pin_cfg, uint8_t *port, uint8_t *pin)
{
    return od_pin_decode_packed(pin_cfg, 2u, port, pin);
}
void od_gpio_configure_output(uint8_t pin, bool high)
{
    CHECK(pin == ENABLE);
    driven = true;
    level = high;
}
void od_gpio_write(uint8_t pin, bool high)
{
    CHECK(pin == ENABLE && driven);
    level = high;
}
void od_gpio_park(uint8_t pin)
{
    CHECK(pin == ENABLE);
    driven = false;
}

bool adc_is_ready_dt(const struct adc_dt_spec *spec) { (void)spec; return true; }
int adc_channel_setup_dt(const struct adc_dt_spec *spec) { CHECK(spec->channel == 2u); return 0; }
int adc_sequence_init_dt(const struct adc_dt_spec *spec, struct adc_sequence *seq)
{
    (void)spec;
    (void)seq;
    return 0;
}
int adc_read(int dev, const struct adc_sequence *seq)
{
    (void)dev;
    CHECK(driven && level == enable_high);
    *(int16_t *)seq->buffer = 1800;
    ++reads;
    return 0;
}
int adc_raw_to_millivolts_dt(const struct adc_dt_spec *spec, int32_t *mv)
{
    (void)spec;
    (void)mv;
    return 0;
}

int main(void)
{
    cfg.power_option.battery_sense_pin = SENSE;
    cfg.power_option.battery_sense_enable_pin = ENABLE;
    cfg.power_option.voltage_scaling_factor = 703u;
    for (uint8_t flags = 0u; flags <= OD_BATTERY_SENSE_FLAG_ENABLE_INVERTED; ++flags) {
        CASE(flags == 0u ? "enable by HIGH" : "enable by LOW");
        cfg.power_option.battery_sense_flags = flags;
        enable_high = flags == 0u;
        reads = 0u;
        now += 60000u; /* past the cached reading */
        const float volts = opendisplay_battery_read_voltage_volts();
        CHECK(volts > 3.59f && volts < 3.61f);
        CHECK(reads == 10u && level == !enable_high && !driven);
    }
    return OD_CHECK_REPORT("nordic_battery");
}
