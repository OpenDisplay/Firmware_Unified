/* nordic_npm1300: the power chip of the XIAO nRF54LM20A charges a LiPo and nothing else.
 *
 * The production driver over a model of the chip: registers with their values after a reset, results
 * that only a measurement renews, a charger that takes over its current when it starts and stops on a
 * latched fault, and transfers that can fail. */
#include "od_check.h"

#include <string.h>

#include "../../targets/nordic-zephyr/src/opendisplay_sensor_npm1300.c"

#define BUS 0u
#define MSD_BYTE 10u

static struct od_config cfg;
const struct od_config *opendisplay_get_global_config(void) { return &cfg; }
static uint8_t msd;
static unsigned adverts;
void opendisplay_ble_set_dynamic_byte(uint8_t index, uint8_t value)
{
    CHECK(index == MSD_BYTE);
    msd = value;
}
void opendisplay_ble_update_msd(bool refresh_advertising)
{
    CHECK(refresh_advertising);
    ++adverts;
}

uint32_t fake_k_uptime_ms;
uint32_t k_uptime_get_32(void) { return fake_k_uptime_ms; }
void k_msleep(int32_t ms) { fake_k_uptime_ms += (uint32_t)ms; }
void k_busy_wait(uint32_t us) { (void)us; }

/* ---- the chip ---- */

static uint8_t reg[16][256];
static unsigned charge_ma, charge_mv, transfers, starts;
static unsigned vbat_mv;
static int air_c, heating_c;                 /* a running charger warms the chip */
static bool halted;                          /* by a fault, until that is cleared and released */
static uint8_t fail_base, fail_offset;       /* a write there is not acknowledged */
static unsigned fail_writes;                 /* as many writes are not acknowledged */
static uint8_t unread_base, unread_offset;   /* a read there is not acknowledged */
static bool bus_dead, garbled;

static bool charging(void) { return charge_ma != 0u && !halted; }

static void chip_status(void) { reg[0x03][0x34] = charging() ? 0x09u : 0x01u; }

static void chip_power_on(void)
{
    memset(reg, 0, sizeof reg);
    reg[0x02][0x01] = 1u;                    /* 100 mA from USB */
    reg[0x02][0x02] = 1u;
    reg[0x03][0x08] = 8u;                    /* 32 mA */
    reg[0x03][0x0C] = 2u;                    /* 3.60 V */
    charge_ma = charge_mv = 0u;
    halted = false;
    chip_status();
}

static void chip_fault(uint8_t reason)
{
    reg[0x03][0x36] = reason;
    halted = true;
    chip_status();
}

static void usb_replugged(void)
{
    reg[0x03][0x36] = 0u;
    halted = false;
    chip_status();
}

static void chip_measure(void)
{
    const unsigned vbat = vbat_mv * 1024u / 5000u;
    const unsigned die = (unsigned)((394670 - (air_c + (charging() ? heating_c : 0)) * 1000) / 792.6);

    reg[0x05][0x11] = (uint8_t)(vbat >> 2);
    reg[0x05][0x13] = (uint8_t)(die >> 2);
    reg[0x05][0x15] = (uint8_t)((vbat & 3u) | ((die & 3u) << 4));
}

static void chip_write(uint8_t base, uint8_t offset, uint8_t value)
{
    if (base == 0x05u && offset == 0x00u) chip_measure();
    reg[base][offset] = value;
    if (base != 0x03u) return;
    if (offset == 0x0Cu && garbled) reg[base][offset] = 13u;   /* 4.45 V */
    if (offset == 0x01u) reg[base][0x36] = 0u;
    if (offset == 0x00u && reg[base][0x36] == 0u) halted = false;
    if (offset == 0x05u && value == 1u) {
        reg[base][0x04] = 0u;
        charge_ma = charge_mv = 0u;
    } else if (offset == 0x04u && value == 1u && charge_ma == 0u) {
        const uint8_t step = reg[base][0x0C];

        charge_ma = reg[base][0x08] * 4u + reg[base][0x09] * 2u;
        charge_mv = step < 4u ? 3500u + step * 50u : 4000u + (step - 4u) * 50u;
        ++starts;
    }
    chip_status();
}

