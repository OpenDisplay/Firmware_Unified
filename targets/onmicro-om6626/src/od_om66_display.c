/* OM6626 display glue over the shared config-driven path (shared/core/od_display.h), after
 * targets/telink-tlsr/src/od_tlsr_display.c.
 *
 * What is this target's own: the pin layer (GPIO through the per-pin MASK registers, as the
 * stock SlideTag firmware drives its panel), a bit-banged SPI bus, and the transfer glue. Every
 * panel command comes from the config's drive packets; a config without them draws nothing and
 * reports "needs migration".
 *
 * Pin bytes: od_om66_pins.h. Also the panel half of claim mode: the setup-family screens, the
 * key-state redraw and the 0x27 reset pin. */
#include "od_om66_sdk.h"

#include "od_om66_ble.h"
#include "od_om66_mac.h"
#include "od_om66_pins.h"
#include "od_om66_target.h"

#include "od_action.h"
#include "od_boot_app.h"
#include "od_boot_screen.h"
#include "od_claim_app.h"
#include "od_claim_mode.h"
#include "od_config.h"
#include "od_config_store.h"
#include "od_display.h"
#include "od_display_app.h"
#include "od_drive_app.h"
#include "od_epd_cfg.h"
#include "od_flash_app.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "od_sec2_app.h"
#include "od_slideshow.h"
#include "od_spi_raw_app.h"
#include "od_store.h"
#include "od_txq.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "opendisplay_protocol.h"

#include "evt.h"

#include <string.h>

#define PIN_UNUSED 0xFFu

/* The rail needs time before the controller will talk (od_config_rail_settle_ms()); the signal
 * lines then settle at their idle levels before RST is toggled. Same two settles as the other
 * targets' rail bring-up. */
#define PIN_SETTLE_MS  100u

/* Half the host's 500 ms tail-flush read, as on ESP32 and Nordic. */
#define REFRESH_BARRIER_MS 250u

#define INFLATE_CHUNK 256u

static uint8_t s_dc = PIN_UNUSED;
static uint8_t s_cs = PIN_UNUSED;
static uint8_t s_rst = PIN_UNUSED;
static uint8_t s_busy = PIN_UNUSED;
static uint8_t s_clk = PIN_UNUSED;
static uint8_t s_mosi = PIN_UNUSED;

static bool s_boot_applied;
static bool s_spi_raw_open;
static bool s_boot_pending;
static bool s_key_redraw;      /* the pending boot screen is the SECURITY_V2 10.7 redraw */
/* The current upload goes to an image-store slot; the panel is not touched. */
static bool s_to_flash;
/* A stored image queued for the loop by FLASH_DISPLAY or the action runner: -1 = none. The
 * digest and config generation pin it to the slot contents and the panel it was armed for. */
static int16_t s_pending_slot = -1;
static uint32_t s_pending_slot_digest;
static uint32_t s_pending_slot_config;
static uint8_t s_inflate[INFLATE_CHUNK];
/* One native row: 400 px at 4 bpp, or a 2 bpp row plus its plane row. The QR module bitmap as
 * on the other targets. */
static uint8_t s_boot_row[200];
static uint8_t s_boot_qr[256];

/* ---- pins: GPIO0, one MASK register per pin, so a write touches that pin only ---- */

#define pin_valid od_om66_pin_usable

static volatile uint32_t *pin_reg(uint8_t p)
{
    volatile uint32_t *bank = &OM_GPIO0->MASK_0_7[0] + (uint32_t)(p >> 3) * 0x100u;

    return &bank[1u << (p & 7u)];
}

static inline void pin_set(uint8_t p, bool high)
{
    if (pin_valid(p)) {
        *pin_reg(p) = high ? 0xFFFFFFFFu : 0u;
    }
}

static inline bool pin_get(uint8_t p)
{
    return (OM_GPIO0->DATA & (1u << p)) != 0u;
}

static void pin_mux_gpio(uint8_t p, pmu_pin_mode_t mode)
{
    const pin_config_t cfg[] = {
        { p, { PINMUX_GPIO_MODE_CFG }, mode, PMU_PIN_DRIVER_CURRENT_NORMAL },
    };

    drv_pin_init(cfg, 1u);
}

static void pin_out(uint8_t p, bool high)
{
    if (!pin_valid(p)) {
        return;
    }
    pin_mux_gpio(p, PMU_PIN_MODE_PP);
    pin_set(p, high);
    OM_GPIO0->OUTENSET = 1u << p;
}

