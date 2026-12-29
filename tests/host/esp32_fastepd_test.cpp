/* esp32_fastepd_test -- targets/esp32-idf/src/display_fastepd.cpp (parallel panels) on host
 * fakes: the real FastEPD header, fake library bodies (fake_fastepd/) and the fake heap
 * (fake_esp32/), which keeps guard bytes after every block.
 *
 * FastEPD allocates its framebuffer once, at the first initPanel(), for that panel's native
 * size, and cannot re-allocate it. A config write changes the 0xB3 parallel panel or the
 * DisplayConfig size with no reboot, so these cases change them while that buffer exists and
 * check that nothing is written past it, that the wrong panel is never refreshed, and that the
 * driver reports the failure. */
#include "display_fastepd.h"
#include "display_native.h"
#include "display_it8951.h"
#include "native_setup.h"
#include "esp_timer.h"
#include "od_boot_screen.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "display_service.h"
#include "fake_esp32.h"
#include "fake_fastepd.h"
#include "od_controller_esp.h"
#include "od_sensor_sht40.h"
#include "od_slideshow.h"
#include "structs.h"

#include <FastEPD.h>
#include <stdio.h>
#include <string.h>
#include "fastepd_backup.inc"

struct od_config globalConfig;
static struct od_controller_desc g_desc;

const struct od_controller_desc *od_controller_esp(void) { return &g_desc; }
bool od_sensor_sht40_read_temp_c(const struct od_config *, int *) { return false; }
void initOrRestoreWireForOpenDisplay(void) {}
extern "C" void od_hal_gpio_config_output(uint8_t, bool) {}
bool fastepd_driver_used(void) { return true; }
void buzzerService(void) {}
/* The slideshow believes that its picture is on the panel. */
static bool slot_on_panel;
void od_slideshow_note_refresh(bool from_slot, uint8_t, uint32_t) { slot_on_panel = from_slot; }

static unsigned g_checks;
static unsigned g_failures;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond);                \
        }                                                                        \
    } while (0)

static uint8_t g_data[16384];

/* What a CONFIG_WRITE leaves behind: a new 0xB3 parallel panel and DisplayConfig. */
static void config(uint8_t parallel, uint16_t w, uint16_t h, bool gray16)
{
    memset(&g_desc, 0, sizeof g_desc);
    g_desc.cls = OD_CTRL_CLASS_PARALLEL;
    g_desc.parallel_panel = parallel;
    g_desc.default_temp_c = OD_CTRL_TEMP_DEFAULT;
    g_desc.miso_pin = g_desc.en_pin = g_desc.ite_en_pin = OD_CTRL_PIN_NONE;
    g_desc.from_packet = true;
    globalConfig.display_count = 1u;
    globalConfig.displays[0].pixel_width = w;
    globalConfig.displays[0].pixel_height = h;
    globalConfig.displays[0].color_scheme = (uint8_t)(gray16 ? (unsigned)OD_COLOR_SCHEME_GRAY16 : 0u);
}

/* One direct transfer of `bytes` and a full refresh, the way display_service drives it.
 * Returns whether every chunk was accepted (display_service ACKs a chunk only then). */
static bool upload(size_t bytes)
{
    bool all = true;

    fastepd_direct_write_reset();
    memset(g_data, 0x5A, sizeof g_data);
    for (size_t done = 0; done < bytes;) {
        size_t n = bytes - done < sizeof g_data ? bytes - done : sizeof g_data;
        all = fastepd_direct_write_chunk(g_data, (uint32_t)n) && all;
        done += n;
    }
    fastepd_direct_refresh(0);
    return all;
}

static void sleep_panel(void)
{
    fastepd_direct_sleep();
    fastepd_mark_hw_deinitialized();
}

/* Matching config: the frame lands and refreshes. */
static void test_native_size_works(void)
{
    config(OD_CTRL_PARALLEL_M5PAPERS3, 960u, 540u, false);
    fastepd_epaper_begin();
    CHECK(!fastepd_init_failed());
    CHECK(fake_fastepd_init_panel_calls == 1);      /* the buffer from the cold case is kept */

    int before = fake_fastepd_updates;
    CHECK(upload(120u * 540u));
    CHECK(fake_fastepd_updates == before + 1);
    CHECK(fake_esp32_guards_intact());
    CHECK(!fastepd_direct_write_chunk(g_data, 1u));          /* one byte past the frame */

    config(OD_CTRL_PARALLEL_M5PAPERS3, 960u, 540u, true);   /* GRAY16: the whole buffer */
    CHECK(upload(480u * 540u));
    CHECK(!fastepd_init_failed());
    CHECK(fake_esp32_guards_intact());
    sleep_panel();
}