int od_hal_i2c_write(uint8_t bus_id, uint8_t addr7, const uint8_t *data, uint16_t len)
{
    CHECK(len >= 3u);
    ++transfers;
    if (bus_id != BUS || addr7 != 0x6Bu) return OD_HAL_I2C_ENODEV;
    if (bus_dead || (fail_base == data[0] && fail_offset == data[1])) return OD_HAL_I2C_EIO;
    if (fail_writes != 0u) {
        --fail_writes;
        return OD_HAL_I2C_EIO;
    }
    for (uint16_t i = 2u; i < len; ++i) chip_write(data[0], (uint8_t)(data[1] + i - 2u), data[i]);
    return OD_HAL_I2C_OK;
}

int od_hal_i2c_write_read(uint8_t bus_id, uint8_t addr7, const uint8_t *tx, uint16_t tx_len,
                          uint8_t *rx, uint16_t rx_len)
{
    CHECK(tx_len == 2u);
    ++transfers;
    if (bus_id != BUS || addr7 != 0x6Bu) return OD_HAL_I2C_ENODEV;
    if (bus_dead || (unread_base == tx[0] && unread_offset == tx[1])) return OD_HAL_I2C_EIO;
    memcpy(rx, &reg[tx[0]][tx[1]], rx_len);
    return OD_HAL_I2C_OK;
}

static void battery(unsigned mv, int temperature_c)
{
    vbat_mv = mv;
    air_c = temperature_c;
    heating_c = 0;
}

/* ---- the display ---- */

static void settings(uint8_t power_mode, uint8_t cell, uint32_t mah)
{
    memset(&cfg, 0, sizeof cfg);
    cfg.sensor_count = 1u;
    cfg.sensors[0].sensor_type = OD_SENSOR_TYPE_NPM1300;
    cfg.sensors[0].bus_id = BUS;
    cfg.sensors[0].msd_data_start_byte = MSD_BYTE;
    cfg.power_option.power_mode = power_mode;
    cfg.power_option.capacity_estimator = cell;
    cfg.power_option.battery_capacity_mah[0] = (uint8_t)mah;
    cfg.power_option.battery_capacity_mah[1] = (uint8_t)(mah >> 8);
    cfg.power_option.battery_capacity_mah[2] = (uint8_t)(mah >> 16);
}

static void lipo(void) { settings(OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION, 2000u); }

/* The program starts; the chip keeps what it has. */
static void boot(void)
{
    s_charger_on = s_fault = s_checked = false;
    s_gauge_ok = s_charging = false;
    s_published = -1;
    opendisplay_sensor_npm1300_init();
}

/* The main loop, a pass per second. */
static void run(unsigned seconds)
{
    while (seconds-- != 0u) {
        fake_k_uptime_ms += 1000u;
        opendisplay_sensor_npm1300_poll();
    }
}

static void next_check(void) { run(31u); }

/* A LiPo that is being charged. */
static void setup(void)
{
    chip_power_on();
    battery(3700u, 24);
    lipo();
    boot();
    run(60u);
    starts = 0u;
    adverts = 0u;
}

static bool charger_is_careful(void)
{
    return (reg[0x03][0x04] & 1u) != 0u && charge_ma == 100u && charge_mv == 4100u && !halted &&
           reg[0x02][0x01] == 5u && reg[0x02][0x02] == 5u && reg[0x05][0x0A] == 1u;
}

static bool charger_is_off(void) { return (reg[0x03][0x04] & 1u) == 0u && charge_ma == 0u; }