static void pin_in(uint8_t p, pmu_pin_mode_t pull)
{
    if (!pin_valid(p)) {
        return;
    }
    OM_GPIO0->OUTENCLR = 1u << p;
    pin_mux_gpio(p, pull);
}

/* High-impedance, no pull: nothing back-powers an unpowered controller. */
static void pin_park(uint8_t p)
{
    pin_in(p, PMU_PIN_MODE_FLOAT);
}

/* ---- config ---- */

static const struct od_config *config(void)
{
    return od_om66_config_loaded() ? od_om66_config() : NULL;
}

static const struct DisplayConfig *display_cfg(void)
{
    const struct od_config *c = config();

    return (c == NULL || c->display_count == 0u) ? NULL : &c->displays[0];
}

/* ---- bus: bit-banged SPI mode 0, MSB first; the data line turns around for reads ---- */

static void epd_spi_write(const uint8_t *d, size_t n)
{
    while (n-- > 0u) {
        uint8_t b = *d++;
        unsigned i;

        for (i = 0u; i < 8u; ++i) {
            pin_set(s_mosi, (b & 0x80u) != 0u);
            pin_set(s_clk, true);
            b = (uint8_t)(b << 1);
            pin_set(s_clk, false);
        }
    }
}

/* Three-wire read: the controller drives the data line while D/C is high and SCK is clocked.
 * One CS frame per byte, sampled after the rising edge, as the stock firmware reads the
 * controller ID (0x70). */
static bool bus_read_bytes(uint8_t pin, uint8_t *dst, uint8_t n)
{
    uint8_t k;

    if (!pin_valid(pin) || !pin_valid(s_clk) || dst == NULL) {
        return false;
    }
    OM_GPIO0->OUTENCLR = 1u << pin;
    pin_set(s_dc, true);
    for (k = 0u; k < n; ++k) {
        uint8_t b = 0u;
        unsigned i;

        pin_set(s_cs, false);
        od_hal_delay_us(10u);
        for (i = 0u; i < 8u; ++i) {
            pin_set(s_clk, false);
            pin_set(s_clk, true);
            b = (uint8_t)((b << 1) | (pin_get(pin) ? 1u : 0u));
        }
        pin_set(s_clk, false);
        pin_set(s_cs, true);
        dst[k] = b;
    }
    if (pin == s_mosi) {
        pin_set(pin, false);
        OM_GPIO0->OUTENSET = 1u << pin;
    }
    return true;
}

static void bus_cmd(uint8_t c)
{
    pin_set(s_dc, false);
    pin_set(s_cs, false);
    epd_spi_write(&c, 1u);
    pin_set(s_cs, true);
    pin_set(s_dc, true);
}

/* A boot-screen plane is rendered row by row between data writes, so each write feeds the
 * watchdog and, at most every 100 ms, ticks the power-cycle count, as on the other targets. */
static void bus_data(const uint8_t *d, size_t n)
{
    static uint32_t last_tick;
    const uint32_t now = od_hal_uptime_ms();

    od_om66_feed_watchdog();
    if ((uint32_t)(now - last_tick) >= 100u) {
        last_tick = now;
        od_claim_mode_tick_count();
    }
    pin_set(s_cs, false);
    epd_spi_write(d, n);
    pin_set(s_cs, true);
}

/* Every BUSY poll and fixed delay of a pass lands here, on the superloop: the watchdog is fed,
 * claim mode's power-cycle count ticks in 100 ms slices, the buttons are read, so a tap during a
 * refresh is not lost, and the BLE stack's events are run, so a connection survives a refresh of
 * 15 s or more. The events only set link state and queue
 * received writes (od_om66_ble.c); the frames wait in the ring until the refresh returns. */
static void bus_delay_ms(uint32_t ms)
{
    while (ms > 0u) {
        const uint32_t step = ms > 100u ? 100u : ms;
        uint32_t left = step;

        while (left > 0u) {
            const uint32_t s = left > 20u ? 20u : left;

            od_om66_feed_watchdog();
            evt_schedule();
            od_om66_ble_refresh_tick();
            od_om66_button_poll();
            od_om66_buzzer_service();
            od_om66_led_service();
            od_om66_sleep_wait_ms(s);
            left -= s;
        }
        ms -= step;
        od_claim_mode_tick_count();
    }
}

static void bus_reset(uint32_t hold_ms)
{
    if (!pin_valid(s_rst)) {
        return;
    }
    pin_set(s_rst, true);
    bus_delay_ms(hold_ms);
    pin_set(s_rst, false);
    bus_delay_ms(hold_ms);
    pin_set(s_rst, true);
    bus_delay_ms(hold_ms);
}

