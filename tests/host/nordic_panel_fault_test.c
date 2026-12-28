#include "drive_fixture.h"
#include "od_check.h"

#include "od_board.h"
#include "od_boot_screen.h"
#include "od_claim_app.h"
#include "od_claim_mode.h"
#include "od_cmd_flash.h"
#include "od_display.h"
#include "od_drive_app.h"
#include "od_epd.h"
#include "od_epd_spi.h"
#include "od_epd_spi_bitbang.h"
#include "od_epd_spi_nrfx_test.h"
#include "od_gpio.h"
#include "od_hal_time.h"
#include "od_spi_raw_app.h"
#include "od_store.h"
#include "od_txq.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "od_zephyr_compat.h"
#include "opendisplay_ble.h"
#include "opendisplay_config_parser.h"
#include "opendisplay_display.h"
#include "opendisplay_touch.h"

#include <errno.h>
#include <zephyr/kernel.h>

enum { SLOT = 1, POWER_PIN = 7, CS_PIN = 4 };
enum fault_point { NO_FAULT, IMAGE_TIMEOUT, BEFORE_REFRESH, GPIO_WRITE, BUS_ACQUIRE, SLEEP_BUSY };

static struct od_config s_config;
static const uint8_t s_frame[] = { 0xA5, 0x27 };
static uint32_t s_now_ms;
static bool s_flash_awake;
static bool s_powered;
static bool s_cs_asserted;
static unsigned s_cs_frames;
static unsigned s_gpio_writes;
static unsigned s_touch_resumes;
static uint8_t s_phase;
static enum fault_point s_inject;
static bool s_panel_busy;
static bool s_adv_settling;
static uint8_t s_drive_write_error;
static unsigned s_refresh_faults;
static uint8_t s_start_error;
static enum { COUNTING, CLEARED_BEFORE_POWER, CLEARED_AFTER_POWER } s_restart_count;
static bool s_count_stuck;
static unsigned s_link_stamps;

#ifdef CONFIG_OD_CARRIER_NOR
/* A failed display must ask the loop to end the carrier flash session; a clean one powers the
 * panel down without touching it (od_carrier_nor.c; nordic_rail covers what the loop does). */
static unsigned s_carrier_aborts;
void od_carrier_nor_request_abort(void) { ++s_carrier_aborts; }
#define CARRIER_ABORT_RESET() (s_carrier_aborts = 0u)
#define CHECK_CARRIER_ABORT() CHECK(s_carrier_aborts != 0u)
#define CHECK_CARRIER_ABORT_IF(x) CHECK((s_carrier_aborts != 0u) == (x))
#else
#define CHECK_CARRIER_ABORT_IF(x) ((void)(x))
#define CARRIER_ABORT_RESET() ((void)0)
#define CHECK_CARRIER_ABORT() ((void)0)
#endif

const struct od_config *opendisplay_get_global_config(void) { return &s_config; }
bool od_boot_render_gate_busy(void) { return false; }
bool od_xfer_active(void) { return false; }
bool od_xfer_owns_hardware(void) { return false; }
bool od_claim_mode_active(void) { return false; }
uint16_t od_txq_depth(void) { return 0u; }
void od_xfer_app_note_start_error(uint8_t err) { s_start_error = err; }
void od_xfer_note_refresh_stored(void) { CHECK(false); }
void od_xfer_note_drive_write_error(uint8_t err) { s_drive_write_error = err; }
void od_xfer_note_refresh_fault(void) { ++s_refresh_faults; }
bool od_flash_store_finish(void) { CHECK(false); return false; }
void od_flash_store_abort(void) { CHECK(false); }
void od_flash_store_wake(void) { CHECK(!s_flash_awake); s_flash_awake = true; }
void od_flash_store_sleep(void) { CHECK(s_flash_awake); s_flash_awake = false; }
bool od_store_storing(void) { return false; }
bool od_store_write(const uint8_t *data, uint32_t len)
{
    (void)data;
    (void)len;
    CHECK(false);
    return false;
}