/* 0xB3 now names a different (larger) parallel panel; the 960x540 buffer stays. */
static void test_panel_changes_with_buffer(void)
{
    config(OD_CTRL_PARALLEL_INKPLATE10, 1200u, 825u, true);   /* 600*825 B > 960*540/2 */
    int before = fake_fastepd_updates;
    fastepd_epaper_begin();
    CHECK(fastepd_init_failed());
    CHECK(!upload(600u * 825u));                    /* refused, not swallowed */
    CHECK(fake_esp32_guards_intact());
    CHECK(fake_fastepd_updates == before);          /* the M5PaperS3 bus is never driven */
    CHECK(fake_fastepd_init_panel_calls == 1);      /* and FastEPD is not re-initialised */

    /* Same with the hardware still warm: no begin, straight into a transfer. */
    config(OD_CTRL_PARALLEL_M5PAPERS3, 960u, 540u, false);
    fastepd_epaper_begin();
    CHECK(!fastepd_init_failed());
    config(OD_CTRL_PARALLEL_INKPLATE10, 1200u, 825u, true);
    before = fake_fastepd_updates;
    CHECK(!upload(600u * 825u));
    CHECK(fake_esp32_guards_intact());
    CHECK(fake_fastepd_updates == before);
    CHECK(fastepd_init_failed());
    sleep_panel();
}

/* Same panel id, but the DisplayConfig size is not the panel's. Runs first, so this is the
 * cold begin that allocates the one 960x540 buffer every later case inherits (the FastEPD
 * object is a file-static, as on the device). */
static void test_config_size_differs(void)
{
    config(OD_CTRL_PARALLEL_M5PAPERS3, 1872u, 1404u, false);   /* 234*1404 B > 259200 */
    int before = fake_fastepd_updates;
    fastepd_epaper_begin();
    CHECK(fake_fastepd_init_panel_calls == 1);
    CHECK(fastepd_init_failed());
    CHECK(!upload(234u * 1404u));
    CHECK(fake_esp32_guards_intact());
    CHECK(fake_fastepd_updates == before);

    /* A boot row past the panel's last line. */
    memset(g_data, 0x33, sizeof g_data);
    fastepd_boot_write_row(1000u, g_data, 234u);
    CHECK(fake_esp32_guards_intact());

    /* Back to the native size: usable again, no reboot. */
    config(OD_CTRL_PARALLEL_M5PAPERS3, 960u, 540u, false);
    fastepd_epaper_begin();
    CHECK(!fastepd_init_failed());
    upload(120u * 540u);
    CHECK(fake_fastepd_updates == before + 1);
    CHECK(fake_esp32_guards_intact());
}

/* A parallel controller whose panel id this firmware does not know. The parser ignores such a
 * 0xB3 (od_controller_esp.cpp); this is the driver's own guard: it must not fall back to
 * FastEPD's IT8951 path, which drives hard-coded SPI pins that are parallel data lines here. */
static void test_unknown_parallel_panel(void)
{
    static const uint8_t kPanels[] = { 0u, 4u };
    for (uint8_t panel : kPanels) {
        config(panel, 960u, 540u, false);
        const int before = fake_fastepd_updates;
        fastepd_mark_hw_deinitialized();
        fastepd_epaper_begin();
        CHECK(fake_fastepd_it8951_calls == 0);
        CHECK(fastepd_init_failed());
        CHECK(!upload(120u * 540u));
        CHECK(fake_fastepd_updates == before);
        CHECK(fake_esp32_guards_intact());
    }
}

/* The library keeps the previous picture in the second half of the frame buffer. Copying the
 * picture there must end with the buffer: what follows belongs to another allocation. */
