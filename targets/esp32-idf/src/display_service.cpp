#include "od_action.h"
#include "od_claim_mode.h"
#include "display_service.h"
#include "device_control.h"
#include "od_cmd_reply.h"

#include <algorithm>
#include <stdio.h>
#include <string.h>
#include "od_hal_i2c.h"
#include "od_hal_i2c_esp.h"
#include "od_hal_gpio.h"
#include "od_data_bus_esp.h"
#include "od_esp_gpio_range.h"
#include "od_hal_time.h"
#include "od_hal_sleep.h"
#include "od_hal_adc.h"
#include "structs.h"
/* shared/core: the 16-byte MSD encoding. This target no longer assembles those bytes. */
#include "od_advert.h"
#include "od_color.h"
#include "od_log.h"
#include "od_watchdog_app.h"
#include "buzzer_control.h"
#include "od_sensor_sht40.h"
#include "od_sensor_bq27220.h"
#include "sensor_axp2101.h"
#include "sensor_aht20.h"
#include "communication.h"
#include "boot_screen.h"
#include "link_owner.h"
#include "session_guard.h"
#include "od_sec2.h"
#include "od_sec2_trace.h"
#include "touch_input.h"
#include "od_zlib_pump.h"
#include "od_flash_app.h"
#include "od_imgstore.h"
#include "od_spi_raw_app.h"
#include "od_store.h"
#include "od_store_display.h"
#include "od_store_esp.h"
#include "od_store_write.h"
#include "od_store_qualified_esp.h"
#include "od_store_inventory_app.h"
#include "od_slideshow.h"
#include "esp_heap_caps.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "od_display.h"
#include "od_drive_app.h"
#include "od_controller_esp.h"
#include "od_display_esp.h"
#include "od_epd.h"
#include "od_epd_cfg.h"
#include "od_epd_esp.h"
#include "display_native.h"
#include "wake_action.h"

#include "wifi_service.h"

#include "ble_transport.h"
#include "od_rxq.h"

extern struct od_config globalConfig;
extern uint8_t msd_payload[16];
extern uint8_t dynamicreturndata[11];
extern uint8_t rebootFlag;
extern uint8_t activeLedInstance;
extern bool connectionRequested;
extern uint8_t mloopcounter;
extern bool displayPowerState;
// EPD panel power state machine — variables DEFINED in main.h TU; enum +
// EPD_KEEPALIVE_MAX_S live in display_service.h.
extern volatile uint8_t pwrmgmState;
extern uint32_t pwrmgmOffDeadlineMs;
extern uint8_t decompressionChunk[OPENDISPLAY_DECOMPRESSION_CHUNK_SIZE];
volatile bool epdRefreshInProgress = false;

// The ONE place the refresh bracket is closed, on every path.
//
// Both bracket sites used to assign epdRefreshInProgress = false inline. Routing
// them through a helper is what makes the R4 refresh exclusion implementable: a
// loop-side edge detector cannot see this transition, because loop() does not run
// for the refresh's whole duration -- both edges happen inside the blocking
// handler while wall-clock time passes. The activity clock has to be re-stamped AT
// the transition or a naive od_hal_uptime_ms()-lastStamp accrues the entire refresh and drops
// an actively engaged client the instant loop() resumes.
//
// Re-stamping can only ever DELAY a drop, never cause a spurious one, which is why
// it is safe to apply unconditionally here. A future third refresh path gets the
// exclusion by calling this instead of remembering a second statement.
void endRefresh(void) {
    epdRefreshInProgress = false;
    linkStampRefreshEnd();
}

extern uint32_t displayed_etag;

void pwrmgm(bool onoff);
void flashLed(uint8_t color, uint8_t brightness);

// od_txq's only drainer is the loop task, which is the same task running these handlers -- so
// anything queued here stays queued until we return. Call od_cmd_flush_before_refresh() before any
// multi-second blocking work (see the refresh tail).

// Shared by both watchdogs below. Measured from START, not from the last accepted
// frame, so it bounds the whole transfer rather than a stall -- see the residual
// note in docs/PLAN_WORK_GATE_TRANSFER_TERMS_2026-07-29.md before changing that.
static const uint32_t TRANSFER_WATCHDOG_MS = 900000UL;   // 15 min (upload + refresh window)

void checkTransferTimeouts(void) {
    const uint32_t now = od_hal_uptime_ms();
    if (od_store_esp_upload_lost(now)) {
        od_log_warn("SD card removed during upload");
#if OD_CAP_STORE_WRITE
        // A bound qualified upload is ended, never replaced: its release must not clean up.
        if (od_store_write_active()) {
            od_store_write_invalidate(OD_STORE_ID_NONE, 0u);
            return;
        }
#endif
        od_xfer_replace_active();
        return;
    }
    // No "&& startTime > 0" sentinel on either watchdog: each START sets the active
    // flag and its od_hal_uptime_ms() stamp in straight-line setup with no return between, so
    // the flag already implies a valid stamp. Zero is a legitimate stamp -- treating
    // it as "unset" would permanently disable the watchdog for a transfer that began
    // in the ~1 ms window where od_hal_uptime_ms() wraps through zero. Of order one in 10^9
    // transfers, so this is removing a special case from the invariant rather than
    // fixing a live risk.
    // Both branches route through the ONE teardown routine (CONNECTION_POLICY R6's
    // teardown extended to a non-disconnect trigger). This function is cited in the
    // freeze-hardening plan as the very reason a shared routine is needed -- it is
    // where a watchdog once tore down a panel while leaving its pipe session live --
    // so exempting it would have argued for the routine while leaving the original
    // drift source untouched.
    //
    // Three deliberate behaviour changes come with it: crypto is now cleared (it
    // used to survive), the link is now dropped, and teardown is no longer selective
    // (each branch used to clean one transfer half). Dropping follows from clearing:
    // a retained link whose session is gone draws RESP_AUTH_REQUIRED with no event
    // to explain it. The client must restart the transfer either way, since the
    // transfer state is gone regardless.
    //
    // dropLink=true dispatches on the OWNER'S transport inside the abort -- this
    // watchdog is origin-agnostic (both tests below read transfer state, not
    // origin), so a timed-out LAN transfer must lose its socket, not some unrelated
    // BLE handle.
    // Drop the link only when the slot's owner is the transport that OWNS THIS
    // TRANSFER. Under the claim CAS the two agree in every sequence I can construct
    // -- a session that does not hold the slot is refused rather than admitted, and
    // every abort clears transfer state BEFORE releasing -- so this comparison is
    // defensive rather than load-bearing. It is kept because the cost is one test
    // and the failure it guards against (dropping an innocent client's link over
    // another transport's stuck transfer) is invisible from the log.
    const LinkId owner = linkOwnerId();
    const bool lanOwnsTransfer = (transferSessionOrigin() != OD_ORIGIN_BLE);
    const bool dropOwnersLink =
        (lanOwnsTransfer && owner.who == OWNER_LAN) ||
        (!lanOwnsTransfer && owner.who == OWNER_BLE);

    if (od_xfer_report_timeout(now, TRANSFER_WATCHDOG_MS)) {
        abortToKnownState("shared transfer watchdog", dropOwnersLink, owner);
        return;
    }

}

#define AXP2101_SLAVE_ADDRESS 0x34
#define AXP2101_REG_POWER_STATUS 0x00
#define AXP2101_REG_DC_ONOFF_DVM_CTRL 0x80
#define AXP2101_REG_LDO_ONOFF_CTRL0 0x90
#define AXP2101_REG_DC_VOL0_CTRL 0x82
#define AXP2101_REG_LDO_VOL2_CTRL 0x94
#define AXP2101_REG_LDO_VOL3_CTRL 0x95
#define AXP2101_REG_POWER_WAKEUP_CTL 0x26
#define AXP2101_REG_ADC_CHANNEL_CTRL 0x30
#define AXP2101_REG_ADC_DATA_BAT_VOL_H 0x34
#define AXP2101_REG_ADC_DATA_VBUS_VOL_H 0x38
#define AXP2101_REG_ADC_DATA_SYS_VOL_H 0x3A
#define AXP2101_REG_BAT_PERCENT_DATA 0xA4
#define AXP2101_REG_PWRON_STATUS 0x20
#define AXP2101_REG_IRQ_ENABLE1 0x40
#define AXP2101_REG_IRQ_ENABLE2 0x41
#define AXP2101_REG_IRQ_ENABLE3 0x42
#define AXP2101_REG_IRQ_STATUS1 0x48
#define AXP2101_REG_IRQ_STATUS2 0x49
#define AXP2101_REG_IRQ_STATUS3 0x4A
#define AXP2101_REG_LDO_ONOFF_CTRL1 0x91

extern uint8_t staticRowBuffer[BOOT_ROW_BUFFER_SIZE];


/* A built-in driver drives the display when 0xB3 names IT8951, or a parallel panel in a build
 * with FastEPD (display_native.h); od_controller_esp reads 0xB3 and nothing else. Every other
 * panel is driven from drive packets. */
static bool nativeClass(uint8_t cls) {
    if (cls == OD_CTRL_CLASS_IT8951) return true;
#if defined(OPENDISPLAY_FASTEPD)
    if (cls == OD_CTRL_CLASS_PARALLEL) return true;
#endif
    return false;
}

bool displayConfigUsesNativeDriver(const struct DisplayConfig *d) {
    if (d == nullptr) return false;
    if (globalConfig.display_count > 0 && d == &globalConfig.displays[0]) {
        return nativeClass(od_controller_esp()->cls);
    }
    struct od_controller_desc desc;
    od_controller_esp_describe(d, &desc);
    return nativeClass(desc.cls);
}

bool displayUsesNativeDriver(void) {
    return globalConfig.display_count > 0 && displayConfigUsesNativeDriver(&globalConfig.displays[0]);
}


static bool s_wire_open_display_ready = false;
static int8_t s_wire_sda_pin = -1;
static int8_t s_wire_scl_pin = -1;
static uint32_t s_wire_clock_hz = 0;

