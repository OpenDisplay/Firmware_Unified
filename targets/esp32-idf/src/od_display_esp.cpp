/* ESP32 glue for the shared config-driven display path (shared/core/od_display.h).
 *
 * Every SPI panel command comes from the config's drive packets; a config without them draws
 * nothing and says "needs migration". What stays here is this target's own: the panel rail and
 * its keep-alive window (pwrmgm, AXP2101), the SPI2 bus (od_epd_esp), the watchdog breadcrumbs,
 * CMD_SPI_RAW, and the boot policy (safe mode, CLEAR_ON_BOOT, the presence probe, the deferred
 * boot screen after a config write). Panels driven by a built-in controller driver (IT8951,
 * FastEPD parallel) never reach od_display; displayUsesNativeDriver() routes them in
 * display_service.cpp.
 */
#include "od_display_esp.h"
#include "od_action_app.h"
#include "od_claim_mode.h"
#include "od_sec2_app.h"

#include <string.h>

#include "boot_screen.h"
#include "display_native.h"
#include "display_service.h"
#include "od_boot_screen.h"
#include "od_controller_esp.h"
#include "od_display.h"
#include "od_display_app.h"
#include "od_drive_app.h"
#include "od_epd_cfg.h"
#include "od_epd_esp.h"
#include "od_hal_gpio.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_ident_app.h"
#include "od_log.h"
#include "od_sd_esp.h"
#include "od_sensor_sht40.h"
#include "od_slideshow.h"
#include "od_spi_raw_app.h"
#include "od_txq.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "opendisplay_protocol.h"
#include "structs.h"
#include "touch_input.h"
#include "display_native.h"

extern struct od_config globalConfig;
extern volatile uint8_t pwrmgmState;
extern uint32_t pwrmgmOffDeadlineMs;
void pwrmgm(bool onoff);

/* After a hardware reset every controller reports BUSY idle within milliseconds. */
static const uint32_t kBootProbeTimeoutMs = 2000u;

static bool s_spi_raw_open;
static bool s_boot_applied;
static bool s_boot_pending;
static bool s_key_redraw;   /* the pending boot screen is the SECURITY_V2 10.7 redraw */

static const struct DisplayConfig *display_cfg(void)
{
    return globalConfig.display_count > 0u ? &globalConfig.displays[0] : nullptr;
}

/* --- panel rail and keep-alive -------------------------------------------------------------- */

static bool axp2101_configured(void)
{
    for (uint8_t i = 0; i < globalConfig.sensor_count; i++) {
        if (globalConfig.sensors[i].sensor_type == OD_SENSOR_TYPE_AXP2101) {
            return true;
        }
    }
    return false;
}

/* screen_timeout_seconds, clamped to EPD_KEEPALIVE_MAX_S unless USB powered, where warm idle
 * costs no battery and a display pushed every minute stays warm. 0 powers the panel straight
 * down. Forced to 0 on AXP2101 boards (PMIC warm idle draw unmeasured). */
static uint32_t keep_alive_window_ms(void)
{
    uint8_t s = globalConfig.power_option.screen_timeout_seconds;

    if (axp2101_configured()) {
        return 0u;
    }
    if (s > EPD_KEEPALIVE_MAX_S && globalConfig.power_option.power_mode != OD_POWER_MODE_USB) {
        s = EPD_KEEPALIVE_MAX_S;
    }
    return (uint32_t)s * 1000u;
}

/* Rail up, or a warm rail taken back to ACTIVE. pwrmgm(true) asserts the rail, waits for it to
 * settle (od_config_rail_settle_ms()), runs the AXP2101 bring-up and drives the panel lines to
 * their idle levels. */
static void rail_on(void)
{
    if (pwrmgmState == PWR_OFF) {
        const uint32_t t0 = od_hal_uptime_ms();

        od_watchdog_app_phase(OD_WDT_PHASE_PWRMGM_RAIL);
        pwrmgm(true);
        od_log_debug("[EPD] rail up %u ms", (unsigned)(od_hal_uptime_ms() - t0));
    } else {
        pwrmgmState = PWR_ACTIVE;
        pwrmgmOffDeadlineMs = 0u;
    }
}

