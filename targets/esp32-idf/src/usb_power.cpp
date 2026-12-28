#include "usb_power.h"

#if OD_LIGHT_SLEEP && CONFIG_ESP_CONSOLE_USB_CDC

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "hal/usb_serial_jtag_ll.h"
#include "hal/usb_wrap_ll.h"
#include "soc/io_mux_reg.h"
#include "soc/usb_reg.h"
#include "soc/usb_struct.h"
#include "soc/usb_wrap_struct.h"

#include "od_config.h"
#include "od_hal_gpio.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_log.h"

extern struct od_config globalConfig;

// The data lines tell what is plugged in. A computer sends a frame every millisecond and pulls both
// lines low through 15 kOhm, asleep too. A charger joins the two lines.
//   Attached (the console is on the bus): frames, or D- stays low against a pull-up: a computer.
//   Detached: D+ is driven low and D- pulled up. D- high: nothing there. Low: a computer or a charger.
static constexpr gpio_num_t kDm = (gpio_num_t)USB_INT_PHY0_DM_GPIO_NUM;
static constexpr gpio_num_t kDp = (gpio_num_t)USB_INT_PHY0_DP_GPIO_NUM;

static constexpr uint32_t kSettleMs = 200;     // for the contacts of a plug, and for frames to start
static constexpr uint32_t kRetryMs = 60000;    // a computer taken for a charger while it was plugged in

static bool s_started;
static bool s_attached;
static bool s_present;
static uint32_t s_frame;
static uint32_t s_sinceMs;   // attached: last frame, or the attach; detached: the last attach

static void attach(void)
{
    gpio_set_direction(kDp, GPIO_MODE_INPUT);
    gpio_set_direction(kDm, GPIO_MODE_INPUT);
    gpio_pullup_dis(kDm);
    usb_serial_jtag_ll_phy_enable_pad(true);
    usb_wrap_ll_phy_enable_pad(&USB_WRAP, true);
    USB0.dctl = USB0.dctl & ~USB_SFTDISCON_M;
    s_attached = true;
}

static void detach(void)
{
    USB0.dctl = USB0.dctl | USB_SFTDISCON_M;
    usb_wrap_ll_phy_enable_pad(&USB_WRAP, false);
    usb_serial_jtag_ll_phy_enable_pad(false);
    od_hal_gpio_config_output((uint8_t)kDp, false);
    od_hal_gpio_config_input((uint8_t)kDm, true, false);
    s_attached = false;
    od_hal_delay_ms(2);
}

static bool nobodyOnBus(void)
{
    gpio_pullup_en(kDm);
    esp_rom_delay_us(100);
    const bool nobody = gpio_get_level(kDm) != 0 && gpio_get_level(kDp) != 0;
    gpio_pullup_dis(kDm);
    return nobody;
}

static void setPresent(bool present, const char *what)
{
    if (s_present == present) return;
    s_present = present;
    od_log_info("USB power: %s", what);
}

static void IRAM_ATTR onPlug(void *arg)
{
    (void)arg;
    gpio_intr_disable(kDm);   // a level: it would fire again at once
    lightSleepWakeFromIsr();
}

// The ROM hands the running USB connection over to the next start, so the port has to be on the bus.
static void attachForRestart(void)
{
    if (!s_attached) attach();
}

// Where a board uses GPIO19/20 as a bus, its USB socket is not on the chip's own port.
static bool pinsTaken(void)
{
    for (uint8_t i = 0; i < globalConfig.data_bus_count; i++) {
        const struct DataBus &bus = globalConfig.data_buses[i];
        if (bus.pin_1 == kDm || bus.pin_1 == kDp || bus.pin_2 == kDm || bus.pin_2 == kDp) return true;
    }
    return false;
}

void usbPowerPoll(void)
{
    if (!lightSleepPossible() || pinsTaken()) {
        if (s_started && !s_attached) attach();
        s_present = false;
        return;
    }
    const uint32_t now = od_hal_uptime_ms();
    if (!s_started) {
        s_started = true;
        (void)od_hal_gpio_config_irq_arg((uint8_t)kDm, OD_GPIO_EDGE_FALLING, onPlug, nullptr);
        gpio_intr_disable(kDm);
        (void)esp_register_shutdown_handler(attachForRestart);
        attach();
        s_sinceMs = now - kSettleMs;   // on the bus since the start of the console
    }
    if (s_attached) {
        const uint32_t frame = (USB0.dsts >> USB_SOFFN_S) & USB_SOFFN_V;
        if (frame != s_frame) {
            s_frame = frame;
            s_sinceMs = now;
            setPresent(true, "a computer");
            return;
        }
        if (now - s_sinceMs < kSettleMs) return;
        if (!nobodyOnBus()) {
            setPresent(true, "a computer, no frames");
            return;
        }
        detach();
    }
    if (gpio_get_level(kDm) != 0) {
        setPresent(false, "none");
        return;
    }
    const bool plugged = !s_present;
    setPresent(true, "plugged in");
    if (plugged || now - s_sinceMs >= kRetryMs) {
        attach();
        s_sinceMs = now;
    }
}

