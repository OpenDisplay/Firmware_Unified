/* nordic_npm1300: the power chip of the XIAO nRF54LM20A charges a LiPo and nothing else.
 *
 * The production driver over a model of the chip: registers with their values after a reset, a
 * charger that takes over its current when it starts, and pins that can fail. */
#include "od_check.h"

#include <string.h>

#include "../../targets/nordic-zephyr/src/opendisplay_sensor_npm1300.c"

#define BUS 0u
#define MSD_BYTE 10u
#define POLL_MS 30000u

static struct od_config cfg;
const struct od_config *opendisplay_get_global_config(void) { return &cfg; }
static uint8_t msd;
void opendisplay_ble_set_dynamic_byte(uint8_t index, uint8_t value)
{
    CHECK(index == MSD_BYTE);
    msd = value;
}

uint32_t fake_k_uptime_ms;
uint32_t k_uptime_get_32(void) { return fake_k_uptime_ms; }
void k_msleep(int32_t ms) { fake_k_uptime_ms += (uint32_t)ms; }
void k_busy_wait(uint32_t us) { (void)us; }

/* ---- the chip ---- */

static uint8_t reg[16][256];
static unsigned charge_ma, charge_mv, transfers, starts;
static uint8_t fail_base, fail_offset;       /* a write there is not acknowledged */
static bool bus_dead, garbled;

static void chip_power_on(void)
{
    memset(reg, 0, sizeof reg);
    reg[0x02][0x01] = 1u;                    /* 100 mA from USB */
    reg[0x02][0x02] = 1u;
    reg[0x03][0x08] = 8u;                    /* 32 mA */
    reg[0x03][0x0C] = 2u;                    /* 3.60 V */
    charge_ma = charge_mv = 0u;
}

static void chip_write(uint8_t base, uint8_t offset, uint8_t value)
{
    reg[base][offset] = value;
    if (base != 0x03u) return;
    if (offset == 0x0Cu && garbled) reg[base][offset] = 13u;   /* 4.45 V */
    if (offset == 0x05u && value == 1u) {
        reg[base][0x04] = 0u;
        charge_ma = charge_mv = 0u;
    } else if (offset == 0x04u && value == 1u && charge_ma == 0u) {
        const uint8_t step = reg[base][0x0C];

        charge_ma = reg[base][0x08] * 4u + reg[base][0x09] * 2u;
        charge_mv = step < 4u ? 3500u + step * 50u : 4000u + (step - 4u) * 50u;
        ++starts;
    }
}

int od_hal_i2c_write(uint8_t bus_id, uint8_t addr7, const uint8_t *data, uint16_t len)
{
    CHECK(bus_id == BUS && addr7 == 0x6Bu && len >= 3u);
    ++transfers;
    if (bus_dead || (fail_base == data[0] && fail_offset == data[1])) return OD_HAL_I2C_EIO;
    for (uint16_t i = 2u; i < len; ++i) chip_write(data[0], (uint8_t)(data[1] + i - 2u), data[i]);
    return OD_HAL_I2C_OK;
}

int od_hal_i2c_write_read(uint8_t bus_id, uint8_t addr7, const uint8_t *tx, uint16_t tx_len,
                          uint8_t *rx, uint16_t rx_len)
{
    CHECK(bus_id == BUS && addr7 == 0x6Bu && tx_len == 2u);
    ++transfers;
    if (bus_dead) return OD_HAL_I2C_EIO;
    memcpy(rx, &reg[tx[0]][tx[1]], rx_len);
    return OD_HAL_I2C_OK;
}

static void measure(unsigned vbat_mv, int die_c)
{
    const unsigned vbat = vbat_mv * 1024u / 5000u;
    const unsigned die = (unsigned)((394670 - die_c * 1000) / 792.6);

    reg[0x05][0x11] = (uint8_t)(vbat >> 2);
    reg[0x05][0x13] = (uint8_t)(die >> 2);
    reg[0x05][0x15] = (uint8_t)((vbat & 3u) | ((die & 3u) << 4));
}

