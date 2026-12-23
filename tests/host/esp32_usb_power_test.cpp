// USB power on a board behind a USB-UART chip: its battery charger, an SY6974B, tells.
#include "od_config.h"
#include "od_hal_i2c.h"
#include "od_hal_time.h"
#include "usb_power.h"

#undef NDEBUG
#include <cassert>

struct od_config globalConfig;

static uint32_t now = 1;
static unsigned reads;
static bool charger, plugged;
static uint8_t part = 0x40;

uint32_t od_hal_uptime_ms() { return now; }

int od_hal_i2c_write_read(uint8_t bus, uint8_t address, const uint8_t *reg, uint16_t txLen, uint8_t *rx, uint16_t rxLen)
{
    ++reads;
    if (bus != 7u || address != 0x6Bu || !charger) return OD_HAL_I2C_ENODEV;
    assert(txLen == 1u && *reg == 0x0Au && rxLen == 2u);
    rx[0] = plugged ? 0x80 : 0x7F;
    rx[1] = part;
    return OD_HAL_I2C_OK;
}

static void poll(unsigned times)
{
    while (times--) {
        now += 1000u;
        usbPowerPoll();
    }
}

int main()
{
    globalConfig.power_option.power_mode = OD_POWER_MODE_BATTERY;
    globalConfig.data_bus_count = 2;
    globalConfig.data_buses[0].bus_type = OD_BUS_TYPE_SPI;
    globalConfig.data_buses[0].instance_number = 7;
    globalConfig.data_buses[1].bus_type = OD_BUS_TYPE_I2C;
    globalConfig.data_buses[1].instance_number = 7;

    usbPowerPoll();
    assert(!usbPowerKnown() && !usbPowerPresent());

    charger = plugged = true;
    poll(1);
    assert(usbPowerKnown() && usbPowerPresent());
    plugged = false;
    poll(1);
    assert(usbPowerKnown() && !usbPowerPresent());

    const unsigned before = reads;      // at most once a second
    usbPowerPoll();
    now += 500u;
    usbPowerPoll();
    assert(reads == before);

    plugged = true;
    poll(1);
    charger = false;                    // two failed reads change nothing, the third does
    poll(2);
    assert(usbPowerKnown() && usbPowerPresent());
    poll(1);
    assert(!usbPowerKnown() && !usbPowerPresent());
    charger = true;
    poll(1);
    assert(usbPowerKnown() && usbPowerPresent());

    part = 0x38;                        // another chip at that address
    poll(3);
    assert(!usbPowerKnown() && !usbPowerPresent());
    part = 0x40;
    poll(1);
    assert(usbPowerKnown());

    globalConfig.power_option.power_mode = OD_POWER_MODE_USB;
    usbPowerPoll();
    assert(!usbPowerKnown() && !usbPowerPresent());
    return 0;
}
