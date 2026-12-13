/* Physical recovery hooks for the soldered SPI NOR on the XIAO module. */
#include "od_raw_nor_nrf52840.h"

#include <string.h>

#include "od_flash_nor.h"
#include "od_hal_time.h"
#include "od_raw_recovery.h"

#define MODULE_NOR_CAPACITY (2u * 1024u * 1024u)
#define MODULE_NOR_MEDIUM 1u
#define MODULE_NOR_ERASE_WAIT_MS 400u
#define MODULE_NOR_PROGRAM_WAIT_MS 20u

static const od_hal_spi_pins_t *s_pins;
static od_raw_media_t s_media;
static bool s_initialized;
static bool s_lost;

static bool owned(void)
{
    return od_nrf52840_nor_bus_owned() && s_pins != NULL;
}

static bool filled(const uint8_t *bytes, size_t len, uint8_t value)
{
    for (size_t i = 0; i < len; ++i) {
        if (bytes[i] != value) {
            return false;
        }
    }
    return true;
}

static bool jedec_matches(void)
{
    const uint8_t cmd = 0x9Fu;
    const uint8_t expected[] = {0x85u, 0x60u, 0x15u};
    uint8_t actual[sizeof expected];

    return od_hal_spi_xfer(&cmd, sizeof cmd, actual, sizeof actual) == OD_HAL_SPI_OK &&
           memcmp(actual, expected, sizeof actual) == 0;
}

static bool read_serial(uint8_t serial[OD_RAW_ID_SIZE])
{
    /* Seeed's P25Q16H-UXH-IR datasheet, section 10.41 and figure 10-42.
     * 4Bh, four dummy bytes, then the 128-bit factory UID under one CS assertion. */
    static const uint8_t cmd[] = {0x4Bu, 0u, 0u, 0u, 0u};

    return od_hal_spi_xfer(cmd, sizeof cmd, serial, OD_RAW_ID_SIZE) == OD_HAL_SPI_OK;
}

bool od_raw_app_acquire(void)
{
    const od_hal_spi_pins_t *pins = od_nrf52840_nor_claim();
    if (pins == NULL) {
        return false;
    }
    s_pins = pins;
    s_initialized = false;
    s_lost = false;
    s_media = (od_raw_media_t){0};
    return true;
}

void od_raw_app_release(void)
{
    if (owned()) {
        if (s_initialized) {
            od_flash_nor_deinit();
        }
        s_pins = NULL;
        od_nrf52840_nor_bus_release();
    }
}

od_raw_media_t od_raw_app_probe(void)
{
    od_raw_media_t media = {0};
    uint8_t confirm[OD_RAW_ID_SIZE];

    if (!owned() || s_lost) {
        return media;
    }
    if (!s_initialized) {
        od_flash_nor_info_t nor;
        s_initialized = true;
        if (!od_flash_nor_init(s_pins, &nor) || nor.size_bytes != MODULE_NOR_CAPACITY) {
            goto lost;
        }
    }
    /* The recovery region is the same whole NOR used by the raw store. No settings,
     * bootloader or config share this medium. Only the module soldered to this route
     * can establish continuity. The board ID is the full 64-bit FICR DEVICEID. */
    if (!od_nrf52840_nor_board_id(media.board) ||
        filled(media.board, 8u, 0u) || filled(media.board, 8u, 0xFFu) ||
        !od_flash_nor_ready() || !jedec_matches() ||
        !read_serial(media.serial) || !read_serial(confirm) ||
        memcmp(media.serial, confirm, sizeof confirm) != 0 || !jedec_matches()) {
        goto lost;
    }
    media.proof = filled(media.serial, sizeof media.serial, 0u) ||
                  filled(media.serial, sizeof media.serial, 0xFFu) ?
                  OD_RAW_MEDIA_ORDINARY_ONLY : OD_RAW_MEDIA_IDENTIFIED;
    media.medium = MODULE_NOR_MEDIUM;
    media.length = MODULE_NOR_CAPACITY;
    media.capacity = MODULE_NOR_CAPACITY;
    /* This fixed soldered route has no runtime rewiring. A power cycle drops the lease. */
    media.continuity = 1u;
    media.fixed = true;

    if (s_media.proof != OD_RAW_MEDIA_UNPROVEN &&
        (memcmp(s_media.serial, media.serial, sizeof media.serial) != 0 ||
         memcmp(s_media.board, media.board, sizeof media.board) != 0)) {
        goto lost;
    }
    s_media = media;
    return media;

lost:
    s_lost = true;
    return (od_raw_media_t){0};
}

static bool range_valid(uint32_t address, size_t length)
{
    return owned() && !s_lost && s_media.proof != OD_RAW_MEDIA_UNPROVEN &&
           length != 0u && address >= s_media.start && address - s_media.start < s_media.length &&
           length <= s_media.length - (address - s_media.start);
}

bool od_raw_app_read(uint32_t address, od_mut_span_t bytes)
{
    if (!od_mut_span_valid(bytes) || !range_valid(address, bytes.n)) {
        return false;
    }
    return od_flash_nor_ready() && od_flash_nor_read(address, bytes.p, bytes.n);
}

static bool ready_wait(uint32_t timeout_ms)
{
    const uint32_t start = od_hal_uptime_ms();
    do {
        if (!owned()) {
            return false;
        }
        if (od_flash_nor_ready()) {
            return true;
        }
        od_nrf52840_nor_yield();
    } while (od_hal_uptime_ms() - start < timeout_ms);
    return owned() && od_flash_nor_ready();
}

bool od_raw_app_erase_sector(uint32_t address)
{
    return range_valid(address, OD_NOR_SECTOR_SIZE) && address % OD_NOR_SECTOR_SIZE == 0u &&
           od_flash_nor_ready() && od_flash_nor_erase_sector(address) &&
           ready_wait(MODULE_NOR_ERASE_WAIT_MS);
}

bool od_raw_app_program_page(uint32_t address, od_span_t bytes)
{
    return od_span_valid(bytes) && range_valid(address, bytes.n) &&
           bytes.n <= OD_NOR_PAGE_SIZE - address % OD_NOR_PAGE_SIZE &&
           od_flash_nor_ready() && od_flash_nor_program_page(address, bytes.p, bytes.n) &&
           ready_wait(MODULE_NOR_PROGRAM_WAIT_MS);
}

void od_raw_app_service(void)
{
    if (owned()) {
        od_nrf52840_nor_yield();
    }
}