/* ---- the display ---- */

static void settings(uint8_t power_mode, uint8_t battery, uint32_t mah)
{
    memset(&cfg, 0, sizeof cfg);
    cfg.sensor_count = 1u;
    cfg.sensors[0].sensor_type = OD_SENSOR_TYPE_NPM1300;
    cfg.sensors[0].bus_id = BUS;
    cfg.sensors[0].msd_data_start_byte = MSD_BYTE;
    cfg.power_option.power_mode = power_mode;
    cfg.power_option.capacity_estimator = battery;
    cfg.power_option.battery_capacity_mah[0] = (uint8_t)mah;
    cfg.power_option.battery_capacity_mah[1] = (uint8_t)(mah >> 8);
    cfg.power_option.battery_capacity_mah[2] = (uint8_t)(mah >> 16);
}

static void lipo(void) { settings(OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION, 2000u); }

/* The program starts; the chip keeps what it has. */
static void boot(void)
{
    s_charger_started = false;
    s_die_code = UINT16_MAX;
    s_gauge_ok = s_charging = false;
    opendisplay_sensor_npm1300_init();
}

static void next_poll(void)
{
    fake_k_uptime_ms += POLL_MS;
    opendisplay_sensor_npm1300_poll();
}

static bool charger_is_careful(void)
{
    return (reg[0x03][0x04] & 1u) != 0u && charge_ma == 100u && charge_mv == 4100u &&
           reg[0x02][0x01] == 5u && reg[0x02][0x02] == 5u && reg[0x05][0x0A] == 1u;
}

static bool charger_is_off(void) { return (reg[0x03][0x04] & 1u) == 0u && charge_ma == 0u; }

