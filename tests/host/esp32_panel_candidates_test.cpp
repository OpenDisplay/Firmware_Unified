#include "drive_fixture.h"
#include "boot_screen.h"
#include "display_native.h"
#include "display_service.h"
#include "od_action.h"
#include "od_action_app.h"
#include "od_boot_screen.h"
#include "od_cfg_index.h"
#include "od_config.h"
#include "od_display.h"
#include "od_display_esp.h"
#include "od_epd.h"
#include "od_epd_esp.h"
#include "od_flash_app.h"
#include "od_hal_crypto.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "od_sd_esp.h"
#include "od_sensor_sht40.h"
#include "od_slideshow.h"
#include "od_spi_raw_app.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"
#include "od_xfer_app.h"
#include "touch_input.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); abort(); \
} } while (0)

struct od_config globalConfig;
volatile uint8_t pwrmgmState;
uint32_t pwrmgmOffDeadlineMs;

static od_epd_cfg_bus_t bus = FX_BUS;
static bool panel_open;
static bool unswitched_sd;
static unsigned probe_reads;

void pwrmgm(bool on)
{
    pwrmgmState = on ? PWR_ACTIVE : PWR_OFF;
    fx_trace_line(on ? "RAIL UP" : "RAIL DOWN");
}

void od_epd_esp_close()
{
    if (panel_open) {
        panel_open = false;
        fx_trace_line("BUS CLOSE");
    }
}

bool od_epd_esp_open(const struct DisplayConfig *)
{
    od_epd_esp_close();
    panel_open = true;
    fx_trace_line("BUS OPEN");
    return true;
}

const od_epd_cfg_bus_t *od_epd_esp_bus() { return &bus; }
void od_sd_esp_prepare_panel()
{
    // An unswitched card sharing the panel bus forces it off before entering SPI mode.
    if (unswitched_sd) {
        epdSessionForceOff();
    }
}
bool od_sd_esp_cut_unprimed_native_panel() { return false; }
void displayXferClear(bool) {}
bool displayUsesNativeDriver() { return false; }
void native_direct_sleep() {}
void native_mark_hw_deinitialized() {}
bool native_drive_supported() { return false; }
bool native_drive_temp_c(int *) { return false; }
bool od_sensor_sht40_read_temp_c(const struct od_config *, int *) { return false; }
bool od_watchdog_app_safe_mode() { return false; }
void od_watchdog_app_phase(uint8_t) {}
void od_watchdog_app_service() {}
uint32_t od_hal_uptime_ms() { return fx_bus_now(); }
void od_hal_delay_ms(uint32_t ms) { fx_bus_delay(ms); }
void od_xfer_app_set_displayed_etag(uint32_t) {}
void touchSuspendForEpdRefresh() {}
void touchResumeAfterEpdRefresh() {}
const struct od_boot_bufs *bootScreenBufs() { return nullptr; }
bool od_boot_screen_render(const struct od_config *, bool, const struct od_boot_bufs *)
{
    return false;
}
extern "C" bool od_boot_screen_render_setup(const struct od_config *, enum od_setup_screen,
                                            uint32_t, const struct od_boot_bufs *)
{
    return false;
}

static bool read_probe(uint8_t pin, uint8_t *dst, uint8_t n)
{
    CHECK(panel_open && pin == globalConfig.displays[0].data_pin && n == 1u);
    ++probe_reads;
    dst[0] = 7u;
    fx_trace_line("PROBE READ");
    return true;
}

