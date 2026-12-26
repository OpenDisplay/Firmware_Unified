/* Realtek display glue over the shared config-driven path (shared/core/od_display.h), after
 * targets/telink-tlsr/src/od_tlsr_display.c.
 *
 * What is this target's own: the pin encoding (od_rtk_pins.h), a bit-banged write-only SPI bus
 * (the board routes the panel to plain GPIOs), the panel rail and its settle times, and the
 * transfer glue. Every panel command comes from the config's drive packets; a config without
 * them draws nothing and reports "needs migration".
 *
 * Every wait (BUSY polls, sequence delays, the refresh) sleeps the app task with os_delay(), so
 * the BLE stack's own tasks keep the link up through a 20-30 s BWRY refresh; GAP and ATT
 * messages for the app task queue until the refresh is done.
 *
 * Also the panel half of claim mode: the setup-family screens, the key-state redraw and the
 * 0x27 reset pin. */
#include "od_rtk_flash.h"
#include "od_rtk_pins.h"
#include "od_rtk_target.h"

#include "od_boot_app.h"
#include "od_boot_screen.h"
#include "od_claim_app.h"
#include "od_claim_mode.h"
#include "od_config.h"
#include "od_display.h"
#include "od_display_app.h"
#include "od_drive_app.h"
#include "od_epd_cfg.h"
#include "od_hal_time.h"
#include "od_sec2_app.h"
#include "od_txq.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "opendisplay_protocol.h"

#include "board.h"
#include "os_sched.h"
#include "platform_utils.h"
#include "rtl876x_gpio.h"
#include "rtl876x_pinmux.h"
#include "rtl876x_rcc.h"

#include <string.h>

#define PIN_UNUSED 0xFFu

/* Rail and reset timing of atc1441's ATC_RTL_BLE_OEPL epd.c for this board: the rail, 20 ms;
 * the signal lines at their idle levels, 30 ms; then RST high 22 ms, low (the sequence's hold),
 * high and 15 ms before the first command. */
#define RAIL_SETTLE_MS 20u
#define PIN_SETTLE_MS  30u
#define RST_HIGH_MS    22u
#define RST_SETTLE_MS  15u

/* od_epd asks for a 10 ms reset hold at every pass start. */
OD_STATIC_ASSERT(OD_CLAIM_SETTLE_MS == RAIL_SETTLE_MS + PIN_SETTLE_MS + RST_HIGH_MS + 10u +
                                       RST_SETTLE_MS,
                 "claim settle budget");

#define INFLATE_CHUNK 256u

static uint8_t s_dc = PIN_UNUSED;
static uint8_t s_cs = PIN_UNUSED;
static uint8_t s_rst = PIN_UNUSED;
static uint8_t s_busy = PIN_UNUSED;
static uint8_t s_clk = PIN_UNUSED;
static uint8_t s_mosi = PIN_UNUSED;
/* GPIO register masks of the bus pins, looked up once per panel-up. */
static uint32_t s_clk_m, s_mosi_m, s_cs_m, s_dc_m;

static bool s_gpio_clock;
/* The controller has been sent its deep-sleep command and nothing since: the panel's last
 * command was 07 A5 (UC81xx/JD79xx DSLP) or 10 01/10 03 (SSD16xx deep sleep), with no reset
 * after it. */
static bool s_panel_asleep;
static uint8_t s_last_cmd;
static bool s_cmd_has_data;
static bool s_claim_screen;
static uint64_t s_claim_escape_pins;
static bool s_rail_settling;
static uint32_t s_settle_at;
static bool s_boot_applied;
static bool s_boot_pending;
static bool s_key_redraw;      /* the pending boot screen is the SECURITY_V2 10.7 redraw */
static uint8_t s_inflate[INFLATE_CHUNK];
/* One native row: 224 px at 2 bpp is 56 B; room for a 4 bpp row of 400 px as on telink. The QR
 * module bitmap as on the other targets. */
static uint8_t s_boot_row[200];
static uint8_t s_boot_qr[256];

/* ---- pins ---- */

#define pin_valid od_rtk_pin_valid

static void gpio_clock_on(void)
{
    if (!s_gpio_clock) {
        RCC_PeriphClockCmd(APBPeriph_GPIO, APBPeriph_GPIO_CLOCK, ENABLE);
        s_gpio_clock = true;
    }
}