bool od_store_slot(uint8_t index, od_store_slot_t *out)
{
    CHECK(s_flash_awake && index == SLOT);
    *out = (od_store_slot_t){
        .state = OD_SLOT_VALID, .width = 8u, .height = 2u,
        .colour_scheme = OD_COLOR_SCHEME_MONO, .payload_len = sizeof s_frame,
    };
    return true;
}

bool od_store_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len)
{
    CHECK(s_flash_awake && index == SLOT && offset == 0u && len == sizeof s_frame);
    if (len != sizeof s_frame) {
        return false;
    }
    memcpy(dst, s_frame, sizeof s_frame);
    if (s_inject == IMAGE_TIMEOUT) {
        od_test_nrfx.auto_done = false;
    }
    return true;
}

void od_claim_mode_tick_wait(void)
{
    if (s_inject == BEFORE_REFRESH) {
        const uint8_t byte = 0xF0;

        /* Latch a transport failure after the last payload byte was accepted. */
        CHECK(od_display_active() && od_test_nrfx.transmitted_len == 1u + sizeof s_frame);
        od_test_nrfx.xfer_result = -EIO;
        CHECK(!od_epd_spi_write(&byte, 1u));
        CHECK(od_epd_spi_faulted());
    }
}

bool od_claim_mode_before_picture(void)
{
    if (s_restart_count == COUNTING) {
        s_restart_count = s_powered ? CLEARED_AFTER_POWER : CLEARED_BEFORE_POWER;
    }
    return !s_count_stuck;
}

void od_gpio_write(uint8_t pin, bool high)
{
    if (pin == CS_PIN) {
        s_cs_asserted = !high;
        s_cs_frames += !high;
    }
}

void od_gpio_configure_output(uint8_t pin, bool high)
{
    if (pin == POWER_PIN) {
        CHECK(high || !s_cs_asserted);
        s_powered = high;
    }
    if (pin == CS_PIN) {
        s_cs_asserted = !high;
    }
}

void od_gpio_configure_input(uint8_t pin, bool up, bool down)
{ (void)pin; (void)up; (void)down; }
int od_gpio_read(uint8_t pin)
{
    /* SLEEP_BUSY: the panel holds BUSY once the sleep command (0x10) is the last byte out. */
    const bool sleeping = s_inject == SLEEP_BUSY && od_test_nrfx.transmitted_len != 0u &&
                          od_test_nrfx.transmitted[od_test_nrfx.transmitted_len - 1u] == 0x10u;

    return pin == s_config.displays[0].busy_pin && (s_panel_busy || sleeping) ? 0 : 1;
}
void od_gpio_park(uint8_t pin) { CHECK(pin != CS_PIN || !s_cs_asserted); }

bool od_pin_decode(uint8_t cfg, uint8_t *port, uint8_t *pin)
{
    *port = 0u;
    *pin = cfg;
    return cfg < 16u;
}

bool od_board_epd_pin_reserved(uint8_t port, uint8_t pin)
{ (void)port; (void)pin; return false; }
bool od_board_spim_pin_ok(uint8_t sck_port, uint8_t sck_pin,
                          uint8_t mosi_port, uint8_t mosi_pin)
{
    (void)sck_port;
    (void)sck_pin;
    (void)mosi_port;
    (void)mosi_pin;
    return s_inject != GPIO_WRITE && s_inject != BUS_ACQUIRE;
}

bool od_epd_bitbang_init(uint8_t mosi_port, uint8_t mosi_pin,
                         uint8_t sck_port, uint8_t sck_pin)
{ (void)mosi_port; (void)mosi_pin; (void)sck_port; (void)sck_pin; return s_inject != BUS_ACQUIRE; }
bool od_epd_bitbang_write(const uint8_t *src, size_t len)
{
    (void)src;
    (void)len;
    ++s_gpio_writes;
    return s_inject != GPIO_WRITE;
}
void od_epd_bitbang_deinit(void) { }
uint32_t od_epd_bitbang_hz(void) { return 0u; }

