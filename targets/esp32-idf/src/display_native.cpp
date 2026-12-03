/* See display_native.h. */
#include "display_native.h"

#include "display_it8951.h"
#include "display_service.h"
#include "od_controller_esp.h"
#include "od_drive_app.h"
#include "od_esp_gpio_range.h"
#include "od_hal_gpio.h"
#include "od_log.h"
#include "od_sensor_sht40.h"
#include "od_slideshow.h"
#include "structs.h"
#if defined(OPENDISPLAY_FASTEPD)
#include "display_fastepd.h"
#endif

extern struct od_config globalConfig;

/* E1003 wiring, kept for any pin the config leaves unset. */
static int8_t s_mosi = 9;
static int8_t s_miso = 8;
static int8_t s_sclk = 7;
static int8_t s_cs = 10;
static int8_t s_rst = 12;
static int8_t s_busy = 13;

static bool is_it8951(void) {
    return globalConfig.display_count > 0 && od_controller_esp()->cls == OD_CTRL_CLASS_IT8951;
}

static int pin_or_previous(uint8_t pin, int8_t &previous) {
    if (pin == OD_PIN_UNUSED) return previous;
    if (od_esp_gpio_in_range(pin)) previous = static_cast<int8_t>(pin);
    return pin;
}

/* A board can name its own supply pins in 0x01. They may supply more than the panel, on the Seeed
 * EE03 its sensor too, so they stay on until deep sleep. The pins of 0xB3, which is the same for every
 * board with this panel, are something else there. A power latch uses the two fields for itself. */
static bool board_supply_on(void) {
    const auto &sys = globalConfig.system_config;
    if ((sys.device_flags & (OD_DEVICE_FLAG_PWR_LATCH | OD_DEVICE_FLAG_PWR_LATCH_DFF)) != 0u) return false;
    const uint8_t pins[] = {sys.pwr_pin_2, sys.pwr_pin_3};
    bool named = false;
    for (const uint8_t pin : pins) {
        if (pin == 0u || !od_esp_gpio_in_range(pin) || !GPIO_IS_VALID_OUTPUT_GPIO(pin)) continue;
        od_hal_gpio_config_output(pin, true);
        named = true;
    }
    return named;
}

/* 4 bpp when 0xB3 says GRAY16 or the scheme is GRAY16; 1 bpp otherwise. */
static bool it8951_gray16(const struct DisplayConfig &d) {
    return (od_controller_esp()->flags & OD_CTRL_FLAG_GRAY16) != 0u ||
           d.color_scheme == OD_COLOR_SCHEME_GRAY16;
}

/* Pins, mounting, VCOM and geometry, from the config each time: a CONFIG_WRITE can change any. */
static void it8951_load(void) {
    const struct DisplayConfig &d = globalConfig.displays[0];
    const struct od_controller_desc *c = od_controller_esp();
    const bool own = board_supply_on();
    od_it8951_set_layout((c->flags & OD_CTRL_FLAG_MIRRORED) != 0u, c->vcom_mv);
    od_it8951_set_panel(pin_or_previous(d.data_pin, s_mosi), pin_or_previous(c->miso_pin, s_miso),
                        pin_or_previous(d.clk_pin, s_sclk), pin_or_previous(d.cs_pin, s_cs),
                        pin_or_previous(d.busy_pin, s_busy), pin_or_previous(d.reset_pin, s_rst),
                        own || c->en_pin == OD_CTRL_PIN_NONE ? -1 : c->en_pin,
                        own || c->ite_en_pin == OD_CTRL_PIN_NONE ? -1 : c->ite_en_pin,
                        d.pixel_width, d.pixel_height, it8951_gray16(d));
}

/* The SHT4x when 0xB3 says the board has one, else 0xB3's default; false when neither. */
static bool it8951_temp_c(int *temp_c) {
    const struct od_controller_desc *c = od_controller_esp();

    if ((c->flags & OD_CTRL_FLAG_TEMP_SENSOR) != 0u &&
        od_sensor_sht40_read_temp_c(&globalConfig, temp_c)) {
        return true;
    }
    if (c->default_temp_c != OD_CTRL_TEMP_DEFAULT) {
        *temp_c = c->default_temp_c;
        return true;
    }
    return false;
}