static void gpio_mode(uint8_t p, GPIOMode_TypeDef mode)
{
    GPIO_InitTypeDef g;

    GPIO_StructInit(&g);
    g.GPIO_Pin = GPIO_GetPin(p);
    g.GPIO_Mode = mode;
    GPIO_Init(&g);
}

static void pin_out(uint8_t p, bool high)
{
    if (!pin_valid(p)) {
        return;
    }
    gpio_clock_on();
    /* The GPIO block is set up to drive the level before the pad is handed to it, so a pad
     * latched in software mode (RST held high at idle) never sees the other level. */
    GPIO_WriteBit(GPIO_GetPin(p), high ? Bit_SET : Bit_RESET);
    gpio_mode(p, GPIO_Mode_OUT);
    GPIO_WriteBit(GPIO_GetPin(p), high ? Bit_SET : Bit_RESET);
    Pinmux_Config(p, DWGPIO);
    Pad_Config(p, PAD_PINMUX_MODE, PAD_IS_PWRON, PAD_PULL_NONE, PAD_OUT_ENABLE,
               high ? PAD_OUT_HIGH : PAD_OUT_LOW);
}

static void pin_in(uint8_t p, PAD_Pull_Mode pull)
{
    if (!pin_valid(p)) {
        return;
    }
    gpio_clock_on();
    Pad_Config(p, PAD_PINMUX_MODE, PAD_IS_PWRON, pull, PAD_OUT_DISABLE, PAD_OUT_LOW);
    Pinmux_Config(p, DWGPIO);
    gpio_mode(p, GPIO_Mode_IN);
}

/* Off the GPIO block, output off, a weak pull-down: nothing back-powers an unpowered controller
 * and no input floats. Software pad mode holds that without the GPIO clock. */
static void pin_park(uint8_t p)
{
    if (!pin_valid(p)) {
        return;
    }
    Pinmux_Config(p, IDLE_MODE);
    Pad_Config(p, PAD_SW_MODE, PAD_IS_PWRON, PAD_PULL_DOWN, PAD_OUT_DISABLE, PAD_OUT_LOW);
}

static inline void pin_set(uint8_t p, bool high)
{
    if (pin_valid(p)) {
        GPIO_WriteBit(GPIO_GetPin(p), high ? Bit_SET : Bit_RESET);
    }
}

/* The ELM35 board's panel BS (bus select) pad is not in the config: it must be low before the
 * rail comes up and for as long as it is up, which no sequence step can promise, since a
 * sequence starts after the controller's reset. config/board.h names it. */
static void board_bs(bool panel_up)
{
#ifdef OD_RTK_BOARD_PANEL_BS_PIN
    if (panel_up) {
        pin_out(OD_RTK_BOARD_PANEL_BS_PIN, false);
    } else {
        pin_park(OD_RTK_BOARD_PANEL_BS_PIN);
    }
#else
    (void)panel_up;
#endif
}

/* ---- config ---- */

static const struct od_config *config(void)
{
    return od_rtk_config_loaded() ? od_rtk_config() : NULL;
}

static const struct DisplayConfig *display_cfg(void)
{
    const struct od_config *c = config();

    return (c == NULL || c->display_count == 0u) ? NULL : &c->displays[0];
}

/* ---- bus: bit-banged SPI mode 0, MSB first, write-only ---- */

static void epd_spi_write(const uint8_t *d, size_t n)
{
    const uint32_t clk = s_clk_m, mosi = s_mosi_m;

    while (n-- > 0u) {
        uint8_t b = *d++;
        unsigned i;

        for (i = 0u; i < 8u; ++i) {
            if (b & 0x80u) {
                GPIO_SetBits(mosi);
            } else {
                GPIO_ResetBits(mosi);
            }
            GPIO_SetBits(clk);
            b = (uint8_t)(b << 1);
            GPIO_ResetBits(clk);
        }
    }
}

static void bus_cmd(uint8_t c)
{
    s_last_cmd = c;
    s_cmd_has_data = false;
    s_panel_asleep = false;
    GPIO_ResetBits(s_dc_m);
    GPIO_ResetBits(s_cs_m);
    epd_spi_write(&c, 1u);
    GPIO_SetBits(s_cs_m);
    GPIO_SetBits(s_dc_m);
}