int main(void)
{
    static const struct { uint8_t mode, battery; uint32_t mah; bool charge; } cells[] = {
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION,          2000u,   true  },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION,          0u,      true  },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION,          100u,    true  },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION,          65600u,  true  },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_SEEED_LI_ION,    2000u,   true  },
        { OD_POWER_MODE_SOLAR,   OD_CAPACITY_EST_LI_ION,          2000u,   true  },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION,          99u,     false },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LITHIUM_PRIMARY, 2400u,   false },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LIFEPO4,         2000u,   false },
        { OD_POWER_MODE_SOLAR,   OD_CAPACITY_EST_SUPERCAP,        2000u,   false },
        { OD_POWER_MODE_BATTERY, 0u,                              2000u,   false },
        { OD_POWER_MODE_BATTERY, 6u,                              2000u,   false },
        { OD_POWER_MODE_USB,     OD_CAPACITY_EST_LI_ION,          2000u,   false },
        { 0u,                    OD_CAPACITY_EST_LI_ION,          2000u,   false },
    };
    static const struct { uint8_t status; bool charging; } states[] = {
        { 0x00u, false }, { 0x01u, false },            /* idle, battery there */
        { 0x05u, true }, { 0x09u, true }, { 0x11u, true },   /* trickle, current, voltage */
        { 0x03u, false }, { 0x21u, false }, { 0xC1u, false },   /* full, waiting, paused */
    };
    static const uint8_t setup[][2] = {
        { 0x05u, 0x0Au }, { 0x05u, 0x0Cu }, { 0x02u, 0x00u }, { 0x02u, 0x01u }, { 0x02u, 0x02u },
        { 0x03u, 0x05u }, { 0x03u, 0x08u }, { 0x03u, 0x0Cu }, { 0x03u, 0x04u },
    };

    CASE("only a LiPo of a usual size is charged, with 100 mA to 4.10 V");
    for (unsigned i = 0u; i < sizeof cells / sizeof cells[0]; ++i) {
        chip_power_on();
        measure(3700u, 24);
        settings(cells[i].mode, cells[i].battery, cells[i].mah);
        boot();
        CHECK(cells[i].charge ? charger_is_careful() : charger_is_off());
        next_poll();
        CHECK(cells[i].charge ? charger_is_careful() : charger_is_off());
    }

    CASE("a charger that another program left on is started again with these values, or stopped");
    for (unsigned i = 0u; i < sizeof cells / sizeof cells[0]; ++i) {
        chip_power_on();
        measure(3700u, 24);
        reg[0x03][0x08] = 37u;
        reg[0x03][0x09] = 1u;
        reg[0x03][0x0C] = 8u;
        chip_write(0x03u, 0x04u, 1u);
        CHECK(charge_ma == 150u && charge_mv == 4200u);
        settings(cells[i].mode, cells[i].battery, cells[i].mah);
        boot();
        CHECK(cells[i].charge ? charger_is_careful() : charger_is_off());
    }

    CASE("a running charger is left alone");
    chip_power_on();
    measure(3700u, 24);
    lipo();
    boot();
    starts = 0u;
    for (unsigned i = 0u; i < 100u; ++i) next_poll();
    CHECK(charger_is_careful() && starts == 0u);

    CASE("new settings count from the next reading on");
    settings(OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LITHIUM_PRIMARY, 2400u);
    next_poll();
    CHECK(charger_is_off());
    lipo();
    next_poll();
    CHECK(charger_is_careful());

    CASE("the chip lost its registers while the program ran on");
    chip_power_on();
    measure(3700u, 24);
    next_poll();
    CHECK(charger_is_careful());

    CASE("no charging in the cold, and again when it is warm");
    measure(3700u, 9);
    next_poll();
    next_poll();
    CHECK(charger_is_off());
    measure(3700u, 12);
    next_poll();
    next_poll();
    CHECK(charger_is_careful());

    CASE("a display that starts in the cold does not charge");
    chip_power_on();
    measure(3700u, -10);
    boot();
    next_poll();
    CHECK(charger_is_off());

    CASE("the charger stays off unless every value has arrived");
    for (unsigned i = 0u; i < sizeof setup / sizeof setup[0]; ++i) {
        chip_power_on();
        measure(3700u, 24);
        fail_base = setup[i][0];
        fail_offset = setup[i][1];
        boot();
        CHECK(charger_is_off());
        fail_base = fail_offset = 0u;
        next_poll();
        CHECK(charger_is_careful());
    }
    chip_power_on();
    measure(3700u, 24);
    garbled = true;
    boot();
    CHECK(charger_is_off());
    garbled = false;

    CASE("nothing starts while the chip does not answer");
    chip_power_on();
    measure(3700u, 24);
    bus_dead = true;
    boot();
    next_poll();
    bus_dead = false;
    CHECK(charger_is_off() && msd == 0xFFu);

    CASE("a cell whose protection has cut it off reads 0 V and is woken by the charger");
    chip_power_on();
    measure(0u, 24);
    boot();
    CHECK(charger_is_careful());

    CASE("the charging flag follows the chip");
    measure(3770u, 24);
    for (unsigned i = 0u; i < sizeof states / sizeof states[0]; ++i) {
        reg[0x03][0x34] = states[i].status;
        next_poll();
        CHECK(msd == (states[i].charging ? 0x80u | 52u : 52u));
    }

    CASE("without the advertised byte the charger is watched all the same");
    cfg.sensors[0].msd_data_start_byte = 0xFFu;
    measure(3700u, 0);
    next_poll();
    next_poll();
    CHECK(charger_is_off());

    CASE("settings without the chip leave the bus alone");
    transfers = 0u;
    cfg.sensor_count = 0u;
    boot();
    next_poll();
    lipo();
    cfg.sensors[0].bus_id = 0xFFu;
    boot();
    next_poll();
    CHECK(transfers == 0u);

    return OD_CHECK_REPORT("nordic_npm1300");
}