/* After one timed-out wait the panel counts as idle until it is powered up again: the sleep
 * sequence then runs to its deep-sleep command, and the pass does not wait twice. */
static int bus_busy_read(void)
{
    if (od_epd_busy_timed_out()) {
        return od_epd_cfg_busy_idle_level() != 0u ? 1 : 0;
    }
    return pin_valid(s_busy) ? (pin_get(s_busy) ? 1 : 0) : -1;
}

static bool bus_faulted(void)
{
    return false;
}

static bool bus_pin_write(uint8_t pin, uint8_t level)
{
    if (!pin_valid(pin) || level > 2u) {
        return false;
    }
    if (level == 2u) {
        pin_in(pin, PMU_PIN_MODE_FLOAT);
    } else {
        pin_out(pin, level != 0u);
    }
    return true;
}

/* cs_select stays NULL (OD_CAP_DUAL_CS 0). */
static const od_epd_cfg_bus_t s_bus = {
    .cmd = bus_cmd,
    .data = bus_data,
    .reset = bus_reset,
    .busy_read = bus_busy_read,
    .delay_ms = bus_delay_ms,
    .now_ms = od_hal_uptime_ms,
    .faulted = bus_faulted,
    .pin_write = bus_pin_write,
    .read_bytes = bus_read_bytes,
};

/* ---- rail ---- */

static bool rail_active_low(const struct od_config *c)
{
    return (c->system_config.device_flags & OD_DEVICE_FLAG_PWR_PIN_ACTIVE_LOW) != 0u;
}

static void rail_set(const struct od_config *c, bool on)
{
    pin_out(c->system_config.pwr_pin, on != rail_active_low(c));
}

static void panel_pins_park(const struct DisplayConfig *d)
{
    pin_park(d->cs_pin);
    pin_park(d->data_pin);
    pin_park(d->clk_pin);
    pin_park(d->dc_pin);
    pin_park(d->reset_pin);
    pin_park(d->busy_pin);
}

static bool panel_pins_ok(const struct DisplayConfig *d)
{
    return pin_valid(d->data_pin) && pin_valid(d->clk_pin) && pin_valid(d->cs_pin) &&
           pin_valid(d->dc_pin);
}

/* 0xFF pwr_pin: the rail is permanently powered, so the lines stay driven at idle. */
static void panel_power_down(void)
{
    const struct od_config *c = config();
    const struct DisplayConfig *d = display_cfg();

    if (c == NULL || d == NULL) {
        return;
    }
    if (pin_valid(c->system_config.pwr_pin)) {
        panel_pins_park(d);
        rail_set(c, false);
    } else {
        /* No switched rail: the controller stays powered in deep sleep, and every line left
         * high feeds it. D/C high alone cost about 630 uA on the bench. The idle state the
         * stock firmware leaves: clock, data and D/C low, BUSY pulled down, CS and RESET high. */
        pin_out(d->clk_pin, false);
        pin_out(d->data_pin, false);
        pin_out(d->dc_pin, false);
        pin_in(d->busy_pin, PMU_PIN_MODE_PD);
    }
}

/* Lines to their idle levels. No glass-temperature read here: the SlideTag's Spectra 6
 * controller is driven only by the stock firmware's command set, which has none. */
static bool panel_power_up(const struct DisplayConfig *d)
{
    const struct od_config *c = config();
    const bool idle_high = od_epd_cfg_busy_idle_level() != 0u;

    if (c == NULL || d == NULL || !panel_pins_ok(d)) {
        return false;
    }
    if (pin_valid(c->system_config.pwr_pin)) {
        rail_set(c, true);
        bus_delay_ms(od_config_rail_settle_ms(&c->system_config));
    }
    od_epd_busy_timeout_clear();
    s_dc = d->dc_pin;
    s_cs = d->cs_pin;
    s_rst = d->reset_pin;
    s_busy = d->busy_pin;
    s_clk = d->clk_pin;
    s_mosi = d->data_pin;
    pin_out(s_rst, true);
    pin_out(s_cs, true);
    pin_out(s_dc, true);
    pin_out(s_clk, false);
    pin_out(s_mosi, false);
    pin_in(s_busy, idle_high ? PMU_PIN_MODE_PU : PMU_PIN_MODE_PD);
    bus_delay_ms(PIN_SETTLE_MS);
    return true;
}