static void store_config(bool candidates, od_span_t actions = {})
{
    uint8_t panel[sizeof(DisplayPanelHead) + 2] = {};
    uint8_t mode[sizeof(DisplayModeHead) + 6] = {};
    fx_cfg_t cfg;

    panel[offsetof(DisplayPanelHead, sleep_seq_len)] = 2u;
    panel[sizeof(DisplayPanelHead)] = 1u;
    panel[sizeof(panel) - 1u] = 0x10u;
    panel[offsetof(DisplayPanelHead, panel_flags)] = OD_PANEL_FLAG_BUSY_USABLE;
    panel[offsetof(DisplayPanelHead, busy_timeout_ms)] = 5u;
    mode[offsetof(DisplayModeHead, color_scheme)] = OD_COLOR_SCHEME_MONO;
    mode[offsetof(DisplayModeHead, passes)] = 1u;
    mode[offsetof(DisplayModeHead, lut_slot)] = 0xFFu;
    const uint8_t seq[] = { 1, 0x24, 0, OD_SEQ_ESC_IMAGE, 1, 0x20 };
    mode[offsetof(DisplayModeHead, seq_len)] = sizeof(seq);
    memcpy(mode + sizeof(DisplayModeHead), seq, sizeof(seq));
    fx_cfg_begin(&cfg, OD_CONFIG_VERSION);
    fx_cfg_legacy_head(&cfg, &globalConfig.displays[0]);
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_PANEL, panel, sizeof(panel));
    fx_cfg_ext(&cfg, OD_PKT_DISPLAY_MODE, mode, sizeof(mode));
    if (candidates) {
        const uint8_t probe[] = {
            0, 6, 1, 1, 0x70, 0, OD_SEQ_ESC_READ_SCRATCH, OD_SEQ_PINREF_DATA, 1, 7, 0xFF,
        };
        uint8_t wrapped_panel[sizeof(DisplayAltHead) + sizeof(panel)] = { 0, OD_PKT_DISPLAY_PANEL };
        uint8_t wrapped_mode[sizeof(DisplayAltHead) + sizeof(mode)] = { 0, OD_PKT_DISPLAY_MODE };
        memcpy(wrapped_panel + sizeof(DisplayAltHead), panel, sizeof(panel));
        wrapped_panel[sizeof(DisplayAltHead) + offsetof(DisplayPanelHead, busy_idle_level)] = 1u;
        wrapped_panel[sizeof(wrapped_panel) - 1u] = 0x11u;
        memcpy(wrapped_mode + sizeof(DisplayAltHead), mode, sizeof(mode));
        wrapped_mode[sizeof(DisplayAltHead) + sizeof(DisplayModeHead) + 1u] = 0x34u;
        fx_cfg_ext(&cfg, OD_PKT_DISPLAY_CANDIDATE, probe, sizeof(probe));
        fx_cfg_ext(&cfg, OD_PKT_DISPLAY_ALT, wrapped_panel, sizeof(wrapped_panel));
        fx_cfg_ext(&cfg, OD_PKT_DISPLAY_ALT, wrapped_mode, sizeof(wrapped_mode));
    }
    if (actions.n != 0u) {
        fx_cfg_ext(&cfg, OD_PKT_ACTION_TABLE, actions.p, actions.n);
    }
    fx_cfg_finish(&cfg);
    uint8_t record[OD_CONFIG_STORE_HEADER_SIZE + OD_CONFIG_MAX_SIZE];
    CHECK(od_config_store_save(record, sizeof(record), cfg.b, cfg.n) == OD_CONFIG_STORE_OK);
}

static void check_raw(bool candidates, const char *expected)
{
    store_config(candidates);
    fx_bus_clear();
    CHECK(opendisplay_display_spi_raw_open(false) == 0);
    bool busy;
    const auto *d = &globalConfig.displays[0];

    // Metadata may be queried at any time while the host owns the bus.
    CHECK(od_epd_cfg_load(d, &bus));
    CHECK(od_epd_cfg_busy_idle_level() == 0u);
    fx_busy_level = candidates ? 1 : 0;
    CHECK(opendisplay_display_spi_raw_busy(0u, nullptr, &busy) == 0 && !busy);
    CHECK(od_epd_cfg_load(d, &bus));
    opendisplay_display_spi_raw_close();
    CHECK(!panel_open && pwrmgmState == PWR_OFF);
    if (strcmp(fx_trace, expected) != 0) {
        fprintf(stderr, "%s", fx_trace);
        abort();
    }
}

static void check_raw_upload(bool shared_sd)
{
    const auto *d = &globalConfig.displays[0];
    const uint8_t frame[] = { 1, 2, 3, 4 };
    od_color_geometry_t geometry;
    store_config(false);
    fx_bus_clear();
    fx_busy_level = 0;
    CHECK(opendisplay_display_spi_raw_open(false) == 0);
    // Full START queries the metadata view before it loads the drive settings.
    CHECK(!od_display_partial_available());
    CHECK(od_color_display_geometry(d, d->color_scheme, &geometry) == OD_COLOR_OK);
    unswitched_sd = shared_sd;
    CHECK(od_display_begin_full(&geometry) == OD_DISPLAY_OK);
    if (shared_sd) {
        CHECK(!opendisplay_display_spi_raw_is_open());
    } else {
        bool busy;
        CHECK(opendisplay_display_spi_raw_busy(0u, nullptr, &busy) == 0 && !busy);
    }
    CHECK(od_display_write(0, frame, sizeof(frame)));
    CHECK(od_display_refresh(0u));
    CHECK(strstr(fx_trace, "C 24\nD 01 02 03 04\nC 20\n") != nullptr);
    unswitched_sd = false;
    opendisplay_display_spi_raw_close();
    CHECK(!panel_open && pwrmgmState == PWR_OFF);
}

