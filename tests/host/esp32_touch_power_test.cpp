// A GT911 in deep sleep: asleep by command, or held in reset where that does not work. The same on
// battery on a board that sleeps between its adverts.
#include "driver/gpio.h"
#include "od_adv_app.h"
#include "od_config.h"
#include "od_hal_gpio.h"
#include "od_hal_i2c.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_touch_gt911.h"
#include "touch_input.h"
#include "wake_action.h"

#undef NDEBUG
#include <cassert>
#include <cstring>

static constexpr uint8_t kRst = 48, kInt = 2, kEnable = 42, kAddress = 0x14;

struct od_config globalConfig;
uint8_t dynamicreturndata[11];

static uint32_t now;
static bool canSleep, usbPower, silent, finger;
static uint8_t published;   // the first byte of the touch in the adverts
static uint8_t onAir;       // the same when the loop was told not to sleep yet
static int level[GPIO_NUM_MAX];
static bool asleep;         // by command, while INT stays low
static unsigned traffic;    // I2C transactions that reached the chip

// The GT911 answers while its reset line is high and it is awake. `silent`: not even then.
static bool answers(uint8_t bus, uint8_t address)
{
    const bool up = bus == 0u && address == kAddress && level[kRst] == 1 && !asleep && !silent;
    if (up) ++traffic;
    return up;
}

static void drive(uint8_t pin, bool high)
{
    if (fake_esp32_pin_held(pin)) return;
    level[pin] = high;
    if ((pin == kInt && high) || (pin == kRst && !high)) asleep = false;
}

int od_hal_i2c_probe(uint8_t bus, uint8_t address) { return answers(bus, address) ? OD_HAL_I2C_OK : OD_HAL_I2C_ENODEV; }
int od_hal_i2c_write(uint8_t bus, uint8_t address, const uint8_t *data, uint16_t len)
{
    if (!answers(bus, address)) return OD_HAL_I2C_ENODEV;
    if (len == 3u && data[0] == 0x80u && data[1] == 0x40u && data[2] == 0x05u) asleep = level[kInt] == 0;
    return OD_HAL_I2C_OK;
}
int od_hal_i2c_read(uint8_t bus, uint8_t address, uint8_t *data, uint16_t len)
{
    if (!answers(bus, address)) return OD_HAL_I2C_ENODEV;
    std::memset(data, finger ? 0x81 : 0, len);
    if (len >= 4u) std::memcpy(data, "911", 4);
    return OD_HAL_I2C_OK;
}
int od_hal_i2c_write_read(uint8_t bus, uint8_t address, const uint8_t *, uint16_t, uint8_t *data, uint16_t len)
{
    return od_hal_i2c_read(bus, address, data, len);
}

void od_hal_gpio_config_output(uint8_t pin, bool high) { drive(pin, high); }
void od_hal_gpio_set_mode_output(uint8_t) {}
void od_hal_gpio_config_input(uint8_t pin, bool pullUp, bool) { if (pullUp) drive(pin, true); }
void od_hal_gpio_write(uint8_t pin, bool high) { drive(pin, high); }
int od_hal_gpio_read(uint8_t) { return 1; }
bool od_hal_gpio_pin_valid(uint8_t pin) { return pin < GPIO_NUM_MAX; }
int od_hal_gpio_config_irq(uint8_t, od_hal_gpio_edge_t, od_hal_gpio_irq_fn) { return 0; }
void od_hal_gpio_clear_irq(uint8_t) {}
void od_hal_gpio_irq_lock(void) {}
void od_hal_gpio_irq_unlock(void) {}

bool lightSleepPossible(void) { return canSleep; }
void lightSleepWake(void) { onAir = published; }
bool usbPowerPresent(void) { return usbPower; }
bool initOrRestoreWireForBus(uint8_t bus) { return bus == 0u; }
void invalidateOpenDisplayWire(void) {}
bool transferActive(void) { return false; }
void WakeActions::noteInput() {}
void updatemsdata() { published = dynamicreturndata[1]; }
void od_adv_app_boost(void) {}
uint32_t od_hal_uptime_ms() { return now; }
void od_hal_delay_ms(uint32_t ms) { now += ms; }
void od_hal_delay_us(uint32_t) {}