#if OD_CAP_SPI_RAW
/* Bring-up only: the controller's ID as the stock firmware reads it at every panel init --
 * two reset pulses, BUSY idle, command 0x70, four bytes back. Nothing here powers the panel's
 * high-voltage side: no power-on, no refresh. */
static void panel_log_id(void)
{
    const struct DisplayConfig *d = display_cfg();
    uint8_t id[4] = { 0u, 0u, 0u, 0u };
    uint32_t t0;
    bool ready;

    if (d == NULL || !panel_power_up(d) || !pin_valid(s_rst) || !pin_valid(s_busy)) {
        return;
    }
    pin_in(s_busy, PMU_PIN_MODE_PU);
    pin_set(s_rst, false);
    bus_delay_ms(20u);
    pin_set(s_rst, true);
    bus_delay_ms(10u);
    pin_set(s_rst, false);
    bus_delay_ms(20u);
    pin_set(s_rst, true);
    bus_delay_ms(10u);
    t0 = od_hal_uptime_ms();
    while (!(ready = pin_get(s_busy)) && (uint32_t)(od_hal_uptime_ms() - t0) < 1000u) {
        bus_delay_ms(1u);
    }
    bus_cmd(0x70u);
    (void)bus_read_bytes(s_mosi, id, sizeof id);
    od_log_info("panel: BUSY %s after reset, id %02X %02X %02X %02X", ready ? "idle" : "stuck",
                id[0], id[1], id[2], id[3]);
    panel_power_down();
}
#endif

void od_om66_display_init(void)
{
    panel_power_down();
#if OD_CAP_SPI_RAW
    panel_log_id();
#endif
}

/* ---- od_display_app / od_drive_app ---- */

void od_display_app_phase(od_display_phase_t phase)
{
    (void)phase;
    od_om66_feed_watchdog();
}

const struct DisplayConfig *od_drive_app_display(void)
{
    return display_cfg();
}

const od_epd_cfg_bus_t *od_drive_app_bus(void)
{
    return &s_bus;
}

void od_drive_app_abort(void)
{
    opendisplay_display_spi_raw_close();
    od_display_abort();
}

bool od_drive_app_panel_up(const struct DisplayConfig *d)
{
    if (!od_claim_mode_before_picture() || !panel_power_up(d)) {
        panel_power_down();
        return false;
    }
    return true;
}

void od_drive_app_panel_down(void)
{
    panel_power_down();
    od_om66_ble_refresh_done();
}

bool od_drive_app_adopt(const od_color_geometry_t *frame, uint8_t passes, bool compressed,
                        od_span_t tail)
{
    return od_display_adopt_drive(frame, passes, compressed, tail);
}

/* Single-threaded superloop: nothing drives the panel behind the handler's back. */
bool od_drive_app_panel_busy(void) { return false; }

int8_t od_drive_app_temp_c(void)
{
    return OD_DRIVE_TEMP_UNKNOWN;
}

/* ---- od_boot_app, identity half (od_display.c is the panel half) ---- */

uint32_t od_boot_app_device_id24(void)
{
    uint8_t mac[6];

    od_om66_mac(mac);
    return ((uint32_t)mac[2] << 16) | ((uint32_t)mac[1] << 8) | mac[0];
}

void od_boot_app_firmware_version(uint8_t *major, uint8_t *minor, uint8_t *patch)
{
    *major = OD_FW_MAJOR;
    *minor = OD_FW_MINOR;
    *patch = OD_FW_PATCH;
}

float od_boot_app_battery_volts(void)
{
    return (float)od_om66_battery_mv() / 1000.0f;
}

float od_boot_app_chip_temp_c(void)
{
    return od_om66_chip_temperature_c();
}

/* A boot that draws nothing. The last reset may have cut a refresh short, which leaves the
 * controller awake (about 630 uA on the bench) until it is reset, initialised and put to sleep. */
static void panel_sleep_only(const struct DisplayConfig *d)
{
    od_color_geometry_t g;

    if (od_color_display_geometry(d, d->color_scheme, &g) == OD_COLOR_OK &&
        od_display_begin_full(&g) == OD_DISPLAY_OK) {
        od_display_abort();
    }
}

