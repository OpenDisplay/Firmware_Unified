/* od_action_app on ESP32 -- the effects the 0xB2 action runner can drive here.
 *
 * The LED goes through device_control's LED_ACTIVATE path, so an action flash is displaced by a
 * host LED command like any other run. DISPLAY_SLOT uses the same queue as CMD_FLASH_DISPLAY.
 *
 * BUZZER entries load as inactive too: od_action names a melody by id, and no melody table
 * exists for the id to index. The passive-buzzer press chirp stays on its flag bit for a config
 * without a table.
 */
#include "od_action_app.h"

#include <limits.h>

#include "freertos/FreeRTOS.h"

#include "device_control.h"
#include "display_service.h"
#include "od_action.h"
#include "od_hal_adc.h"
#include "od_flash_app.h"
#include "od_slideshow.h"
#include "od_slideshow_esp.h"

#if OD_CAP_WAKE_ACTION && OD_CAP_SLIDESHOW
#include "nvs.h"
#include "od_log.h"
#include "power_latch.h"

static constexpr const char *kSlideshowNamespace = "od_slideshow";
static constexpr const char *kCursorKey = "cursor";

static esp_err_t readCursor(uint8_t *cursor)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kSlideshowNamespace, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        err = nvs_get_u8(handle, kCursorKey, cursor);
        nvs_close(handle);
    }
    return err;
}

bool slideshowRetainedAtBoot(esp_reset_reason_t reset)
{
    const bool valid = od_slideshow_validate_retained();
    // The bootloader reloads initialized RTC data on every non-deep-sleep reset.
    return reset == ESP_RST_DEEPSLEEP && valid;
}

void slideshowRestoreCursorIfLost(bool retained)
{
    if (retained || od_action_stats()->tables == 0u || !powerLatchConfigured()) return;

    uint8_t cursor = OD_SLIDESHOW_NONE;
    const esp_err_t err = readCursor(&cursor);
    if (err == ESP_OK) {
        od_slideshow_restore(cursor);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        od_log_warn("Slideshow cursor read failed: %s", esp_err_to_name(err));
    }
}

bool slideshowSaveCursor()
{
    const uint8_t cursor = od_slideshow_cursor();
    uint8_t saved = OD_SLIDESHOW_NONE;
    esp_err_t err = readCursor(&saved);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    // Coalesce cursor changes up to rail cut. An absent key already means no cursor.
    if (err == ESP_OK && saved != cursor) {
        nvs_handle_t handle;
        err = nvs_open(kSlideshowNamespace, NVS_READWRITE, &handle);
        if (err == ESP_OK) {
            err = nvs_set_u8(handle, kCursorKey, cursor);
            if (err == ESP_OK) {
                err = nvs_commit(handle);
            }
            nvs_close(handle);
        }
    }
    if (err != ESP_OK) {
        od_log_warn("Slideshow cursor write failed: %s", esp_err_to_name(err));
    }
    return err == ESP_OK;
}
#endif

extern "C" void od_action_app_led(uint8_t colour, uint8_t brightness)
{
    ledActionFlash(colour, brightness);
}

extern "C" void od_action_app_led_stop(void)
{
    ledActionStop();
}

extern "C" bool od_action_app_display_slot(uint8_t slot)
{
    return od_display_from_slot_arm(slot);
}

static portMUX_TYPE s_event_mux = portMUX_INITIALIZER_UNLOCKED;

extern "C" uint32_t od_action_app_lock(void)
{
    portENTER_CRITICAL(&s_event_mux);
    return 0u;
}

extern "C" void od_action_app_unlock(uint32_t key)
{
    (void)key;
    portEXIT_CRITICAL(&s_event_mux);
}

extern "C" void od_action_app_invalidate(bool reset_slideshow)
{
    displayDropPendingSlot();
#if OD_CAP_SLIDESHOW
    if (reset_slideshow) {
        od_slideshow_reset();
    }
#else
    (void)reset_slideshow;
#endif
}

extern "C" void od_action_app_buzzer(uint8_t melody)
{
    (void)melody;
}

extern "C" bool od_action_app_has_buzzer(void)
{
    return false;
}

extern "C" bool od_action_app_has_nfc_field(void)
{
    return false;
}

/* Die temperature, the same source readChipTemperature() reports. The classic ESP32 has no
 * usable sensor, so there temperature entries load as inactive. */
extern "C" int8_t od_action_app_temperature_c(void)
{
    const float c = od_hal_adc_die_temp_c();

    if (c < -128.0f || c > 127.0f) {
        return INT8_MIN;
    }
    return (int8_t)c;
}