static void test_cells(void)
{
    static const struct { uint8_t mode, cell; uint32_t mah; bool charge; } cells[] = {
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION,          2000u,   true  },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION,          100u,    true  },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION,          65600u,  true  },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_SEEED_LI_ION,    2000u,   true  },
        { OD_POWER_MODE_SOLAR,   OD_CAPACITY_EST_LI_ION,          2000u,   true  },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION,          0u,      false },   /* unknown */
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION,          99u,     false },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LITHIUM_PRIMARY, 2400u,   false },
        { OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LIFEPO4,         2000u,   false },
        { OD_POWER_MODE_SOLAR,   OD_CAPACITY_EST_SUPERCAP,        2000u,   false },
        { OD_POWER_MODE_BATTERY, 0u,                              2000u,   false },
        { OD_POWER_MODE_BATTERY, 6u,                              2000u,   false },
        { OD_POWER_MODE_USB,     OD_CAPACITY_EST_LI_ION,          2000u,   false },
        { 0u,                    OD_CAPACITY_EST_LI_ION,          2000u,   false },
    };

    for (unsigned i = 0u; i < sizeof cells / sizeof cells[0]; ++i) {
        CASE("only a LiPo of a known and usual size is charged, with 100 mA to 4.10 V");
        chip_power_on();
        battery(3700u, 24);
        settings(cells[i].mode, cells[i].cell, cells[i].mah);
        starts = 0u;
        boot();
        CHECK(cells[i].charge ? charger_is_careful() : charger_is_off());
        next_check();
        CHECK(cells[i].charge ? charger_is_careful() : charger_is_off());
        CHECK(starts == (cells[i].charge ? 1u : 0u));

        CASE("a charger that another program left on is started again with these values, or stopped");
        chip_power_on();
        reg[0x03][0x08] = 37u;
        reg[0x03][0x09] = 1u;
        reg[0x03][0x0C] = 8u;
        chip_write(0x03u, 0x04u, 1u);
        CHECK(charge_ma == 150u && charge_mv == 4200u);
        boot();
        CHECK(cells[i].charge ? charger_is_careful() : charger_is_off());
    }
}

static void test_temperature(void)
{
    static const struct { int c; bool charge; } walk[] = {
        { 9, false }, { 11, false }, { 13, true }, { 11, true }, { 44, true }, { 46, false },
        { 39, false }, { 37, true }, { 44, true }, { -20, false }, { 24, true }, { 90, false },
    };

    CASE("the first measurement outside the range switches off, and on again needs a distance");
    setup();
    for (unsigned i = 0u; i < sizeof walk / sizeof walk[0]; ++i) {
        air_c = walk[i].c;
        next_check();
        CHECK(walk[i].charge ? charger_is_careful() : charger_is_off());
    }

    CASE("its own warmth does not make the charger flip");
    for (int air = -10; air <= 60; ++air) {
        chip_power_on();
        battery(3700u, air);
        heating_c = 5;
        boot();
        run(60u);
        starts = 0u;
        run(1800u);
        CHECK(starts == 0u);
        CHECK(charging() ? air + 5 <= 45 && air >= 12 : air < 13 || air > 37);
    }

    CASE("an old reading never starts the charger: the chip was reset and it is cold or hot now");
    for (unsigned i = 0u; i < 2u; ++i) {
        setup();
        chip_power_on();
        air_c = i == 0u ? -10 : 60;
        run(120u);
        CHECK(charger_is_off() && starts == 0u);
        chip_power_on();
        boot();
        run(120u);
        CHECK(charger_is_off() && starts == 0u);
    }
}