static bool boot_apply(void)
{
    const struct DisplayConfig *d = display_cfg();
    const struct od_boot_bufs bufs = { s_boot_row, sizeof s_boot_row, s_boot_qr, sizeof s_boot_qr };
    od_display_rc_t rc;

    s_boot_pending = false;
    if (s_boot_applied) {
        return true;
    }
    if (d == NULL) {
        return false;
    }
    if (!s_key_redraw && (d->transmission_modes & OD_TRANSMISSION_MODE_CLEAR_ON_BOOT) != 0u) {
        s_boot_applied = true;
        panel_sleep_only(d);
        return true;
    }
    /* Once a render has ended in a reset, no boot screen at boot until the next power-on: a
     * render that resets the chip would otherwise do so on every boot, refreshing the panel each
     * time, before a command could reach the tag. The key-state redraw still runs: a host asked
     * for it, and if it resets the next boot skips the screen as before. */
    if (od_om66_render_died() && !s_key_redraw) {
        s_boot_applied = true;
        od_om66_render_mark(true); /* for the boots after this one, until a picture is drawn */
        panel_sleep_only(d);
        return true;
    }
    /* Not latched: the first config write that brings drive packets shows the boot screen. */
    if (od_display_needs_migration()) {
        return true;
    }
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
    od_om66_render_mark(true);
    rc = od_display_boot(config(), &bufs);
    od_om66_render_mark(false);
    s_key_redraw = false;
    s_boot_applied = rc == OD_DISPLAY_OK;
    return s_boot_applied;
}

/* Claim mode draws its own screen, and a boot that may be one on-period of a power-cycle pattern
 * waits until the pattern can no longer continue (od_claim_mode_defer_boot_screen), so the
 * gesture never cuts a refresh short. As on BG22 and Nordic. */
static bool s_boot_deferred;

void od_om66_display_request_boot(void)
{
    if (s_boot_applied || od_claim_mode_active()) {
        return;
    }
    if (od_claim_mode_defer_boot_screen()) {
        s_boot_deferred = true;
        return;
    }
    s_boot_pending = true;
}

/* The action runner's timer waits for a slot it queued, drawn or not. */
static void pending_slot_drop(void)
{
    if (s_pending_slot >= 0) {
        s_pending_slot = -1;
        od_action_slot_done(od_hal_uptime_ms());
    }
}

/* SECURITY_V2 7.8 / FACTORY_RESET.md 4 (od_claim_app.h): a setup-family screen through the
 * mode-0 pass, from od_claim_mode_tick() on the superloop. Blocks for the refresh. A drawn
 * screen latches the boot screen, so a config write in claim mode does not paint the normal
 * screen over it. */
bool od_claim_app_draw(enum od_setup_screen kind, uint32_t code)
{
    const struct od_boot_bufs bufs = { s_boot_row, sizeof s_boot_row, s_boot_qr, sizeof s_boot_qr };

    if (kind == OD_SETUP_SCREEN_NORMAL || display_cfg() == NULL || s_spi_raw_open ||
        od_display_needs_migration()) {
        return false;
    }
    /* The setup-family screen supersedes an older stored-image draw. */
    pending_slot_drop();
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
    if (od_display_setup_screen(config(), kind, code, &bufs) != OD_DISPLAY_OK) {
        return false;
    }
    s_boot_applied = true;
    s_boot_pending = false;
    return true;
}

/* SECURITY_V2 10.7 (od_sec2_app.h): the key lines went stale, so the NORMAL boot screen is drawn
 * again from od_om66_display_service() once the link is idle. */
void od_sec2_app_key_screen_changed(void)
{
    if (od_claim_mode_active()) {
        return;
    }
    s_boot_applied = false;
    s_boot_pending = true;
    s_key_redraw = true;
}

/* A drawn picture takes the place of a boot screen or BOOT that is still due, but not of that
 * redraw. */
static void boot_screen_replaced(void)
{
    if (!s_key_redraw) {
        s_boot_applied = true;
    }
    od_om66_action_picture_drawn();
}

void od_om66_pin_output(uint8_t pin, bool high)
{
    pin_out(pin, high);
}

void od_om66_pin_level(uint8_t pin, bool high)
{
    pin_set(pin, high);
}

/* The 0x27 reset pin, in the config pin encoding (od_om66_pins.h). */
bool od_claim_app_pin_input(uint8_t pin, bool pull_up, bool pull_down)
{
    if (!pin_valid(pin)) {
        return false;
    }
    pin_in(pin, pull_up ? PMU_PIN_MODE_PU : pull_down ? PMU_PIN_MODE_PD : PMU_PIN_MODE_FLOAT);
    return true;
}

int od_claim_app_pin_read(uint8_t pin)
{
    if (!pin_valid(pin)) {
        return -1;
    }
    return pin_get(pin) ? 1 : 0;
}

