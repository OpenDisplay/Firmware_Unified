/* nordic_npm1300: the power chip of the XIAO nRF54LM20A charges a LiPo and nothing else.
 *
 * The production driver over a model of the chip: registers with their values after a reset, results
 * that only a measurement renews, a charger that takes over its current when it starts and stops on a
 * latched fault, and transfers that can fail. */
#include "od_check.h"

#include <stdbool.h>
#include <string.h>

static bool this_board = true;               /* the XIAO nRF54LM20A */
#define NPM1300_CHARGES_HERE this_board
#include "../../targets/nordic-zephyr/src/opendisplay_sensor_npm1300.c"

#define BUS 2u
#define SCL 0x21u
#define SDA 0x22u
#define MSD_BYTE 10u
#define OTHER_BYTE 3u

static struct od_config cfg;
const struct od_config *opendisplay_get_global_config(void) { return &cfg; }
static bool confirmed = true;                /* no restart brings an older firmware back */
bool od_health_app_confirmed(void) { return confirmed; }
static uint8_t msd, other_msd;
static unsigned adverts;
void opendisplay_ble_set_dynamic_byte(uint8_t index, uint8_t value)
{
    CHECK(index == MSD_BYTE || index == OTHER_BYTE);
    *(index == MSD_BYTE ? &msd : &other_msd) = value;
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

static unsigned logged_off;
void _od_log(int level, const char *fmt, ...)
{
    (void)level;
    if (strstr(fmt, "charger off") != NULL) ++logged_off;
}

/* ---- the chip ---- */

static uint8_t reg[16][256];
static unsigned charge_ma, charge_mv, transfers, starts;
static unsigned vbat_mv;
static int air_c, heating_c;                 /* a running charger warms the chip */
static bool unplugged, full;
static bool held_back;                       /* charged once, and a second time is disabled */
static bool halted;                          /* by a fault, until that is cleared and released */
static bool timer_over;                      /* its fault cannot be cleared before the timer */
static unsigned timers_cleared;
static bool silent_once_off;                 /* the chip hears its switch-off and nothing after it */
static uint8_t fail_base, fail_offset;       /* a write there is not acknowledged */
static unsigned fail_writes;                 /* as many writes are not acknowledged */
static uint8_t unread_base, unread_offset;   /* a read there is not acknowledged */
static bool bus_dead;
static uint8_t garbled;                      /* the charger's register that takes a wrong value */
static bool ack_lost;                        /* the charger is switched on, but nobody hears it */
static bool silent_once_on;                  /* and the chip answers nothing from then on */
static unsigned by_pins;                     /* transfers over pins that the driver kept */
static bool stranger;                        /* another device answers at every other address */
static bool second_chip;                     /* and it is a chip like this one */
static unsigned second_starts;

/* Below 2.1 V only when register 0x50 allows it, and after a full charge again only when bit 0 of
 * 0x06 does not forbid it. */
static bool charging(void)
{
    return charge_ma != 0u && !halted && !unplugged && !full && !held_back &&
           (vbat_mv >= 2100u || (reg[0x03][0x50] & 1u) != 0u);
}

static void chip_status(void)
{
    if (full && (reg[0x03][0x06] & 1u) != 0u) held_back = true;
    reg[0x03][0x34] = charging() ? 0x09u : full ? 0x03u : 0x01u;
}

static void chip_power_on(void)
{
    memset(reg, 0, sizeof reg);
    reg[0x02][0x01] = 1u;                    /* 100 mA from USB */
    reg[0x02][0x02] = 1u;
    reg[0x03][0x08] = 8u;                    /* 32 mA */
    reg[0x03][0x0C] = reg[0x03][0x0D] = 2u;  /* 3.60 V */
    charge_ma = charge_mv = 0u;
    halted = timer_over = held_back = false;
    chip_status();
    memset(s_kept, 0x5A, sizeof s_kept);     /* it feeds the processor, whose memory is lost too */
}

static void chip_fault(uint8_t reason)
{
    reg[0x03][0x36] = reason;
    halted = true;
    timer_over = reason == 0x20u;
    chip_status();
}

static void usb_replugged(void)
{
    reg[0x03][0x36] = 0u;
    halted = timer_over = false;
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
    if (offset == garbled && garbled != 0u) reg[base][offset] = 13u;   /* 4.45 V */
    if (offset == 0x07u) {
        reg[base][0x06] &= (uint8_t)~value;
        reg[base][offset] = reg[base][0x06];
    }
    if (offset == 0x02u) {
        timer_over = false;
        ++timers_cleared;
    }
    if (offset == 0x01u && !timer_over) reg[base][0x36] = 0u;
    if (offset == 0x00u && reg[base][0x36] == 0u) halted = false;
    if (offset == 0x05u && value == 1u) {
        reg[base][0x04] = 0u;
        charge_ma = charge_mv = 0u;
        held_back = false;
    } else if (offset == 0x04u && value == 1u && charge_ma == 0u) {
        const uint8_t step = reg[base][0x0C];

        charge_ma = reg[base][0x08] * 4u + reg[base][0x09] * 2u;
        charge_mv = step < 4u ? 3500u + step * 50u : 4000u + (step - 4u) * 50u;
        ++starts;
    }
    chip_status();
}

/* A bus of the settings has the pins that they name at that moment. */
static bool settings_lead_here(uint8_t bus_id, uint8_t addr7)
{
    const struct DataBus *bus = od_config_data_bus(&cfg, bus_id);

    return bus != NULL && bus->pin_1 == SCL && bus->pin_2 == SDA && addr7 == 0x6Bu;
}

static int chip_receive(bool here, const uint8_t *data, size_t len)
{
    CHECK(len >= 3u);
    ++transfers;
    if (!here) {
        if (second_chip && data[0] == 0x03u && data[1] == 0x04u) ++second_starts;
        return stranger || second_chip ? OD_HAL_I2C_OK : OD_HAL_I2C_ENODEV;
    }
    if (bus_dead || (fail_base == data[0] && fail_offset == data[1])) return OD_HAL_I2C_EIO;
    if (fail_writes != 0u) {
        --fail_writes;
        return OD_HAL_I2C_EIO;
    }
    for (size_t i = 2u; i < len; ++i) chip_write(data[0], (uint8_t)(data[1] + i - 2u), data[i]);
    if (ack_lost && data[0] == 0x03u && data[1] == 0x04u) {
        bus_dead = silent_once_on;
        return OD_HAL_I2C_EIO;
    }
    return OD_HAL_I2C_OK;
}

int od_hal_i2c_write(uint8_t bus_id, uint8_t addr7, const uint8_t *data, uint16_t len)
{
    return chip_receive(settings_lead_here(bus_id, addr7), data, len);
}

bool od_i2c_init(struct od_i2c_bus *bus, uint8_t scl_cfg, uint8_t sda_cfg, uint32_t speed_hz,
                 bool scl_pullup, bool sda_pullup)
{
    CHECK(speed_hz == 100000u && scl_pullup && sda_pullup);
    bus->scl_cfg = scl_cfg;
    bus->sda_cfg = sda_cfg;
    return true;
}

enum od_i2c_result od_i2c_write_ex(struct od_i2c_bus *bus, uint8_t addr7, const uint8_t *data,
                                   size_t len, bool stop)
{
    CHECK(stop);
    ++by_pins;
    const bool ok = chip_receive(bus->scl_cfg == SCL && bus->sda_cfg == SDA && addr7 == 0x6Bu, data,
                                 len) == OD_HAL_I2C_OK;

    if (ok && silent_once_off) bus_dead = true;
    return ok ? OD_I2C_RES_OK : OD_I2C_RES_ERR;
}

int od_hal_i2c_write_read(uint8_t bus_id, uint8_t addr7, const uint8_t *tx, uint16_t tx_len,
                          uint8_t *rx, uint16_t rx_len)
{
    CHECK(tx_len == 2u);
    ++transfers;
    if (!settings_lead_here(bus_id, addr7) && !second_chip) {
        memset(rx, 6, rx_len);
        return stranger ? OD_HAL_I2C_OK : OD_HAL_I2C_ENODEV;
    }
    if ((bus_dead && !second_chip) || (unread_base == tx[0] && unread_offset == tx[1])) return OD_HAL_I2C_EIO;
    memcpy(rx, &reg[tx[0]][tx[1]], rx_len);
    if (!settings_lead_here(bus_id, addr7) && tx[0] == 0x03u && tx[1] == 0x04u) rx[0] = second_starts != 0u;
    return OD_HAL_I2C_OK;
}

static void battery(unsigned mv, int temperature_c)
{
    vbat_mv = mv;
    air_c = temperature_c;
    heating_c = 0;
    unplugged = full = false;
}

/* ---- the display ---- */

static void settings(uint8_t power_mode, uint8_t cell, uint32_t mah)
{
    memset(&cfg, 0, sizeof cfg);
    cfg.loaded = true;
    cfg.data_bus_count = 1u;
    cfg.data_buses[0].instance_number = BUS;
    cfg.data_buses[0].bus_type = 1u;
    cfg.data_buses[0].pin_1 = SCL;
    cfg.data_buses[0].pin_2 = SDA;
    cfg.data_buses[0].bus_speed_hz = 100000u;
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

/* The processor restarts: the chip keeps what it has, and so does s_kept. */
static void restart(void)
{
    s_charger_on = s_started = s_fault = s_checked = false;
    s_gauge_ok = s_charging = false;
    s_timeouts = 0u;
    s_published = -1;
}

static void boot(void)
{
    restart();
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

static void until_start(void)
{
    starts = 0u;
    for (unsigned i = 0u; i < 7200u && starts == 0u; ++i) run(1u);
    CHECK(starts == 1u);
}

/* A LiPo that is being charged. */
static void setup(void)
{
    chip_power_on();
    battery(3700u, 24);
    lipo();
    boot();
    run(60u);
    starts = adverts = logged_off = 0u;
}

static bool charger_is_careful(void)
{
    return (reg[0x03][0x04] & 1u) != 0u && charge_ma == 100u && charge_mv == 4100u && !halted &&
           reg[0x03][0x06] == 0u && reg[0x03][0x50] == 1u &&
           reg[0x03][0x0D] == 4u && reg[0x03][0x0E] == 0u &&     /* 4.00 V when warm, trickle to 2.9 V */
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
        reg[0x03][0x0C] = reg[0x03][0x0D] = 8u;
        reg[0x03][0x0E] = 1u;                /* trickle to 2.5 V */
        chip_write(0x03u, 0x04u, 1u);
        CHECK(charge_ma == 150u && charge_mv == 4200u);
        boot();
        CHECK(cells[i].charge ? charger_is_careful() : charger_is_off());
    }
}

static void test_other_board(void)
{
    CASE("another board does not charge: its battery sensor may be wired in another way");
    this_board = false;
    setup();
    run(3600u);
    CHECK(charger_is_off() && msd == 44u);
    this_board = true;
}

static void test_firmware_on_trial(void)
{
    CASE("a firmware on trial switches the charger off, and charges once it is confirmed");
    setup();
    CHECK(charger_is_careful());
    confirmed = false;
    boot();
    CHECK(charger_is_off() && s_kept[0] == 0u);
    run(3600u);
    CHECK(charger_is_off() && starts == 0u && msd == 44u);
    confirmed = true;
    next_check();
    CHECK(charger_is_careful() && starts == 1u);
}

static void test_update(void)
{
    CASE("an update switches the charger off within a second, and it stays off until ten minutes after");
    setup();
    od_smp_command_seen(k_uptime_get_32());
    run(1u);
    CHECK(charger_is_off() && s_kept[0] == 0u && msd == 44u && adverts == 1u);
    const uint32_t switched_off = s_check_ms;
    run(29u);
    CHECK(s_check_ms == switched_off);
    for (unsigned i = 0u; i < 1200u; ++i) {
        od_smp_command_seen(k_uptime_get_32());
        run(1u);
    }
    run(599u);
    CHECK(charger_is_off() && starts == 0u);
    next_check();
    CHECK(charger_is_careful() && starts == 1u);

    CASE("an update from seven weeks ago does not come back with the clock");
    fake_k_uptime_ms -= 660000u;
    next_check();
    CHECK(charger_is_careful() && starts == 1u);

    CASE("a chip that does not answer during an update is asked once a second");
    setup();
    od_smp_command_seen(k_uptime_get_32());
    bus_dead = true;
    run(3u);
    CHECK(!charger_is_off());
    const uint32_t asked = s_check_ms;
    fake_k_uptime_ms += 500u;
    opendisplay_sensor_npm1300_poll();
    CHECK(s_check_ms == asked);
    bus_dead = false;
    run(1u);
    CHECK(charger_is_off());
    run(700u);

    CASE("a charger that did not obey before the update is switched off within a second too");
    setup();
    bus_dead = true;
    opendisplay_sensor_npm1300_release();
    run(5u);
    bus_dead = false;
    CHECK(!charger_is_off() && !s_charger_on && s_kept[0] != 0u);
    od_smp_command_seen(k_uptime_get_32());
    run(1u);
    CHECK(charger_is_off());
    run(700u);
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

    CASE("a charger that charges nothing has the range of the start: no USB, full, a fault, a reset");
    for (unsigned i = 0u; i < 8u; ++i) {
        const int start_c = i < 4u ? 37 : 13;

        setup();
        air_c = i < 4u ? 40 : 11;
        next_check();
        CHECK(charger_is_careful());
        if (i % 4u == 0u) unplugged = true;
        if (i % 4u == 1u) full = true;
        if (i % 4u == 2u) chip_fault(0x20u);
        if (i % 4u == 3u) chip_power_on();
        chip_status();
        next_check();
        CHECK(charger_is_off() && starts == 0u);
        unplugged = full = false;
        usb_replugged();
        run(600u);
        CHECK(charger_is_off() && starts == 0u);
        air_c = start_c;
        next_check();
        CHECK(charger_is_careful() && starts == 1u);
    }

    CASE("another program had forbidden a second charge and the look at the cell's temperature");
    chip_power_on();
    battery(3700u, 24);
    lipo();
    chip_write(0x03u, 0x06u, 3u);
    boot();
    CHECK(charger_is_careful());
    full = true;
    chip_status();
    next_check();
    CHECK(!charging());
    full = false;
    chip_status();
    next_check();
    CHECK(charger_is_careful() && charging());

    CASE("so has one that another program left on");
    chip_power_on();
    battery(3700u, 40);
    chip_write(0x03u, 0x04u, 1u);
    boot();
    CHECK(charger_is_off());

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
        { 0x03u, 0x00u }, { 0x03u, 0x01u }, { 0x03u, 0x05u }, { 0x03u, 0x08u }, { 0x03u, 0x0Cu },
        { 0x03u, 0x04u }, { 0x03u, 0x07u }, { 0x03u, 0x50u },
    };
    static const uint8_t readings[][2] = {
        { 0x03u, 0x34u }, { 0x03u, 0x36u }, { 0x03u, 0x04u }, { 0x05u, 0x10u },
    };

    CASE("the charger stays off unless every value has arrived");
    for (unsigned i = 0u; i < 2u * sizeof values / sizeof values[0]; ++i) {
        setup();
        chip_power_on();
        fail_base = values[i / 2u][0];
        fail_offset = values[i / 2u][1];
        if (i % 2u == 0u) boot();
        next_check();
        CHECK(charger_is_off());
        fail_base = fail_offset = 0u;
        next_check();
        CHECK(charger_is_careful());
    }
    for (garbled = 0x0Cu; garbled <= 0x0Eu; ++garbled) {
        chip_power_on();
        boot();
        CHECK(charger_is_off());
    }
    garbled = 0u;
    ack_lost = true;
    next_check();
    CHECK(charger_is_off());
    ack_lost = false;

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

    CASE("switching off is tried again until it arrives, and before that nobody hears that it is off");
    setup();
    air_c = 60;
    fail_base = 0x03u;
    fail_offset = 0x05u;
    for (unsigned i = 0u; i < 3u; ++i) {
        next_check();
        CHECK(!charger_is_off() && logged_off == 0u && (msd & 0x80u) != 0u && adverts == 0u);
    }
    fail_base = fail_offset = 0u;
    next_check();
    CHECK(charger_is_off() && logged_off == 1u && (msd & 0x80u) == 0u && adverts == 1u);
    next_check();
    CHECK(logged_off == 1u);

    CASE("a charger that ran on while the bus was silent is not started again");
    setup();
    bus_dead = true;
    run(300u);
    CHECK(logged_off == 0u && (msd & 0x80u) != 0u);
    bus_dead = false;
    next_check();
    CHECK(charger_is_careful() && starts == 0u && adverts == 0u);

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
    CHECK(charger_is_careful() && charging());
    next_check();
    CHECK(charger_is_careful() && charging() && msd == 0xFFu);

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
    CHECK(charger_is_careful() && msd == 44u);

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

    CASE("a charger that did not switch off before is switched off over the pins of that time, also "
         "when the device restarts after the attempt, before and after it, or instead of it");
    for (unsigned i = 0u; i < 24u; ++i) {
        const unsigned change = i % 6u, restarts = i / 6u;

        setup();
        bus_dead = true;
        if (restarts == 2u) restart();
        if (restarts != 3u) opendisplay_sensor_npm1300_release();
        if (change == 0u) cfg.sensor_count = 0u;
        if (change == 1u) cfg.sensors[0].bus_id = BUS + 1u;
        if (change == 2u) cfg.sensors[0].i2c_addr_7bit = 0x55u;
        if (change == 3u) cfg.data_buses[0].pin_1 = 0x05u;
        if (change == 4u) memset(&cfg, 0, sizeof cfg);
        if (change == 5u) cfg.power_option.capacity_estimator = OD_CAPACITY_EST_LITHIUM_PRIMARY;
        if (restarts != 0u) boot();
        run(300u);
        CHECK(!charger_is_off() && logged_off == 0u);
        by_pins = 0u;
        run(300u);
        CHECK(by_pins >= 9u && by_pins <= 10u);
        bus_dead = false;
        next_check();
        CHECK(charger_is_off() && logged_off == 1u);
        by_pins = 0u;
        run(600u);
        CHECK(charger_is_off() && starts == 0u && logged_off == 1u && by_pins == 0u);
    }

    CASE("a factory reset runs before the chip is asked, and the restart after it has no settings");
    setup();
    restart();
    bus_dead = true;
    opendisplay_sensor_npm1300_release();
    CHECK(!charger_is_off());
    bus_dead = false;
    memset(&cfg, 0, sizeof cfg);
    boot();
    run(1u);
    CHECK(charger_is_off());
    transfers = 0u;
    boot();
    run(600u);
    CHECK(transfers == 0u);

    CASE("a restart with settings without the chip: its charger is off before the main loop runs");
    setup();
    cfg.sensor_count = 0u;
    boot();
    CHECK(charger_is_off());

    CASE("a charger that another program left on, and that did not obey this one either");
    chip_power_on();
    battery(3700u, 60);
    lipo();
    chip_write(0x03u, 0x04u, 1u);
    fail_base = 0x03u;
    fail_offset = 0x05u;
    boot();
    CHECK(!charger_is_off());
    cfg.sensor_count = 0u;
    boot();
    fail_base = fail_offset = 0u;
    next_check();
    CHECK(charger_is_off());

    CASE("the same, and the chip confirms nothing but the first write");
    chip_power_on();
    battery(3700u, 24);
    lipo();
    chip_write(0x03u, 0x04u, 1u);
    fail_base = unread_base = 0x03u;
    fail_offset = 0x05u;
    unread_offset = 0x34u;
    boot();
    CHECK(!charger_is_off());
    cfg.sensor_count = 0u;
    boot();
    fail_base = fail_offset = unread_base = unread_offset = 0u;
    next_check();
    CHECK(charger_is_off());

    CASE("another chip is charged only when the first one is off, also after a restart");
    for (unsigned i = 0u; i < 2u; ++i) {
        setup();
        bus_dead = true;
        opendisplay_sensor_npm1300_release();
        cfg.sensors[0].i2c_addr_7bit = 0x55u;
        second_chip = true;
        second_starts = 0u;
        if (i != 0u) boot();
        run(300u);
        CHECK(second_starts == 0u && !charger_is_off());
        bus_dead = false;
        next_check();
        CHECK(charger_is_off() && second_starts == 1u);
        second_chip = false;
    }

    CASE("another device answers where the new settings lead");
    setup();
    bus_dead = true;
    opendisplay_sensor_npm1300_release();
    cfg.sensors[0].i2c_addr_7bit = 0x55u;
    stranger = true;
    run(300u);
    opendisplay_sensor_npm1300_release();
    cfg.sensor_count = 0u;
    bus_dead = stranger = false;
    run(1u);
    CHECK(charger_is_off());

    CASE("the settings change once more, or the device restarts, before it has obeyed");
    setup();
    bus_dead = true;
    opendisplay_sensor_npm1300_release();
    cfg.sensors[0].bus_id = BUS + 1u;
    run(300u);
    bus_dead = false;
    opendisplay_sensor_npm1300_release();
    CHECK(charger_is_off());

    CASE("it had not obeyed, and the settings still charge the same cell");
    setup();
    fail_writes = 3u;
    opendisplay_sensor_npm1300_release();
    CHECK(!charger_is_off());
    run(1u);
    CHECK(charger_is_careful() && starts == 1u);
    by_pins = 0u;
    run(600u);
    CHECK(charger_is_careful() && starts == 1u && by_pins == 0u);

    CASE("new settings for a chip that is silent: nobody hears that it is off");
    setup();
    bus_dead = true;
    opendisplay_sensor_npm1300_release();
    run(120u);
    CHECK(!charger_is_off() && logged_off == 0u && (msd & 0x80u) != 0u);
    bus_dead = false;

    CASE("it obeys at last and is silent from then on: nobody hears that it charges");
    setup();
    bus_dead = true;
    opendisplay_sensor_npm1300_release();
    bus_dead = false;
    silent_once_off = true;
    run(120u);
    CHECK(charger_is_off() && (msd & 0x80u) == 0u);
    bus_dead = silent_once_off = false;

    CASE("settings that were not read to their end charge nothing");
    for (unsigned i = 0u; i < 3u; ++i) {
        setup();
        if (i == 0u) chip_power_on();
        if (i == 1u) opendisplay_sensor_npm1300_release();
        cfg.loaded = false;
        if (i != 1u) boot();
        run(120u);
        CHECK(charger_is_off() && starts == 0u);
    }

    CASE("pins on which the chip has never answered are left alone");
    setup();
    opendisplay_sensor_npm1300_release();
    cfg.data_buses[0].pin_1 = 0x05u;
    next_check();
    opendisplay_sensor_npm1300_release();
    cfg.sensor_count = 0u;
    transfers = 0u;
    run(600u);
    boot();
    run(600u);
    CHECK(transfers == 0u);

    CASE("a memory that has lost power names no pins");
    setup();
    s_kept[1] ^= 1u;
    cfg.sensor_count = 0u;
    transfers = 0u;
    boot();
    run(600u);
    CHECK(transfers == 0u);

    CASE("the byte of a sensor that is gone or has moved is empty");
    for (unsigned i = 0u; i < 4u; ++i) {
        setup();
        other_msd = 0u;
        CHECK(msd == (0x80u | 44u));
        opendisplay_sensor_npm1300_release();
        if (i == 0u) cfg.sensor_count = 0u;
        if (i == 1u) memset(&cfg, 0, sizeof cfg);
        if (i == 2u) cfg.sensors[0].msd_data_start_byte = 0xFFu;
        if (i == 3u) cfg.sensors[0].msd_data_start_byte = OTHER_BYTE;
        CHECK(msd == 0u);
        run(1u);
        CHECK(msd == 0u && (other_msd & 0x7Fu) == (i == 3u ? 44u : 0u));
        run(60u);
        CHECK(msd == 0u && other_msd == (i == 3u ? 0x80u | 44u : 0u));
    }

    CASE("settings without the chip leave the bus alone");
    chip_power_on();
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
    static const uint8_t lasting[] = { 0x01u, 0x02u, 0x04u, 0x08u, 0x10u, 0x80u, 0x21u, 0x60u };

    static const struct { uint32_t mah; unsigned times; } cells[] = {
        { 100u, 0u }, { 499u, 0u }, { 500u, 1u }, { 2000u, 4u }, { 2500u, 5u }, { 65600u, 5u },
    };

    CASE("the charge timer is cleared only as often as a cell of this size can need it");
    for (unsigned i = 0u; i < sizeof cells / sizeof cells[0]; ++i) {
        setup();
        settings(OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION, cells[i].mah);
        for (unsigned n = 0u; n < 7u; ++n) {
            chip_fault(0x20u);
            run(3700u);
        }
        CHECK(starts == cells[i].times && halted);
    }

    CASE("the charge timer is cleared after an hour, five times in a row, then only by USB");
    setup();
    settings(OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION, 4000u);
    for (unsigned row = 0u; row < 2u; ++row) {
        starts = 0u;
        for (unsigned i = 0u; i < 5u; ++i) {
            full = row != 0u;                /* a chip that reports both */
            chip_fault(0x20u);
            next_check();
            CHECK(starts == i && halted && (msd & 0x80u) == 0u);
            run(3500u);
            CHECK(starts == i && halted);
            full = false;
            run(120u);
            CHECK(starts == i + 1u && charger_is_careful() && (msd & 0x80u) != 0u);
        }
        chip_fault(0x20u);
        run(7u * 24u * 3600u);
        CHECK(starts == 5u && halted && (msd & 0x80u) == 0u);
        usb_replugged();
        next_check();
        CHECK(charger_is_careful() && (msd & 0x80u) != 0u);
    }

    CASE("an interruption does not give the cell the chip's full time again, only a cleared fault does");
    setup();
    timers_cleared = 0u;
    air_c = 60;
    next_check();
    CHECK(charger_is_off());
    air_c = 24;
    next_check();
    unread_base = 0x03u;
    unread_offset = 0x34u;
    next_check();
    CHECK(charger_is_off());
    unread_base = unread_offset = 0u;
    next_check();
    opendisplay_sensor_npm1300_release();
    CHECK(charger_is_off());
    next_check();
    boot();
    CHECK(charger_is_careful() && starts == 4u && timers_cleared == 0u);
    chip_fault(0x20u);
    run(3700u);
    CHECK(charger_is_careful() && starts == 5u && timers_cleared == 1u);
    chip_fault(0x20u);
    fail_base = 0x03u;
    fail_offset = 0x02u;
    run(3700u);
    CHECK(charger_is_off() && starts == 5u);
    fail_base = fail_offset = 0u;

    CASE("a weak source ends in the trickle timeout, which passes like the charge timer");
    setup();
    for (unsigned i = 0u; i < 7u; ++i) {
        chip_fault(0x40u);
        run(3500u);
        CHECK(halted);
        run(200u);
        CHECK(starts == (i < 4u ? i + 1u : 4u) && halted == (i >= 4u));
    }
    usb_replugged();
    next_check();
    CHECK(charger_is_careful());

    CASE("but it stays when the cell is empty");
    for (unsigned mv = 2500u; mv <= 3200u; mv += 700u) {
        setup();
        vbat_mv = mv;
        chip_fault(0x40u);
        run(24u * 3600u);
        CHECK(halted == (mv < 3100u));
    }

    CASE("a full battery ends the row");
    setup();
    settings(OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION, 4000u);
    starts = 0u;
    for (unsigned i = 0u; i < 12u; ++i) {
        chip_fault(0x20u);
        run(3700u);
        CHECK(charger_is_careful() && starts == i + 1u);
        if (i % 4u == 3u) {
            full = true;
            chip_status();
            next_check();
            full = false;
            chip_status();
        }
    }

    CASE("a start that breaks off does not end it");
    setup();
    settings(OD_POWER_MODE_BATTERY, OD_CAPACITY_EST_LI_ION, 4000u);
    for (unsigned i = 0u; i < 6u; ++i) {
        chip_fault(0x20u);
        fail_base = 0x03u;
        fail_offset = 0x0Cu;
        run(3700u);
        CHECK(!charging());
        fail_base = fail_offset = 0u;
        run(60u);
        CHECK(charging() == (i < 5u));
    }

    CASE("every other fault stays until USB is plugged in again, also with new settings");
    for (unsigned i = 0u; i < sizeof lasting; ++i) {
        setup();
        chip_fault(lasting[i]);
        reg[0x03][0x34] = 0x09u;
        next_check();
        CHECK(starts == 0u && halted && msd == 44u && adverts == 1u);
        run(7u * 24u * 3600u);
        CHECK(starts == 0u && halted);
        if (i % 2u != 0u) {
            opendisplay_sensor_npm1300_release();
            run(7200u);
            CHECK(starts == 0u && halted && charger_is_off());
        }
        usb_replugged();
        next_check();
        CHECK(charger_is_careful() && starts == i % 2u && msd == (0x80u | 44u));
    }

    CASE("so does the fault of a start that nobody has heard");
    chip_power_on();
    battery(2500u, 24);
    lipo();
    starts = 0u;
    ack_lost = silent_once_on = true;
    boot();
    CHECK(starts == 1u && charging() && bus_dead);
    ack_lost = silent_once_on = false;
    run(700u);
    chip_fault(0x40u);                       /* ten minutes of 10 mA were not enough */
    bus_dead = false;
    run(24u * 3600u);
    CHECK(starts == 1u && halted && charger_is_off());
    usb_replugged();
    next_check();
    CHECK(charger_is_careful() && starts == 2u);

    CASE("a restart of the device clears a fault once");
    for (unsigned i = 0u; i < 2u; ++i) {
        setup();
        vbat_mv = 2500u;
        chip_fault(i == 0u ? 0x20u : 0x40u);
        boot();
        CHECK(charger_is_careful() && starts == 1u);
        chip_fault(0x40u);
        run(24u * 3600u);
        CHECK(starts == 1u && halted);
    }
    setup();
    chip_fault(0x40u);
    fail_base = 0x03u;
    fail_offset = 0x01u;
    boot();
    CHECK(starts == 0u && halted);           /* that start broke off and does not count */
    fail_base = fail_offset = 0u;
    next_check();
    CHECK(charger_is_careful() && starts == 1u);
    setup();
    chip_fault(0x20u);
    boot();
    starts = 0u;
    for (unsigned i = 0u; i < 6u; ++i) {
        chip_fault(0x20u);
        run(3700u);
    }
    CHECK(starts == 4u && halted);           /* as for every cell of 2000 mAh */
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

    CASE("so it does after every other start, and a restart of the charger is no news");
    for (unsigned i = 0u; i < 4u; ++i) {
        setup();
        if (i == 0u || i == 3u) chip_power_on();
        if (i == 1u) chip_fault(0x20u);
        if (i == 2u) {
            air_c = 60;
            next_check();
            air_c = 24;
        }
        until_start();
        if (i == 3u) {
            opendisplay_sensor_npm1300_release();
            until_start();
        }
        adverts = transfers = 0u;
        run(1u);
        CHECK(transfers != 0u && (msd & 0x80u) != 0u && adverts == (i == 0u ? 0u : 1u));
        transfers = 0u;
        run(29u);
        CHECK(transfers == 0u);
        run(1u);
        CHECK(transfers != 0u);
    }

    CASE("a start that does not last is not repeated every second");
    setup();
    for (unsigned i = 0u; i < 620u; ++i) {
        chip_power_on();
        run(1u);
    }
    CHECK(starts >= 20u && starts <= 42u);

    CASE("the charging flag follows the chip, and only its changes renew the advertisement");
    setup();
    battery(3770u, 24);
    next_check();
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
    CHECK(NPM1300_KEPT_OVER_RESTART == 1);
    CHECK(NPM1300_UPDATE_SEEN == 1);
}

int main(void)
{
    test_cells();
    test_other_board();
    test_firmware_on_trial();
    test_update();
    test_temperature();
    test_transfers();
    test_new_settings();
    test_faults();
    test_advertised();
    test_callers();
    return OD_CHECK_REPORT("nordic_npm1300");
}