static void test_transfers(void)
{
    static const uint8_t values[][2] = {
        { 0x05u, 0x0Au }, { 0x05u, 0x0Cu }, { 0x02u, 0x00u }, { 0x02u, 0x01u }, { 0x02u, 0x02u },
        { 0x03u, 0x00u }, { 0x03u, 0x01u }, { 0x03u, 0x02u }, { 0x03u, 0x05u }, { 0x03u, 0x08u },
        { 0x03u, 0x0Cu }, { 0x03u, 0x04u },
    };
    static const uint8_t readings[][2] = {
        { 0x03u, 0x34u }, { 0x03u, 0x36u }, { 0x03u, 0x04u }, { 0x05u, 0x10u },
    };

    CASE("the charger stays off unless every value has arrived");
    for (unsigned i = 0u; i < sizeof values / sizeof values[0]; ++i) {
        chip_power_on();
        battery(3700u, 24);
        lipo();
        fail_base = values[i][0];
        fail_offset = values[i][1];
        boot();
        CHECK(charger_is_off());
        fail_base = fail_offset = 0u;
        next_check();
        CHECK(charger_is_careful());
    }
    chip_power_on();
    garbled = true;
    boot();
    CHECK(charger_is_off());
    garbled = false;

    CASE("no measurement, no charging: the chip answers, but its converter does not start");
    setup();
    fail_base = 0x05u;
    fail_offset = 0x00u;
    next_check();
    CHECK(charger_is_off() && msd == 52u - 8u);
    run(120u);
    CHECK(charger_is_off() && starts == 0u);
    fail_base = fail_offset = 0u;
    next_check();
    CHECK(charger_is_careful() && starts == 1u);

    CASE("a charger whose state or temperature cannot be read is switched off");
    for (unsigned i = 0u; i < sizeof readings / sizeof readings[0]; ++i) {
        setup();
        unread_base = readings[i][0];
        unread_offset = readings[i][1];
        next_check();
        unread_base = unread_offset = 0u;
        CHECK(charger_is_off() && starts == 0u);
    }

    CASE("switching off is tried again until it arrives");
    setup();
    air_c = 60;
    fail_base = 0x03u;
    fail_offset = 0x05u;
    next_check();
    CHECK(!charger_is_off());
    fail_base = fail_offset = 0u;
    next_check();
    CHECK(charger_is_off());

    CASE("nothing starts while the chip does not answer");
    chip_power_on();
    battery(3700u, 24);
    bus_dead = true;
    boot();
    CHECK(msd == 0xFFu);
    next_check();
    bus_dead = false;
    CHECK(charger_is_off() && msd == 0xFFu);

    CASE("a cell whose protection has cut it off reads 0 V and is woken by the charger");
    chip_power_on();
    battery(0u, 24);
    boot();
    CHECK(charger_is_careful());
    next_check();
    CHECK(charger_is_careful() && msd == 0xFFu);

    CASE("the chip lost its registers while the program ran on");
    setup();
    chip_power_on();
    next_check();
    CHECK(charger_is_careful() && starts == 1u);

    CASE("a running charger is left alone");
    setup();
    run(3600u);
    CHECK(charger_is_careful() && starts == 0u);
}

static void test_new_settings(void)
{
    CASE("new settings count at once");
    setup();
    opendisplay_sensor_npm1300_release();
    CHECK(charger_is_off());
    settings(OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LITHIUM_PRIMARY, 2400u);
    run(1u);
    CHECK(charger_is_off() && starts == 0u && adverts == 1u);
    opendisplay_sensor_npm1300_release();
    lipo();
    run(1u);
    CHECK(charger_is_careful());

    CASE("the values of new settings are advertised at once, also when nothing is charged");
    setup();
    air_c = 60;
    next_check();
    adverts = 0u;
    opendisplay_sensor_npm1300_release();
    run(1u);
    CHECK(charger_is_off() && adverts == 1u);

    CASE("settings that no longer lead to the chip: its charger is off before they are used");
    for (unsigned i = 0u; i < 4u; ++i) {
        setup();
        fail_writes = i == 0u ? 2u : 0u;
        opendisplay_sensor_npm1300_release();
        CHECK(charger_is_off());
        if (i == 0u) cfg.sensor_count = 0u;
        if (i == 1u) cfg.sensors[0].bus_id = BUS + 1u;
        if (i == 2u) cfg.sensors[0].i2c_addr_7bit = 0x55u;
        if (i == 3u) memset(&cfg, 0, sizeof cfg);
        run(120u);
        CHECK(charger_is_off() && starts == 0u);
    }

    CASE("settings without the chip leave the bus alone");
    cfg.sensor_count = 0u;
    transfers = 0u;
    boot();
    next_check();
    opendisplay_sensor_npm1300_release();
    lipo();
    cfg.sensors[0].bus_id = 0xFFu;
    boot();
    next_check();
    opendisplay_sensor_npm1300_release();
    CHECK(transfers == 0u);
}