static void rail_off(void)
{
    od_sd_esp_finish_panel();
    if (pwrmgmState == PWR_OFF) {
        return;
    }
    od_watchdog_app_phase(OD_WDT_PHASE_FORCE_OFF);
    pwrmgm(false);
    od_watchdog_app_phase(OD_WDT_PHASE_IDLE_OFF);
}

/* The keep-alive decision once the controller is asleep: warm for the configured window, or off
 * now. Never calls back into od_display, which is mid end_session when it gets here. */
static void rail_release(uint32_t min_ms)
{
    uint32_t window = keep_alive_window_ms();

    if (window < min_ms) {
        window = min_ms;
    }

    if (pwrmgmState == PWR_OFF || window == 0u) {
        rail_off();
        return;
    }
    pwrmgmState = PWR_WARM;
    pwrmgmOffDeadlineMs = od_hal_uptime_ms() + window;
    od_watchdog_app_phase(OD_WDT_PHASE_IDLE_WARM);
    od_log_info("[EPD session] release: rail warm, off in %u ms", (unsigned)window);
}

bool displayRailAcquire(void)
{
    /* Never bring the rail up in watchdog safe mode: the one refusal point for the boot screen
     * and every pushed image alike. */
    if (od_watchdog_app_safe_mode()) {
        od_log_warn("panel: power-up refused - watchdog safe mode");
        return false;
    }
    OD_SLIDE(stage(SLIDE_CARDWAIT));
    if (!od_sd_esp_prepare_panel()) {
        od_log_warn("panel: SD bus handoff failed");
        return false;
    }
    od_watchdog_app_phase(pwrmgmState == PWR_OFF ? OD_WDT_PHASE_ACQUIRE_COLD
                                                 : OD_WDT_PHASE_ACQUIRE_WARM);
    OD_SLIDE(stage(SLIDE_POWER));
    rail_on();
    OD_SLIDE(stage(SLIDE_INIT));
    return true;
}

void displayRailRelease(bool success)
{
    if (!success || keep_alive_window_ms() == 0u) {
        epdSessionForceOff();
        return;
    }
    rail_release(0u);
}

void displayRailReleaseHold(void)
{
    rail_release(EPD_KEEPALIVE_MAX_S * 1000u);
}

void epdSessionForceOff(void)
{
    if (s_spi_raw_open) {
        opendisplay_display_spi_raw_close();
    }
    if (od_display_active()) {
        od_display_abort();
    }
    if (displayUsesNativeDriver() && pwrmgmState != PWR_OFF) {
        if (!od_sd_esp_cut_unprimed_native_panel()) {
            native_direct_sleep();
        }
        /* The rail is about to drop: the next push must fully re-init the controller. */
        native_mark_hw_deinitialized();
    }
    od_epd_esp_close();
    if (pwrmgmState != PWR_OFF) {
        od_log_info("[EPD session] force off");
    }
    rail_off();
}

void epdSessionTick(void)
{
    if (pwrmgmState == PWR_WARM && (int32_t)(od_hal_uptime_ms() - pwrmgmOffDeadlineMs) >= 0) {
        od_log_info("[EPD session] keep-alive expired - powering panel off");
        epdSessionForceOff();
    }
}

bool epdSessionIsWarm(void)
{
    return pwrmgmState == PWR_WARM;
}

/* --- od_display_app / od_drive_app / od_ident_app seams ------------------------------------- */

extern "C" void od_display_app_phase(od_display_phase_t phase)
{
    switch (phase) {
    case OD_DISPLAY_PHASE_INIT:
        od_watchdog_app_phase(OD_WDT_PHASE_INIT_SEQ);
        break;
    case OD_DISPLAY_PHASE_STREAM:
        od_watchdog_app_phase(OD_WDT_PHASE_STREAM);
        break;
    case OD_DISPLAY_PHASE_REFRESH:
        od_watchdog_app_phase(OD_WDT_PHASE_REFRESH_WAIT);
        break;
    case OD_DISPLAY_PHASE_IDLE:
    default:
        break;
    }
    /* Pass boundaries of a multi-pass drive transfer land here between refreshes, inside one
     * transfer write; feed so a 16-colour frame does not outlast the task watchdog. */
    od_watchdog_app_service();
}