// Loop passes for `ms`; true if the chip was asked for touches.
static bool polledDuring(uint32_t ms)
{
    const unsigned before = traffic;
    for (const uint32_t end = now + ms; now < end; now += 100u) processTouchInput();
    return traffic != before;
}

static bool off() { return !polledDuring(5000) && asleep; }
static bool inReset() { return !polledDuring(5000) && level[kRst] == 0; }
static bool on() { return polledDuring(5000) && level[kRst] == 1; }

// The start after a deep sleep, which loses the RAM but no pad hold.
static void wake()
{
    (void)od_touch_gt911_init(nullptr, now);
    initTouchInput();
    assert(!fake_esp32_pin_held(kInt) && !fake_esp32_pin_held(kRst) && !fake_esp32_pin_held(kEnable));
    assert(on());
}

static void testOnBattery()
{
    (void)od_touch_gt911_init(nullptr, now);
    silent = canSleep = true;           // no answer at the start, then a new config finds it
    initTouchInput();
    processTouchInput();
    silent = false;
    initTouchInput();
    assert(off());
    canSleep = false;

    assert(on());                       // a board that does not sleep between its adverts keeps it

    canSleep = usbPower = true;
    assert(on());
    usbPower = false;
    processTouchInput();
    assert(off());

    touchSuspendForEpdRefresh();        // a refresh on battery
    touchResumeAfterEpdRefresh();
    assert(off());
    touchForceResume();                 // the end of every connection
    assert(off());
    touchSuspendForEpdRefresh();        // one that was aborted
    touchForceResume();
    assert(off());
    initTouchInput();                   // a new config
    assert(off());

    usbPower = true;
    processTouchInput();
    assert(on());
    touchSuspendForEpdRefresh();
    assert(!polledDuring(5000));
    touchResumeAfterEpdRefresh();
    assert(on());

    finger = true;                      // still down when USB goes: 1 contact, then 6, a release
    assert(on() && (published & 0x0Fu) == 1u);
    usbPower = false;
    processTouchInput();
    assert(off() && (onAir & 0x0Fu) == 6u);
    finger = false;
    usbPower = true;
    processTouchInput();
    assert(on());

    silent = true;                      // one that takes no command is held in reset
    usbPower = false;
    processTouchInput();
    assert(inReset());
    silent = false;
    usbPower = true;
    processTouchInput();
    assert(on());

    usbPower = false;
    processTouchInput();
    assert(off());
    touchPrepareForDeepSleep();         // asleep already
    assert(asleep && fake_esp32_pin_held(kInt) && !fake_esp32_pin_held(kRst));
    globalConfig.touch_controller_count = 0;
    processTouchInput();
    assert(!polledDuring(5000));
}

int main()
{
    globalConfig.loaded = true;
    globalConfig.data_bus_count = 1;
    globalConfig.data_buses[0].bus_type = OD_BUS_TYPE_I2C;
    globalConfig.data_buses[0].pin_1 = 20;
    globalConfig.data_buses[0].pin_2 = 19;
    globalConfig.touch_controller_count = 1;
    struct TouchController &touch = globalConfig.touch_controllers[0];
    touch.touch_ic_type = OD_TOUCH_IC_GT911;
    touch.i2c_addr_7bit = kAddress;
    touch.int_pin = kInt;
    touch.rst_pin = kRst;
    touch.poll_interval_ms = 100;
    touch.touch_data_start_byte = 1;
    wake();

    for (int cycle = 0; cycle < 2; ++cycle) {
        touchPrepareForDeepSleep();
        assert(asleep && fake_esp32_pin_held(kInt) && level[kInt] == 0);
        assert(!fake_esp32_pin_held(kRst) && level[kRst] == 1);
        wake();
    }

    silent = true;                      // one that takes no command is held in reset
    touchPrepareForDeepSleep();
    assert(!asleep && fake_esp32_pin_held(kRst) && level[kRst] == 0);
    silent = false;
    wake();

    touch.enable_pin = kEnable;         // one whose supply can be switched off
    wake();
    touchPrepareForDeepSleep();
    assert(!asleep && fake_esp32_pin_held(kEnable) && level[kEnable] == 0);
    assert(fake_esp32_pin_held(kRst) && level[kRst] == 0);

    touch.enable_pin = 0;
    testOnBattery();
    return 0;
}