void od_board_prepare_epd_rail(void) { }
bool od_board_epd_requires_cold_cycle(void) { return false; }
const struct od_board_carrier_nor *od_board_carrier_nor(uint16_t manufacturer_id,
                                                        uint8_t board_type)
{
    (void)manufacturer_id;
    (void)board_type;
    return NULL;
}
void od_gpio_park_hard(uint8_t pin) { (void)pin; }
void od_watchdog_app_phase(uint8_t phase) { s_phase = phase; }
bool od_watchdog_app_safe_mode(void) { return false; }
void opendisplay_touch_resume_after_refresh(void) { ++s_touch_resumes; }
float opendisplay_ble_get_chip_temperature(void) { return 20.0f; }
bool opendisplay_ble_advertising_settling(void) { return s_adv_settling; }
void opendisplay_ble_stamp_activity(void) { CHECK(!s_powered); ++s_link_stamps; }
uint32_t od_hal_uptime_ms(void) { return s_now_ms; }
void od_msleep(int32_t ms) { s_now_ms += (uint32_t)ms; }
k_tid_t k_current_get(void) { return NULL; }

bool od_boot_screen_render(const struct od_config *cfg, bool partial_available,
                           const struct od_boot_bufs *bufs)
{
    (void)cfg;
    (void)partial_available;
    (void)bufs;
    CHECK(false);
    return false;
}

bool od_boot_screen_render_setup(const struct od_config *cfg, enum od_setup_screen kind,
                                 uint32_t code, const struct od_boot_bufs *bufs)
{
    (void)cfg;
    (void)kind;
    (void)code;
    (void)bufs;
    CHECK(false);
    return false;
}

static void install_config(void)
{
    const uint8_t mode[] = {
        0, 0, 'f', 'u', 'l', 'l', 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 1, 0, 0, 0,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0,
        11, 0,
        1, 0x24, 0, 3,           /* Image write, then the image marker. */
        2, 0x22, 0xF7, 0, 1,     /* Refresh, then wait for BUSY. */
        0, 0,
    };
    const uint8_t panel[] = {
        0, 1, 1, 0xE8, 0x03, 0, 0, 0, 1, 3, 2, 1, 6, 1, 0x10, 0, 1, 0, 0,   /* sleep, BUSY wait */
    };
    fx_cfg_t cfg;
    struct DisplayConfig *d = &s_config.displays[0];

    s_config.loaded = true;
    s_config.display_count = 1u;
    s_config.system_config.pwr_pin = POWER_PIN;
    *d = fx_display(0u, 8u, 2u, OD_COLOR_SCHEME_MONO);
    fx_cfg_begin(&cfg, 1u);
    fx_cfg_legacy_head(&cfg, d);
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_PANEL, panel, sizeof panel);
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_MODE, mode, sizeof mode);
    fx_cfg_finish(&cfg);
    fx_cfg_store(&cfg);
}

static void draw_slot(enum fault_point fault)
{
    s_inject = fault;
    s_cs_frames = 0u;
    s_touch_resumes = 0u;
    s_gpio_writes = 0u;
    s_link_stamps = 0u;
    od_test_nrfx_reset();
    CARRIER_ABORT_RESET();
    CHECK(od_display_from_slot_arm(SLOT));
    opendisplay_display_service();
    CHECK_CARRIER_ABORT_IF(fault != NO_FAULT);
    CHECK(s_link_stamps == 1u);   /* the time a redraw took is not the host's silence */
    CHECK(!s_powered && !s_flash_awake && !s_cs_asserted && !od_display_active());
    CHECK(!opendisplay_display_config_busy());
    CHECK(s_phase == OD_WDT_PHASE_IDLE_OFF);
    CHECK(od_epd_spi_backend() == OD_EPD_SPI_BACKEND_NONE);
}

