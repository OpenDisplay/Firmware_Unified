#include "native_setup.h"

#include <atomic>
#include <cstring>
#include "touch_input.h"
#include "display_fastepd.h"
#include "od_xfer_app.h"
#include "od_ble_claim_epd.h"
#include "boot_screen.h"
#include "display_native.h"
#include "display_it8951.h"
#include "od_display_esp.h"
#include "display_service.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "od_boot_screen.h"
#include "od_controller_esp.h"
#include "od_slideshow.h"
#include "structs.h"

extern struct od_config globalConfig;

static std::atomic<native_setup_result> result{NATIVE_SETUP_IDLE};
static std::atomic<bool> cancelled;
static int64_t deadline;
static od_setup_screen screen;
static uint32_t screen_code;
static od_bc_panel_job job;
static uint64_t generation, completed;
static bool retired;

static bool render()
{
    if (!job) return od_boot_screen_render_setup(&globalConfig, screen, screen_code, bootScreenBufs());
    if (job >= OD_BC_RESTORE) return writeBootScreenWithQr();
    const auto *bufs = bootScreenBufs();
    for (uint16_t y = 0; y < globalConfig.displays[0].pixel_height; ++y) {
        if (native_setup_stopped()) return false;
        unsigned pitch = od_boot_claim_row(&globalConfig, job, screen_code, y, bufs);
        if (!pitch) return false;
        native_boot_write_row(y, bufs->row, pitch);
    }
    return true;
}

bool native_setup_stopped()
{
    return cancelled.load() || esp_timer_get_time() >= deadline;
}

/* Both drivers block inside the draw itself. Only this task touches them until publication.
 * No task handle is retained: deleting a task mid-transfer would strand CS or DMA. */
static void draw(void *)
{
    const bool it = od_controller_esp()->cls == OD_CTRL_CLASS_IT8951;
    bool ok = false;
    if (!native_setup_stopped()) {
        if (it) od_it8951_setup_worker(true);
        native_epaper_begin();
        if (native_init_failed()) {
            native_mark_hw_deinitialized();
        } else if (!native_setup_stopped() && render() && !native_setup_stopped()) {
            ok = native_setup_refresh();
            completed = esp_timer_get_time() / 1000;
        }
        if (job == OD_BC_CODE) {
            const auto *bufs = bootScreenBufs();
            memset(bufs->row, 0, bufs->row_len);
#ifdef OPENDISPLAY_FASTEPD
            if (!it) fastepd_forget_setup();
#endif
        }
        if (it) od_it8951_setup_worker(false);
    }
    screen_code = 0;
    result.store(ok && !native_setup_stopped() ? NATIVE_SETUP_COMPLETE : NATIVE_SETUP_FAILED);
    vTaskDelete(nullptr);
}

static bool launch(od_setup_screen kind, uint32_t code, int64_t until)
{
    if (result.load() != NATIVE_SETUP_IDLE ||
        kind <= OD_SETUP_SCREEN_NORMAL || kind > OD_SETUP_SCREEN_LOW_BATTERY ||
        !globalConfig.display_count || !displayUsesNativeDriver() ||
        !displayBootBitsPerPixel(globalConfig.displays[0].color_scheme)) return false;
    deadline = until;
    completed = 0;
    screen = kind;
    screen_code = code;
    cancelled.store(false);
    result.store(NATIVE_SETUP_PENDING);
    if (xTaskCreate(draw, "native_setup", 8192, nullptr, 1, nullptr) != pdPASS) {
        screen_code = 0;
        result.store(NATIVE_SETUP_IDLE);
        return false;
    }
    return true;
}

bool native_setup_start(od_setup_screen kind, uint32_t code, unsigned timeout_ms)
{
    return !job && timeout_ms && timeout_ms <= 60000 &&
           launch(kind, code, esp_timer_get_time() + (int64_t)timeout_ms * 1000);
}

void native_setup_cancel()
{
    cancelled.store(true);
}

static native_setup_result consume()
{
    const auto state = result.load();
    if (state == NATIVE_SETUP_PENDING || state == NATIVE_SETUP_IDLE) return state;
    result.store(NATIVE_SETUP_IDLE);
    return native_setup_stopped() ? NATIVE_SETUP_FAILED : state;
}

native_setup_result native_setup_poll()
{
    return job ? NATIVE_SETUP_PENDING : consume();
}

/* The pump owns job and generation until the worker publishes its terminal
 * state. All resources listed in native_setup.h remain leased through drain. */
bool od_claim_app_panel_start(uint64_t gen, od_bc_panel_job next, uint32_t code, uint64_t until)
{
    uint64_t now = esp_timer_get_time() / 1000;
    if (job || result.load() != NATIVE_SETUP_IDLE || !gen || !next ||
        until <= now || until - now > OD_BLE_CLAIM_DEADLINE_MS) return false;
#if OD_CLAIM_NATIVE_PANEL
    if (!displayUsesNativeDriver()) return od_claim_epd_start(gen, next, code, until);
#endif
    if (!displayRailAcquire()) return false;
    od_xfer_app_set_displayed_etag(0u);
#if OD_CAP_SLIDESHOW
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
#endif
    touchSuspendForEpdRefresh();
    job = next;
    generation = gen;
    retired = false;
    bootScreenHoldReadings(job >= OD_BC_RESTORE);
    if (launch(OD_SETUP_SCREEN_CODE, code, (int64_t)until * 1000)) return true;
    bootScreenHoldReadings(false);
    job = OD_BC_IDLE;
    epdSessionForceOff();
    touchResumeAfterEpdRefresh();
    return false;
}

bool od_claim_app_panel_poll(uint64_t gen, od_bc_panel_job current, bool *ok, uint64_t *at)
{
#if OD_CLAIM_NATIVE_PANEL
    if (!job) return od_claim_epd_poll(gen, current, ok, at);
#endif
    if (!job || job != current || gen != generation || retired) return false;
    const auto state = consume();
    if (state == NATIVE_SETUP_PENDING || state == NATIVE_SETUP_IDLE) return false;
    retired = true;
    *ok = state == NATIVE_SETUP_COMPLETE;
    *at = *ok ? completed : esp_timer_get_time() / 1000;
    return true;
}

bool od_claim_app_panel_drain(uint64_t gen, od_bc_panel_job current, bool cancel)
{
#if OD_CLAIM_NATIVE_PANEL
    if (!job) return od_claim_epd_drain(gen, current, cancel);
#endif
    if (!job || job != current || gen != generation) return false;
    if (!retired) {
        if (!cancel) return false;
        native_setup_cancel();
        bool ok;
        uint64_t at;
        if (!od_claim_app_panel_poll(gen, current, &ok, &at)) return false;
    }
    epdSessionForceOff();
    touchResumeAfterEpdRefresh();
    bootScreenHoldReadings(false);
    job = OD_BC_IDLE;
    return true;
}