/* Bus bring-up, with compat/Wire.h's begin() semantics preserved EXACTLY (phase C step 14).
 *
 * A named three-line function over od_hal_i2c, not a re-implementation of the Arduino object:
 * the difference matters, because the two behaviours below are load-bearing at call sites that
 * were written against them.
 *
 *   1. ALREADY-UP WINS, whatever pins are asked for. The shim returned true without touching
 *      hardware when the bus was up, and callers rely on that to be idempotent.
 *   2. NO DEFAULT PINS. odI2cBegin(-1, -1, 100000u) with no arguments passed sda = scl = -1 and therefore
 *      returned FALSE unless the bus happened to be up already. Two call sites below are
 *      commented "Uses default I2C pins" -- THEY NEVER DID. That is a pre-existing defect,
 *      translated faithfully rather than fixed: on a board where those paths matter, giving
 *      them real pins changes which bus comes up and on which GPIOs, which is a hardware
 *      question. Flagged here so it is findable.
 */
static bool odI2cBegin(int sda, int scl, uint32_t hz) {
    if (od_hal_i2c_esp_is_up()) {
        return true;
    }
    if (sda < 0 || scl < 0) {
        return false;
    }
    return od_hal_i2c_esp_begin((uint8_t)sda, (uint8_t)scl, hz);
}

static bool wireBeginForOpenDisplay(int sda, int scl, uint32_t hz) {
    // Do not pinMode() before begin on ESP32 — periman must hand pins to the I2C driver.
    if (odI2cBegin(sda, scl, hz)) {
        od_hal_i2c_esp_set_clock(hz);
        s_wire_sda_pin = (int8_t)sda;
        s_wire_scl_pin = (int8_t)scl;
        s_wire_clock_hz = hz;
        s_wire_open_display_ready = true;
        return true;
    }
    if (hz > 100000u && odI2cBegin(sda, scl, 100000u)) {
        od_log_info("NOTE: I2C fallback to 100kHz (SDA=GPIO%d SCL=GPIO%d)", sda, scl);
        od_hal_i2c_esp_set_clock(100000u);
        s_wire_sda_pin = (int8_t)sda;
        s_wire_scl_pin = (int8_t)scl;
        s_wire_clock_hz = 100000u;
        s_wire_open_display_ready = true;
        return true;
    }
    od_log_error("I2C bus init failed (SDA=GPIO%d SCL=GPIO%d)", sda, scl);
    return false;
}

// The first usable I2C record, or nullptr. For consumers that want "whichever bus exists" rather
// than a particular one -- the panel's own bring-up, which no config field names.
static const struct DataBus* firstUsableI2cBus(void) {
    for (uint8_t i = 0; i < globalConfig.data_bus_count; i++) {
        if (dataBusUsable(globalConfig.data_buses[i])) {
            return &globalConfig.data_buses[i];
        }
    }
    return nullptr;
}

bool openDisplayI2cBusConfigured(void) {
    return firstUsableI2cBus() != nullptr;
}

void invalidateOpenDisplayWire(void) {
    if (s_wire_open_display_ready) {
        od_hal_i2c_esp_deinit();
    }
    s_wire_open_display_ready = false;
}

// bus_id is a DataBus.instance_number. 0xFF means the device was never assigned one, and is
// REFUSED rather than resolved to bus 0: substituting a bus probes an unassigned device on
// somebody else's pins, where an address collision returns a plausible-but-wrong reading instead
// of a failure (DIVERGENCE_MATRIX 13).
static bool selectConfiguredBus(uint8_t bus_id);

/* The seam shared/hal/od_hal_i2c.h's four operations call before every transaction. It lives on
 * this side because resolving a bus_id means reading globalConfig; the HAL owns the IDF bus
 * handle and nothing above it.
 *
 * IT TAKES bus_id LITERALLY, including 0xFF, because that is what the shared header promises:
 * refusing the unassigned sentinel is the CONSUMER's rule -- sensors, touch and the PMIC each
 * apply it before they get here -- and a transport that applies it too makes a record genuinely
 * numbered 0xFF unreachable. */
extern "C" bool od_hal_i2c_esp_select(uint8_t bus_id) {
    return selectConfiguredBus(bus_id);
}

/* Refuses the unassigned sentinel, then selects. For the callers that pre-open a bus rather than
 * transacting through the shared operations. */
bool initOrRestoreWireForBus(uint8_t bus_id) {
    if (bus_id == 0xFF) {
        return false;
    }
    return selectConfiguredBus(bus_id);
}

static bool selectConfiguredBus(uint8_t bus_id) {
    const struct DataBus* found = od_config_data_bus(&globalConfig, bus_id);
    if (found == nullptr || !dataBusUsable(*found)) {
        return false;
    }
    const struct DataBus& bus = *found;
    uint32_t hz = bus.bus_speed_hz ? bus.bus_speed_hz : 100000u;
    int sda = (int)bus.pin_2;
    int scl = (int)bus.pin_1;
    /* Speed is part of the identity, not just the pins. IDF fixes the clock when a DEVICE handle
     * is attached, so two instances sharing pins at different rates would otherwise leave the
     * second running at the first one's rate -- and a cached device handle keeps it. */
    if (s_wire_open_display_ready && s_wire_sda_pin == sda && s_wire_scl_pin == scl &&
        s_wire_clock_hz == hz) {
        return true;
    }
    if (s_wire_open_display_ready) {
        od_hal_i2c_esp_deinit();
        s_wire_open_display_ready = false;
    }
    if (!wireBeginForOpenDisplay(sda, scl, hz)) {
        s_wire_open_display_ready = false;
        return false;
    }
    return true;
}

void initOrRestoreWireForOpenDisplay(void) {
    // The panel has no bus_id of its own and takes the FIRST RECORD, which is what this has
    // always done -- the change here is only that it asks for that record's instance_number
    // rather than for instance 0, because those are no longer the same question. Which record
    // the panel should prefer is a separate decision and not this cutover's to make.
    if (globalConfig.data_bus_count > 0 && dataBusUsable(globalConfig.data_buses[0])) {
        (void)initOrRestoreWireForBus(globalConfig.data_buses[0].instance_number);
        return;
    }
    if (!s_wire_open_display_ready) {
        if (odI2cBegin(-1, -1, 100000u)) {
            s_wire_open_display_ready = true;
        }
    }
}

void initDataBuses(){
    od_log_info("=== Initializing Data Buses ===");
    if(globalConfig.data_bus_count == 0){
        od_log_info("No data buses configured");
        return;
    }
    for(uint8_t i = 0; i < globalConfig.data_bus_count; i++){
        struct DataBus* bus = &globalConfig.data_buses[i];
        if(bus->bus_type == 0x01){ // I2C bus
            od_log_info("Initializing I2C bus %u (instance %u)", i, bus->instance_number);
            if (!dataBusUsable(*bus)) {
                od_log_error("Invalid I2C pins for bus %u (SCL=%u, SDA=%u)", i, bus->pin_1, bus->pin_2);
                continue;
            }
            uint32_t busSpeed = (bus->bus_speed_hz > 0) ? bus->bus_speed_hz : 100000;
            if(i == 0){
                initOrRestoreWireForOpenDisplay();
                od_log_info("I2C bus %u initialized: SCL=pin%u, SDA=pin%u, Speed=%uHz", i, bus->pin_1, bus->pin_2, (unsigned)busSpeed);
            } else {
                od_log_info("I2C bus %u configured (init on demand): SCL=pin%u, SDA=pin%u, Speed=%uHz",
                    i, bus->pin_1, bus->pin_2, (unsigned)busSpeed);
            }
        }
        else if(bus->bus_type == 0x02){
            od_log_info("SPI bus %u detected (not yet implemented)", i);
            od_log_info("  Instance: %u", bus->instance_number);
        }
        else{
            od_log_warn("Unknown bus type 0x%02X for bus %u", bus->bus_type, i);
        }
    }
    od_log_info("=== Data Bus Initialization Complete ===");
}

void initio(){
    od_log_info("[initio] >> LEDs"); od_log_flush();
    if(globalConfig.led_count > 0){
        for (uint8_t i = 0; i < globalConfig.led_count; i++) {
            struct LedConfig* led = &globalConfig.leds[i];
            bool invertRed = (led->led_flags & 0x01) != 0;
            bool invertGreen = (led->led_flags & 0x02) != 0;
            bool invertBlue = (led->led_flags & 0x04) != 0;
            bool invertLed4 = (led->led_flags & 0x08) != 0;
                if (led->led_1_r != 0xFF) {
                    od_hal_gpio_config_output(led->led_1_r, invertRed);
                }
                if (led->led_2_g != 0xFF) {
                    od_hal_gpio_config_output(led->led_2_g, invertGreen);
                }
                if (led->led_3_b != 0xFF) {
                    od_hal_gpio_config_output(led->led_3_b, invertBlue);
                }
                if (fourthLedPin(led) != 0xFF) {
                    od_hal_gpio_config_output(led->led_4, invertLed4);
                }
        }
        for (uint8_t i = 0; i < globalConfig.led_count; i++) {
            if (globalConfig.leds[i].led_type == 0) {
                activeLedInstance = i;
                {
                    flashLed(0xE0, 15);
                    flashLed(0x1C, 15);
                    flashLed(0x03, 15);
                    flashLed(0xFF, 15);
                }
            }
        }
    }
    od_log_info("[initio] >> initPassiveBuzzers"); od_log_flush();
    initPassiveBuzzers();
    od_log_info("[initio] >> pwr_pin"); od_log_flush();
    if(globalConfig.system_config.pwr_pin != 0xFF){
    // Start with the rail off: LOW, or HIGH when the rail switch is active-low.
    od_hal_gpio_config_output(globalConfig.system_config.pwr_pin,
                              (globalConfig.system_config.device_flags & OD_DEVICE_FLAG_PWR_PIN_ACTIVE_LOW) != 0);
    }
    else{
        od_log_warn("Power pin not set");
    }
    od_log_info("[initio] >> initDataBuses"); od_log_flush();
    initDataBuses();
    od_log_info("[initio] >> initSensors"); od_log_flush();
    initSensors();
    od_log_info("[initio] << done"); od_log_flush();
}

void scanI2CDevices(){
    od_log_info("=== Scanning I2C Bus for Devices ===");
    initOrRestoreWireForOpenDisplay();
    uint8_t deviceCount = 0;
    uint8_t foundDevices[128];
    for(uint8_t address = 0x08; address < 0x78; address++){
        uint8_t error = (uint8_t)od_hal_i2c_esp_probe_current(address);
        if(error == 0){
            foundDevices[deviceCount] = address;
            deviceCount++;
            od_log_debug("I2C device found at address 0x%02X (%u)", address, address);
        }
        else if(error == 4){
            od_log_error("Unknown error at address 0x%02X", address);
        }
    }
    if(deviceCount == 0){
        od_log_warn("No I2C devices found on bus");
    } else {
        od_log_debug("Found %u I2C device(s)", deviceCount);
        od_log_debug("Device addresses: ");
        char addrList[700];
        int pos = snprintf(addrList, sizeof(addrList), "%s", "");
        if (pos < 0) {
            pos = 0;
            addrList[0] = '\0';
        }
        for(uint8_t i = 0; i < deviceCount && pos < (int)sizeof(addrList); i++){
            int n = snprintf(addrList + pos, sizeof(addrList) - pos, i > 0 ? ", 0x%02X" : "0x%02X", foundDevices[i]);
            if (n < 0) {
                break;
            }
            pos += n;
        }
        od_log_debug("%s", addrList);
    }
    od_log_info("=== I2C Scan Complete ===");
}