extern "C" const struct DisplayConfig *od_drive_app_display(void)
{
    return display_cfg();
}

extern "C" const od_epd_cfg_bus_t *od_drive_app_bus(void)
{
    return od_epd_esp_bus();
}

extern "C" bool od_drive_app_panel_up(const struct DisplayConfig *d)
{
    if (d == nullptr || displayUsesNativeDriver()) {
        return false;
    }
#if OD_CAP_PANEL_CANDIDATES
    /* A probe must not reclock a bus the raw SPI host owns. */
    if (od_epd_cfg_probing() && s_spi_raw_open) {
        return false;
    }
#endif
    if (!displayRailAcquire()) {
        return false;
    }
    od_watchdog_app_phase(OD_WDT_PHASE_PWRMGM_BUS);
    if (!od_epd_esp_open(d)) {
        rail_off();
        return false;
    }
    od_watchdog_app_phase(OD_WDT_PHASE_INIT_SEQ);
    return true;
}

/* Keep the rail warm only if the bus stayed healthy through shutdown. */
extern "C" void od_drive_app_panel_down(void)
{
    od_epd_esp_close();
    if (od_epd_esp_faulted()) {
        rail_off();
    } else {
        rail_release(0u);
    }
}

extern "C" void od_drive_app_abort(void)
{
    if (s_spi_raw_open) {
        opendisplay_display_spi_raw_close();
    }
    displayXferClear(false);
}

extern "C" bool od_drive_app_adopt(const od_color_geometry_t *frame, uint8_t passes,
                                   bool compressed, od_span_t tail)
{
    return od_display_adopt_drive(frame, passes, compressed, tail);
}

/* The boot screen renders before BLE starts here: nothing else drives the panel. */
extern "C" bool od_drive_app_panel_busy(void) { return false; }

/* The SHT40 when one is configured; otherwise no reading, which skips temp_policy. On an IT8951,
 * the temperature its refresh uses (0xB3's sensor flag and default). The die sensor is not used:
 * on this target it reads well above the glass. */
extern "C" int8_t od_drive_app_temp_c(void)
{
    int t = 0;
    const bool valid = native_drive_supported() ? native_drive_temp_c(&t)
                                                : od_sensor_sht40_read_temp_c(&globalConfig, &t);

    if (!valid || t < -128 || t > 126) {
        return OD_DRIVE_TEMP_UNKNOWN;
    }
    return (int8_t)t;
}

extern "C" const struct od_config *od_ident_app_config(void)
{
    return &globalConfig;
}

extern "C" bool od_ident_app_native_panel(const struct DisplayConfig *d)
{
    return displayConfigUsesNativeDriver(d);
}

/* --- boot screen ---------------------------------------------------------------------------- */

/* BUSY must reach its idle level within kBootProbeTimeoutMs of a reset, or the panel is absent or
 * silent and every later BUSY wait would run into its timeout. Not probed: split panels (two
 * controllers on one BUSY), no BUSY or RST pin, or a BUSY the 0xB1 says cannot be believed. */
static bool boot_panel_responds(const struct DisplayConfig *d)
{
    const od_epd_cfg_bus_t *bus = od_epd_esp_bus();
    uint32_t start;
    int idle;

    if (d->busy_pin == OD_PIN_UNUSED || d->reset_pin == OD_PIN_UNUSED ||
        (d->cs_pin_2 != OD_PIN_UNUSED && d->cs_pin_2 != d->cs_pin) ||
        !od_epd_cfg_load_for_drive(d, bus) || !od_epd_cfg_busy_usable()) {
        return true;
    }
    if (!od_drive_app_panel_up(d)) {
        return true;   /* refused for another reason; od_display_boot reports it */
    }
    bus->reset(20u);
    idle = (int)od_epd_cfg_busy_idle_level();
    start = od_hal_uptime_ms();
    do {
        od_hal_delay_ms(10);
        if (bus->busy_read() == idle) {
            od_epd_esp_close();
            return true;
        }
    } while (od_hal_uptime_ms() - start < kBootProbeTimeoutMs);
#if OD_CAP_PANEL_CANDIDATES
    od_epd_cfg_forget_probe();
#endif
    /* Raw rail cut: a sleep sequence would wait on the BUSY that just failed. */
    od_epd_esp_close();
    rail_off();
    return false;
}