static void begin_drive(void)
{
    const struct DisplayConfig *d = od_drive_app_display();
    od_color_geometry_t geometry;

    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    s_drive_write_error = 0u;
    s_refresh_faults = 0u;
    CHECK(od_color_display_geometry(d, d->color_scheme, &geometry) == OD_COLOR_OK);
    CHECK(od_epd_cfg_load_for_drive(d, od_drive_app_bus()));
    CHECK(od_epd_cfg_select(0u, NULL) && od_drive_app_panel_up(d));
    CHECK(od_epd_cfg_begin_drive_pass(0u));
    CHECK(od_drive_app_adopt(&geometry, 1u, false, od_span_none()));
}

/* Every panel operation that powered the panel and failed for a panel reason requests a carrier
 * abort, whoever drove it; one that powered nothing, or ran no pass of its own, does not. */
static void panel_failures_request_abort(void)
{
    const struct DisplayConfig *d = od_drive_app_display();
    od_color_geometry_t geometry;

    CHECK(od_color_display_geometry(d, d->color_scheme, &geometry) == OD_COLOR_OK);

    CASE("a boot screen whose panel stays BUSY requests a carrier abort");
    od_sec2_app_key_screen_changed();   /* due again, after the pictures above */
    s_panel_busy = true;
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    CHECK(!opendisplay_display_boot_apply());
    CHECK(od_epd_cfg_last_rc() == OD_EPD_RC_BUSY);
    CHECK_CARRIER_ABORT_IF(true);
    CHECK(!s_powered && !od_display_active());

    CASE("a setup screen whose panel stays BUSY requests a carrier abort");
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    CHECK(!od_claim_app_draw(OD_SETUP_SCREEN_SETUP, 0u));
    CHECK_CARRIER_ABORT_IF(true);
    CHECK(!s_powered && !od_display_active());

    CASE("a transfer start whose panel stays BUSY requests a carrier abort, once decided");
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    s_start_error = 0u;
    CHECK(!od_xfer_app_begin_full(&geometry) && s_start_error == OD_ERR_PANEL_BUSY);
    CHECK_CARRIER_ABORT_IF(true);
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    od_xfer_app_abort(OD_XFER_ABORT_START_FAILED);
    CHECK_CARRIER_ABORT_IF(false);

    CASE("a drive begin whose panel stays BUSY requests a carrier abort");
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    CHECK(od_epd_cfg_load_for_drive(d, od_drive_app_bus()));
    CHECK(od_epd_cfg_select(0u, NULL) && od_drive_app_panel_up(d));
    CHECK(!od_epd_cfg_begin_drive_pass(0u));
    od_drive_app_panel_down();
    CHECK_CARRIER_ABORT_IF(true);

    CASE("an SPI_RAW panel init that stays BUSY requests a carrier abort");
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    CHECK(opendisplay_display_spi_raw_open(true) == -(int)OD_ERR_SPI_RAW_PANEL);
    CHECK_CARRIER_ABORT_IF(true);
    CHECK(!s_powered);
    s_panel_busy = false;

    CASE("a power-up that runs no pass of its own ignores the last pass's BUSY");
    CHECK(od_epd_cfg_last_rc() == OD_EPD_RC_BUSY);
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    CHECK(opendisplay_display_spi_raw_open(false) == 0);
    opendisplay_display_spi_raw_close();
    CHECK_CARRIER_ABORT_IF(false);
    CHECK(od_epd_cfg_load_for_drive(d, od_drive_app_bus()));
    CHECK(od_epd_cfg_select(0u, NULL) && od_drive_app_panel_up(d));
    CHECK(od_drive_app_adopt(&geometry, 1u, false, od_span_none()) && od_display_active());
    od_xfer_app_abort(OD_XFER_ABORT_REPLACED);
    CHECK_CARRIER_ABORT_IF(false);
    CHECK(!s_powered && !od_display_active());

    CASE("a setup screen whose panel I/O fails requests a carrier abort");
    s_inject = GPIO_WRITE;
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    CHECK(!od_claim_app_draw(OD_SETUP_SCREEN_SETUP, 0u));
    CHECK(od_epd_spi_faulted());
    CHECK_CARRIER_ABORT_IF(true);
    s_inject = NO_FAULT;

    CASE("a boot screen whose panel bus cannot be acquired requests a carrier abort");
    od_sec2_app_key_screen_changed();
    s_inject = BUS_ACQUIRE;
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    CHECK(!opendisplay_display_boot_apply());
    CHECK_CARRIER_ABORT_IF(true);
    CHECK(!s_powered && !od_display_active());
    s_inject = NO_FAULT;

    CASE("an SPI_RAW DATA write the bus fails is refused and ends the session");
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    CHECK(opendisplay_display_spi_raw_open(false) == 0 && s_powered);
    od_test_nrfx.xfer_result = -EIO;
    CHECK(opendisplay_display_spi_raw_data(s_frame, sizeof s_frame) == -(int)OD_ERR_SPI_RAW_PANEL);
    od_test_nrfx.xfer_result = 0;
    CHECK_CARRIER_ABORT_IF(true);
    CHECK(!s_powered && opendisplay_display_spi_raw_data(s_frame, 1u) == -(int)OD_ERR_SPI_RAW_NOT_OPEN);

    CASE("an SPI_RAW CMD write the bus fails is refused and ends the session");
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    CHECK(opendisplay_display_spi_raw_open(false) == 0 && s_powered);
    od_test_nrfx.xfer_result = -EIO;
    CHECK(opendisplay_display_spi_raw_cmd(s_frame, 1u) == -(int)OD_ERR_SPI_RAW_PANEL);
    od_test_nrfx.xfer_result = 0;
    CHECK_CARRIER_ABORT_IF(true);
    CHECK(!s_powered && opendisplay_display_spi_raw_cmd(s_frame, 1u) == -(int)OD_ERR_SPI_RAW_NOT_OPEN);

    CASE("a clean SPI_RAW write session requests nothing");
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    CHECK(opendisplay_display_spi_raw_open(false) == 0);
    CHECK(opendisplay_display_spi_raw_cmd(s_frame, 1u) == 0);
    CHECK(opendisplay_display_spi_raw_data(s_frame, sizeof s_frame) == 0);
    opendisplay_display_spi_raw_close();
    CHECK_CARRIER_ABORT_IF(false);

    CASE("a pass begun after adoption that times out at refresh requests a carrier abort");
    od_sec2_app_key_screen_changed();
    s_panel_busy = true;
    CHECK(!opendisplay_display_boot_apply() && od_epd_cfg_last_rc() == OD_EPD_RC_BUSY);
    s_panel_busy = false;
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    CHECK(od_epd_cfg_load_for_drive(d, od_drive_app_bus()));
    CHECK(od_epd_cfg_select(0u, NULL) && od_drive_app_panel_up(d));
    CHECK(od_drive_app_adopt(&geometry, 1u, false, od_span_none()));
    CHECK(od_epd_cfg_begin_drive_pass(0u));
    CHECK(od_xfer_app_write(0u, od_span_make(s_frame, sizeof s_frame)) == sizeof s_frame);
    s_panel_busy = true;
    {
        bool completed = true;

        CHECK(od_xfer_app_refresh(0u, &completed) && !completed);
    }
    s_panel_busy = false;
    CHECK_CARRIER_ABORT_IF(true);
    CHECK(!s_powered && !od_display_active());

    CASE("a refresh that succeeds and a sleep that times out requests a carrier abort");
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    s_inject = SLEEP_BUSY;
    CHECK(od_xfer_app_begin_full(&geometry));
    CHECK(od_xfer_app_write(0u, od_span_make(s_frame, sizeof s_frame)) == sizeof s_frame);
    {
        bool completed = false;

        CHECK(od_xfer_app_refresh(0u, &completed) && completed);
    }
    s_inject = NO_FAULT;
    CHECK(od_epd_cfg_last_rc() == OD_EPD_RC_OK);
    CHECK_CARRIER_ABORT_IF(true);
    CHECK(!s_powered && !od_display_active());

    CASE("a failed transfer or barrier with no panel session requests nothing");
    CARRIER_ABORT_RESET();
    od_test_nrfx_reset();
    od_xfer_app_abort(OD_XFER_ABORT_STREAM_FAILED);
    od_xfer_app_barrier_abort(NULL);
    CHECK_CARRIER_ABORT_IF(false);
    begin_drive();
    od_xfer_app_barrier_abort(NULL);
    CHECK_CARRIER_ABORT_IF(true);
    CHECK(!s_powered && !od_display_active());
}