void initSensors(){
    od_log_info("=== Initializing Sensors ===");
    if(globalConfig.sensor_count == 0){
        od_log_warn("No sensors configured");
        return;
    }
    for(uint8_t i = 0; i < globalConfig.sensor_count; i++){
        struct SensorData* sensor = &globalConfig.sensors[i];
        od_log_debug("Initializing sensor %u (instance %u)", i, sensor->instance_number);
        od_log_debug("  Type: 0x%04X", sensor->sensor_type);
        od_log_debug("  Bus ID: %u", sensor->bus_id);
        if(sensor->sensor_type == OD_SENSOR_TYPE_AXP2101){
            od_log_debug("  Detected AXP2101 PMIC sensor");
        }
        else if(sensor->sensor_type == OD_SENSOR_TYPE_TEMPERATURE){
            od_log_debug("  Temperature sensor (initialization not implemented)");
        }
        else if(sensor->sensor_type == OD_SENSOR_TYPE_HUMIDITY){
            od_log_debug("  Humidity sensor (initialization not implemented)");
        }
        else if(sensor->sensor_type == OD_SENSOR_TYPE_SHT40){
            od_log_debug("  SHT40 (I2C + MSD slot)");
        }
        else if(sensor->sensor_type == OD_SENSOR_TYPE_PCF8563){
            od_log_debug("  PCF8563/BM8563 RTC (power-off wake source with pwr_latch)");
        }
        else if(sensor->sensor_type == OD_SENSOR_TYPE_BQ27220){
            od_log_debug("  BQ27220 fuel gauge (MSD voltage + optional dynamic SOC/status bytes)");
        }
        else{
            od_log_warn("  Unknown sensor type 0x%04X", sensor->sensor_type);
        }
    }
    od_sensor_sht40_init(&globalConfig);
    od_sensor_bq27220_init(&globalConfig);
    od_log_info("=== Sensor Initialization Complete ===");
}

/* The bus initAXP2101() was given. readAXP2101Data() has no argument and the PMIC does not
 * move, so the bus is remembered rather than guessed -- reading it on "whichever bus is up"
 * is the same class of defect as substituting bus 0. */
static uint8_t s_axp2101_bus_id = 0xFF;

void initAXP2101(uint8_t busId){
    od_hal_gpio_config_output(kAxp2101EnablePin, false);
    od_epd_esp_delay_ms(100u);
    od_hal_gpio_write(kAxp2101EnablePin, true);
    od_log_info("=== Initializing AXP2101 PMIC ===");
    // Resolved the same way initOrRestoreWireForBus() resolves it, or these prechecks can pass
    // on one record while the call below selects another (DIVERGENCE_MATRIX 14).
    const struct DataBus* bus = od_config_data_bus(&globalConfig, busId);
    if(bus == nullptr){
        od_log_error("Bus instance %u is absent or declared more than once (%u buses configured)",
                     busId, globalConfig.data_bus_count);
        return;
    }
    if(bus->bus_type != 0x01){
        od_log_error("Bus %u is not an I2C bus", busId);
        return;
    }
    s_axp2101_bus_id = busId;
    if(!initOrRestoreWireForBus(busId)){
        od_log_error("Failed to (re)init I2C bus %u for AXP2101", busId);
        return;
    }
    uint8_t error = (uint8_t)od_hal_i2c_probe(busId, AXP2101_SLAVE_ADDRESS);
    if(error != 0){
        od_log_error("AXP2101 not found at address 0x%02X (error: %u)", AXP2101_SLAVE_ADDRESS, error);
        return;
    }
    od_log_debug("AXP2101 detected at address 0x%02X", AXP2101_SLAVE_ADDRESS);
    const uint8_t od_i2c_tx2 = (uint8_t)(AXP2101_REG_POWER_STATUS);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx2, 1);
    if(error == 0){
        uint8_t od_i2c_rx0 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx0, 1) == OD_HAL_I2C_OK) {
            uint8_t status = od_i2c_rx0;
            od_log_debug("Power status: 0x%02X", status);
        }
    }
    const uint8_t od_i2c_tx3[2] = { (uint8_t)(AXP2101_REG_DC_VOL0_CTRL), (uint8_t)(0x12) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx3, 2);
    if(error == 0){
        od_log_debug("DCDC1 voltage set to 3.3V");
    } else {
        od_log_error("Failed to set DCDC1 voltage");
    }
    od_hal_delay_ms(10);
    const uint8_t od_i2c_tx4 = (uint8_t)(AXP2101_REG_DC_ONOFF_DVM_CTRL);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx4, 1);
    uint8_t dcEnable = 0x00;
    if(error == 0){
        uint8_t od_i2c_rx1 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx1, 1) == OD_HAL_I2C_OK) {
            dcEnable = od_i2c_rx1;
        }
    }
    dcEnable |= 0x01;
    const uint8_t od_i2c_tx5[2] = { (uint8_t)(AXP2101_REG_DC_ONOFF_DVM_CTRL), (uint8_t)(dcEnable) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx5, 2);
    if(error == 0){
        od_log_debug("DCDC1 enabled (3.3V)");
    } else {
        od_log_error("Failed to enable DCDC1");
    }
    od_hal_delay_ms(10);
    const uint8_t od_i2c_tx6 = (uint8_t)(AXP2101_REG_LDO_ONOFF_CTRL0);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx6, 1);
    uint8_t aldoEnable = 0x00;
    if(error == 0){
        uint8_t od_i2c_rx2 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx2, 1) == OD_HAL_I2C_OK) {
            aldoEnable = od_i2c_rx2;
        }
    }
    const uint8_t od_i2c_tx7 = (uint8_t)(AXP2101_REG_LDO_VOL2_CTRL);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx7, 1);
    uint8_t aldo3VolReg = 0x00;
    if(error == 0){
        uint8_t od_i2c_rx3 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx3, 1) == OD_HAL_I2C_OK) {
            aldo3VolReg = od_i2c_rx3;
        }
    }
    aldo3VolReg = (aldo3VolReg & 0xE0) | 0x1C;
    const uint8_t od_i2c_tx8[2] = { (uint8_t)(AXP2101_REG_LDO_VOL2_CTRL), (uint8_t)(aldo3VolReg) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx8, 2);
    if(error == 0){
        od_log_debug("ALDO3 voltage set to 3.3V");
    }
    const uint8_t od_i2c_tx9 = (uint8_t)(AXP2101_REG_LDO_VOL3_CTRL);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx9, 1);
    uint8_t aldo4VolReg = 0x00;
    if(error == 0){
        uint8_t od_i2c_rx4 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx4, 1) == OD_HAL_I2C_OK) {
            aldo4VolReg = od_i2c_rx4;
        }
    }
    aldo4VolReg = (aldo4VolReg & 0xE0) | 0x1C;
    const uint8_t od_i2c_tx10[2] = { (uint8_t)(AXP2101_REG_LDO_VOL3_CTRL), (uint8_t)(aldo4VolReg) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx10, 2);
    if(error == 0){
        od_log_debug("ALDO4 voltage set to 3.3V");
    }
    aldoEnable |= 0x0C;
    const uint8_t od_i2c_tx11[2] = { (uint8_t)(AXP2101_REG_LDO_ONOFF_CTRL0), (uint8_t)(aldoEnable) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx11, 2);
    if(error == 0){
        od_log_debug("ALDO3 and ALDO4 enabled (3.3V)");
    }
    const uint8_t od_i2c_tx12 = (uint8_t)(AXP2101_REG_POWER_WAKEUP_CTL);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx12, 1);
    if(error == 0){
        uint8_t od_i2c_rx5 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx5, 1) == OD_HAL_I2C_OK) {
            uint8_t wakeupCtl = od_i2c_rx5;
            od_log_debug("Wakeup control: 0x%02X", wakeupCtl);
            if(wakeupCtl & 0x01){
                od_log_debug("Wakeup already enabled");
            } else {
                const uint8_t od_i2c_tx13[2] = { (uint8_t)(AXP2101_REG_POWER_WAKEUP_CTL), (uint8_t)(wakeupCtl | 0x01) };
                error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx13, 2);
                if(error == 0){
                    od_log_debug("Wakeup enabled");
                }
            }
        }
    }
    od_log_info("=== AXP2101 PMIC Initialization Complete ===");
}