/* A boot-screen plane is rendered row by row between data writes; the power-cycle count ticks
 * at most every 100 ms so a render that starts before T_ARM still lets the factory-reset pattern
 * count, as on the other targets. */
static void bus_data(const uint8_t *d, size_t n)
{
    static uint32_t last_tick;
    const uint32_t now = od_hal_uptime_ms();

    if ((uint32_t)(now - last_tick) >= 100u) {
        last_tick = now;
        od_claim_mode_tick_count();
    }
    if (!s_cmd_has_data && n != 0u) {
        s_cmd_has_data = true;
        s_panel_asleep = (s_last_cmd == 0x07u && d[0] == 0xA5u) ||
                         (s_last_cmd == 0x10u && (d[0] == 0x01u || d[0] == 0x03u));
    }
    GPIO_ResetBits(s_cs_m);
    epd_spi_write(d, n);
    GPIO_SetBits(s_cs_m);
}

/* Sleeps the app task; the claim-mode power-cycle count ticks in 100 ms slices. */
static void bus_delay_ms(uint32_t ms)
{
    while (ms > 0u) {
        const uint32_t step = ms > 100u ? 100u : ms;

        os_delay(step);
        ms -= step;
        od_claim_mode_tick_count();
    }
}

static void bus_reset(uint32_t hold_ms)
{
    if (!pin_valid(s_rst)) {
        return;
    }
    s_panel_asleep = false;
    pin_set(s_rst, true);
    bus_delay_ms(RST_HIGH_MS);
    pin_set(s_rst, false);
    bus_delay_ms(hold_ms);
    pin_set(s_rst, true);
    bus_delay_ms(RST_SETTLE_MS);
}

static int bus_busy_read(void)
{
    return pin_valid(s_busy) ? (GPIO_ReadInputDataBit(GPIO_GetPin(s_busy)) ? 1 : 0) : -1;
}

static bool bus_faulted(void)
{
    return false;
}

/* While a claim screen holds the panel, remember the escape pins a sequence drove beyond the
 * bus, so a cancelled pass can park them. */
static void track_aux_pin(uint8_t pin)
{
    if (s_claim_screen && pin != s_clk && pin != s_mosi && pin != s_cs && pin != s_dc &&
        pin != s_rst) {
        s_claim_escape_pins |= UINT64_C(1) << pin;
    }
}

static bool bus_pin_write(uint8_t pin, uint8_t level)
{
    if (!pin_valid(pin) || level > 2u) {
        return false;
    }
    track_aux_pin(pin);
    if (level == 2u) {
        pin_in(pin, PAD_PULL_NONE);
    } else {
        pin_out(pin, level != 0u);
    }
    return true;
}

/* read_bytes and cs_select stay NULL: no three-wire read on this board yet, single CS. */
static const od_epd_cfg_bus_t s_bus = {
    .cmd = bus_cmd,
    .data = bus_data,
    .reset = bus_reset,
    .busy_read = bus_busy_read,
    .delay_ms = bus_delay_ms,
    .now_ms = od_hal_uptime_ms,
    .faulted = bus_faulted,
    .pin_write = bus_pin_write,
};

/* ---- rail ---- */

static bool rail_active_low(const struct od_config *c)
{
    return (c->system_config.device_flags & OD_DEVICE_FLAG_PWR_PIN_ACTIVE_LOW) != 0u;
}

/* Off is driven and pulled toward the off level, in software pad mode so it holds without the
 * GPIO block. */
static void rail_set(const struct od_config *c, bool on)
{
    const uint8_t p = c->system_config.pwr_pin;
    const bool level = on != rail_active_low(c);

    if (!pin_valid(p)) {
        return;
    }
    if (on) {
        pin_out(p, level);
    } else {
        Pinmux_Config(p, IDLE_MODE);
        Pad_Config(p, PAD_SW_MODE, PAD_IS_PWRON, level ? PAD_PULL_UP : PAD_PULL_DOWN,
                   PAD_OUT_ENABLE, level ? PAD_OUT_HIGH : PAD_OUT_LOW);
    }
}

/* Software pad mode, output on, no pull: holds through DLPS. The pad register is written before
 * the pinmux is released, so the level never lapses. */