static void drive_fault_reports(void)
{
    const od_span_t frame = od_span_make(s_frame, sizeof s_frame);
    bool completed;

    CASE("the Nordic drive write adapter reports execution fault on a failed image write");
    begin_drive();
    od_test_nrfx.xfer_result = -EIO;
    CHECK(od_xfer_app_write(0u, frame) == 0u && s_drive_write_error == OD_ERR_DRIVE_RUNTIME);
    od_xfer_app_abort(OD_XFER_ABORT_START_FAILED);
    CHECK(!s_powered && !s_cs_asserted && !od_display_active());
    CHECK_CARRIER_ABORT();

    CASE("the Nordic drive refresh adapter reports an attempted final refresh with a bus fault");
    begin_drive();
    CHECK(od_xfer_app_write(0u, frame) == sizeof s_frame);
    od_test_nrfx.xfer_result = -EIO;
    CHECK(od_xfer_app_refresh(0u, &completed) && !completed && s_refresh_faults == 1u);
    CHECK(!s_powered && !s_cs_asserted && !od_display_active());
    CHECK_CARRIER_ABORT();

    CASE("the Nordic adapter leaves a final BUSY timeout as an incomplete refresh");
    begin_drive();
    CHECK(od_xfer_app_write(0u, frame) == sizeof s_frame);
    s_panel_busy = true;
    CHECK(od_xfer_app_refresh(0u, &completed) && !completed && s_refresh_faults == 0u);
    s_panel_busy = false;
    CHECK(!s_powered && !s_cs_asserted && !od_display_active());
    CHECK_CARRIER_ABORT();
}