void readAXP2101Data(){
    const uint8_t busId = s_axp2101_bus_id;
    if (busId == 0xFF) {
        return;   /* never initialised: no bus, so nothing to read */
    }
    od_log_info("=== Reading AXP2101 PMIC Data ===");
    uint8_t error = (uint8_t)od_hal_i2c_probe(busId, AXP2101_SLAVE_ADDRESS);
    if(error != 0){
        od_log_error("AXP2101 not found at address 0x%02X", AXP2101_SLAVE_ADDRESS);
        return;
    }
    // 0x3F, not 0xFF: bits 5:0 are the channel enables, bits 7:6 are
    // reserved (R0) and must be written as zero.
    const uint8_t od_i2c_tx15[2] = { (uint8_t)(AXP2101_REG_ADC_CHANNEL_CTRL), (uint8_t)(0x3F) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx15, 2);
    od_hal_delay_ms(10);
    const uint8_t od_i2c_tx16 = (uint8_t)(AXP2101_REG_POWER_STATUS);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx16, 1);
    if(error == 0){
        uint8_t od_i2c_rx100[2] = { 0 };
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, od_i2c_rx100, 2) == OD_HAL_I2C_OK) {
            uint8_t status1 = od_i2c_rx100[0];
            uint8_t status2 = od_i2c_rx100[1];
            od_log_debug("Power Status 1: 0x%02X", status1);
            od_log_debug("Power Status 2: 0x%02X", status2);
            bool batteryPresent = (status1 & 0x08) != 0;
            bool charging = ((status2 >> 5) & 0x03) == 0x01;
            bool vbusPresent = (status1 & 0x20) != 0;
            od_log_debug("Battery Present: %s", batteryPresent ? "Yes" : "No");
            od_log_debug("Charging: %s", charging ? "Yes" : "No");
            od_log_debug("VBUS Present: %s", vbusPresent ? "Yes" : "No");
        }
    }
    const uint8_t od_i2c_tx17 = (uint8_t)(AXP2101_REG_PWRON_STATUS);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx17, 1);
    if(error == 0){
        uint8_t od_i2c_rx6 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx6, 1) == OD_HAL_I2C_OK) {
            uint8_t pwronStatus = od_i2c_rx6;
            od_log_debug("Power On Status: 0x%02X", pwronStatus);
        }
    }
    const uint8_t od_i2c_tx18 = (uint8_t)(AXP2101_REG_ADC_DATA_BAT_VOL_H);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx18, 1);
    if(error == 0){
        uint8_t od_i2c_rx101[2] = { 0 };
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, od_i2c_rx101, 2) == OD_HAL_I2C_OK) {
            uint8_t batVolH = od_i2c_rx101[0];
            uint8_t batVolL = od_i2c_rx101[1];
            uint16_t batVolRaw = ((uint16_t)(batVolH & 0x3F) << 8) | batVolL;
            float batVoltage = batVolRaw;  // 1 mV per count
            od_log_debug("Battery Voltage: %.1f mV (%.2f V)", batVoltage, batVoltage / 1000.0);
        }
    }
    const uint8_t od_i2c_tx19 = (uint8_t)(AXP2101_REG_ADC_DATA_VBUS_VOL_H);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx19, 1);
    if(error == 0){
        uint8_t od_i2c_rx102[2] = { 0 };
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, od_i2c_rx102, 2) == OD_HAL_I2C_OK) {
            uint8_t vbusVolH = od_i2c_rx102[0];
            uint8_t vbusVolL = od_i2c_rx102[1];
            uint16_t vbusVolRaw = ((uint16_t)(vbusVolH & 0x3F) << 8) | vbusVolL;
            float vbusVoltage = vbusVolRaw;  // 1 mV per count
            od_log_debug("VBUS Voltage: %.1f mV (%.2f V)", vbusVoltage, vbusVoltage / 1000.0);
        }
    }
    const uint8_t od_i2c_tx20 = (uint8_t)(AXP2101_REG_ADC_DATA_SYS_VOL_H);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx20, 1);
    if(error == 0){
        uint8_t od_i2c_rx103[2] = { 0 };
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, od_i2c_rx103, 2) == OD_HAL_I2C_OK) {
            uint8_t sysVolH = od_i2c_rx103[0];
            uint8_t sysVolL = od_i2c_rx103[1];
            uint16_t sysVolRaw = ((uint16_t)(sysVolH & 0x3F) << 8) | sysVolL;
            float sysVoltage = sysVolRaw;  // 1 mV per count
            od_log_debug("System Voltage: %.1f mV (%.2f V)", sysVoltage, sysVoltage / 1000.0);
        }
    }
    const uint8_t od_i2c_tx21 = (uint8_t)(AXP2101_REG_BAT_PERCENT_DATA);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx21, 1);
    if(error == 0){
        uint8_t od_i2c_rx7 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx7, 1) == OD_HAL_I2C_OK) {
            uint8_t batPercent = od_i2c_rx7;
            if(batPercent <= 100){
                od_log_debug("Battery Percentage: %u%%", batPercent);
            } else {
                od_log_debug("Battery Percentage: Not available (fuel gauge may be disabled)");
            }
        }
    }
    const uint8_t od_i2c_tx22 = (uint8_t)(AXP2101_REG_DC_ONOFF_DVM_CTRL);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx22, 1);
    if(error == 0){
        uint8_t od_i2c_rx8 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx8, 1) == OD_HAL_I2C_OK) {
            uint8_t dcEnable = od_i2c_rx8;
            od_log_debug("DC Enable Status: 0x%02X", dcEnable);
            od_log_debug("  DCDC1: %s", (dcEnable & 0x01) ? "ON" : "OFF");
            od_log_debug("  DCDC2: %s", (dcEnable & 0x02) ? "ON" : "OFF");
            od_log_debug("  DCDC3: %s", (dcEnable & 0x04) ? "ON" : "OFF");
            od_log_debug("  DCDC4: %s", (dcEnable & 0x08) ? "ON" : "OFF");
            od_log_debug("  DCDC5: %s", (dcEnable & 0x10) ? "ON" : "OFF");
        }
    }
    const uint8_t od_i2c_tx23 = (uint8_t)(AXP2101_REG_LDO_ONOFF_CTRL0);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx23, 1);
    if(error == 0){
        uint8_t od_i2c_rx9 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx9, 1) == OD_HAL_I2C_OK) {
            uint8_t aldoEnable = od_i2c_rx9;
            od_log_debug("ALDO Enable Status: 0x%02X", aldoEnable);
            od_log_debug("  ALDO1: %s", (aldoEnable & 0x01) ? "ON" : "OFF");
            od_log_debug("  ALDO2: %s", (aldoEnable & 0x02) ? "ON" : "OFF");
            od_log_debug("  ALDO3: %s", (aldoEnable & 0x04) ? "ON" : "OFF");
            od_log_debug("  ALDO4: %s", (aldoEnable & 0x08) ? "ON" : "OFF");
        }
    }
    od_log_info("=== AXP2101 Data Read Complete ===");
}

void powerDownAXP2101(){
    const uint8_t busId = s_axp2101_bus_id;

    od_log_info("=== Powering Down AXP2101 PMIC Rails ===");
    if (busId == 0xFF) {
        return;   /* never initialised: no bus, so nothing to power down over I2C */
    }
    uint8_t error = (uint8_t)od_hal_i2c_probe(busId, AXP2101_SLAVE_ADDRESS);
    if(error != 0){
        od_log_error("AXP2101 not found at address 0x%02X (error: %u)", AXP2101_SLAVE_ADDRESS, error);
        return;
    }
    const uint8_t od_i2c_tx25[2] = { (uint8_t)(AXP2101_REG_IRQ_ENABLE1), (uint8_t)(0x00) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx25, 2);
    if(error == 0){
        const uint8_t od_i2c_tx26[2] = { (uint8_t)(AXP2101_REG_IRQ_ENABLE2), (uint8_t)(0x00) };
        error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx26, 2);
    }
    if(error == 0){
        const uint8_t od_i2c_tx27[2] = { (uint8_t)(AXP2101_REG_IRQ_ENABLE3), (uint8_t)(0x00) };
        error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx27, 2);
    }
    if(error == 0){
        const uint8_t od_i2c_tx29[2] = { (uint8_t)(AXP2101_REG_IRQ_STATUS1), (uint8_t)(0xFF) };
        error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx29, 2);
    }
    if(error == 0){
        const uint8_t od_i2c_tx30[2] = { (uint8_t)(AXP2101_REG_IRQ_STATUS2), (uint8_t)(0xFF) };
        error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx30, 2);
    }
    if(error == 0){
        // 0xDF, not 0xFF: bit 5 of the third IRQ-status register is reserved.
        const uint8_t od_i2c_tx31[2] = { (uint8_t)(AXP2101_REG_IRQ_STATUS3), (uint8_t)(0xDF) };
        error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx31, 2);
        if(error == 0){
            od_log_debug("All IRQs disabled and status cleared");
        }
    }
    const uint8_t od_i2c_tx33 = (uint8_t)(AXP2101_REG_DC_ONOFF_DVM_CTRL);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx33, 1);
    uint8_t dcEnable = 0x00;
    if(error == 0){
        uint8_t od_i2c_rx10 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx10, 1) == OD_HAL_I2C_OK) {
            dcEnable = od_i2c_rx10;
        }
    }
    dcEnable &= 0x01;
    const uint8_t od_i2c_tx34[2] = { (uint8_t)(AXP2101_REG_DC_ONOFF_DVM_CTRL), (uint8_t)(dcEnable) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx34, 2);
    if(error == 0){
        od_log_debug("DC2-5 disabled (DC1 kept enabled)");
    } else {
        od_log_error("Failed to disable DC2-5");
    }
    const uint8_t od_i2c_tx35[2] = { (uint8_t)(AXP2101_REG_LDO_ONOFF_CTRL1), (uint8_t)(0x00) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx35, 2);
    if(error == 0){
        od_log_debug("DLDO2 disabled");
    } else {
        od_log_error("Failed to disable DLDO2");
    }
    const uint8_t od_i2c_tx37[2] = { (uint8_t)(AXP2101_REG_LDO_ONOFF_CTRL0), (uint8_t)(0x00) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx37, 2);
    if(error == 0){
        od_log_debug("ALDO1-4, BLDO1-2, CPUSLDO, DLDO1 disabled");
    } else {
        od_log_error("Failed to disable ALDO/BLDO/CPUSLDO/DLDO1 rails");
    }
    const uint8_t od_i2c_tx38 = (uint8_t)(AXP2101_REG_POWER_WAKEUP_CTL);
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_tx38, 1);
    uint8_t wakeupCtrl = 0x00;
    if(error == 0){
        uint8_t od_i2c_rx12 = 0;
        if (od_hal_i2c_read(busId, AXP2101_SLAVE_ADDRESS, &od_i2c_rx12, 1) == OD_HAL_I2C_OK) {
            wakeupCtrl = od_i2c_rx12;
        }
    }
    if(!(wakeupCtrl & 0x04)) {
        wakeupCtrl |= 0x04;
    }
    if(wakeupCtrl & 0x08) {
        wakeupCtrl &= ~0x08;
    }
    if(!(wakeupCtrl & 0x10)) {
        wakeupCtrl |= 0x10;
    }
    const uint8_t od_i2c_tx39[2] = { (uint8_t)(AXP2101_REG_POWER_WAKEUP_CTL), (uint8_t)(wakeupCtrl) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx39, 2);
    if(error == 0){
        od_log_debug("AXP2101 wake-up configured and sleep mode enabled");
    } else {
        od_log_error("Failed to configure AXP2101 sleep mode");
    }
    const uint8_t od_i2c_tx40[2] = { (uint8_t)(AXP2101_REG_ADC_CHANNEL_CTRL), (uint8_t)(0x00) };
    error = od_hal_i2c_write(busId, AXP2101_SLAVE_ADDRESS, od_i2c_tx40, 2);
    if(error == 0){
        od_log_debug("All ADC channels disabled");
    } else {
        od_log_error("Failed to disable ADC channels");
    }
    od_log_info("=== AXP2101 PMIC Rails Powered Down ===");
}

