#include "od_ble_claim_epd.h"
#include "od_check.h"
#include "od_claim_mode.h"
#include "od_config_store.h"
#include "od_display.h"
#include "od_hal_nvs.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "od_spi_raw_app.h"
#include "od_drive_app.h"
#include "od_tlsr_pins.h"
#include "od_tlsr_target.h"
#include "od_xfer_app.h"
#include <string.h>

static uint64_t now = UINT32_MAX - 500u;
static bool uploading;
static bool writable = true, supply_ok = true;
static bool reserved, marked, stuck, aux, aux_input, restarts_counted, count_stuck;
static unsigned writes, clocks, rail, key_reads, data, dc;
static uint32_t picture;   /* a hash over the data bits the panel gets */
static struct od_config cfg;
static uint8_t record[256];
static uint32_t size;

uint64_t od_claim_app_now_ms(void) { return now; }
uint32_t od_hal_uptime_ms(void) { return (uint32_t)now; }
bool od_tlsr_flash_idle(void) { return writable; }
bool od_tlsr_flash_supply_ok(void) { return supply_ok; }
bool od_tlsr_ble_claim_reserved(void) { return reserved; }
bool od_tlsr_config_loaded(void) { return true; }
const struct od_config *od_tlsr_config(void) { return &cfg; }
void od_claim_mode_tick_count(void) {}
bool od_claim_mode_active(void) { return false; }
bool od_claim_mode_defer_boot_screen(void) { return restarts_counted; }
/* A supply that gives way as soon as the panel has power must find the restart count cleared. */
bool od_claim_mode_before_picture(void)
{
    CHECK(!restarts_counted || !rail);
    restarts_counted = restarts_counted && count_stuck;
    return !restarts_counted;
}
bool od_tlsr_hal_render_died(void) { return false; }
const char *od_boot_app_build_id(void) { return ""; }
void od_tlsr_mac(uint8_t mac[6]) { memset(mac, 0, 6); }
uint16_t od_tlsr_battery_mv(void) { return 3000; }
float od_tlsr_chip_temperature_c(void) { return 25; }
const struct SecurityConfig *od_sec2_app_security(void) { return &cfg.security; }
enum od_sec2_state od_sec2_state(void) { return OD_SEC2_CLAIMED; }
bool od_sec2_k_dev(uint8_t out[16])
{
    ++key_reads;
    memset(out, 0x55, 16);
    return true;
}
uint16_t od_txq_depth(void) { return 0; }
bool od_xfer_active(void) { return uploading; }
void od_xfer_app_note_start_error(uint8_t err) { (void)err; CHECK(false); }
void od_tlsr_hal_render_mark(bool on) { CHECK(marked != on); marked = on; }
void sleep_us(uint32_t us) { now += us / 1000; }
int gpio_read(unsigned pin)
{
    /* The data line is read for the temperature of the panel. */
    CHECK(pin == od_tlsr_pin_sdk(8) || pin == od_tlsr_pin_sdk(10) || pin == od_tlsr_pin_sdk(1));
    return !stuck;
}
void gpio_set_input_en(unsigned pin, unsigned on)
{
    if (pin == od_tlsr_pin_sdk(10)) aux_input = on;
}
void gpio_set_output_en(unsigned pin, unsigned on)
{
    if (pin == od_tlsr_pin_sdk(10)) aux = on;
}
void gpio_write(unsigned pin, unsigned high)
{
    ++writes;
    if (pin == od_tlsr_pin_sdk(1)) data = high;
    if (pin == od_tlsr_pin_sdk(4)) dc = high;
    if (pin == od_tlsr_pin_sdk(2) && high) {
        ++clocks;
        if (dc) picture = (picture ^ !!data) * 16777619u;
    }
    if (pin == od_tlsr_pin_sdk(9)) rail = high;
}

