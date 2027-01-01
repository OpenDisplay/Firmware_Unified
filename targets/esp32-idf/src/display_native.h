/* display_native: display 0 on a built-in controller driver, selected by 0xB3 (od_controller_esp).
 *
 * IT8951 (display_it8951.cpp, plain ESP-IDF SPI) is in every build. The MCU-timed parallel panels
 * (display_fastepd.cpp) are only in builds that define OPENDISPLAY_FASTEPD; without it a parallel
 * 0xB3 is not a native panel and the display stays command-driven (displayConfigUsesNativeDriver).
 * Every call here acts on whichever of the two display 0 names. */
#ifndef DISPLAY_NATIVE_H
#define DISPLAY_NATIVE_H

#include "od_drive_rect.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool native_init_failed(void);
void native_prepare_hardware(void);
void native_epaper_begin(void);
void native_full_update(void);
bool native_setup_refresh(void);
bool native_wait_refresh(int timeout_sec);
void native_sleep_after_refresh(void);

void native_boot_write_row(uint16_t y, const uint8_t *row, unsigned pitch);
void native_boot_skip_planes(void);

void native_direct_write_reset(void);
/* False when the bytes did not land: init failed, or past the end of the frame. */
bool native_direct_write_chunk(const uint8_t *data, uint32_t len);
/* refresh_mode: 0 = REFRESH_FULL (IT8951 GC16), 1 = REFRESH_FAST (IT8951 DU). */
void native_direct_refresh(int refresh_mode);
void native_direct_sleep(void);
/* The next push fully re-initialises the controller. Call whenever the panel rail is cut. */
void native_mark_hw_deinitialized(void);

/* 0x0076 rectangles: the old plane then the new plane, 1-bit. The IT8951 writes the old plane
 * into its record of the glass, so a rectangle draws with DU after a power cut too. False when
 * the controller is not ready. */
bool native_partial_supported(void);
bool native_partial_prepare(uint16_t x, uint16_t y, uint16_t w, uint16_t h);
bool native_partial_write_chunk(const uint8_t *data, uint32_t len);
bool native_partial_refresh(int refresh_mode);

/* Drive modes on a built-in controller (od_drive_app.h, OD_DRIVE_NATIVE): IT8951 only. A frame of
 * color_scheme MONO or GRAY16, drawn with the controller's waveform number, or taken as its
 * record of the glass for OD_DRIVE_NATIVE_LOAD_STATE. */
bool native_drive_supported(void);
/* The temperature the controller refreshes with, which temp_policy must judge too. */
bool native_drive_temp_c(int *temp_c);
bool native_drive_accepts(uint8_t color_scheme, uint8_t waveform);
/* od_drive_app_native_ready (od_drive_app.h). */
bool native_drive_ready(uint8_t *waveform, bool needs_record, bool prior_claimed,
                        bool may_substitute);
/* A whole frame, or `rect` of the panel (NULL = whole), or with `list` each listed rectangle in
 * turn (`rect` is then their bounding box). */
bool native_drive_begin(uint8_t color_scheme, uint8_t waveform, const od_drive_rect_t *rect,
                        const od_drive_rect_list_t *list);
/* False when the frame did not land. `clear` (OD_DRIVE_NATIVE_NONE: none) is drawn from the
 * same frame before `waveform`. */
bool native_drive_refresh(uint8_t clear, uint8_t waveform);

#ifdef __cplusplus
}
#endif

#endif /* DISPLAY_NATIVE_H */