/* keyRedraw: the key lines of the boot screen changed, so CLEAR_ON_BOOT does not skip it. */
void initDisplay(bool keyRedraw){
    /* Three consecutive watchdog resets say the panel path is what wedges, so a fourth attempt
     * is another reset. Returning before the rail is powered leaves the device up on BLE, which
     * is the only way a bad config or a bad image can be replaced. */
    if (od_watchdog_app_safe_mode()) {
        od_log_warn("Display init skipped: watchdog safe mode");
        return;
    }
    od_log_info("=== Initializing Display ===");
    /* The boot refresh is the longest uninterruptible span in the firmware and the likeliest
     * place to wedge, so it is the one phase worth breadcrumbing even on its own: the boot after
     * a watchdog reset can then say whether the panel or something else stopped the last run. */
    od_watchdog_app_phase(OD_WDT_PHASE_BOOT_REFRESH);
    if (globalConfig.display_count == 0) {
        od_log_warn("No display found");
        od_watchdog_app_phase(OD_WDT_PHASE_IDLE);
        return;
    }
    const DisplayConfig& d = globalConfig.displays[0];
    od_log_info("Display: panel_ic %u, %ux%u", (unsigned)d.panel_ic_type,
                (unsigned)d.pixel_width, (unsigned)d.pixel_height);
    if (displayUsesNativeDriver()) {
        int bitsPerPixel = displayBootBitsPerPixel(d.color_scheme);
        if (bitsPerPixel == 0) {
            od_log_warn("Display: unsupported boot color scheme %u", (unsigned)d.color_scheme);
            od_watchdog_app_phase(OD_WDT_PHASE_IDLE);
            return;
        }
        if (!displayRailAcquire()) {
            od_watchdog_app_phase(OD_WDT_PHASE_IDLE);
            return;
        }
        od_log_info("Display: built-in driver, %d bpp", bitsPerPixel);
        native_epaper_begin();
        if (native_init_failed()) {
            od_log_warn("FastEPD init failed — skipping boot refresh");
            native_mark_hw_deinitialized();
            epdSessionForceOff();
            od_watchdog_app_phase(OD_WDT_PHASE_IDLE);
            return;
        }
        if (keyRedraw || !(d.transmission_modes & OD_TRANSMISSION_MODE_CLEAR_ON_BOOT)) {
            if (!writeBootScreenWithQr()) {
                od_log_warn("FastEPD boot screen render failed");
                epdSessionForceOff();
                od_watchdog_app_phase(OD_WDT_PHASE_IDLE);
                return;
            }
            od_log_info("EPD refresh: FULL (boot, FastEPD)");
            touchSuspendForEpdRefresh();
            native_full_update();
            native_wait_refresh(60);
            epdSessionForceOff();
            touchResumeAfterEpdRefresh();
        } else {
            epdSessionForceOff();
        }
        od_watchdog_app_phase(OD_WDT_PHASE_IDLE);
        return;
    }
    if (!displayBootConfigDriven()) {
        od_log_warn("Boot screen refresh did not complete");
    }
    od_watchdog_app_phase(OD_WDT_PHASE_IDLE);
}

// A completed refresh takes the place of a boot screen that is still due.
static bool pictureShown;

bool displayPictureShown(void)
{
    return pictureShown;
}

void displayServiceDeferredStartup(bool &pending)
{
    if (pictureShown) {
        pending = false;
    }
    if (pending && !od_claim_mode_defer_boot_screen() && !displayConfigBusy()) {
        OD_SEC2_TRACE("deferred NORMAL boot screen now due");
        pending = false;
        initDisplay();
    }
}

/* Bits per pixel the boot renderer draws for the built-in drivers' framebuffers. */
int displayBootBitsPerPixel(uint8_t colorScheme) {
    if (colorScheme == OD_COLOR_SCHEME_GRAY8) return 0;
    if (displayUsesNativeDriver() && (od_controller_esp()->flags & OD_CTRL_FLAG_GRAY16) != 0u) {
        return 4;
    }
    if (colorScheme == OD_COLOR_SCHEME_BWGBRY || colorScheme == OD_COLOR_SCHEME_GRAY16) return 4;
    if (colorScheme == OD_COLOR_SCHEME_BWRY || colorScheme == OD_COLOR_SCHEME_GRAY4) return 2;
    if (colorScheme == OD_COLOR_SCHEME_MONO || colorScheme == OD_COLOR_SCHEME_BWR ||
        colorScheme == OD_COLOR_SCHEME_BWY || colorScheme == OD_COLOR_SCHEME_SEVEN_COLOR) return 1;
    return 0;
}


static float readBatteryVoltageUncached() {
    if (od_sensor_bq27220_is_configured(&globalConfig)) {
        float gaugeV = od_sensor_bq27220_voltage_volts();
        if (gaugeV >= 0.0f) {
            return gaugeV;
        }
    }
    const float pmicV = axp2101BatteryVoltageVolts(globalConfig.sensors, globalConfig.sensor_count);
    if (pmicV >= 0.0f) {
        return pmicV;
    }
    uint8_t sensePin = globalConfig.power_option.battery_sense_pin;
    uint8_t enablePin = globalConfig.power_option.battery_sense_enable_pin;
    if (!od_esp_gpio_in_range(sensePin)) return -1.0;
    uint16_t scalingFactor = globalConfig.power_option.voltage_scaling_factor;
    if (scalingFactor == 0) return -1.0;
    // voltage_scaling_factor >= kRatioFactorMin is the divider ratio x1000 (a 2:1 divider is
    // 2000), applied to calibrated millivolts at the pin: one value per board, from the resistors.
    // A divider ratio is never below 1, so anything smaller is a raw-count factor
    // (V = raw * factor / 100000) that was tuned on one unit and carries that chip's ADC error.
    // Those are still read as before, so a config written for older firmware keeps working.
    static constexpr uint16_t kRatioFactorMin = 1000;
    const bool ratio = scalingFactor >= kRatioFactorMin;
    if (!ratio) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            od_log_warn("voltage_scaling_factor %u is a raw-count factor; write the divider ratio "
                        "x1000 (2:1 = 2000) for a calibrated reading", (unsigned)scalingFactor);
        }
    }
    od_hal_gpio_config_input(sensePin, false, false);
    const bool enableHigh =
        (globalConfig.power_option.battery_sense_flags & OD_BATTERY_SENSE_FLAG_ENABLE_INVERTED) == 0;
    if (enablePin != 0xFF) {
        od_hal_gpio_config_output(enablePin, enableHigh);
        od_hal_delay_ms(10);
    }
    const int numSamples = 10;
    uint32_t adcSum = 0;
    bool readFailed = false;
    for (int i = 0; i < numSamples; i++) {
        if (ratio) {
            const int mv = od_hal_adc_read_mv(sensePin);
            if (mv < 0) {
                readFailed = true;
                break;
            }
            adcSum += (uint32_t)mv;
        } else {
            adcSum += od_hal_adc_read(sensePin);
        }
        od_hal_delay_ms(2);
    }
    if (enablePin != 0xFF) {
        od_hal_gpio_write(enablePin, !enableHigh);
    }
    // A failed read is "unknown", not a plausible 0.0 V (see od_hal_adc.h).
    if (readFailed) return -1.0;
    uint32_t adcAverage = adcSum / numSamples;
    if (ratio) return (adcAverage * scalingFactor) / (1000000.0);
    return (adcAverage * scalingFactor) / (100000.0);
}

float readBatteryVoltageNow() {
    return readBatteryVoltageUncached();
}

static constexpr uint32_t kBatteryVoltageTtlMs = 30000u;
float readBatteryVoltage() {
    static uint32_t lastReadMs = 0;
    static float cachedVoltage = -1.0f;
    static bool haveReading = false;
    if (haveReading && (uint32_t)(od_hal_uptime_ms() - lastReadMs) < kBatteryVoltageTtlMs) {
        return cachedVoltage;
    }
    cachedVoltage = readBatteryVoltageUncached();
    lastReadMs = od_hal_uptime_ms();
    haveReading = true;
    return cachedVoltage;
}

float readChipTemperature() {
    return od_hal_adc_die_temp_c();
}

// pollSensors false rebuilds from the readings the last poll took, leaving the sensor slots in
// dynamicreturndata as they are.
static void buildMsd(bool pollSensors) {
    static bool haveReadings = false;
    static float batteryVoltage = -1.0f;
    static float chipTemperature = 0.0f;
    // od_log_debug("updatemsdata() called (mloopcounter: %u)", mloopcounter);
    if (pollSensors || !haveReadings) {
        pollAht20SensorsForMsd();
        od_sensor_sht40_poll(&globalConfig, od_hal_uptime_ms());
        od_sensor_bq27220_poll(&globalConfig, od_hal_uptime_ms());
        batteryVoltage = readBatteryVoltage();
        chipTemperature = readChipTemperature();
        haveReadings = true;
    }
    // The 16 bytes are encoded by shared/core/od_advert.c, not here. What stays in this file is
    // ACQUISITION -- the sensor polls above and the two conversions below -- because that is the
    // part that is genuinely this target's: readBatteryVoltage() returns volts from an ADC this
    // chip owns, and the negative sentinel is this target's way of saying "no reading".
    //
    // The clamps, the (t + 40) * 2 step encoding, the 10-bit battery split across
    // battery_voltage_low and status bit0, and the company id all left with the encoder. Nordic
    // and Silabs open-coded the same arithmetic; a host that mis-reads a temperature now has one
    // file to look at rather than three that agree only by inspection.
    uint16_t batteryVoltage10mv = 0;
    if (batteryVoltage >= 0.0f) {
        batteryVoltage10mv = od_advert_battery_10mv_from_mv((uint16_t)(batteryVoltage * 1000.0f));
    }
    struct od_advert_inputs adv;
    memset(&adv, 0, sizeof adv);
    adv.dynamic = dynamicreturndata;   // FF x 11 when no drivable display: od_advert_apply_device_state
    adv.chip_temperature_c = chipTemperature;
    adv.battery_10mv = batteryVoltage10mv;
    adv.reboot_flag = rebootFlag;
    adv.connection_requested = connectionRequested;
    adv.loop_counter = mloopcounter;
    // Status bits 2 (CLAIM_MODE), 3 (SESSION_REQUIRED) and the unconfigured FF x 11: SECURITY_V2
    // 5.3, shared.
    struct od_advert_device_state st;
    od_advert_device_state_now(&st);
    od_advert_apply_device_state(&adv, &st);
    od_advert_build(&adv, msd_payload);
    // Skip the (relatively expensive) advertisement rebuild when nothing changed;
    // the loop counter still advances so successive advertisements stay
    // distinguishable. Both targets used to keep their own copy of this check
    // inside their own #ifdef -- it is transport-independent, so it lives once
    // here and only the push below is platform-specific.
    static uint8_t prev_msd_payload[16] = {0xFF};
    if (memcmp(prev_msd_payload, msd_payload, 16) == 0) {
        mloopcounter = od_advert_advance_counter(mloopcounter);
        return;
    }
    memcpy(prev_msd_payload, msd_payload, 16);
    // The only record of what actually reaches the air. Without it, "the button
    // event is logged but the host never sees it" cannot be split into a firmware
    // publish failure vs a host-side one without a BLE sniffer.
    {
        char line[96];
        od_log_hex_line(line, sizeof(line), "MSD publish: ", msd_payload, 16);
        od_log_debug("%s", line);
    }
    ble.setManufacturerData(msd_payload, 16);
#ifdef OPENDISPLAY_HAS_WIFI
    opendisplay_mdns_update_msd_txt();
#endif
    mloopcounter = od_advert_advance_counter(mloopcounter);
}