static void test_backup_stays_in_buffer(void)
{
    enum { FRAME = 960 * 540 / 2 };
    static const uint8_t kModes[] = { BB_MODE_1BPP, BB_MODE_2BPP };
    static uint8_t mem[2 * FRAME];

    for (uint8_t mode : kModes) {
        FASTEPDSTATE st = {};
        st.mode = mode;
        st.native_width = 960;
        st.native_height = 540;
        st.pCurrent = mem;
        st.pPrevious = &mem[FRAME / 2];
        memset(mem, 0xA5, sizeof mem);
        memset(mem, 0, FRAME);
        memset(mem, 0x5A, FRAME / 2);
        bbepBackupPlane(&st);
        CHECK(!memcmp(st.pPrevious, mem, 960 * 540 / (mode == BB_MODE_1BPP ? 8 : 4)));
        CHECK(mem[FRAME] == 0xA5 && !memcmp(&mem[FRAME], &mem[FRAME + 1], FRAME - 1));
    }
}

static void test_rejected_rows()
{
    config(OD_CTRL_PARALLEL_M5PAPERS3, 960u, 540u, false);
    fastepd_epaper_begin();
    for (int path = 0; path < 4; ++path) {
        const int backups = fake_backups;
        const int fast = fake_fast_updates;
        static unsigned rejected_waits;
        rejected_waits = 0;
        fake_esp32_delay_hook = [] {
            ++rejected_waits;
            dma_is_done = true;
        };
        fake_reject_dma = true;
        if (path == 0) {
            fastepd_full_update();
        } else if (path == 1 || path == 2) {
            fastepd_direct_refresh(path - 1);
        } else {
            fastepd_partial_prepare(0, 0, 8, 1);
            CHECK(fastepd_partial_write_chunk(g_data, 2));
            CHECK(!fastepd_partial_refresh(1));
        }
        CHECK(!fastepd_wait_refresh(1) && fake_backups == backups);
        fake_esp32_delay_hook = nullptr;
        CHECK(rejected_waits == 0 && dma_is_done && fake_esp32_pin_level(6) == 1);
        CHECK(fake_fast_updates == fast + (path >= 2));
        fake_reject_dma = false;
        sleep_panel();
        fastepd_epaper_begin();
        fastepd_direct_refresh(1);
        CHECK(fastepd_wait_refresh(1) && fake_backups == backups + 1);
        CHECK(fake_fast_updates == fast + (path >= 2));
        fastepd_direct_refresh(1);
        CHECK(fastepd_wait_refresh(1) && fake_fast_updates == fast + (path >= 2) + 1);
    }
    sleep_panel();
}

static void (*worker)(void *);
static bool fail_create, short_frame, cancel_render, fail_spi;
static unsigned waits;
static unsigned busy_after_render;
static bool fail_preload;
static unsigned rows;

static void cancel_row(const spi_transaction_t *t)
{
    if (!(t->flags & SPI_TRANS_USE_TXDATA) && t->tx_buffer && ++rows == 2) native_setup_cancel();
}

static unsigned display_words;
static bool reject_prefix, cancel_on_mode;

static void observe_display_command(const spi_transaction_t *t)
{
    if (!(t->flags & SPI_TRANS_USE_TXDATA)) return;
    if (!display_words && (t->tx_data[0] != 0 || t->tx_data[1] != 0x34)) return;
    ++display_words;
    if (reject_prefix && display_words == 1) fake_esp32_spi_rx_result = ESP_FAIL;
    // DPY_AREA plus four arguments and the mode preamble. HRDY blocks the mode.
    if (!cancel_on_mode && display_words == 10) fake_esp32_input_level = 0;
    if (cancel_on_mode && display_words == 11) native_setup_cancel();
}

static void release_stuck()
{
    if (++waits == 5000) {
        fake_esp32_input_level = 1;
        fake_esp32_spi_rx_result = ESP_OK;
    }
}

int xTaskCreate(void (*task)(void *), const char *, unsigned, void *, unsigned, void **)
{
    if (fail_create) return 0;
    worker = task;
    return pdPASS;
}