static void draw_picture(void)
{
    bool completed;

    CHECK(od_xfer_app_write(0u, od_span_make(s_frame, sizeof s_frame)) == sizeof s_frame);
    CHECK(od_xfer_app_refresh(0u, &completed) && completed);
    od_test_nrfx_reset();
}

static void picture_replaces_boot_screen(void)
{
    CASE("a boot screen that falls due during an upload does not cover the new picture");
    begin_drive();
    opendisplay_display_request_boot();
    opendisplay_display_service();
    draw_picture();
    opendisplay_display_service();
    CHECK(od_test_nrfx.init_calls == 0u && !s_powered);

    CASE("a changed key is still shown over a new picture");
    begin_drive();
    od_sec2_app_key_screen_changed();
    draw_picture();
    s_panel_busy = true;
    opendisplay_display_service();
    s_panel_busy = false;
    CHECK(od_epd_cfg_last_rc() == OD_EPD_RC_BUSY);

    CASE("a boot screen that is switched off is drawn for a changed key only");
    s_config.displays[0].transmission_modes = OD_TRANSMISSION_MODE_CLEAR_ON_BOOT;
    od_test_nrfx_reset();
    od_sec2_app_key_screen_changed();
    s_panel_busy = true;
    opendisplay_display_service();
    s_panel_busy = false;
    CHECK(od_test_nrfx.init_calls != 0u);
    od_test_nrfx_reset();
    opendisplay_display_request_boot();
    opendisplay_display_service();
    CHECK(od_test_nrfx.init_calls == 0u);
    s_config.displays[0].transmission_modes = 0u;
}

static void picture_clears_restart_count(void)
{
    CASE("a stored picture, a drive write and a changed key clear the restart count before the "
         "panel has power");
    s_restart_count = COUNTING;
    draw_slot(NO_FAULT);
    CHECK(s_restart_count == CLEARED_BEFORE_POWER);
    s_restart_count = COUNTING;
    begin_drive();
    CHECK(s_restart_count == CLEARED_BEFORE_POWER);
    draw_picture();
    s_restart_count = COUNTING;
    od_sec2_app_key_screen_changed();
    s_panel_busy = true;
    opendisplay_display_service();
    s_panel_busy = false;
    CHECK(s_restart_count == CLEARED_BEFORE_POWER);

    CASE("the panel gets no power while the count cannot be cleared");
    s_count_stuck = true;
    CHECK(opendisplay_display_spi_raw_open(false) == -(int)OD_ERR_SPI_RAW_PANEL && !s_powered);
    s_count_stuck = false;
}