#if OD_CAP_PANEL_CANDIDATES
static void check_boot_presence()
{
    store_config(true);
    fx_bus_clear();
    const uint32_t start = fx_clock_ms;
    fx_busy_level = 0;
    probe_reads = 0;
    CHECK(!displayBootConfigDriven());
    CHECK(probe_reads == 1 && fx_clock_ms - start >= 2000u && !panel_open);

    const auto *d = &globalConfig.displays[0];
    od_color_geometry_t geometry;
    CHECK(od_color_display_geometry(d, d->color_scheme, &geometry) == OD_COLOR_OK);
    fx_busy_level = 1;
    CHECK(od_display_begin_full(&geometry) == OD_DISPLAY_OK);
    CHECK(probe_reads == 2 && strstr(fx_trace, "C 34\n") != nullptr);
    od_display_abort();
}

static void check_probe_with_raw_open()
{
    store_config(false);
    fx_busy_level = 0;
    CHECK(opendisplay_display_spi_raw_open(false) == 0);
    store_config(true);
    probe_reads = 0;
    fx_bus_clear();
    CHECK(od_epd_cfg_load_for_drive(&globalConfig.displays[0], &bus));
    CHECK(od_epd_cfg_busy_idle_level() == 0u);
    CHECK(panel_open && probe_reads == 0 && fx_trace_n == 0);
    opendisplay_display_spi_raw_close();
    CHECK(od_epd_cfg_load_for_drive(&globalConfig.displays[0], &bus));
    CHECK(od_epd_cfg_busy_idle_level() == 1u && probe_reads == 1);
}
#endif

#if OD_CAP_SLIDESHOW
static uint8_t playable_mask;
static unsigned store_lookups;
static uint8_t queued_slot;
static unsigned led_actions;

void od_action_app_led(uint8_t colour, uint8_t brightness)
{
    CHECK(colour == 0x21u && brightness == 8u);
    ++led_actions;
}
void od_action_app_led_stop() { CHECK(false); }
void od_action_app_buzzer(uint8_t) { CHECK(false); }
bool od_action_app_has_buzzer() { return false; }
bool od_action_app_has_nfc_field() { return false; }
int8_t od_action_app_temperature_c() { return INT8_MIN; }
bool od_action_app_display_slot(uint8_t slot) { return od_display_from_slot_arm(slot); }
uint32_t od_action_app_lock() { return 0u; }
void od_action_app_unlock(uint32_t) {}
void od_action_app_invalidate(bool reset_slideshow)
{
    queued_slot = OD_SLIDESHOW_NONE;
    if (reset_slideshow) {
        od_slideshow_reset();
    }
}

const od_store_info_t *od_store_status()
{
    static const od_store_info_t info = {true, 2u, 0u, 0u, 0u};
    return &info;
}
bool od_store_storing() { return false; }
bool od_xfer_active() { return false; }
bool displaySlotPending() { return false; }
volatile bool epdRefreshInProgress;
void od_flash_store_wake() {}
void od_flash_store_sleep() {}
uint8_t od_store_playable(od_mut_span_t mask)
{
    ++store_lookups;
    mask.p[0] = playable_mask;
    return 2u;
}
bool od_store_slot(uint8_t slot, od_store_slot_t *metadata)
{
    ++store_lookups;
    metadata->state = (playable_mask & (1u << slot)) != 0u ? OD_SLOT_VALID : OD_SLOT_FREE;
    return true;
}
bool od_display_from_slot_arm(uint8_t slot)
{
    if (opendisplay_display_spi_raw_is_open()) return false;
    queued_slot = slot;
    return true;
}
enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    memset(buf, 0, len);
    return OD_HAL_CRYPTO_OK;
}