static void it8951_update_temperature(void) {
    int temp_c = 0;
    const bool valid = it8951_temp_c(&temp_c);

    od_it8951_set_temperature(valid, temp_c);
}

/* The parallel branch of each call: FastEPD where the build has it, nothing otherwise (no
 * parallel panel reaches here then, see display_native.h). */
#if defined(OPENDISPLAY_FASTEPD)
#define PARALLEL(call) call
#define PARALLEL_OR(call, otherwise) call
#else
#define PARALLEL(call) ((void)0)
#define PARALLEL_OR(call, otherwise) (otherwise)
#endif

extern "C" {

bool native_init_failed(void) {
    return is_it8951() ? od_it8951_init_failed() : PARALLEL_OR(fastepd_init_failed(), true);
}

void native_prepare_hardware(void) {
    if (is_it8951()) { it8951_load(); return; }
}

void native_epaper_begin(void) {
    if (is_it8951()) { it8951_load(); od_it8951_epaper_begin(); return; }
    PARALLEL(fastepd_epaper_begin());
}

void native_full_update(void) {
#if OD_CAP_SLIDESHOW
    od_slideshow_note_refresh(false, OD_SLIDESHOW_NONE, 0u);
#endif
    if (is_it8951()) { it8951_update_temperature(); od_it8951_full_update(); return; }
    PARALLEL(fastepd_full_update());
}

bool native_setup_refresh(void) {
    if (is_it8951()) {
        it8951_update_temperature();
        return od_it8951_setup_refresh();
    }
    return PARALLEL_OR(fastepd_setup_refresh(), false);
}

bool native_wait_refresh(int timeout_sec) {
    if (is_it8951()) return od_it8951_wait_refresh(timeout_sec);
    return PARALLEL_OR(fastepd_wait_refresh(timeout_sec), false);
}

void native_sleep_after_refresh(void) {
    if (is_it8951()) { od_it8951_sleep(); return; }
    PARALLEL(fastepd_sleep_after_refresh());
}

void native_boot_write_row(uint16_t y, const uint8_t *row, unsigned pitch) {
    if (is_it8951()) { od_it8951_boot_write_row(y, row, pitch); return; }
    PARALLEL(fastepd_boot_write_row(y, row, pitch));
}

void native_boot_skip_planes(void) {}

void native_direct_write_reset(void) {
    if (is_it8951()) { (void)od_it8951_stream_begin(it8951_gray16(globalConfig.displays[0])); return; }
    PARALLEL(fastepd_direct_write_reset());
}

bool native_direct_write_chunk(const uint8_t *data, uint32_t len) {
    if (is_it8951()) return od_it8951_stream_write(data, len);
    return PARALLEL_OR(fastepd_direct_write_chunk(data, len), false);
}

void native_direct_refresh(int refresh_mode) {
    if (is_it8951()) {
        /* FAST draws against the controller's record of the glass, which a legacy upload has no
         * way to resend: without it the frame is a full one. */
        const bool fast = refresh_mode == 1 && od_it8951_state_valid();

        if (refresh_mode == 1 && !fast) {
            od_log_info("it8951: FAST runs GC16, the controller does not know what the glass shows");
        }
        it8951_update_temperature();
        od_it8951_refresh(fast ? OD_IT8951_WAVE_DU : OD_IT8951_WAVE_GC16);
        return;
    }
    PARALLEL(fastepd_direct_refresh(refresh_mode));
}

void native_direct_sleep(void) {
    if (is_it8951()) { od_it8951_sleep(); return; }
    PARALLEL(fastepd_direct_sleep());
}

void native_mark_hw_deinitialized(void) {
    if (is_it8951()) { od_it8951_mark_hw_deinitialized(); return; }
    PARALLEL(fastepd_mark_hw_deinitialized());
}

bool native_partial_prepare(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    if (is_it8951()) { it8951_load(); return od_it8951_partial_begin(x, y, w, h); }
    PARALLEL(fastepd_partial_prepare(x, y, w, h));
    return PARALLEL_OR(true, false);
}

bool native_partial_write_chunk(const uint8_t *data, uint32_t len) {
    if (is_it8951()) return od_it8951_stream_write(data, len);
    return PARALLEL_OR(fastepd_partial_write_chunk(data, len), false);
}

bool native_partial_refresh(int refresh_mode) {
    if (is_it8951()) {
        (void)refresh_mode;
        it8951_update_temperature();
        return od_it8951_partial_refresh();
    }
    return PARALLEL_OR(fastepd_partial_refresh(refresh_mode), false);
}

bool native_partial_supported(void) {
    return true;
}

bool native_drive_supported(void) {
    return is_it8951();
}

bool native_drive_temp_c(int *temp_c) {
    return is_it8951() && it8951_temp_c(temp_c);
}

bool native_drive_accepts(uint8_t color_scheme, uint8_t waveform) {
    if (!is_it8951()) return false;
    it8951_load();
    if (color_scheme != OD_COLOR_SCHEME_GRAY16 && color_scheme != OD_COLOR_SCHEME_MONO) return false;
    if (waveform == OD_DRIVE_NATIVE_LOAD_STATE) {
        return od_it8951_state_known() &&
               od_it8951_accepts(color_scheme == OD_COLOR_SCHEME_GRAY16, OD_IT8951_WAVE_INIT);
    }
    return od_it8951_accepts(color_scheme == OD_COLOR_SCHEME_GRAY16, waveform);
}

bool native_drive_ready(uint8_t *waveform, bool needs_record, bool prior_claimed,
                        bool may_substitute) {
    if (!is_it8951() || !needs_record || od_it8951_state_valid()) return true;
    if (!may_substitute || (prior_claimed && od_it8951_state_known())) return false;
    *waveform = OD_IT8951_WAVE_GC16;
    return true;
}

bool native_drive_begin(uint8_t color_scheme, uint8_t waveform, const od_drive_rect_t *rect,
                        const od_drive_rect_list_t *list) {
    static_assert(OD_IT8951_RECTS_MAX >= OD_DRIVE_RECT_LIST_MAX, "IT8951 holds every list");
    if (!is_it8951()) return false;
    it8951_load();
    const bool gray16 = color_scheme == OD_COLOR_SCHEME_GRAY16;
    if (list != nullptr) {
        uint16_t r[OD_IT8951_RECTS_MAX][4];
        for (uint8_t i = 0; i < list->count && i < OD_IT8951_RECTS_MAX; i++) {
            r[i][0] = list->r[i].x;
            r[i][1] = list->r[i].y;
            r[i][2] = list->r[i].w;
            r[i][3] = list->r[i].h;
        }
        return waveform != OD_DRIVE_NATIVE_LOAD_STATE &&
               od_it8951_rects_begin(r, list->count, gray16);
    }
    if (rect != nullptr) {
        return waveform != OD_DRIVE_NATIVE_LOAD_STATE &&
               od_it8951_rect_begin(rect->x, rect->y, rect->w, rect->h, gray16, false);
    }
    return waveform == OD_DRIVE_NATIVE_LOAD_STATE ? od_it8951_state_begin(gray16)
                                                  : od_it8951_stream_begin(gray16);
}

bool native_drive_refresh(uint8_t clear, uint8_t waveform) {
    if (!is_it8951()) return false;
    if (waveform == OD_DRIVE_NATIVE_LOAD_STATE) return od_it8951_state_commit();
    it8951_update_temperature();
    if (clear == OD_DRIVE_NATIVE_NONE) {
        od_it8951_refresh(waveform);
    } else {
        od_it8951_refresh_then(clear, waveform);
    }
    return true;
}

} // extern "C"

/* The panel SPI bus release before deep sleep (display_service.h). The IT8951 owns its own
 * spi_master device; the parallel driver never takes SPI; the FastEPD adapter's SPI object is
 * released by display_fastepd.cpp, which owns it. SPI panels on od_display release their bus in
 * od_epd_esp_close(). */
void displayReleaseSpiBus(void) {
    if (is_it8951()) {
        od_it8951_release_bus();
        return;
    }
    PARALLEL(fastepd_release_spi_bus());
}