static void test_faults(void)
{
    CASE("a fault is cleared once an hour");
    setup();
    chip_fault(0x40u);
    reg[0x03][0x34] = 0x09u;
    next_check();
    CHECK(starts == 0u && halted && msd == 52u - 8u && adverts == 1u);
    run(3500u);
    CHECK(starts == 0u && halted);
    run(120u);
    CHECK(starts == 1u && charger_is_careful() && (msd & 0x80u) != 0u);

    CASE("a fault that comes back waits another hour each time");
    starts = 0u;
    for (unsigned i = 0u; i < 24u * 3600u; ++i) {
        if (!halted) chip_fault(0x40u);
        run(1u);
    }
    CHECK(starts >= 22u && starts <= 24u);

    CASE("plugging USB in again clears it at once");
    setup();
    chip_fault(0x40u);
    next_check();
    usb_replugged();
    next_check();
    CHECK(charger_is_careful() && starts == 0u && (msd & 0x80u) != 0u);

    CASE("a fault from before the program started: off until the hour is over");
    chip_power_on();
    battery(3700u, 24);
    lipo();
    reg[0x03][0x0C] = 8u;
    chip_write(0x03u, 0x04u, 1u);
    chip_fault(0x40u);
    starts = 0u;
    boot();
    CHECK(charger_is_off());
    run(3500u);
    CHECK(charger_is_off() && starts == 0u);
    run(120u);
    CHECK(charger_is_careful() && starts == 1u);
}

static void test_advertised(void)
{
    static const struct { uint8_t status; bool charging; } states[] = {
        { 0x00u, false }, { 0x01u, false },            /* idle, battery there */
        { 0x05u, true }, { 0x09u, true }, { 0x11u, true },   /* trickle, current, voltage */
        { 0x03u, false }, { 0x21u, false }, { 0xC1u, false },   /* full, waiting, paused */
    };
    bool was = true;

    CASE("a second after the start the advertisement says that the battery is charged");
    chip_power_on();
    battery(3770u, 24);
    lipo();
    boot();
    CHECK(msd == 52u);
    adverts = 0u;
    run(1u);
    CHECK(msd == (0x80u | 52u) && adverts == 1u);
    run(600u);
    CHECK(adverts == 1u);

    CASE("the charging flag follows the chip, and only its changes renew the advertisement");
    for (unsigned i = 0u; i < sizeof states / sizeof states[0]; ++i) {
        adverts = 0u;
        reg[0x03][0x34] = states[i].status;
        vbat_mv += i % 2u != 0u ? 90u : -90u;
        next_check();
        CHECK(msd == ((states[i].charging ? 0x80u : 0u) | (i % 2u != 0u ? 52u : 41u)));
        CHECK(adverts == (states[i].charging != was ? 1u : 0u));
        was = states[i].charging;
    }

    CASE("a battery that is taken out");
    adverts = 0u;
    vbat_mv = 0u;
    next_check();
    CHECK(msd == 0xFFu && adverts == 1u);

    CASE("without the advertised byte the charger is watched all the same");
    setup();
    cfg.sensors[0].msd_data_start_byte = 0xFFu;
    air_c = 0;
    next_check();
    CHECK(charger_is_off() && adverts == 0u);
}

/* The event layer: the advertisement is also built in an interrupt, where no transfer may run. */
static void test_callers(void)
{
    CASE("the chip is watched in the main loop, also while a claim holds the display");
    CHECK(NPM1300_POLL_IN_MSD == 0);
    CHECK(NPM1300_POLL_BEFORE_CLAIM == 1);

    CASE("the charger is switched off before the settings are replaced or a reset forgets them");
    CHECK(NPM1300_RELEASE_BEFORE_RELOAD == 1);
    CHECK(NPM1300_RELEASE_BEFORE_BOOT_RELOAD == 1);
    CHECK(NPM1300_RELEASE_BEFORE_REBOOT == 1);
}

int main(void)
{
    test_cells();
    test_temperature();
    test_transfers();
    test_new_settings();
    test_faults();
    test_advertised();
    test_callers();
    return OD_CHECK_REPORT("nordic_npm1300");
}