static void check_raw_slideshow(bool expect_busy)
{
    store_config(false);
    const uint8_t effects[] = {
        OD_ACTION_EFF_DISPLAY_NEXT, OD_ACTION_EFF_DISPLAY_SHUFFLE, OD_ACTION_EFF_DISPLAY_PREV
    };
    for (uint8_t effect : effects) {
        const bool prev = effect == OD_ACTION_EFF_DISPLAY_PREV;
        playable_mask = prev ? 0x03u : 0x02u;
        od_slideshow_reset();
        od_slideshow_note_slot(0u);
        od_slideshow_note_slot(1u);
        od_slideshow_note_refresh(true, 1u, 0u);
        queued_slot = OD_SLIDESHOW_NONE;
        CHECK(opendisplay_display_spi_raw_open(false) == 0);
        if (expect_busy) {
            store_lookups = 0u;
            CHECK(!od_slideshow_step(effect));
            CHECK(store_lookups == 0u && queued_slot == OD_SLIDESHOW_NONE);
        }
        opendisplay_display_spi_raw_close();
        CHECK(od_slideshow_cursor() == 1u);
        CHECK(od_slideshow_step(effect));
        CHECK(queued_slot == (prev ? 0u : 1u));
    }
}

static void check_raw_open_failure()
{
    od_slideshow_note_slot(1u);
    od_slideshow_note_refresh(true, 1u, 0u);
    globalConfig.display_count = 0u;
    CHECK(opendisplay_display_spi_raw_open(false) == -static_cast<int>(OD_ERR_SPI_RAW_NO_CONFIG));
    CHECK(!opendisplay_display_spi_raw_is_open());
    CHECK(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE && od_slideshow_cursor() == 1u);
}

static void check_raw_action_timer()
{
    const uint8_t actions[] = {
        10u, OD_TRIG_HOST, 0u, 0u, 1u, 1u, OD_EFF_LED, 0x21u, 8u, 0u,
        10u, OD_TRIG_TIMER, 1u, 0u, 1u, 1u, OD_ACTION_EFF_DISPLAY_NEXT, 0u, 0u, 0u,
    };
    constexpr uint32_t period = 60000u;
    store_config(false, od_span_make(actions, sizeof actions));
    CHECK(od_cfg_index_build() >= 0);
    od_action_reload(0u);
    CHECK(od_action_stats()->active == 2u);
    playable_mask = 0x03u;
    od_slideshow_note_slot(0u);
    CHECK(opendisplay_display_spi_raw_open(false) == 0);

    od_action_trigger(OD_TRIG_HOST, 0u);
    (void)od_action_service(1u);
    CHECK(led_actions == 1u);

    store_lookups = 0u;
    (void)od_action_service(period);
    CHECK(od_action_stats()->last_trigger == OD_TRIG_TIMER);
    CHECK(od_action_next_delay(period) == period);
    CHECK(store_lookups == 0u && queued_slot == OD_SLIDESHOW_NONE && od_slideshow_cursor() == 0u);

    opendisplay_display_spi_raw_close();
    (void)od_action_service(period + 1u);
    (void)od_action_service(2u * period - 1u);
    CHECK(queued_slot == OD_SLIDESHOW_NONE && od_slideshow_cursor() == 0u);
    (void)od_action_service(2u * period);
    CHECK(queued_slot == 1u && od_slideshow_cursor() == 1u);
}
#endif

int main(int argc, char **argv)
{
    globalConfig.display_count = 1u;
    globalConfig.displays[0] = fx_display(0, 8, 4, OD_COLOR_SCHEME_MONO);
    bus.read_bytes = read_probe;
    if (argc == 2 && strcmp(argv[1], "upload-busy") == 0) {
        check_raw_upload(false);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "upload-sd") == 0) {
        check_raw_upload(true);
        return 0;
    }
#if OD_CAP_SLIDESHOW
    if (argc == 2 && strcmp(argv[1], "raw-identity") == 0) {
        check_raw_slideshow(false);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "raw-slideshow-busy") == 0) {
        check_raw_slideshow(true);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "raw-open-failure") == 0) {
        check_raw_open_failure();
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "raw-action-timer") == 0) {
        check_raw_action_timer();
        return 0;
    }
#endif
    check_raw(false, "RAIL UP\nBUS OPEN\nC 10\nBUS CLOSE\nRAIL DOWN\n");
#if OD_CAP_PANEL_CANDIDATES
    check_raw(true, "RAIL UP\nBUS OPEN\nC 70\nPROBE READ\nBUS CLOSE\nRAIL DOWN\n"
                    "RAIL UP\nBUS OPEN\nC 11\nBUS CLOSE\nRAIL DOWN\n");
    check_boot_presence();
    check_probe_with_raw_open();
#endif
}