bool displayBootConfigDriven(void)
{
    const struct DisplayConfig *d = display_cfg();
    od_display_rc_t rc;

    s_boot_pending = false;
    if (s_boot_applied) {
        return true;
    }
    if (od_watchdog_app_safe_mode()) {
        od_log_warn("boot display skipped: watchdog safe mode");
        s_boot_applied = true;
        return true;
    }
    if (d == nullptr) {
        od_log_warn("No display found");
        return false;
    }
    if (!s_key_redraw && (d->transmission_modes & OD_TRANSMISSION_MODE_CLEAR_ON_BOOT) != 0u) {
        od_log_info("boot display intentionally skipped by CLEAR_ON_BOOT");
        s_boot_applied = true;
        return true;
    }
    /* Not latched: the first config write that brings drive packets shows the boot screen. */
    if (od_display_needs_migration()) {
        od_log_warn("boot display skipped: config has no drive packets (needs migration)");
        return true;
    }
    if (!boot_panel_responds(d)) {
        od_log_warn("Panel not responding (BUSY stays busy after reset) - skipping boot screen");
        s_boot_applied = true;
        return false;
    }
    touchSuspendForEpdRefresh();
    od_xfer_app_set_displayed_etag(0u);   /* the boot screen is no host frame */
    rc = od_display_boot(&globalConfig, bootScreenBufs());
    s_key_redraw = false;
    epdSessionForceOff();   /* boot ends with the rail off, never warm */
    touchResumeAfterEpdRefresh();
    if (rc == OD_DISPLAY_OK) {
        s_boot_applied = true;
        od_log_info("boot display refresh complete");
        return true;
    }
    od_log_error("boot display: rc=%d", (int)rc);
    /* A config that cannot render one would fail identically next time. */
    if (rc != OD_DISPLAY_PANEL) {
        s_boot_applied = true;
    }
    return false;
}

void displaySkipBootOnWake(void)
{
    /* A config that cannot draw yet still gets its first boot screen. */
    s_boot_applied = display_cfg() != nullptr && !od_display_needs_migration();
    /* A parallel panel has no memory: the picture a partial update starts from was in RAM. */
    if (od_controller_esp()->cls == OD_CTRL_CLASS_PARALLEL) {
        od_xfer_app_set_displayed_etag(0u);
    }
}

void displayRequestBootAfterConfigWrite(void)
{
    if (!s_boot_applied && !displayPictureShown() && !displayUsesNativeDriver()) {
        s_boot_pending = true;
    }
}

/* SECURITY_V2 10.7 (od_sec2_app.h): the key lines went stale, so the NORMAL boot screen is drawn
 * again over whatever the panel shows, from displayServiceDeferredBoot() once the link is idle. */
extern "C" void od_sec2_app_key_screen_changed(void)
{
    if (!od_claim_mode_active()) {
        s_boot_applied = false;
        s_boot_pending = true;
        s_key_redraw = true;
    }
}

extern "C" bool od_action_app_display_busy(void)
{
    return s_boot_pending || epdRefreshInProgress || displaySlotPending();
}

void displayServiceDeferredBoot(void)
{
    if (!s_boot_pending || od_txq_depth() != 0u || od_xfer_active() || od_display_active() ||
        s_spi_raw_open || epdRefreshInProgress) {
        return;
    }
    if (displayUsesNativeDriver()) {
        if (displayConfigBusy()) {
            return;
        }
        s_boot_pending = false;
        s_key_redraw = false;
        od_xfer_app_set_displayed_etag(0u);   /* the boot screen is no host frame */
        initDisplay(true);
        return;
    }
    if (!displayBootConfigDriven()) {
        od_log_error("boot display after config write failed");
    }
}

/* --- CMD_SPI_RAW ----------------------------------------------------------------------------
 *
 * The session owns the panel: OPEN aborts any transfer, and the link-loss path closes it, so
 * bytes never go to an unpowered panel. Needs drive packets in the config: without them there is
 * no BUSY sense and no init sequence. */

extern "C" bool opendisplay_display_spi_raw_is_open(void)
{
    return s_spi_raw_open;
}

