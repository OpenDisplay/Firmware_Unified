/* od_epd_esp -- the ESP32 panel bus under od_epd_cfg: SPI2 for the bytes, GPIO for D/C, CS, RST
 * and BUSY. No panel knowledge: every command comes from the drive packets.
 *
 * One owner of SPI2_HOST for SPI panels. open() (re)initialises the bus every time, because the
 * power-down path parks SCLK/MOSI as plain GPIO and only spi_bus_initialize() routes them back to
 * the peripheral. close() releases it; both are idempotent. */
#ifndef OD_EPD_ESP_H
#define OD_EPD_ESP_H

#include "od_epd_cfg.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct DisplayConfig;

const od_epd_cfg_bus_t *od_epd_esp_bus(void);
/* Main task only: it ticks claim mode and serves the buzzer. */
void od_epd_esp_delay_ms(uint32_t ms);
/* Bus up and pins claimed: D/C, CS, CS2 (when distinct), RST high, BUSY pulled toward
 * od_epd_cfg_busy_idle_level(). False leaves the bus down. */
bool od_epd_esp_open(const struct DisplayConfig *d);
void od_epd_esp_close(void);
bool od_epd_esp_is_open(void);
/* Transfer faults remain latched until the next successful open. */
bool od_epd_esp_faulted(void);
/* Scope transmit failures to one raw CMD or DATA request. */
void od_epd_esp_raw_request(bool active);

#ifdef __cplusplus
}
#endif

#endif /* OD_EPD_ESP_H */
