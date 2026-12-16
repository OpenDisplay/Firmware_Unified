#include "native_setup.h"

#include <atomic>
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
#include "structs.h"

extern struct od_config globalConfig;

static std::atomic<native_setup_result> result{NATIVE_SETUP_IDLE};
static std::atomic<bool> cancelled;
static int64_t deadline;
static od_setup_screen screen;
static uint32_t screen_code;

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
        } else if (!native_setup_stopped() &&
                   od_boot_screen_render_setup(&globalConfig, screen, screen_code, bootScreenBufs()) &&
                   !native_setup_stopped()) {
            ok = native_setup_refresh();
        }
        if (it) od_it8951_setup_worker(false);
    }
    screen_code = 0;
    result.store(ok && !native_setup_stopped() ? NATIVE_SETUP_COMPLETE : NATIVE_SETUP_FAILED);
    vTaskDelete(nullptr);
}

bool native_setup_start(od_setup_screen kind, uint32_t code, unsigned timeout_ms)
{
    if (result.load() != NATIVE_SETUP_IDLE || !timeout_ms || timeout_ms > 60000 ||
        kind <= OD_SETUP_SCREEN_NORMAL || kind > OD_SETUP_SCREEN_LOW_BATTERY ||
        !globalConfig.display_count || !displayUsesNativeDriver() ||
        !displayBootBitsPerPixel(globalConfig.displays[0].color_scheme)) return false;
    deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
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

void native_setup_cancel()
{
    cancelled.store(true);
}

native_setup_result native_setup_poll()
{
    const auto state = result.load();
    if (state == NATIVE_SETUP_PENDING || state == NATIVE_SETUP_IDLE) return state;
    result.store(NATIVE_SETUP_IDLE);
    return native_setup_stopped() ? NATIVE_SETUP_FAILED : state;
}