/* ---- CMD_SPI_RAW: the session owns the panel until CLOSE, a re-OPEN or a transfer abort
 * (which a BLE disconnect reaches), so bytes never go to an unpowered panel. Needs drive
 * packets: without them there is no BUSY sense and no init sequence. ---- */

int opendisplay_display_spi_raw_gpio(uint8_t pin, uint8_t mode, uint8_t *level_out)
{
    if (!pin_valid(pin) || level_out == NULL) {
        return -(int)OD_ERR_SPI_RAW_BAD_ARGS;
    }
    switch (mode) {
    case OD_SPI_RAW_GPIO_READ:
        break;
    case OD_SPI_RAW_GPIO_IN_FLOAT:
        pin_in(pin, PMU_PIN_MODE_FLOAT);
        break;
    case OD_SPI_RAW_GPIO_IN_PULLUP:
        pin_in(pin, PMU_PIN_MODE_PU);
        break;
    case OD_SPI_RAW_GPIO_IN_PULLDOWN:
        pin_in(pin, PMU_PIN_MODE_PD);
        break;
    case OD_SPI_RAW_GPIO_OUT_LOW:
    case OD_SPI_RAW_GPIO_OUT_HIGH:
        pin_out(pin, mode == OD_SPI_RAW_GPIO_OUT_HIGH);
        break;
    default:
        return -(int)OD_ERR_SPI_RAW_BAD_ARGS;
    }
    *level_out = pin_get(pin) ? 1u : 0u;
    return 0;
}

bool opendisplay_display_spi_raw_is_open(void)
{
    return s_spi_raw_open;
}

int opendisplay_display_spi_raw_open(bool run_panel_init)
{
    const struct DisplayConfig *d = display_cfg();

    od_drive_app_abort();
    if (d == NULL || !od_epd_cfg_load(d, &s_bus)) {
        return -OD_ERR_SPI_RAW_NO_CONFIG;
    }
    if (!od_drive_app_panel_up(d)) {
        return -OD_ERR_SPI_RAW_PANEL;
    }
    /* The init stops at the image marker, so the caller owns everything after the registers. */
    if (run_panel_init && (!od_epd_cfg_select(0u, NULL) || !od_epd_cfg_begin_pass(0u))) {
        od_drive_app_panel_down();
        return -OD_ERR_SPI_RAW_PANEL;
    }
    if (run_panel_init) {
        od_epd_cfg_raw_detach();
    }
    s_spi_raw_open = true;
    return 0;
}

int opendisplay_display_spi_raw_cmd(const uint8_t *data, uint16_t len)
{
    if (!s_spi_raw_open) {
        return -OD_ERR_SPI_RAW_NOT_OPEN;
    }
    if (data == NULL || len == 0u) {
        return -OD_ERR_SPI_RAW_BAD_ARGS;
    }
    od_epd_cfg_raw_cmd(data, len);
    return 0;
}

int opendisplay_display_spi_raw_data(const uint8_t *data, uint16_t len)
{
    if (!s_spi_raw_open) {
        return -OD_ERR_SPI_RAW_NOT_OPEN;
    }
    if (data == NULL || len == 0u) {
        return -OD_ERR_SPI_RAW_BAD_ARGS;
    }
    od_epd_cfg_raw_data(data, len);
    return 0;
}

int opendisplay_display_spi_raw_busy(uint32_t timeout_ms, uint16_t *elapsed_ms_out,
                                     bool *still_busy_out)
{
    if (!s_spi_raw_open) {
        return -OD_ERR_SPI_RAW_NOT_OPEN;
    }
    if (timeout_ms > 90000u) {
        timeout_ms = 90000u;
    }
    od_epd_cfg_raw_busy(timeout_ms, elapsed_ms_out, still_busy_out);
    return 0;
}

int opendisplay_display_spi_raw_reset(uint8_t hold_ms)
{
    if (!s_spi_raw_open) {
        return -OD_ERR_SPI_RAW_NOT_OPEN;
    }
    od_epd_cfg_raw_reset(hold_ms < 1u ? 1u : (hold_ms > 50u ? 50u : hold_ms));
    return 0;
}

void opendisplay_display_spi_raw_close(void)
{
    if (!s_spi_raw_open) {
        return;
    }
    s_spi_raw_open = false;
    od_epd_cfg_sleep();
    od_drive_app_panel_down();
}

bool od_om66_display_idle(void)
{
    return !s_boot_pending && !s_spi_raw_open && !od_display_active() && !s_to_flash &&
           s_pending_slot < 0;
}