extern "C" int opendisplay_display_spi_raw_open(bool run_panel_init)
{
    const struct DisplayConfig *d = display_cfg();

    od_drive_app_abort();
    od_xfer_app_set_displayed_etag(0u);   /* raw SPI may draw anything */
#if OD_CAP_SLIDESHOW
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
#endif
    if (d == nullptr || displayUsesNativeDriver() || !od_epd_cfg_load_for_drive(d, od_epd_esp_bus())) {
        return -OD_ERR_SPI_RAW_NO_CONFIG;
    }
    if (!od_drive_app_panel_up(d)) {
        return -OD_ERR_SPI_RAW_PANEL;
    }
    /* run_panel_init stops at the image marker, so the caller owns everything after the
     * registers. A raw open without init clocks out only a panel probe, when one is needed. */
    if (run_panel_init && (!od_epd_cfg_select(0u, nullptr) || !od_epd_cfg_begin_pass(0u))) {
        od_log_warn("spi_raw: panel init failed rc=%d", od_epd_cfg_last_rc());
        od_epd_esp_close();
        rail_off();
        return -OD_ERR_SPI_RAW_PANEL;
    }
    if (run_panel_init) {
        od_epd_cfg_raw_detach();
    }
    s_spi_raw_open = true;
    return 0;
}

extern "C" int opendisplay_display_spi_raw_cmd(const uint8_t *data, uint16_t len)
{
    if (!s_spi_raw_open) {
        return -OD_ERR_SPI_RAW_NOT_OPEN;
    }
    if (data == nullptr || len == 0u) {
        return -OD_ERR_SPI_RAW_BAD_ARGS;
    }
    od_epd_esp_raw_request(true);
    od_epd_cfg_raw_cmd(data, len);
    od_epd_esp_raw_request(false);
    return 0;
}

extern "C" int opendisplay_display_spi_raw_data(const uint8_t *data, uint16_t len)
{
    if (!s_spi_raw_open) {
        return -OD_ERR_SPI_RAW_NOT_OPEN;
    }
    if (data == nullptr || len == 0u) {
        return -OD_ERR_SPI_RAW_BAD_ARGS;
    }
    od_epd_esp_raw_request(true);
    od_epd_cfg_raw_data(data, len);
    od_epd_esp_raw_request(false);
    return 0;
}

extern "C" int opendisplay_display_spi_raw_busy(uint32_t timeout_ms, uint16_t *elapsed_ms_out,
                                                bool *still_busy_out)
{
    if (!s_spi_raw_open) {
        return -OD_ERR_SPI_RAW_NOT_OPEN;
    }
#if OD_CAP_PANEL_CANDIDATES
    if (!od_epd_cfg_drive_view()) {
        (void)od_epd_cfg_load_for_drive(display_cfg(), od_epd_esp_bus());
    }
#endif
    if (timeout_ms > 90000u) {
        timeout_ms = 90000u;
    }
    od_watchdog_app_phase(OD_WDT_PHASE_REFRESH_WAIT);
    od_epd_cfg_raw_busy(timeout_ms, elapsed_ms_out, still_busy_out);
    return 0;
}

extern "C" int opendisplay_display_spi_raw_reset(uint8_t hold_ms)
{
    if (!s_spi_raw_open) {
        return -OD_ERR_SPI_RAW_NOT_OPEN;
    }
    /* Clamped per the protocol: 0 is not a pulse, and a long hold from one byte is a mistake. */
    od_epd_cfg_raw_reset(hold_ms < 1u ? 1u : (hold_ms > 50u ? 50u : hold_ms));
    return 0;
}

/* Idempotent, so a host recovering from a dropped link can always get to a known state. */
extern "C" void opendisplay_display_spi_raw_close(void)
{
    if (!s_spi_raw_open) {
        return;
    }
#if OD_CAP_PANEL_CANDIDATES
    if (!od_epd_cfg_drive_view()) {
        (void)od_epd_cfg_load_for_drive(display_cfg(), od_epd_esp_bus());
    }
#endif
    s_spi_raw_open = false;
    od_epd_cfg_sleep();
    od_epd_esp_close();
    rail_off();
}