void updatemsdata() { buildMsd(true); }
void updatemsdataFromCache() { buildMsd(false); }

/* --- od_xfer_app ------------------------------------------------------------------------------
 *
 * SPI panels go through od_display, driven entirely by the config's drive packets. The panels on
 * a built-in controller driver (IT8951, FastEPD parallel) keep their FastEPD paths below. */

static bool directWriteTouchSuspended = false;

static void touchSuspendForUpload(void) {
    if (!directWriteTouchSuspended) {
        touchSuspendForEpdRefresh();
        directWriteTouchSuspended = true;
    }
}

static void touchResumeAfterUpload(void) {
    if (directWriteTouchSuspended) {
        touchResumeAfterEpdRefresh();
        directWriteTouchSuspended = false;
    }
}

enum NativeXferMode : uint8_t {
    NATIVE_XFER_IDLE = 0,
    NATIVE_XFER_FULL,
    NATIVE_XFER_PARTIAL,
    NATIVE_XFER_DRIVE,     /* CMD_DRIVE_WRITE_START: a frame or a rectangle, drawn with `waveform` */
};

struct NativeXferState {
    NativeXferMode mode;
    uint32_t total_bytes;
    uint16_t x;
    uint16_t y;
    uint16_t width;
    uint16_t height;
    uint8_t waveform;
    uint8_t clear;
};

static NativeXferState nativeXfer = {};
static int pendingSlot = -1;

static bool displayHardwareBusy(void) {
    return od_xfer_owns_hardware() || od_store_storing() || od_display_active() ||
           nativeXfer.mode != NATIVE_XFER_IDLE || opendisplay_display_spi_raw_is_open() ||
           epdRefreshInProgress;
}

bool displayConfigBusy(void) {
    // A deferred boot draw reads the config when it runs.
    return displayHardwareBusy() || displaySlotPending();
}

/* A GRAY16-flagged controller takes a FastEPD 4-bpp framebuffer whatever the scheme says. */
static od_color_status_t nativeGeometry(const struct DisplayConfig& d, od_color_geometry_t* geometry) {
    if ((od_controller_esp()->flags & OD_CTRL_FLAG_GRAY16) != 0u) {
        memset(geometry, 0, sizeof(*geometry));
        if (d.pixel_width == 0u || d.pixel_height == 0u) return OD_COLOR_BAD_GEOMETRY;
        const uint64_t rowBytes = ((uint64_t)d.pixel_width + 1u) / 2u;
        const uint64_t totalBytes = rowBytes * d.pixel_height;
        if (totalBytes > UINT32_MAX) return OD_COLOR_OVERFLOW;
        geometry->layout = OD_COLOR_LAYOUT_PACKED_ROWS;
        geometry->bits_per_pixel = 4u;
        geometry->part_count = 1u;
        geometry->initial_plane = OD_COLOR_PLANE_0;
        geometry->part_width[0] = d.pixel_width;
        geometry->row_bytes[0] = (uint32_t)rowBytes;
        geometry->part_bytes[0] = (uint32_t)totalBytes;
        geometry->total_bytes = (uint32_t)totalBytes;
        return OD_COLOR_OK;
    }
    return od_color_display_geometry(&d, d.color_scheme, geometry);
}

static bool fullGeometry(od_color_geometry_t *geometry) {
    if (!globalConfig.loaded || globalConfig.display_count == 0u) return false;
    const struct DisplayConfig &d = globalConfig.displays[0];
    if (d.color_scheme == OD_COLOR_SCHEME_GRAY8) return false;
    const auto status = displayUsesNativeDriver() ? nativeGeometry(d, geometry)
                                                 : od_color_display_geometry(&d, d.color_scheme, geometry);
    return status == OD_COLOR_OK;
}

void displayReloadStore(bool retained) {
    od_color_geometry_t geometry;
    const uint32_t size = fullGeometry(&geometry) ? geometry.total_bytes : 0u;
    od_store_esp_reload(globalConfig, size, retained);
}

void displayXferClear(bool forceOff) {
#if OD_CAP_STORE_WRITE
    // A bound qualified upload holds no panel state; its lease releases the medium.
    if (od_store_write_active()) return;
#endif
    if (od_store_storing()) {
        od_store_abort();
        return;
    }
    bool nativeActive = false;
    nativeActive = nativeXfer.mode != NATIVE_XFER_IDLE;
    memset(&nativeXfer, 0, sizeof(nativeXfer));
    if (od_display_active()) {
        od_display_abort();
    }
    touchResumeAfterUpload();
    if (forceOff) {
        epdSessionForceOff();
    } else if (nativeActive && pwrmgmState == PWR_ACTIVE) {
        displayRailRelease(true);
    }
}

extern "C" void od_xfer_app_prepare_start(void) {
    bool busy = od_display_active();
    busy = busy || nativeXfer.mode != NATIVE_XFER_IDLE || od_store_storing();
    if (busy) displayXferClear(false);
}