/* A config write would swap the panel and the store's layout under these. */
bool od_om66_display_config_busy(void)
{
    return od_xfer_owns_hardware() || od_display_active() || s_to_flash || od_store_storing() ||
           s_pending_slot >= 0;
}

static void display_pending_slot(void);

/* On the superloop with the link idle: nothing queued, no transfer holding the panel. */
void od_om66_display_service(void)
{
    if (s_boot_deferred && !od_claim_mode_defer_boot_screen()) {
        s_boot_deferred = false;
        od_om66_display_request_boot();
    }
    if (s_spi_raw_open || od_txq_depth() != 0u || od_xfer_active() || od_display_active() ||
        s_to_flash) {
        return;
    }
    if (s_pending_slot >= 0) {
        display_pending_slot();
        od_action_slot_done(od_hal_uptime_ms());
        return;
    }
    if (s_boot_pending) {
        (void)boot_apply();
    }
}

/* ---- od_xfer_app ---- */

static void xfer_app_clear(void)
{
    if (s_to_flash) {
        od_store_abort();
        od_flash_store_sleep();
        s_to_flash = false;
    }
    od_display_abort();
}

/* An upload owns the panel and the store from here: a queued slot draw would paint an older
 * image over this one. */
void od_xfer_app_prepare_start(void)
{
    pending_slot_drop();
    if (od_display_active() || s_to_flash) {
        xfer_app_clear();
    }
}

bool od_xfer_app_begin_store(uint8_t slot, const od_color_geometry_t *geometry, bool from_owner)
{
    const struct DisplayConfig *d = display_cfg();

    (void)from_owner;
    if (d == NULL || geometry == NULL) {
        return false;
    }
    od_flash_store_wake();
    if (!od_store_begin(slot, d->pixel_width, d->pixel_height, d->color_scheme, 1u,
                        geometry->total_bytes)) {
        od_flash_store_sleep();
        return false;
    }
    s_to_flash = true;
    return true;
}

bool od_xfer_app_panel_info(od_xfer_panel_info_t *out)
{
    const struct DisplayConfig *d = display_cfg();
    bool geometry_ok;

    if (out == NULL || d == NULL) {
        return false;
    }
    memset(out, 0, sizeof *out);
    out->needs_migration = od_display_needs_migration();
    out->compression_ok = (d->transmission_modes & (OD_TRANSMISSION_MODE_STREAMING_DECOMPRESSION |
                                                    OD_TRANSMISSION_MODE_ZIP)) != 0u;
    geometry_ok = od_color_display_geometry(d, d->color_scheme, &out->geometry) == OD_COLOR_OK;
    if (!geometry_ok && !out->needs_migration) {
        return false;
    }
    out->width = d->pixel_width;
    out->height = d->pixel_height;
    out->partial_enabled = false; /* OD_CAP_PARTIAL 0 */
    return true;
}

bool od_xfer_app_begin_full(const od_color_geometry_t *geometry)
{
    od_display_rc_t rc;

    if (display_cfg() == NULL || geometry == NULL || geometry->total_bytes == 0u) {
        return false;
    }
    rc = od_display_begin_full(geometry);
    if (rc == OD_DISPLAY_PANEL_BUSY) {
        od_xfer_app_note_start_error(OD_ERR_PANEL_BUSY);
    }
    return rc == OD_DISPLAY_OK;
}

uint32_t od_xfer_app_write(uint32_t stream_offset, od_span_t data)
{
    if (!od_span_valid(data) || data.n == 0u) {
        return 0u;
    }
    od_om66_feed_watchdog();
    if (s_to_flash) {
        return od_store_write(data.p, (uint32_t)data.n) ? (uint32_t)data.n : 0u;
    }
    return od_display_write(stream_offset, data.p, data.n) ? (uint32_t)data.n : 0u;
}

od_mut_span_t od_xfer_app_inflate_scratch(void)
{
    return od_mut_span_make(s_inflate, sizeof s_inflate);
}

void od_xfer_app_abort(od_xfer_abort_reason_t reason)
{
    (void)reason;
    xfer_app_clear();
}

/* Let the END acknowledgement reach the air before the refresh holds the loop. PIPE queues a data
 * ack in front of it, and the link takes one frame at a time: the next one goes after
 * bus_delay_ms() has run the stack's events. */
