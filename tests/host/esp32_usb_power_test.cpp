// USB power on a board behind a USB-UART chip: its battery charger, an SY6974B, tells, or a pin.
#include "od_config.h"
#include "od_hal_gpio.h"
#include "od_hal_i2c.h"
#include "od_hal_time.h"
#include "usb_power.h"

#undef NDEBUG
#include <cassert>
#include <initializer_list>

struct od_config globalConfig;

static uint32_t now = 1;
static unsigned reads;
static bool charger, plugged;
static uint8_t part = 0x40;

static bool pinInput, pinHigh;

uint32_t od_hal_uptime_ms() { return now; }

bool od_hal_gpio_pin_valid(uint8_t pin) { return pin < 49u; }

void od_hal_gpio_config_input(uint8_t pin, bool pullUp, bool pullDown)
{
    assert(pin == globalConfig.power_option.usb_power_pin && !pullUp && !pullDown);
    pinInput = true;
}

int od_hal_gpio_read(uint8_t pin)
{
    assert(pin == globalConfig.power_option.usb_power_pin && pinInput);
    return pinHigh;
}

int od_hal_i2c_write_read(uint8_t bus, uint8_t address, const uint8_t *reg, uint16_t txLen, uint8_t *rx, uint16_t rxLen)
{
    ++reads;
    assert(bus == 7u);
    if (address != 0x6Bu || !charger) return OD_HAL_I2C_ENODEV;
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
    globalConfig.data_bus_count = 1;
    globalConfig.data_buses[0].bus_type = OD_BUS_TYPE_I2C;
    globalConfig.data_buses[0].instance_number = 7;
    globalConfig.sensor_count = 1;
    globalConfig.sensors[0].sensor_type = OD_SENSOR_TYPE_SHT40;
    globalConfig.sensors[0].bus_id = 7;

    charger = plugged = true;
    poll(4);
    assert(!reads && !usbPowerKnown() && !usbPowerPresent());   // nothing in the settings, nothing asked

    globalConfig.sensor_count = 2;
    globalConfig.sensors[1].sensor_type = OD_SENSOR_TYPE_SY6974B;
    globalConfig.sensors[1].bus_id = 7;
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

    globalConfig.power_option.power_mode = OD_POWER_MODE_SOLAR;
    poll(1);
    assert(usbPowerKnown() && usbPowerPresent());

    globalConfig.power_option.power_mode = OD_POWER_MODE_BATTERY;
    globalConfig.sensors[1].i2c_addr_7bit = 0x6A;
    poll(3);
    assert(!usbPowerKnown());           // the address in the settings is the one it asks
    globalConfig.sensors[1].i2c_addr_7bit = 0xFF;
    poll(1);
    assert(usbPowerKnown() && usbPowerPresent());

    globalConfig.sensors[1].bus_id = 0xFF;      // a charger that belongs to no bus
    poll(3);
    assert(!usbPowerKnown());
    globalConfig.sensors[1].bus_id = 7;

    globalConfig.power_option.usb_power_pin = 254;  // no such pin: the charger tells
    poll(1);
    assert(!pinInput && usbPowerKnown() && usbPowerPresent());
    const unsigned asked = reads;
    globalConfig.power_option.usb_power_pin = 9;
    for (const uint8_t flags : {0u, OD_CHARGER_FLAG_USB_POWER_ACTIVE_LOW}) {
        globalConfig.power_option.charger_flags = flags;
        for (const bool high : {true, false, true}) {
            pinHigh = high;
            poll(1);
            assert(usbPowerKnown() && usbPowerPresent() == (high != (flags != 0u)));
        }
    }
    assert(pinInput && reads == asked);
    return 0;
}
