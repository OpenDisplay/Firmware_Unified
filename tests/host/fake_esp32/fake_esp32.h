/* Host fakes for the ESP-IDF calls the ESP32 native display drivers make (display_it8951.cpp,
 * display_fastepd.cpp). Only what those files use; behaviour is controlled by the test. */
#ifndef FAKE_ESP32_H
#define FAKE_ESP32_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_TIMEOUT 0x107

/* Every 16-bit word the fake SPI device clocks back. */
extern uint16_t fake_esp32_rx_word;
/* Level gpio_get_level() reports for every pin. */
extern int fake_esp32_input_level;
/* Last level written per pin (-1 never written). */
int fake_esp32_pin_level(int pin);
bool fake_esp32_pin_held(int pin);
/* Output level when gpio_hold_dis() was called, or -1 if never released as an output. */
int fake_esp32_output_level_at_release(int pin);
bool fake_esp32_hold_released(int pin);
/* Reset GPIO direction and output latches while preserving held pads. */
void fake_esp32_wake(void);
extern unsigned fake_esp32_gpio_calls;
extern unsigned fake_esp32_gpio_reads;
extern int fake_esp32_pull_at_read;

/* Level writes in order since the last reset. The SD test logs delays with pin -1. */
#define FAKE_ESP32_GPIO_WRITES_MAX 256u
struct fake_esp32_gpio_write { int pin; bool high; uint32_t delay_ms; };
extern struct fake_esp32_gpio_write fake_esp32_gpio_writes[FAKE_ESP32_GPIO_WRITES_MAX];
extern unsigned fake_esp32_gpio_write_count;

/* SPI log since the last reset / log_clear: bulk (pixel) bytes, the first of them, and every
 * 16-bit command/data word. */
#define FAKE_ESP32_BULK_KEEP 64u
#define FAKE_ESP32_WORDS_MAX 4096u
extern uint32_t fake_esp32_bulk_bytes;
extern uint8_t fake_esp32_bulk_first[FAKE_ESP32_BULK_KEEP];
extern uint16_t fake_esp32_words[FAKE_ESP32_WORDS_MAX];
extern uint32_t fake_esp32_word_count;
void fake_esp32_log_clear(void);
/* The mode word of the last DPY_AREA (0x0034) sent, or -1. */
int fake_esp32_last_dpy_mode(void);

/* An IT8951 behind the SPI device, as display_it8951.cpp assumes the E1003's behaves. Off by
 * default: every word reads fake_esp32_rx_word, as above.
 *
 * Memory is 8-bit, pitch w. Loads write the image buffer at LISAR: 4 bpp stores g << 4 with the
 * high nibble the lower x, 8 bpp stores the byte. DPY_AREA reads the image (UP1SR bit 2: one bit
 * per pixel, LSB the lower x, eight pixels per byte of a row) and writes g * 0x11 into the record
 * of the glass, w * h bytes at img_buf - w * h - gap. A separate model of the glass counts a
 * ghost for every refresh with a waveform other than INIT/GC16 whose rectangle's record differs
 * from what the glass shows. EN going low fills the memory with noise. Memory bursts carry each
 * 16-bit word high byte first, so a byte at an even address travels second. A register answer
 * clocked above 16 MHz is the value of the register accessed before (the E1003 does this now and
 * then at 20 MHz, the model always). */
void fake_it8951_enable(int cs_pin, int en_pin, uint16_t w, uint16_t h, uint32_t img_buf,
                        uint32_t gap);
void fake_it8951_disable(void);
uint8_t *fake_it8951_mem(uint32_t addr);   /* NULL out of range */
uint8_t fake_it8951_glass(uint16_t x, uint16_t y);
extern unsigned fake_it8951_busy_reads;
extern unsigned fake_it8951_ghosts;        /* refreshes that drew against a stale record */
extern unsigned fake_it8951_refreshes;
extern unsigned fake_it8951_oob;           /* memory accesses outside the model */
extern unsigned fake_it8951_garbled;       /* refreshes with a UP1SR bit other than 2 changed */

/* Allocations: each block carries guard bytes after its requested size. With no_psram set (until
 * the next reset) a MALLOC_CAP_SPIRAM request fails, as on a board without PSRAM. */
extern bool fake_esp32_no_psram;
size_t fake_esp32_live_blocks(void);
bool fake_esp32_guards_intact(void);
void fake_esp32_reset(void);
extern void (*fake_esp32_delay_hook)(void);

#ifdef __cplusplus
}
#endif
#endif