od_xfer_barrier_t od_xfer_app_before_refresh(const od_reply_t *owner)
{
    const uint32_t deadline = od_hal_uptime_ms() + REFRESH_BARRIER_MS;

    (void)owner;
    while (od_txq_flush(od_hal_uptime_ms(), deadline) == OD_TXQ_BUSY) {
        bus_delay_ms(5u);
    }
    bus_delay_ms(20u);
    return OD_XFER_BARRIER_PROCEED;
}

void od_xfer_app_barrier_abort(const od_reply_t *owner)
{
    (void)owner;
    xfer_app_clear();
}

bool od_xfer_app_refresh(uint8_t mode, bool *completed)
{
    if (completed != NULL && s_to_flash) {
        uint32_t digest = 0u;

        s_to_flash = false;
        *completed = od_store_finish(&digest);
        od_flash_store_sleep();
        od_xfer_note_refresh_stored(); /* stored, not shown: the displayed etag stands */
        return true;
    }
    if (completed == NULL || !od_display_active()) {
        return false;
    }
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
    *completed = od_display_refresh(mode);
    if (*completed) {
        od_om66_render_mark(false);
        boot_screen_replaced();
    }
    return true;
}

/* ---- stored images: FLASH_DISPLAY and the action runner queue one, the loop draws it ---- */

bool od_display_from_slot_arm(uint8_t index)
{
    const struct DisplayConfig *d = display_cfg();
    const uint32_t generation = od_config_store_generation();
    od_store_slot_t slot;
    bool valid;

    if (s_spi_raw_open || d == NULL || od_xfer_active() || s_to_flash || od_display_active() ||
        od_display_needs_migration()) {
        return false;
    }
    od_flash_store_wake();
    valid = od_store_slot(index, &slot) && slot.state == OD_SLOT_VALID;
    od_flash_store_sleep();
    /* A stored frame only means something on the panel it was rendered for. */
    if (!valid || slot.width != d->pixel_width || slot.height != d->pixel_height ||
        slot.colour_scheme != d->color_scheme) {
        return false;
    }
    if (s_pending_slot >= 0) {
        od_action_slot_done(od_hal_uptime_ms());
    }
    s_pending_slot_digest = slot.digest;
    s_pending_slot_config = generation;
    s_pending_slot = (int16_t)index;
    return true;
}

/* Streams the slot through the same full-frame path an upload takes, one inflate-buffer chunk at
 * a time: the loop owns the panel here, so no transfer competes for the buffer. */
static void display_pending_slot(void)
{
    const struct DisplayConfig *d = display_cfg();
    const uint8_t index = (uint8_t)s_pending_slot;
    od_color_geometry_t geometry;
    od_store_slot_t slot;
    uint32_t off = 0u;
    bool ok;

    s_pending_slot = -1;
    if (s_pending_slot_config != od_config_store_generation() || d == NULL ||
        od_color_display_geometry(d, d->color_scheme, &geometry) != OD_COLOR_OK) {
        return;
    }
    od_flash_store_wake();
    ok = od_store_slot(index, &slot) && slot.state == OD_SLOT_VALID &&
         slot.digest == s_pending_slot_digest && slot.payload_len == geometry.total_bytes &&
         slot.width == d->pixel_width && slot.height == d->pixel_height &&
         slot.colour_scheme == d->color_scheme;
    if (ok) {
        od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
        od_om66_render_mark(true);
        ok = od_display_begin_full(&geometry) == OD_DISPLAY_OK;
    }
    while (ok && off < slot.payload_len) {
        uint32_t n = slot.payload_len - off;

        if (n > sizeof s_inflate) {
            n = sizeof s_inflate;
        }
        od_om66_feed_watchdog();
        ok = od_store_read(index, off, s_inflate, n) && od_display_write(off, s_inflate, n);
        off += n;
    }
    od_flash_store_sleep();
    ok = ok && od_display_refresh(0u);
    od_om66_render_mark(false);
    if (ok) {
        od_slideshow_note_refresh(true, index, slot.digest);
        boot_screen_replaced();
    } else {
        if (od_display_active()) {
            od_display_abort();
        }
        od_log_error("flash: display of slot %u failed", (unsigned)index);
    }
}

/* od_action_app's display half: the queue above is the only way an action reaches the panel. */
bool od_action_app_display_busy(void)
{
    return s_pending_slot >= 0 || s_boot_pending;
}

void od_action_app_invalidate(bool reset_slideshow)
{
    s_pending_slot = -1;
    if (reset_slideshow) {
        od_slideshow_reset();
    }
}

uint32_t od_xfer_app_now_ms(void)
{
    return od_hal_uptime_ms();
}