int od_hal_nvs_init(void) { return OD_HAL_NVS_OK; }
int od_hal_nvs_size(uint32_t *out) { *out = size; return OD_HAL_NVS_OK; }
int od_hal_nvs_read(uint32_t offset, void *buf, uint32_t n)
{
    if (offset > size || n > size - offset) return OD_HAL_NVS_EIO;
    memcpy(buf, record + offset, n);
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_write(const void *p, uint32_t n)
{
    if (p != record || n > sizeof record) return OD_HAL_NVS_EIO;
    size = n;
    return OD_HAL_NVS_OK;
}

static unsigned stamps;
void od_tlsr_ble_stamp_activity(void) { CHECK(!rail); ++stamps; }

static void drive_escape(unsigned delay, uint8_t escape, uint8_t ref, uint8_t arg)
{
    uint8_t payload[] = {
        0, 0, 1,
        0, OD_PKT_DISPLAY_PANEL, 13, 0,
        0, OD_PANEL_FLAG_BUSY_USABLE, 1, 0xe8, 3, 0, 0, 0, 1, 2, 3, 1, 0,
        0, OD_PKT_DISPLAY_MODE, 55, 0,
        0, 0, 'f','u','l','l',0,0,0,0,0,0,0,0, 0xff, 1, 0, 0, OD_DRIVE_TEMP_ADVISORY,
        255,255,255,255,255,255,255,255, 0,0,0,0,0,0,0,0, 18,0,
        0, escape, ref, arg,
        0, OD_EPD_ESC_DELAY, (uint8_t)delay, (uint8_t)(delay >> 8),
        1, 0x24, 0, 3, 1, 0x20, 0, 1, 0, 0,
        0, 0
    };
    CHECK(od_config_store_save(record, sizeof record, payload, sizeof payload) == OD_CONFIG_STORE_OK);
}

static void drive(unsigned delay)
{
    drive_escape(delay, OD_EPD_ESC_SET_PIN, OD_SEQ_PINREF_AUX_1, 1);
}

static struct od_bc_snapshot inspect(void)
{
    struct od_bc_snapshot s = {0};
    od_claim_app_panel_snapshot(&s);
    return s;
}

/* Clocks the panel gets in one loop pass: a boot screen, or none. */
static unsigned service(void)
{
    clocks = picture = 0;
    od_tlsr_display_service();
    return clocks;
}

static void upload(void)
{
    static const uint8_t frame[128 * 48 / 8];
    const struct DisplayConfig *d = &cfg.displays[0];
    od_color_geometry_t g;
    bool shown = false;

    CHECK(od_color_display_geometry(d, d->color_scheme, &g) == OD_COLOR_OK);
    CHECK(od_xfer_app_begin_full(&g));
    CHECK(od_xfer_app_write(0, od_span_make(frame, sizeof frame)) == sizeof frame);
    CHECK(od_xfer_app_refresh(0, &shown) && shown);
}

int main(int argc, char **argv)
{
    struct DisplayConfig *d = &cfg.displays[0];
    cfg.loaded = true;
    cfg.display_count = 1;
    cfg.security.encryption_enabled = 1;
    cfg.system_config.pwr_pin = 9;
    d->pixel_width = 128;
    d->pixel_height = 48;
    d->color_scheme = OD_COLOR_SCHEME_MONO;
    d->data_pin = 1;
    d->clk_pin = 2;
    d->cs_pin = 3;
    d->cs_pin_2 = 255;
    d->dc_pin = 4;
    d->reset_pin = 5;
    d->busy_pin = 8;
    d->aux_pin_1 = 10;

    if (argc == 2 && strcmp(argv[1], "clear_on_boot") == 0) {
        CASE("ordinary reboot with key hidden and CLEAR_ON_BOOT leaves the glass alone");
        drive(1);
        d->transmission_modes = OD_TRANSMISSION_MODE_CLEAR_ON_BOOT;
        od_tlsr_display_init();
        od_tlsr_display_request_boot();
        CHECK(!service() && od_tlsr_display_idle() && !key_reads);
        return OD_CHECK_REPORT("tlsr_clear_on_boot");
    }

    CASE("preflight before power or debit");
    drive(27870);
    CHECK(!inspect().drawable);
    drive(27869);
    writable = false;
    CHECK(inspect().busy && !writes);
    writable = true;
    supply_ok = false;
    CHECK(inspect().busy && !rail);
    supply_ok = true;
    CHECK(inspect().drawable);
    drive(1);
    d->aux_pin_1 = 7;
    CHECK(!inspect().drawable);
    d->aux_pin_1 = 9;
    CHECK(!inspect().drawable);
    d->aux_pin_1 = 8;
    CHECK(!inspect().drawable);
    d->aux_pin_1 = 10;
    d->busy_pin = 7;
    CHECK(!inspect().drawable && inspect().configured);
    d->busy_pin = 255;
    CHECK(!inspect().drawable);
    d->busy_pin = 8;
    d->reset_pin = 32;
    CHECK(!inspect().drawable);
    d->reset_pin = 5;
    cfg.system_config.pwr_pin = 3;
    CHECK(!inspect().drawable);
    cfg.system_config.pwr_pin = 9;
    CHECK(inspect().drawable && !writes);

    CASE("input escapes on named outputs and auxiliary aliases");
    const uint8_t refs[] = { OD_SEQ_PINREF_CLK, OD_SEQ_PINREF_CS, OD_SEQ_PINREF_DC,
                             OD_SEQ_PINREF_RESET, OD_SEQ_PINREF_DATA };
    const uint8_t pins[] = { d->clk_pin, d->cs_pin, d->dc_pin, d->reset_pin, d->data_pin };
    for (unsigned i = 0; i < sizeof pins; ++i) {
        d->aux_pin_1 = pins[i];
        for (unsigned alias = 0; alias < 2; ++alias) {
            uint8_t ref = alias ? OD_SEQ_PINREF_AUX_1 : refs[i];
            drive_escape(1, OD_EPD_ESC_READ_SCRATCH, ref, 1);
            CHECK(inspect().drawable == (pins[i] == d->data_pin));
            drive_escape(1, OD_EPD_ESC_SET_PIN, ref, 2);
            CHECK(!inspect().drawable);
            drive_escape(1, OD_EPD_ESC_SET_PIN, ref, 1);
            CHECK(inspect().drawable);
        }
    }
    d->aux_pin_1 = 10;
    drive(1);
    CHECK(!writes);

    CASE("rail and pin polls across clock wrap");
    reserved = true;
    CHECK(!od_tlsr_display_idle());
    CHECK(od_claim_app_panel_start(1, OD_BC_CODE, 123456, now + 60000));
    CHECK(marked && rail && writes == 1);
    CHECK(!od_tlsr_display_idle() && inspect().busy);
    CHECK(opendisplay_display_spi_raw_open(false) < 0);
    uint8_t level;
    CHECK(opendisplay_display_spi_raw_gpio(2, OD_SPI_RAW_GPIO_OUT_HIGH, &level) < 0);
    bool ok = false, done = false;
    uint64_t at;
    now += 799;
    CHECK(!od_claim_app_panel_poll(1, OD_BC_CODE, &ok, &at) && writes == 1);
    ++now;
    CHECK(!od_claim_app_panel_poll(1, OD_BC_CODE, &ok, &at) && writes == 6);
    now += 99;
    CHECK(!od_claim_app_panel_poll(1, OD_BC_CODE, &ok, &at) && writes == 6);
    for (unsigned i = 0; i < 200 && !done; ++i) {
        ++now;
        done = od_claim_app_panel_poll(1, OD_BC_CODE, &ok, &at);
    }
    CHECK(!aux);
    CHECK(done && ok && clocks >= 128 * 48 && !rail && !marked);
    CHECK(od_claim_app_panel_drain(1, OD_BC_CODE, false));

    CASE("the time of a silent host starts again once the panel is off");
    rail = 1;
    stamps = 0;
    od_drive_app_panel_down();
    CHECK(!rail && stamps == 1);

    CASE("cancel before pins settle and drain a stuck BUSY");
    CHECK(od_claim_app_panel_start(2, OD_BC_CLEAR, 0, now + 60000));
    stuck = true;
    CHECK(od_claim_app_panel_drain(2, OD_BC_CLEAR, true) && !rail && !marked);
    cfg.system_config.pwr_pin = 255;
    CHECK(od_claim_app_panel_start(3, OD_BC_RESTORE, 0, now + 60000));
    CHECK(!od_claim_app_panel_drain(3, OD_BC_RESTORE, true) && marked);
    now += 500;
    CHECK(od_claim_app_panel_drain(3, OD_BC_RESTORE, true) && !marked);
    CASE("fixed rail cancellation retires auxiliary inputs and outputs");
    stuck = false;
    for (unsigned read = 0; read < 2; ++read) {
        drive_escape(1000, read ? OD_EPD_ESC_READ_SCRATCH : OD_EPD_ESC_SET_PIN,
                     OD_SEQ_PINREF_AUX_1, 1);
        CHECK(od_claim_app_panel_start(4 + read, OD_BC_CLEAR, 0, now + 60000));
        now += 100;
        for (unsigned i = 0; i < 8 && !aux && !aux_input; ++i)
            CHECK(!od_claim_app_panel_poll(4 + read, OD_BC_CLEAR, &ok, &at));
        CHECK(read ? aux_input : aux);
        CHECK(od_claim_app_panel_drain(4 + read, OD_BC_CLEAR, true));
        CHECK(!aux && !aux_input && !marked);
    }
    CHECK(!od_tlsr_display_idle());
    reserved = false;
    CHECK(od_tlsr_display_idle());
    od_tlsr_display_request_boot();
    CHECK(inspect().busy);
    reserved = true;
    writable = supply_ok = false;
    CHECK(inspect().drawable);
    reserved = false;

    CASE("the boot screen waits while quick restarts are counted; an upload clears the count and "
         "takes its place");
    drive(1);
    cfg.system_config.pwr_pin = 9;
    restarts_counted = true;
    CHECK(!service() && !od_tlsr_display_idle());
    upload();
    CHECK(!restarts_counted && !service() && od_tlsr_display_idle());

    CASE("silence after upload start or the last write releases the panel");
    od_color_geometry_t g;
    CHECK(od_color_display_geometry(d, d->color_scheme, &g) == OD_COLOR_OK);
    for (unsigned progress = 0; progress <= 1; ++progress) {
        CHECK(od_xfer_app_begin_full(&g));
        uploading = true;
        now += 119999;
        CHECK(!od_tlsr_upload_stalled() && rail);
        if (progress) {
            CHECK(od_xfer_app_write(0, od_span_make(record, 1)) == 1);
            now += 119999;
            CHECK(!od_tlsr_upload_stalled() && rail);
        }
        ++now;
        CHECK(od_tlsr_upload_stalled());
        od_xfer_app_abort(OD_XFER_ABORT_RESET);
        uploading = false;
        CHECK(!od_tlsr_upload_stalled() && !rail && od_tlsr_display_idle());
    }

    CASE("the panel gets no power while the count cannot be cleared");
    restarts_counted = count_stuck = true;
    CHECK(opendisplay_display_spi_raw_open(false) == -(int)OD_ERR_SPI_RAW_PANEL && !rail);
    restarts_counted = count_stuck = false;

    CASE("a changed key waits as well, and is shown over a new picture");
    od_sec2_app_key_screen_changed();
    upload();
    restarts_counted = true;
    CHECK(!service());
    restarts_counted = false;
    CHECK(service() && od_tlsr_display_idle() && !service());

    CASE("a claim ends with the boot screen and the key");
    cfg.security.flags = OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN;
    od_sec2_app_key_screen_changed();
    CHECK(service() >= 128 * 48 && key_reads == 1);
    const uint32_t boot = picture;
    picture = 0;
    reserved = true;
    CHECK(od_claim_app_panel_start(6, OD_BC_RESTORE, 0, now + 60000));
    done = false;
    for (unsigned i = 0; i < 2000 && !done; ++i) {
        ++now;
        done = od_claim_app_panel_poll(6, OD_BC_RESTORE, &ok, &at);
    }
    CHECK(done && ok && picture == boot && key_reads == 2);
    CHECK(od_claim_app_panel_drain(6, OD_BC_RESTORE, false));
    reserved = false;
    CHECK(od_tlsr_display_idle());

    CASE("disabling key display and enabling CLEAR_ON_BOOT redraws once after disconnect");
    key_reads = 1;
    restarts_counted = true;
    od_sec2_app_key_screen_changed();
    cfg.security.flags = 0;
    d->transmission_modes = OD_TRANSMISSION_MODE_CLEAR_ON_BOOT;
    od_tlsr_display_init();
    od_tlsr_display_request_boot();
    CHECK(!service() && !od_tlsr_display_idle());
    od_xfer_app_abort(OD_XFER_ABORT_RESET);
    restarts_counted = false;
    CHECK(service() >= 128 * 48 && key_reads == 1);
    CHECK(od_tlsr_display_idle() && !service());
    return OD_CHECK_REPORT("tlsr_claim_panel");
}