void vTaskDelete(void *) { worker = nullptr; }
extern "C" void od_xfer_app_set_displayed_etag(uint32_t etag) { CHECK(!etag); }
static bool rail, suspended, rail_fail;
bool displayRailAcquire() { CHECK(!rail); return rail = !rail_fail; }
void epdSessionForceOff() { CHECK(rail && suspended); rail = false; }
void touchSuspendForEpdRefresh() { CHECK(rail && !suspended); suspended = true; }
void touchResumeAfterEpdRefresh() { CHECK(!rail && suspended); suspended = false; }
bool displayUsesNativeDriver() { return true; }
int displayBootBitsPerPixel(uint8_t) { return 1; }
static od_boot_bufs bufs{g_data, sizeof g_data, nullptr, 0};
const od_boot_bufs *bootScreenBufs() { return &bufs; }

static od_bc_panel_job expected;
unsigned od_boot_claim_row(const od_config *, od_bc_panel_job job, uint32_t code,
                           uint16_t, const od_boot_bufs *)
{
    CHECK(job == expected && code == 123456);
    memset(g_data, 0x55, 120);
    return 120;
}

static bool readings_held;
static unsigned boot_screens;
void bootScreenHoldReadings(bool hold) { readings_held = hold; }
bool writeBootScreenWithQr()
{
    CHECK(readings_held);
    ++boot_screens;
    for (unsigned y = 0; y < globalConfig.displays[0].pixel_height; ++y)
        native_boot_write_row(y, g_data, globalConfig.displays[0].pixel_width / 8);
    return true;
}

static void test_claim_jobs()
{
    config(OD_CTRL_PARALLEL_M5PAPERS3, 960, 540, false);
    uint64_t until = esp_timer_get_time() / 1000 + OD_BLE_CLAIM_DEADLINE_MS;
    bool ok;
    uint64_t at;
    CHECK(!od_claim_app_panel_start(9, OD_BC_CODE, 123456, 1));
    rail_fail = slot_on_panel = true;
    CHECK(!od_claim_app_panel_start(9, OD_BC_CODE, 123456, until));
    CHECK(!rail && !suspended && slot_on_panel);
    rail_fail = false;
    CHECK(od_claim_app_panel_start(9, OD_BC_CODE, 123456, until));
    CHECK(!slot_on_panel);
    CHECK(!od_claim_app_panel_drain(9, OD_BC_CODE, true));
    CHECK(!od_claim_app_panel_start(9, OD_BC_RESTORE, 0, until));
    worker(nullptr);
    CHECK(od_claim_app_panel_drain(9, OD_BC_CODE, true));
    expected = OD_BC_CODE;
    CHECK(od_claim_app_panel_start(10, OD_BC_CODE, 123456, until));
    CHECK(!od_claim_app_panel_poll(10, OD_BC_CODE, &ok, &at));
    CHECK(!od_claim_app_panel_drain(9, OD_BC_CODE, true));
    CHECK(!od_claim_app_panel_drain(10, OD_BC_CLEAR, true));
    worker(nullptr);
    uint64_t after = esp_timer_get_time() / 1000;
    CHECK(native_setup_poll() == NATIVE_SETUP_PENDING);
    CHECK(!od_claim_app_panel_poll(9, OD_BC_CODE, &ok, &at));
    CHECK(od_claim_app_panel_poll(10, OD_BC_CODE, &ok, &at));
    CHECK(ok && at && at < after);
    CHECK(!od_claim_app_panel_poll(10, OD_BC_CODE, &ok, &at));
    CHECK(!od_claim_app_panel_start(10, OD_BC_RESTORE, 0, until));
    CHECK(rail && suspended && !g_data[0]);
    CHECK(od_claim_app_panel_drain(10, OD_BC_CODE, false));
    CHECK(!rail && !suspended && !readings_held && !boot_screens);

    /* The claim ends with the boot screen. The loop reads the sensors for the task. */
    fail_create = true;
    CHECK(!od_claim_app_panel_start(11, OD_BC_RESTORE, 0, until));
    CHECK(!rail && !readings_held);
    fail_create = false;
    CHECK(od_claim_app_panel_start(11, OD_BC_RESTORE, 0, until) && readings_held);
    worker(nullptr);
    CHECK(od_claim_app_panel_poll(11, OD_BC_RESTORE, &ok, &at) && ok && boot_screens == 1);
    CHECK(od_claim_app_panel_drain(11, OD_BC_RESTORE, false));
    CHECK(!rail && !readings_held);
    sleep_panel();
}

