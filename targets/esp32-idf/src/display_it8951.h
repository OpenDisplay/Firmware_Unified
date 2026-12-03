/* od_it8951: the IT8951 controller over SPI, for the ED103TC2 panel on the reTerminal E1003. */
#ifndef DISPLAY_IT8951_H
#define DISPLAY_IT8951_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Waveform modes the controller holds (DPY_AREA's mode word), as numbered on the ED103TC2. */
#define OD_IT8951_WAVE_INIT  0u
#define OD_IT8951_WAVE_DU    1u
#define OD_IT8951_WAVE_GC16  2u
#define OD_IT8951_WAVE_GL16  3u
#define OD_IT8951_WAVE_GLR16 4u
#define OD_IT8951_WAVE_GLD16 5u
#define OD_IT8951_WAVE_A2    6u
#define OD_IT8951_WAVE_DU4   7u
#define OD_IT8951_WAVE_MAX   7u
#define OD_IT8951_WAVE_NONE  0xFFu

/* gray16 is the depth of legacy frames and the boot screen; a drive mode picks its own per
 * stream (od_it8951_stream_begin). */
void od_it8951_set_panel(int mosi, int miso, int sclk, int cs, int busy, int rst,
                        int en, int ite_en, uint16_t width, uint16_t height, bool gray16);
/* Panel mounting and VCOM. Mirrored (ED103TC2) reverses each row; unmirrored (M5Paper ED047TC1)
 * sends gray rows as-is and bit-reverses 1-bit bytes. vcom_mv 0 keeps the controller's stored
 * VCOM. Defaults: mirrored, 1500 mV. Call before od_it8951_epaper_begin(). */
void od_it8951_set_layout(bool mirrored, uint16_t vcom_mv);
/* The next refresh uses this temperature; invalid selects the default. */
void od_it8951_set_temperature(bool valid, int temp_c);
bool od_it8951_init_failed(void);
/* Whether a frame of this depth can be drawn with this waveform: 1-bit needs a width that is a
 * multiple of 8. */
bool od_it8951_accepts(bool gray16, uint8_t waveform);
void od_it8951_epaper_begin(void);
bool od_it8951_wait_refresh(int timeout_sec);
/* Controller and supplies off; its image memory and its record of the glass are lost. */
void od_it8951_sleep(void);
void od_it8951_mark_hw_deinitialized(void);
void od_it8951_release_bus(void);

/* One whole frame, rows top to bottom: 1-bit rows of (w + 7) / 8 bytes, MSB the leftmost pixel,
 * 0 black; 16-gray rows of (w + 1) / 2 bytes, high nibble first, 0 black, 15 white. Rows not
 * delivered load white. Powers the controller up if needed. */
bool od_it8951_stream_begin(bool gray16);
/* False when the bytes did not land: nothing open, or past the end of the frame. Also feeds the
 * load-state and partial streams below. */
bool od_it8951_stream_write(const uint8_t *data, uint32_t len);
/* Close the frame and refresh the whole panel with this waveform; for an od_it8951_rect_begin
 * stream, refresh the rectangle alone. */
void od_it8951_refresh(uint8_t waveform);
/* The same, then the loaded image again with `then` (OD_IT8951_WAVE_NONE: nothing more): INIT
 * then GC16 clears the glass before drawing the frame. */
void od_it8951_refresh_then(uint8_t waveform, uint8_t then);

/* The controller's record of what the glass shows (display_it8951.cpp): the differential
 * waveforms draw against it, and it is lost whenever the controller's supply goes off. Which
 * drive modes need it is the config's to say (0xAE tail FAST). */
/* Its location is known (found on the first whole-frame refresh of this geometry). */
bool od_it8951_state_known(void);
/* It matches the glass now: the controller is up and nothing has cut its supply since the last
 * whole-frame refresh or load-state frame. */
bool od_it8951_state_valid(void);
/* Load-state: one whole frame at this depth, written into the record instead of the image buffer,
 * through od_it8951_stream_write; commit draws nothing. False when the location is unknown. */
bool od_it8951_state_begin(bool gray16);
bool od_it8951_state_commit(void);

/* A rectangle at either depth through od_it8951_stream_write, in rows of the rectangle's width
 * (1-bit: x and w multiples of 8; 16-gray: even). with_old: the stream starts with the
 * rectangle's old plane, which goes into the record. od_it8951_refresh draws it. */
bool od_it8951_rect_begin(uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool gray16,
                          bool with_old);
/* Up to OD_IT8951_RECTS_MAX rectangles ({x, y, w, h}, each as od_it8951_rect_begin takes it,
 * without an old plane) in one stream: each rectangle's rows in turn, in table order.
 * od_it8951_refresh draws each rectangle alone, nothing between them. */
#define OD_IT8951_RECTS_MAX 16u
bool od_it8951_rects_begin(const uint16_t (*rects)[4], uint8_t count, bool gray16);
/* A 0x0076 rectangle: a 1-bit rect_begin with the old plane, so the refresh is DU whether or not
 * the controller was powered off; GC16 when the record's location is unknown. */
bool od_it8951_partial_begin(uint16_t x, uint16_t y, uint16_t w, uint16_t h);
bool od_it8951_partial_refresh(void);

/* Boot screen: rows at the set_panel depth, each once, top to bottom; full_update refreshes with
 * GC16. */
void od_it8951_boot_write_row(uint16_t y, const uint8_t *row, unsigned pitch);
void od_it8951_full_update(void);
void od_it8951_setup_worker(bool active);
bool od_it8951_setup_refresh(void);

#ifdef __cplusplus
}
#endif

#endif /* DISPLAY_IT8951_H */