static void pin_latch(uint8_t p, bool high)
{
    if (!pin_valid(p)) {
        return;
    }
    Pad_Config(p, PAD_SW_MODE, PAD_IS_PWRON, PAD_PULL_NONE, PAD_OUT_ENABLE,
               high ? PAD_OUT_HIGH : PAD_OUT_LOW);
    Pinmux_Config(p, IDLE_MODE);
}

/* After a deep-sleep command. On this board the rail does not gate the controller's supply, so
 * it stays powered: RST is held high (low would hold it in hardware reset, about 45 uA more;
 * only an RST pulse wakes it from deep sleep), CS high, the data lines low without pull (30 uA
 * less than pulled down, measured), BUSY pulled down as before. */
static void panel_pins_asleep(const struct DisplayConfig *d)
{
    pin_latch(d->reset_pin, true);
    pin_latch(d->cs_pin, true);
    pin_latch(d->dc_pin, false);
    pin_latch(d->clk_pin, false);
    pin_latch(d->data_pin, false);
    pin_park(d->busy_pin);
#ifdef OD_RTK_BOARD_PANEL_BS_PIN
    pin_latch(OD_RTK_BOARD_PANEL_BS_PIN, false);
#endif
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

/* 0xFF pwr_pin: the rail is permanently powered, so the bus lines stay driven at idle. */
static void panel_power_down(void)
{
    const struct od_config *c = config();
    const struct DisplayConfig *d = display_cfg();

    if (c == NULL || d == NULL) {
        board_bs(false);
        return;
    }
    /* Escapes can leave auxiliary outputs driven when a pass is cancelled. */
    for (uint8_t pin = 0u; s_claim_escape_pins != 0u; ++pin, s_claim_escape_pins >>= 1) {
        if (s_claim_escape_pins & 1u) {
            pin_park(pin);
        }
    }
    if (pin_valid(c->system_config.pwr_pin)) {
        if (s_panel_asleep) {
            panel_pins_asleep(d);
            rail_set(c, false);
        } else {
            panel_pins_park(d);
            rail_set(c, false);
            board_bs(false);
        }
    } else {
        pin_out(d->clk_pin, false);
        pin_out(d->data_pin, false);
    }
}

static void panel_pins_enable(const struct DisplayConfig *d, bool idle_high)
{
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
    pin_in(s_busy, idle_high ? PAD_PULL_UP : PAD_PULL_DOWN);
    s_clk_m = GPIO_GetPin(s_clk);
    s_mosi_m = GPIO_GetPin(s_mosi);
    s_cs_m = GPIO_GetPin(s_cs);
    s_dc_m = GPIO_GetPin(s_dc);
}

static bool panel_power_up(const struct DisplayConfig *d)
{
    const struct od_config *c = config();
    const bool idle_high = od_epd_cfg_busy_idle_level() != 0u;

    if (c == NULL || d == NULL || !panel_pins_ok(d)) {
        return false;
    }
    board_bs(true);
    /* The claim screen does not sleep the app task: od_claim_app_power_poll() reports the
     * settle times as they pass. */
    if (s_claim_screen) {
        s_rail_settling = pin_valid(c->system_config.pwr_pin);
        if (s_rail_settling) {
            s_cs = s_rst = s_busy = PIN_UNUSED;
            rail_set(c, true);
        } else {
            panel_pins_enable(d, idle_high);
        }
        s_settle_at = od_hal_uptime_ms();
        return true;
    }
    if (pin_valid(c->system_config.pwr_pin)) {
        rail_set(c, true);
        bus_delay_ms(RAIL_SETTLE_MS);
    }
    panel_pins_enable(d, idle_high);
    bus_delay_ms(PIN_SETTLE_MS);
    return true;
}

void od_rtk_display_init(void)
{
    panel_power_down();
}

/* ---- od_display_app / od_drive_app ---- */

void od_display_app_phase(od_display_phase_t phase)
{
    (void)phase;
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
    od_display_abort();
}

bool od_drive_app_panel_up(const struct DisplayConfig *d)
{
    if (!panel_power_up(d)) {
        panel_power_down();
        return false;
    }
    return true;
}

void od_drive_app_panel_down(void)
{
    panel_power_down();
}

bool od_drive_app_adopt(const od_color_geometry_t *frame, uint8_t passes, bool compressed,
                        od_span_t tail)
{
    return od_display_adopt_drive(frame, passes, compressed, tail);
}

bool od_drive_app_panel_busy(void)
{
    return s_claim_screen;
}

/* No glass temperature yet: the controller's TSC read needs the three-wire read path. */
int8_t od_drive_app_temp_c(void)
{
    return OD_DRIVE_TEMP_UNKNOWN;
}

#if OD_EPD_WITH_ASYNC
/* No controller traffic until the rail and then the pins have settled. Cancellation during rail
 * startup must not touch pins left over from a previous configuration. */
int od_claim_app_power_poll(void)
{
    const uint32_t elapsed = od_hal_uptime_ms() - s_settle_at;

    if (!s_claim_screen) {
        return OD_EPD_RC_STATE;
    }
    if (s_rail_settling) {
        if (elapsed < RAIL_SETTLE_MS) {
            return OD_EPD_RC_WAIT;
        }
        panel_pins_enable(display_cfg(), od_epd_cfg_busy_idle_level() != 0u);
        s_rail_settling = false;
        s_settle_at = od_hal_uptime_ms();
        return OD_EPD_RC_WAIT;
    }
    return elapsed < PIN_SETTLE_MS ? OD_EPD_RC_WAIT : OD_EPD_RC_OK;
}

const struct od_config *od_claim_app_screen(struct od_boot_bufs *bufs, bool *busy, bool *native)
{
    const struct od_config *c = config();

    /* Admission requires a writable store. Cleanup must still restore the glass. */
    *busy = s_claim_screen || od_display_active() ||
            (!od_rtk_ble_claim_reserved() &&
             (s_boot_pending || !od_rtk_flash_idle() || !od_rtk_flash_supply_ok()));
    *native = false;
    bufs->row = NULL;
    if (c == NULL || c->display_count == 0u) {
        return c;
    }
    /* Keep configured-but-unusable distinct from a missing config. Only fixed-delay panels may
     * omit BUSY, checked by od_claim_epd_check. */
    const struct DisplayConfig *d = &c->displays[0];
    const uint8_t pins[] = { d->data_pin, d->clk_pin, d->cs_pin, d->dc_pin,
                             d->reset_pin, d->busy_pin, c->system_config.pwr_pin };
    uint64_t used = 0u;
    for (unsigned i = 0u; i < sizeof pins; ++i) {
        const uint8_t p = pins[i];
        if (i >= 5u && p == PIN_UNUSED) {
            continue;
        }
        if (!pin_valid(p) || (used & (UINT64_C(1) << p)) != 0u) {
            return c;
        }
        used |= UINT64_C(1) << p;
    }
    bufs->row = s_boot_row;
    bufs->row_len = sizeof s_boot_row;
    return c;
}

void od_claim_app_screen_lock(bool acquire)
{
    s_claim_escape_pins = 0u;
    s_claim_screen = acquire;
}

bool od_epd_async_release_cs(void)
{
    if (pin_valid(s_cs)) {
        GPIO_SetBits(s_cs_m);
    }
    return true;
}
#endif

/* ---- od_boot_app, identity half (od_display.c is the panel half) ---- */

uint32_t od_boot_app_device_id24(void)
{
    uint8_t mac[6] = { 0 };

    (void)od_rtk_mac(mac);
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
    return (float)od_rtk_battery_mv() / 1000.0f;
}

float od_boot_app_chip_temp_c(void)
{
    return od_rtk_chip_temperature_c();
}

/* With no boot screen drawn the controller would stay in power-on standby: send it the sleep
 * sequence alone so it idles in deep sleep. Needs the config's drive data. */
static void panel_sleep_only(void)
{
    const struct DisplayConfig *d = display_cfg();

    if (d == NULL || s_panel_asleep || od_display_needs_migration() || !od_epd_cfg_load(d, &s_bus)) {
        return;
    }
    if (panel_power_up(d)) {
        od_epd_cfg_sleep();
    }
    panel_power_down();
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
    if ((d->transmission_modes & OD_TRANSMISSION_MODE_CLEAR_ON_BOOT) != 0u) {
        s_boot_applied = true;
        panel_sleep_only();
        return true;
    }
    /* Not latched: the first config write that brings drive packets shows the boot screen. */
    if (od_display_needs_migration()) {
        return true;
    }
    rc = od_display_boot(config(), &bufs);
    s_key_redraw = false;
    s_boot_applied = rc == OD_DISPLAY_OK;
    return s_boot_applied;
}

void od_rtk_display_request_boot(void)
{
    if (!s_boot_pending && !s_boot_applied) {
        s_boot_pending = true;
    }
}

/* A config change draws the boot screen again with the new config. */
void od_rtk_display_config_changed(void)
{
    s_boot_applied = false;
    s_boot_pending = true;
}

/* SECURITY_V2 7.8 / FACTORY_RESET.md 4 (od_claim_app.h): a setup-family screen through the
 * mode-0 pass, from od_claim_mode_tick() in the app task. Blocks the app task for the refresh.
 * A drawn screen latches the boot screen, so a config write in claim mode does not paint the
 * normal screen over it. */
bool od_claim_app_draw(enum od_setup_screen kind, uint32_t code)
{
    const struct od_boot_bufs bufs = { s_boot_row, sizeof s_boot_row, s_boot_qr, sizeof s_boot_qr };

    if (od_rtk_ble_claim_reserved() || kind == OD_SETUP_SCREEN_NORMAL || display_cfg() == NULL ||
        od_display_needs_migration()) {
        return false;
    }
    if (od_display_setup_screen(config(), kind, code, &bufs) != OD_DISPLAY_OK) {
        return false;
    }
    s_boot_applied = true;
    s_boot_pending = false;
    return true;
}

/* SECURITY_V2 10.7 (od_sec2_app.h): the key lines went stale, so the NORMAL boot screen is drawn
 * again from od_rtk_display_service() once the link is idle. */
void od_sec2_app_key_screen_changed(void)
{
    if (od_claim_mode_active()) {
        return;
    }
    s_boot_applied = false;
    s_boot_pending = true;
    s_key_redraw = true;
}

/* The 0x27 reset pin, in the config pin encoding. */
bool od_claim_app_pin_input(uint8_t pin, bool pull_up, bool pull_down)
{
    if (!pin_valid(pin)) {
        return false;
    }
    pin_in(pin, pull_up ? PAD_PULL_UP : pull_down ? PAD_PULL_DOWN : PAD_PULL_NONE);
    return true;
}

int od_claim_app_pin_read(uint8_t pin)
{
    if (!pin_valid(pin)) {
        return -1;
    }
    return GPIO_ReadInputDataBit(GPIO_GetPin(pin)) ? 1 : 0;
}

bool od_rtk_display_idle(void)
{
    return !od_rtk_ble_claim_reserved() && !s_claim_screen && !s_boot_pending &&
           !od_display_active();
}

/* From the app task, with nothing queued and no transfer holding the panel. The boot screen
 * waits for the stack's address, which it prints. */
void od_rtk_display_service(void)
{
    uint8_t mac[6];

    if (!s_boot_pending || od_rtk_ble_claim_reserved() || od_txq_depth() != 0u ||
        od_xfer_active() || od_display_active() || !od_rtk_mac(mac)) {
        return;
    }
    (void)boot_apply();
}

/* ---- od_xfer_app ---- */

void od_xfer_app_prepare_start(void)
{
    if (od_display_active()) {
        od_display_abort();
    }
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
    out->compression_ok = (d->transmission_modes &
                           (OD_TRANSMISSION_MODE_STREAMING_DECOMPRESSION |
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
    return od_display_write(stream_offset, data.p, data.n) ? (uint32_t)data.n : 0u;
}

od_mut_span_t od_xfer_app_inflate_scratch(void)
{
    return od_mut_span_make(s_inflate, sizeof s_inflate);
}

void od_xfer_app_abort(od_xfer_abort_reason_t reason)
{
    (void)reason;
    od_display_abort();
}

/* The END acknowledgement is handed to the stack here; the stack's tasks send it while the
 * refresh sleeps the app task. */
od_xfer_barrier_t od_xfer_app_before_refresh(const od_reply_t *owner)
{
    (void)owner;
    (void)od_txq_process();
    bus_delay_ms(20u);
    return OD_XFER_BARRIER_PROCEED;
}

void od_xfer_app_barrier_abort(const od_reply_t *owner)
{
    (void)owner;
    od_display_abort();
}

bool od_xfer_app_refresh(uint8_t mode, bool *completed)
{
    if (completed == NULL || !od_display_active()) {
        return false;
    }
    *completed = od_display_refresh(mode);
    return true;
}

uint32_t od_xfer_app_now_ms(void)
{
    return od_hal_uptime_ms();
}