bool od_boot_screen_render_setup(const od_config *cfg, od_setup_screen kind, uint32_t code,
                                 const od_boot_bufs *)
{
    CHECK(kind == OD_SETUP_SCREEN_CODE && code == 123456);
    if (fail_preload) fake_esp32_spi_rx_result = ESP_FAIL;
    const auto &d = cfg->displays[0];
    for (unsigned y = 0; y < d.pixel_height - (unsigned)short_frame; ++y)
        native_boot_write_row(y, g_data, d.pixel_width / 8);
    if (cancel_render) native_setup_cancel();
    if (busy_after_render) fake_it8951_busy_reads = busy_after_render;
    if (fail_spi) fake_esp32_spi_fail_tx_at = fake_esp32_spi_tx_attempts + 1;
    return true;
}

static bool start(unsigned timeout = 60000)
{
    return native_setup_start(OD_SETUP_SCREEN_CODE, 123456, timeout);
}

static void drain_dma()
{
    CHECK(native_setup_poll() == NATIVE_SETUP_PENDING);
    CHECK(!start());
    native_setup_cancel();
    if (++waits == 3) dma_is_done = true;
}

static void hold_lut()
{
    if (fake_it8951_refreshes == 2) ++waits;
    if (fake_it8951_busy_reads) {
        CHECK(native_setup_poll() == NATIVE_SETUP_PENDING);
        CHECK(fake_esp32_pin_level(5) == 1);
    }
}

/* Fail the first retry after a busy status. A failed read returns zero data. */
static void fault_lut()
{
    if (fake_it8951_refreshes != 3) return;
    CHECK(native_setup_poll() == NATIVE_SETUP_PENDING);
    fake_esp32_spi_rx_result = ++waits == 1 ? ESP_FAIL : ESP_OK;
}

