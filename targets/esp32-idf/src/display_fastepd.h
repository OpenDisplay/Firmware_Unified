/* display_fastepd: the MCU-timed parallel panels (Inkplate, PaperS3) on FastEPD. Reached only
 * through display_native.cpp, and only in builds that define OPENDISPLAY_FASTEPD. */
#ifndef DISPLAY_FASTEPD_H
#define DISPLAY_FASTEPD_H

#include <stdint.h>
#include <stdbool.h>

#if defined(OPENDISPLAY_FASTEPD)

#ifdef __cplusplus
extern "C" {
#endif

bool fastepd_init_failed(void);

#ifdef __cplusplus
}
#endif

void fastepd_epaper_begin(void);
void fastepd_full_update(void);
bool fastepd_setup_refresh(void);
void fastepd_forget_setup(void);
bool fastepd_wait_refresh(int timeout_sec);
void fastepd_sleep_after_refresh(void);

void fastepd_boot_write_row(uint16_t y, const uint8_t* row, unsigned pitch);

void fastepd_direct_write_reset(void);
/* False when the bytes did not land: init failed, or past the end of the frame. */
bool fastepd_direct_write_chunk(const uint8_t* data, uint32_t len);
/** refresh_mode: 0 = REFRESH_FULL, 1 = REFRESH_FAST. */
void fastepd_direct_refresh(int refresh_mode);
void fastepd_direct_sleep(void);
void fastepd_mark_hw_deinitialized(void);

void fastepd_partial_prepare(uint16_t x, uint16_t y, uint16_t w, uint16_t h);
bool fastepd_partial_write_chunk(const uint8_t* data, uint32_t len);
bool fastepd_partial_refresh(int refresh_mode);

/* SPI.end() on the vendor adapter, unless display 0 is a parallel panel. */
void fastepd_release_spi_bus(void);

#endif

#endif