bool usbPowerPresent(void)
{
    return s_present;
}

void usbPowerArmWake(bool arm)
{
    if (!s_started || s_attached || s_present) return;
    if (arm) {
        gpio_wakeup_enable(kDm, GPIO_INTR_LOW_LEVEL);
        gpio_intr_enable(kDm);
        return;
    }
    gpio_intr_disable(kDm);
    gpio_wakeup_disable(kDm);
    gpio_sleep_sel_dis(kDm);   // gpio_wakeup_disable() hands the pin back to be cut off in light sleep
}

#elif OD_LIGHT_SLEEP

#include "device_control.h"
#include "od_config.h"
#include "od_hal_gpio.h"
#include "od_hal_i2c.h"
#include "od_hal_time.h"
#include "od_log.h"

extern struct od_config globalConfig;

// Silergy SY6974B, a battery charger. Only read: a write would start its watchdog, which then resets it.
static constexpr uint8_t kChargerAddress = 0x6B;
static constexpr uint8_t kRegBus = 0x0A;       // bit 7: there is a voltage on USB
static constexpr uint8_t kBusGood = 0x80;
static constexpr uint8_t kPartMask = 0x78;     // in the register after it
static constexpr uint8_t kPart = 0x40;

static constexpr uint32_t kPollMs = 1000;
static constexpr uint8_t kMaxFails = 3;        // one failed read is no answer

static bool s_polled;
static bool s_known;
static bool s_present;
static uint8_t s_fails;
static uint8_t s_pin;                          // set up as an input
static uint32_t s_polledMs;

static bool readUsbPin(bool *present)
{
    const struct PowerOption &power = globalConfig.power_option;
    const uint8_t pin = power.usb_power_pin;
    if (pin == 0u || !od_hal_gpio_pin_valid(pin)) return false;
    if (s_pin != pin) od_hal_gpio_config_input(pin, false, false);
    s_pin = pin;
    const bool high = od_hal_gpio_read(pin) != 0;
    *present = high != ((power.charger_flags & OD_CHARGER_FLAG_USB_POWER_ACTIVE_LOW) != 0u);
    return true;
}

static bool readCharger(bool *present)
{
    for (uint8_t i = 0; i < globalConfig.sensor_count; i++) {
        const struct SensorData &sensor = globalConfig.sensors[i];
        const bool own = sensor.i2c_addr_7bit != 0u && sensor.i2c_addr_7bit != 0xFFu;
        uint8_t value[2];
        if (sensor.sensor_type != OD_SENSOR_TYPE_SY6974B || sensor.bus_id == 0xFFu ||
            od_hal_i2c_write_read(sensor.bus_id, own ? sensor.i2c_addr_7bit : kChargerAddress, &kRegBus, 1u, value,
                                  sizeof value) != OD_HAL_I2C_OK ||
            (value[1] & kPartMask) != kPart) {
            continue;
        }
        *present = (value[0] & kBusGood) != 0;
        return true;
    }
    return false;
}

void usbPowerPoll(void)
{
    const uint32_t now = od_hal_uptime_ms();
    bool present;
    if (!deepSleepPowerMode(globalConfig.power_option.power_mode)) {
        s_known = s_present = false;
        return;
    }
    if (s_polled && now - s_polledMs < kPollMs) return;
    s_polled = true;
    s_polledMs = now;
    if (!readUsbPin(&present) && !readCharger(&present)) {
        if (s_fails < kMaxFails && ++s_fails == kMaxFails) s_known = s_present = false;
        return;
    }
    if (!s_known || s_present != present) od_log_info("USB power: %s", present ? "plugged in" : "none");
    s_fails = 0;
    s_known = true;
    s_present = present;
}

bool usbPowerKnown(void)
{
    return s_known;
}

bool usbPowerPresent(void)
{
    return s_present;
}

// A plug is noticed on the next pass of the loop.
void usbPowerArmWake(bool arm)
{
    (void)arm;
}

#endif