int main(void)
{
    install_config();
    picture_replaces_boot_screen();
    picture_clears_restart_count();

    CASE("SPIM timeout during image data suppresses refresh and sleep");
    draw_slot(IMAGE_TIMEOUT);
    CHECK(od_epd_cfg_last_rc() == OD_EPD_RC_IO);
    CHECK(od_epd_spi_faulted());
    CHECK(od_test_nrfx.xfer_calls == 2u && s_cs_frames == 2u);
    CHECK(od_test_nrfx.uninit_calls == 1u && s_gpio_writes == 0u);
    CHECK(s_touch_resumes == 0u);

    CASE("a fault after streaming still cleans up on refresh refusal");
    draw_slot(BEFORE_REFRESH);
    CHECK(od_epd_spi_faulted());
    CHECK(od_test_nrfx.xfer_calls == 2u && s_cs_frames == 2u);
    CHECK(od_test_nrfx.uninit_calls == 1u && s_gpio_writes == 0u);
    CHECK(s_touch_resumes == 0u);

    CASE("GPIO write failure reaches the executor before image data");
    draw_slot(GPIO_WRITE);
    CHECK(od_epd_cfg_last_rc() == OD_EPD_RC_IO);
    CHECK(od_epd_spi_faulted());
    CHECK(od_test_nrfx.init_calls == 0u && s_gpio_writes == 1u && s_cs_frames == 1u);

    CASE("a clean session draws the entire slot");
    const uint8_t expected[] = { 0x24, 0xA5, 0x27, 0x22, 0xF7, 0x10 };
    draw_slot(NO_FAULT);
    CHECK(!od_epd_spi_faulted());
    CHECK(od_test_nrfx.transmitted_len == sizeof expected);
    CHECK(memcmp(od_test_nrfx.transmitted, expected, sizeof expected) == 0);
    CHECK(od_test_nrfx.uninit_calls == 1u && s_touch_resumes == 1u);

    CASE("a slot is drawn once the new advertising data is on the air");
    od_test_nrfx_reset();
    s_adv_settling = true;
    CHECK(od_display_from_slot_arm(SLOT));
    opendisplay_display_service();
    CHECK(od_test_nrfx.init_calls == 0u);
    s_adv_settling = false;
    opendisplay_display_service();
    CHECK(od_test_nrfx.init_calls == 1u && !opendisplay_display_config_busy());
    drive_fault_reports();

    panel_failures_request_abort();

    CASE("a boot screen whose panel fails twice requests a carrier abort");
    od_sec2_app_key_screen_changed();
    s_inject = GPIO_WRITE;
    CARRIER_ABORT_RESET();
    CHECK(!opendisplay_display_boot_apply());
    CHECK_CARRIER_ABORT_IF(true);
    CHECK(!s_powered && !od_display_active());
    s_inject = NO_FAULT;

    CASE("a successful SPI_RAW open from an idle panel requests no carrier abort");
    CARRIER_ABORT_RESET();
    CHECK(opendisplay_display_spi_raw_open(false) == 0);
    CHECK_CARRIER_ABORT_IF(false);
    opendisplay_display_spi_raw_close();
    CHECK_CARRIER_ABORT_IF(false);

    CASE("a replaced transfer requests no carrier abort; a failed one does");
    begin_drive();
    od_xfer_app_abort(OD_XFER_ABORT_REPLACED);
    CHECK_CARRIER_ABORT_IF(false);
    begin_drive();
    od_xfer_app_abort(OD_XFER_ABORT_STREAM_FAILED);
    CHECK_CARRIER_ABORT_IF(true);
    return OD_CHECK_REPORT("nordic_panel_fault");
}