static void test_setup()
{
    config(OD_CTRL_PARALLEL_M5PAPERS3, 960, 540, false);
    fail_create = true;
    CHECK(!start() && native_setup_poll() == NATIVE_SETUP_IDLE);
    fail_create = false;
    const int before = fake_fastepd_updates;
    CHECK(!start(0) && !start(60001));
    CHECK(start() && !start() && native_setup_poll() == NATIVE_SETUP_PENDING);
    CHECK(fake_fastepd_updates == before);
    native_setup_cancel();
    worker(nullptr);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED);
    CHECK(start(1));
    worker(nullptr);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED);
    cancel_render = true;
    CHECK(start());
    worker(nullptr);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED);
    cancel_render = false;
    short_frame = true;
    CHECK(start());
    worker(nullptr);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED);
    short_frame = false;
    CHECK(fake_fastepd_updates == before);

    dma_is_done = false;
    fake_esp32_delay_hook = drain_dma;
    CHECK(start());
    worker(nullptr);
    fake_esp32_delay_hook = nullptr;
    CHECK(waits == 3 && fake_fastepd_updates == before + 1);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED);
    fake_reject_dma = true;
    waits = 0;
    fake_esp32_delay_hook = drain_dma;
    CHECK(start());
    worker(nullptr);
    fake_esp32_delay_hook = nullptr;
    CHECK(waits == 0 && dma_is_done && fake_esp32_pin_level(6) == 1);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED);
    fake_reject_dma = false;
    fake_fastepd_result = -1;
    CHECK(start());
    worker(nullptr);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED);
    fake_fastepd_result = 0;
    CHECK(start());
    worker(nullptr);
    CHECK(!start());
    native_setup_cancel();
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED);
    CHECK(start());
    worker(nullptr);
    CHECK(native_setup_poll() == NATIVE_SETUP_COMPLETE);
    CHECK(native_setup_poll() == NATIVE_SETUP_IDLE);
    sleep_panel();

    config(0, 64, 16, false);
    g_desc.cls = OD_CTRL_CLASS_IT8951;
    auto &d = globalConfig.displays[0];
    d.cs_pin = 10;
    d.data_pin = 9;
    d.clk_pin = 7;
    d.busy_pin = 13;
    d.reset_pin = 12;
    g_desc.en_pin = 5;
    fake_it8951_enable(10, 5, 64, 16, 0x10000, 16);
    fake_esp32_delay_hook = release_stuck;
    waits = 0;
    fake_esp32_input_level = 0;
    CHECK(start(250));
    worker(nullptr);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED && waits < 200);
    fake_esp32_input_level = 1;
    waits = 0;
    fail_preload = true;
    CHECK(start());
    worker(nullptr);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED && waits < 200);
    fail_preload = false;
    fake_esp32_spi_rx_result = ESP_OK;
    fake_esp32_delay_hook = nullptr;
    fake_it8951_busy_reads = 1000;
    CHECK(start(500));
    worker(nullptr);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED && fake_it8951_busy_reads > 990);
    fake_it8951_busy_reads = 0;
    fake_esp32_spi_observe = cancel_row;
    CHECK(start());
    worker(nullptr);
    fake_esp32_spi_observe = nullptr;
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED && rows == 2);
    CHECK(fake_it8951_refreshes == 0 && fake_esp32_pin_level(10) == 0);
    CHECK(fake_esp32_pin_level(12) == 0 && fake_esp32_pin_level(5) == 0);
    fake_esp32_spi_observe = observe_display_command;
    fake_esp32_delay_hook = release_stuck;
    for (int i = 0; i < 2; ++i) {
        reject_prefix = i != 0;
        waits = display_words = 0;
        CHECK(start(1500));
        worker(nullptr);
        CHECK(native_setup_poll() == NATIVE_SETUP_FAILED && waits < 5000);
        CHECK(display_words == (reject_prefix ? 1u : 10u));
        CHECK(fake_it8951_refreshes == 0 && fake_esp32_pin_level(10) == 0);
        CHECK(fake_esp32_pin_level(12) == 0 && fake_esp32_pin_level(5) == 0);
        fake_esp32_input_level = 1;
        fake_esp32_spi_rx_result = ESP_OK;
    }
    fake_esp32_spi_observe = nullptr;
    fake_esp32_delay_hook = nullptr;
    g_data[0] = 0x01;
    fake_esp32_word_count = 0;
    CHECK(start());
    worker(nullptr);
    CHECK(native_setup_poll() == NATIVE_SETUP_COMPLETE && fake_it8951_refreshes == 1);
    CHECK(!od_it8951_state_known());
    CHECK(fake_esp32_word_count <= FAKE_ESP32_WORDS_MAX);
    for (unsigned i = 0; i < fake_esp32_word_count && i < FAKE_ESP32_WORDS_MAX; ++i)
        CHECK(fake_esp32_words[i] != 0x0012u); /* MEM_BST_RD_T */
    native_direct_sleep();
    fail_spi = true;
    CHECK(start());
    worker(nullptr);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED && fake_it8951_refreshes == 1);
    native_direct_sleep();
    fail_spi = false;
    waits = 0;
    busy_after_render = 2000;
    fake_esp32_delay_hook = hold_lut;
    CHECK(start());
    worker(nullptr);
    fake_esp32_delay_hook = nullptr;
    CHECK(waits > 0 && fake_it8951_busy_reads == 0);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED);
    native_direct_sleep();
    waits = 0;
    busy_after_render = 1;
    fake_esp32_delay_hook = fault_lut;
    CHECK(start());
    worker(nullptr);
    fake_esp32_delay_hook = nullptr;
    CHECK(waits >= 2 && fake_esp32_spi_rx_result == ESP_OK);
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED);
    native_direct_sleep();
    reject_prefix = false;
    cancel_on_mode = true;
    display_words = 0;
    fake_esp32_spi_observe = observe_display_command;
    busy_after_render = 3;
    CHECK(start());
    worker(nullptr);
    fake_esp32_spi_observe = nullptr;
    CHECK(native_setup_poll() == NATIVE_SETUP_FAILED);
    CHECK(fake_it8951_refreshes == 4 && fake_it8951_busy_reads == 0);
    native_direct_sleep();
    fake_it8951_disable();
}

int main(void)
{
    fake_esp32_reset();
    test_config_size_differs();
    test_native_size_works();
    test_panel_changes_with_buffer();
    test_unknown_parallel_panel();
    test_backup_stays_in_buffer();
    test_rejected_rows();
    test_claim_jobs();
    test_setup();
    printf("esp32_fastepd: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