#if OD_CAP_PANEL_CANDIDATES
static bool panel_info(od_xfer_panel_info_t *out, bool for_partial) {
#else
extern "C" bool od_xfer_app_panel_info(od_xfer_panel_info_t *out) {
#endif
    if (out == nullptr || globalConfig.display_count == 0) return false;
    const struct DisplayConfig& d = globalConfig.displays[0];
    memset(out, 0, sizeof(*out));
    out->width = d.pixel_width;
    out->height = d.pixel_height;
    out->compression_ok = (d.transmission_modes & (OD_TRANSMISSION_MODE_STREAMING_DECOMPRESSION | OD_TRANSMISSION_MODE_ZIP)) != 0u;
    if (displayUsesNativeDriver()) {
        if (d.color_scheme == OD_COLOR_SCHEME_GRAY8) return false;
        if (nativeGeometry(d, &out->geometry) != OD_COLOR_OK) return false;
        out->partial_enabled = native_partial_supported();
        return true;
    }
    out->needs_migration = od_display_needs_migration();
    const bool geometryOk = od_color_display_geometry(&d, d.color_scheme, &out->geometry) == OD_COLOR_OK;
    if (!geometryOk && !out->needs_migration) return false;
    /* Partial needs a "partial" mode to drive it, whatever 0x20 claims. */
    out->partial_enabled = !out->needs_migration &&
#if OD_CAP_PANEL_CANDIDATES
        (for_partial ? od_display_partial_available_for_drive() : od_display_partial_available());
#else
        od_display_partial_available();
#endif
    /* The drive stream walks a split frame by the sequence's IMAGE_SLICE markers, one CS each. */
    out->split_halves_ok = true;
    return true;
}

#if OD_CAP_PANEL_CANDIDATES
extern "C" bool od_xfer_app_panel_info(od_xfer_panel_info_t *out) {
    return panel_info(out, false);
}

extern "C" bool od_xfer_app_panel_info_for_partial(od_xfer_panel_info_t *out) {
    return panel_info(out, true);
}
#endif

static bool displayStarted(od_display_rc_t rc, const char *what) {
    if (rc != OD_DISPLAY_OK) {
        if (rc == OD_DISPLAY_PANEL_BUSY) {
            od_xfer_app_note_start_error(OD_ERR_PANEL_BUSY);
        }
        od_log_error("display: %s refused rc=%d", what, (int)rc);
        touchResumeAfterUpload();
        return false;
    }
    return true;
}

/* A built-in driver whose init failed takes no frame: refuse the START instead of ACKing a
 * stream that would be dropped, and drop the rail the begin just took. */
static bool nativeStarted(const char *what) {
    if (!native_init_failed()) {
        return true;
    }
    od_log_error("display: %s refused, built-in driver init failed", what);
    memset(&nativeXfer, 0, sizeof(nativeXfer));
    displayRailRelease(false);
    touchResumeAfterUpload();
    return false;
}

extern "C" bool od_xfer_app_begin_store(uint8_t slot, const od_color_geometry_t *geometry,
                             bool was_protected) {
    if (!globalConfig.loaded || globalConfig.display_count == 0u ||
        opendisplay_display_spi_raw_is_open() || epdRefreshInProgress) {
        return false;
    }
    // The SD driver powers down the panel before taking the shared bus.
    const struct DisplayConfig &d = globalConfig.displays[0];
#if OD_STORE_LEGACY_OWNER
    return od_store_esp_begin_legacy(slot, d.pixel_width, d.pixel_height, d.color_scheme,
                                     geometry->total_bytes, was_protected);
#else
    (void)was_protected;
    return od_store_begin(slot, d.pixel_width, d.pixel_height, d.color_scheme, 1u,
                          geometry->total_bytes);
#endif
}

extern "C" bool od_xfer_app_begin_full(const od_color_geometry_t *geometry) {
    if (geometry == nullptr || geometry->total_bytes == 0u) return false;
    touchSuspendForUpload();
    if (displayUsesNativeDriver()) {
        if (!displayRailAcquire()) {
            touchResumeAfterUpload();
            return false;
        }
        nativeXfer.mode = NATIVE_XFER_FULL;
        nativeXfer.total_bytes = geometry->total_bytes;
        native_prepare_hardware();
        native_direct_write_reset();
        return nativeStarted("full upload");
    }
    return displayStarted(od_display_begin_full(geometry), "full upload");
}

extern "C" bool od_xfer_app_begin_partial(uint16_t x, uint16_t y, uint16_t width,
                                            uint16_t height, uint32_t planeBytes) {
    if (planeBytes == 0u) return false;
    touchSuspendForUpload();
    if (displayUsesNativeDriver()) {
        if (!displayRailAcquire()) {
            touchResumeAfterUpload();
            return false;
        }
        nativeXfer.mode = NATIVE_XFER_PARTIAL;
        nativeXfer.total_bytes = planeBytes * 2u;
        nativeXfer.x = x;
        nativeXfer.y = y;
        nativeXfer.width = width;
        nativeXfer.height = height;
        if (!native_partial_prepare(x, y, width, height)) {
            od_log_error("display: partial refused, built-in driver not ready");
            memset(&nativeXfer, 0, sizeof(nativeXfer));
            displayRailRelease(false);
            touchResumeAfterUpload();
            return false;
        }
        return nativeStarted("partial upload");
    }
    return displayStarted(od_display_begin_partial(x, y, width, height, planeBytes),
                          "partial upload");
}

extern "C" bool od_drive_app_native(void) {
    return native_drive_supported();
}

extern "C" bool od_drive_app_native_accepts(uint8_t color_scheme, uint8_t waveform) {
    return native_drive_accepts(color_scheme, waveform);
}

extern "C" bool od_drive_app_native_ready(uint8_t *waveform, bool needs_record,
                                          bool prior_claimed, bool may_substitute) {
    // A new card restarts a warm panel and its controller forgets the glass: acquire, then ask.
    if (epdSessionIsWarm()) (void)displayRailAcquire();
    const bool ready = native_drive_ready(waveform, needs_record, prior_claimed, may_substitute);
    if (!ready) displayRailRelease(true);
    return ready;
}

extern "C" bool od_drive_app_native_adopt(const od_color_geometry_t *frame, uint8_t color_scheme,
                                          uint8_t clear, uint8_t waveform,
                                          const od_drive_rect_t *rect,
                                          const od_drive_rect_list_t *list) {
    if (frame == nullptr || frame->total_bytes == 0u) return false;
    touchSuspendForUpload();
    if (!displayRailAcquire()) {
        touchResumeAfterUpload();
        return false;
    }
    nativeXfer.mode = NATIVE_XFER_DRIVE;
    nativeXfer.total_bytes = frame->total_bytes;
    nativeXfer.waveform = waveform;
    nativeXfer.clear = clear;
    nativeXfer.x = nativeXfer.y = nativeXfer.width = nativeXfer.height = 0u;
    if (rect != nullptr) {
        nativeXfer.x = rect->x;
        nativeXfer.y = rect->y;
        nativeXfer.width = rect->w;
        nativeXfer.height = rect->h;
    }
    if (!native_drive_begin(color_scheme, waveform, rect, list) || native_init_failed()) {
        od_log_error("display: drive frame refused, built-in driver not ready");
        memset(&nativeXfer, 0, sizeof(nativeXfer));
        displayRailRelease(false);
        touchResumeAfterUpload();
        return false;
    }
    return true;
}

extern "C" uint32_t od_xfer_app_write(uint32_t streamOffset, od_span_t data) {
    if (!od_span_valid(data) || data.n == 0u || data.n > UINT32_MAX) return 0u;
    if (od_store_storing()) {
        return od_store_write(data.p, (uint32_t)data.n) ? (uint32_t)data.n : 0u;
    }
    if (nativeXfer.mode != NATIVE_XFER_IDLE) {
        if (streamOffset > nativeXfer.total_bytes ||
            data.n > nativeXfer.total_bytes - streamOffset) {
            return 0u;
        }
        if (nativeXfer.mode == NATIVE_XFER_FULL || nativeXfer.mode == NATIVE_XFER_DRIVE) {
            const bool accepted = native_direct_write_chunk(data.p, (uint32_t)data.n);
#if OD_CAP_DRIVE_WRITE
            if (!accepted && nativeXfer.mode == NATIVE_XFER_DRIVE) {
                od_xfer_note_drive_write_error(OD_ERR_DRIVE_RUNTIME);
            }
#endif
            return accepted ? (uint32_t)data.n : 0u;
        }
        return native_partial_write_chunk(data.p, (uint32_t)data.n) ? (uint32_t)data.n : 0u;
    }
    od_watchdog_app_phase(OD_WDT_PHASE_STREAM);
    const bool accepted = od_display_write(streamOffset, data.p, data.n);
#if OD_CAP_DRIVE_WRITE
    if (!accepted || od_epd_esp_faulted()) {
        od_xfer_note_drive_write_error(accepted ? OD_ERR_DRIVE_RUNTIME : od_display_drive_write_error());
    }
#endif
    return accepted && !od_epd_esp_faulted() ? (uint32_t)data.n : 0u;
}

extern "C" od_mut_span_t od_xfer_app_inflate_scratch(void) {
    return od_mut_span_make(decompressionChunk, OPENDISPLAY_DECOMPRESSION_CHUNK_SIZE);
}

extern "C" void od_xfer_app_abort(od_xfer_abort_reason_t reason) {
    const bool forceOff = reason == OD_XFER_ABORT_STREAM_FAILED ||
                          reason == OD_XFER_ABORT_PIPE_INCOMPLETE ||
                          reason == OD_XFER_ABORT_REPLY_FAILED ||
                          reason == OD_XFER_ABORT_REFRESH_FAILED ||
                          reason == OD_XFER_ABORT_RESET;
    displayXferClear(forceOff);
}

extern "C" od_xfer_barrier_t od_xfer_app_before_refresh(const od_reply_t *owner) {
    (void)owner;
    od_cmd_flush_before_refresh();
    od_hal_delay_ms(20);
    return OD_XFER_BARRIER_PROCEED;
}

extern "C" void od_xfer_app_barrier_abort(const od_reply_t *owner) {
    (void)owner;
    displayXferClear(true);
}

static bool nativeRefresh(uint8_t mode) {
#if OD_CAP_SLIDESHOW
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
#endif
    bool ok;
    epdRefreshInProgress = true;
    OD_SLIDE(stage(SLIDE_REFRESH));
    if (nativeXfer.mode == NATIVE_XFER_PARTIAL) {
        od_log_info("EPD refresh: PARTIAL (rect %u,%u %ux%u)", nativeXfer.x, nativeXfer.y,
                    nativeXfer.width, nativeXfer.height);
        ok = native_partial_refresh(mode);
    } else if (nativeXfer.mode == NATIVE_XFER_DRIVE) {
        if (nativeXfer.width != 0u) {
            od_log_info("EPD refresh: drive, clear %u, waveform %u, rect %u,%u %ux%u",
                        (unsigned)nativeXfer.clear, (unsigned)nativeXfer.waveform, nativeXfer.x,
                        nativeXfer.y, nativeXfer.width, nativeXfer.height);
        } else {
            od_log_info("EPD refresh: drive, clear %u, waveform %u", (unsigned)nativeXfer.clear,
                        (unsigned)nativeXfer.waveform);
        }
        const bool refresh_started = native_drive_refresh(nativeXfer.clear, nativeXfer.waveform);
        ok = refresh_started && native_wait_refresh(60);
#if OD_CAP_DRIVE_WRITE
        if (!refresh_started || (!ok && native_init_failed())) {
            od_xfer_note_refresh_fault();
        }
#endif
    } else {
        od_log_info("EPD refresh: %s (mode=%u)", mode == 1u ? "FAST" : "FULL",
                    (unsigned)mode);
        native_direct_refresh(mode);
        ok = native_wait_refresh(60);
    }
    OD_SLIDE(refreshed(ok));
    /* A loaded record is only worth anything to the next frame: keep the controller powered for
     * the host's retry even when screen_timeout_seconds is 0. */
    const bool hold = ok && nativeXfer.mode == NATIVE_XFER_DRIVE &&
                      nativeXfer.waveform == OD_DRIVE_NATIVE_LOAD_STATE;
    endRefresh();
    memset(&nativeXfer, 0, sizeof(nativeXfer));
    touchResumeAfterUpload();
    if (hold) {
        displayRailReleaseHold();
    } else {
        displayRailRelease(ok);
    }
    return ok;
}

extern "C" bool od_xfer_app_refresh(uint8_t mode, bool *completed) {
    if (completed == nullptr) return false;
    if (od_store_storing()) {
        *completed = od_store_finish(nullptr);
        od_xfer_note_refresh_stored();
        return true;
    }
    if (nativeXfer.mode != NATIVE_XFER_IDLE) {
        *completed = nativeRefresh(mode);
        pictureShown |= *completed;
        requestAdvertisingRestart();
        return true;
    }
    if (!od_display_active() || od_epd_esp_faulted()) return false;
    OD_SLIDE(stage(SLIDE_REFRESH));
    od_log_info("EPD refresh: mode=%u", (unsigned)mode);
    epdRefreshInProgress = true;
    const bool ok = od_display_refresh(mode);
#if OD_CAP_DRIVE_WRITE
    if (od_epd_esp_faulted() || (!ok && od_epd_cfg_last_rc() != OD_EPD_RC_BUSY)) {
        od_xfer_note_refresh_fault();
    }
#endif
    endRefresh();
    if (!ok) {
        epdSessionForceOff();
    }
    touchResumeAfterUpload();
    requestAdvertisingRestart();
    *completed = ok;
    pictureShown |= ok;
    return true;
}

// Sends a stored picture to the panel: from `frame`, or piece by piece from the partition. After false it must
// not be refreshed: the panel refused it, or the partition does not hold the bytes its digest stands for.
static bool writeStored(const od_color_geometry_t &geometry, const uint8_t *frame, uint8_t slot, uint32_t digest) {
    OD_SLIDE(stage(SLIDE_INIT));
    if (!od_xfer_app_begin_full(&geometry)) return false;
    OD_SLIDE(stage(SLIDE_SEND));
    uint32_t crc = 0u;
    for (uint32_t off = 0u; off < geometry.total_bytes;) {
        const uint32_t n = std::min(geometry.total_bytes - off, (uint32_t)sizeof decompressionChunk);
        const uint8_t *piece = decompressionChunk;
        if (frame != nullptr) {
            piece = frame + off;
        } else {
            if (!od_imgstore_read(slot, off, decompressionChunk, n)) return false;
            crc = od_imgstore_crc32(crc, decompressionChunk, n);
        }
        if (od_xfer_app_write(off, od_span_make(piece, n)) != n) return false;
        off += n;
        od_claim_mode_tick_wait();
    }
    OD_SLIDE(stage(SLIDE_IDLE));
    return frame != nullptr || crc == digest;
}

static bool compatibleSlot(uint8_t index, od_color_geometry_t *geometry, od_store_slot_t *slot) {
    if (!od_store_status()->mounted || !fullGeometry(geometry) ||
        !od_store_slot(index, slot) || slot->state != OD_SLOT_VALID) {
        return false;
    }
    const struct DisplayConfig &d = globalConfig.displays[0];
    return slot->width == d.pixel_width && slot->height == d.pixel_height &&
           slot->colour_scheme == d.color_scheme && slot->payload_len == geometry->total_bytes &&
           (!od_store_esp_card_selected() || od_store_esp_frame_fits(slot->payload_len));
}

extern "C" bool od_display_from_slot_arm(uint8_t index) {
    OD_SLIDE(source(od_store_esp_card_selected() ? OD_STORE_ESP_SOCKET_ID : OD_STORE_ESP_PARTITION_ID));
    od_color_geometry_t geometry;
    od_store_slot_t slot;
    if (displayHardwareBusy() || od_watchdog_app_safe_mode() ||
        (!displayUsesNativeDriver() && od_display_needs_migration())) {
        return false;
    }
#if OD_CAP_WAKE_ACTION
    if (!WakeActions::allowSlot()) return false;
#endif
    od_flash_store_wake();
    const bool compatible = compatibleSlot(index, &geometry, &slot);
    od_flash_store_sleep();
    if (!compatible) return false;
#if OD_CAP_WAKE_ACTION
    if (!WakeActions::allowSlot()) return false;
#endif
    if (pendingSlot >= 0) {
        od_action_slot_done(od_hal_uptime_ms());
    }
#if OD_CAP_STORE_DISPLAY
    od_store_display_drop();
#endif
    pendingSlot = index;
    return true;
}

#if OD_CAP_STORE_DISPLAY
extern "C" bool od_store_display_app_legacy_pending(void) {
    return pendingSlot >= 0;
}

#if OD_ESP32_STORE_COEXISTENCE
static uint8_t *storeFrame;
static uint32_t storeFrameSize;

extern "C" bool od_store_display_app_busy(void) {
    return displayHardwareBusy() || od_xfer_active() || od_store_qualified_esp_busy();
}

// The panel and replay policy for one qualified image, from the open store's slot metadata.
static uint8_t checkStored(const od_store_display_identity_t *image, const od_store_slot_t &slot) {
    od_color_geometry_t geometry;
    if (od_watchdog_app_safe_mode() || (!displayUsesNativeDriver() && od_display_needs_migration()) ||
        !fullGeometry(&geometry)) {
        return OD_ERR_STORE_UNAVAILABLE;
    }
#if OD_CAP_WAKE_ACTION
    if (!WakeActions::allowSlot()) return OD_ERR_STORE_UNAVAILABLE;
#endif
    const struct DisplayConfig &d = globalConfig.displays[0];
    if (slot.state != OD_SLOT_VALID || slot.digest != image->digest || slot.width != d.pixel_width ||
        slot.height != d.pixel_height || slot.colour_scheme != d.color_scheme ||
        slot.payload_len != geometry.total_bytes) {
        return OD_ERR_STORE_CONFLICT;
    }
    return image->ref.store_id != OD_STORE_ESP_SOCKET_ID || od_store_esp_frame_fits(slot.payload_len)
        ? 0u : OD_ERR_STORE_UNAVAILABLE;
}

#if OD_STORE_JOIN_DRAW
extern "C" uint8_t od_store_display_app_check_slot(const od_store_display_identity_t *image,
                                                   const od_store_slot_t *slot) {
    return checkStored(image, *slot);
}
#else
extern "C" uint8_t od_store_display_app_check(const od_store_display_identity_t *image) {
    od_store_slot_t slot;
    if (!od_store_inventory_app_slot(image->ref.slot, &slot)) return OD_ERR_STORE_IO;
    return checkStored(image, slot);
}
#endif

// Verify the picture. A card shares the panel's bus, so its whole frame waits in RAM.
extern "C" bool od_store_display_app_prepare(const od_store_display_identity_t *image) {
    OD_SLIDE(stage(SLIDE_LOAD));
    od_color_geometry_t geometry;
    if (storeFrameSize != 0u || !fullGeometry(&geometry)) return false;
#if OD_CAP_WAKE_ACTION && OD_STORE_ORDERED_NAV
    if (WakeActions::cancelOnAdmission()) return false;
#endif
    storeFrameSize = geometry.total_bytes;
    const bool card = image->ref.store_id == OD_STORE_ESP_SOCKET_ID;
    OD_SLIDE(payload(storeFrameSize));
    if (card) storeFrame = od_store_esp_alloc_frame(storeFrameSize);
    od_store_slot_t loaded;
    if (!od_store_qualified_esp_stage(image->ref.slot, card ? storeFrame : decompressionChunk,
                                      card ? storeFrameSize : sizeof decompressionChunk, image->digest, &loaded)) {
        return false;
    }
    OD_SLIDE(stage(SLIDE_RECHECK));
#if OD_CAP_WAKE_ACTION && OD_STORE_ORDERED_NAV
    // The BLE callback can claim ownership while the store is read.
    if (WakeActions::cancelOnAdmission()) return false;
#endif
    return !card || (od_store_qualified_esp_recheck(image->ref.slot, loaded) &&
                     checkStored(image, loaded) == 0u);
}

extern "C" bool od_store_display_app_draw_pass(const od_store_display_identity_t *image, uint8_t pass) {
    od_color_geometry_t geometry;
    if (pass != 0u || storeFrameSize == 0u || !fullGeometry(&geometry) ||
        geometry.total_bytes != storeFrameSize ||
        !writeStored(geometry, storeFrame, image->ref.slot, image->digest)) {
        displayXferClear(true);
        return false;
    }
#if OD_CAP_WAKE_ACTION && OD_STORE_ORDERED_NAV
    // Commit to the refresh against the latest admission after staging.
    if (WakeActions::cancelOnAdmission()) {
        displayXferClear(true);
        return false;
    }
#endif
    // The last moment the image can be held back: its store must still be held continuously.
    if (!od_store_qualified_esp_draw_current()) {
        displayXferClear(true);
        return false;
    }
    bool completed = false;
    const bool ok = od_xfer_app_refresh(0u, &completed) && completed;
    if (!ok) displayXferClear(true);
    return ok;
}

extern "C" void od_store_display_app_finish(void) {
    heap_caps_free(storeFrame);
    storeFrame = nullptr;
    storeFrameSize = 0u;
}
#endif
#endif

bool displaySlotPending(void) {
#if OD_CAP_STORE_DISPLAY
    if (od_store_display_pending()) return true;
#endif
    return pendingSlot >= 0;
}

void displayDropPendingSlot(void) {
#if OD_CAP_STORE_DISPLAY
    od_store_display_drop();
#endif
    OD_SLIDE_IF(pendingSlot >= 0, drop());
    pendingSlot = -1;
}

void displayServicePendingSlot(void) {
    if (!displaySlotPending() || od_txq_depth() != 0u || displayHardwareBusy()) {
        return;
    }
#if OD_CAP_STORE_DISPLAY
    if (od_store_display_service() || pendingSlot < 0) return;
#endif
#if OD_CAP_WAKE_ACTION
    if (WakeActions::cancelOnAdmission()) return;
#endif
    const uint8_t index = (uint8_t)pendingSlot;
    OD_SLIDE(service());
    OD_SLIDE(stage(SLIDE_OPEN));
    pendingSlot = -1;
    od_color_geometry_t geometry;
    od_store_slot_t slot;
    uint8_t *frame = nullptr;
    bool loaded = false;
    bool ok = false;
    bool completed = false;
    bool canceled = false;
    od_flash_store_wake();
    loaded = compatibleSlot(index, &geometry, &slot);
    OD_SLIDE(stage(SLIDE_LOAD));
    OD_SLIDE_IF(loaded, payload(slot.payload_len));
    if (loaded && od_store_esp_card_selected()) {
        frame = od_store_esp_alloc_frame(slot.payload_len);
        loaded = frame != nullptr && od_store_read(index, 0u, frame, slot.payload_len);
    }
    od_flash_store_sleep();
    OD_SLIDE(stage(SLIDE_RECHECK));
    if (!loaded) goto cleanup;
#if OD_CAP_WAKE_ACTION
    // The BLE callback can claim ownership while the image store is reading.
    canceled = WakeActions::cancelOnAdmission();
    if (canceled) goto cleanup;
#endif

    od_xfer_app_set_displayed_etag(0u);
#if OD_CAP_SLIDESHOW
    // Staging can disturb the panel even when the requested slot matches the last draw.
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
#endif
    if (!writeStored(geometry, frame, index, slot.digest)) {
        displayXferClear(true);
        goto cleanup;
    }
#if OD_CAP_WAKE_ACTION
    // Commit to the refresh against the latest admission after staging.
    canceled = WakeActions::cancelOnAdmission();
    if (canceled) {
        // The staged pixels may have replaced the base for partial updates.
        displayXferClear(true);
        goto cleanup;
    }
#endif
    ok = od_xfer_app_refresh(0u, &completed) && completed;
#if OD_CAP_SLIDESHOW
    if (ok) {
        od_slideshow_note_refresh(true, index, slot.digest);
    }
#endif
    if (!ok) {
        displayXferClear(true);
    }

cleanup:
    heap_caps_free(frame);
    OD_SLIDE(finish());
    od_action_slot_done(od_hal_uptime_ms());
    if (!ok && !canceled) {
        od_log_error("flash: display of slot %u failed", (unsigned)index);
    }
}

extern "C" uint32_t od_xfer_app_displayed_etag(void) {
    return displayed_etag;
}

extern "C" void od_xfer_app_set_displayed_etag(uint32_t etag) {
    displayed_etag = etag;
}

extern "C" uint32_t od_xfer_app_now_ms(void) {
    return od_hal_uptime_ms();
}

od_origin_t transferSessionOrigin(void) {
    od_reply_t owner;
    return od_xfer_owner(&owner) ? owner.origin : OD_ORIGIN_BLE;
}

bool transferActive(void) {
    return od_xfer_owns_hardware();
}


