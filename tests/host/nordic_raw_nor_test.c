#include <assert.h>
#include <string.h>

#include "od_flash_nor.h"
#include "od_hal_time.h"
#include "od_raw_nor_nrf52840.h"
#include "od_raw_recovery.h"

static const od_hal_spi_pins_t pins = {.mosi = 0x14, .miso = 0x18, .sck = 0x15, .cs = 0x19};
static uint8_t serial[OD_RAW_ID_SIZE] = {0x12, 0x34, 0x56, 0x78};
static uint8_t manufacturer = 0x85;
static bool bus_claimed;
static bool denied;
static bool bad_board;
static bool unstable_serial;
static bool read_fails;
static bool in_transaction;
static unsigned serial_reads;
static unsigned reads;
static unsigned erases;
static unsigned programs;
static unsigned yields;
static unsigned busy_polls;
static unsigned mutation_busy_polls = 3u;

const od_hal_spi_pins_t *od_nrf52840_nor_claim(void)
{
    if (bus_claimed || denied) {
        return NULL;
    }
    bus_claimed = true;
    return &pins;
}

bool od_nrf52840_nor_bus_owned(void)
{
    return bus_claimed;
}

void od_nrf52840_nor_bus_release(void)
{
    bus_claimed = false;
}

bool od_nrf52840_nor_board_id(uint8_t id[8])
{
    memset(id, bad_board ? 0xFF : 0x95, 8);
    return true;
}

void od_nrf52840_nor_yield(void)
{
    ++yields;
}

uint32_t od_hal_uptime_ms(void)
{
    return yields;
}

void od_hal_delay_us(uint32_t us)
{
    (void)us;
}

int od_hal_spi_open(const od_hal_spi_pins_t *actual)
{
    assert(bus_claimed && actual == &pins);
    return OD_HAL_SPI_OK;
}

void od_hal_spi_close(void)
{
    assert(bus_claimed && !in_transaction);
}

int od_hal_spi_begin(void)
{
    assert(bus_claimed && !in_transaction);
    in_transaction = true;
    return OD_HAL_SPI_OK;
}

int od_hal_spi_cont(const uint8_t *tx, uint32_t len)
{
    assert(bus_claimed && in_transaction && len != 0u && tx != NULL);
    if (tx[0] == 0x02 && len == 4u) {
        ++programs;
        busy_polls = mutation_busy_polls;
    }
    return OD_HAL_SPI_OK;
}

int od_hal_spi_end(void)
{
    assert(bus_claimed && in_transaction);
    in_transaction = false;
    return OD_HAL_SPI_OK;
}

int od_hal_spi_xfer(const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
    assert(bus_claimed && !in_transaction && tx_len > 0u);
    switch (tx[0]) {
    case 0x9F: {
        const uint8_t jedec[] = {manufacturer, 0x60, 0x15};
        assert(tx_len == 1u && rx_len == sizeof jedec);
        memcpy(rx, jedec, sizeof jedec);
        break;
    }
    case 0x4B: {
        static const uint8_t command[] = {0x4B, 0, 0, 0, 0};
        assert(tx_len == sizeof command && memcmp(tx, command, sizeof command) == 0);
        assert(rx_len == sizeof serial);
        memcpy(rx, serial, sizeof serial);
        if (unstable_serial && serial_reads % 2u == 0u) {
            rx[0] ^= 1u;
        }
        ++serial_reads;
        break;
    }
    case 0x05:
        assert(tx_len == 1u && rx_len == 1u);
        rx[0] = busy_polls != 0u;
        if (busy_polls != 0u) {
            --busy_polls;
        }
        break;
    case 0x03:
        assert(tx_len == 4u && rx_len > 0u);
        if (read_fails) {
            return OD_HAL_SPI_EIO;
        }
        memset(rx, (int)++reads, rx_len);
        break;
    case 0x20:
        assert(tx_len == 4u && rx_len == 0u);
        ++erases;
        busy_polls = mutation_busy_polls;
        break;
    case 0x06:
    case 0xAB:
    case 0xB9:
        assert(tx_len == 1u && rx_len == 0u);
        break;
    default:
        assert(false);
    }
    return OD_HAL_SPI_OK;
}

int main(void)
{
    const uint32_t end = 2u * 1024u * 1024u;
    uint8_t buf[8] = {0};
    od_span_t in = od_span_make(buf, sizeof buf);
    od_mut_span_t out = od_mut_span_make(buf, sizeof buf);

    denied = true;
    assert(!od_raw_app_acquire());
    assert(od_raw_app_probe().proof == OD_RAW_MEDIA_UNPROVEN);
    denied = false;
    assert(od_raw_app_acquire());
    assert(!od_raw_app_acquire());
    assert(!od_raw_app_erase_sector(0u));
    const od_raw_media_t media = od_raw_app_probe();
    assert(media.proof == OD_RAW_MEDIA_IDENTIFIED && media.fixed && media.continuity != 0u);
    assert(media.start == 0u && media.length == end && media.capacity == end && media.medium != 0u);
    assert(memcmp(media.serial, serial, sizeof serial) == 0 && serial_reads == 2u);
    assert(media.board[0] == 0x95u && media.board[7] == 0x95u && media.board[8] == 0u);
    assert(!od_raw_app_read(UINT32_MAX, out));
    assert(!od_raw_app_read(end - 7u, out));
    assert(!od_raw_app_read(0u, od_mut_span_make(NULL, 8u)));
#if SIZE_MAX > UINT32_MAX
    assert(!od_raw_app_read(0u, od_mut_span_make(buf, (size_t)UINT32_MAX + 9u)));
#endif
    assert(!od_raw_app_erase_sector(1u));
    assert(!od_raw_app_erase_sector(end));
    assert(!od_raw_app_program_page(OD_NOR_PAGE_SIZE - 7u, in));
    assert(erases == 0u && programs == 0u && reads == 0u);
    assert(od_raw_app_read(end - sizeof buf, out) && buf[0] == 1u);
    assert(od_raw_app_read(end - sizeof buf, out) && buf[0] == 2u);
    assert(od_raw_app_erase_sector(end - OD_NOR_SECTOR_SIZE) && erases == 1u);
    assert(od_raw_app_program_page(end - sizeof buf, in) && programs == 1u && yields == 6u);
    serial[0] ^= 1u;
    assert(od_raw_app_probe().proof == OD_RAW_MEDIA_UNPROVEN);
    assert(!od_raw_app_read(0u, out) && !od_raw_app_erase_sector(0u));
    od_raw_app_release();
    assert(!od_raw_app_read(0u, out));

    memset(serial, 0xFF, sizeof serial);
    assert(od_raw_app_acquire());
    assert(od_raw_app_probe().proof == OD_RAW_MEDIA_ORDINARY_ONLY);
    read_fails = true;
    assert(!od_raw_app_read(0u, out));
    assert(od_raw_app_probe().proof == OD_RAW_MEDIA_ORDINARY_ONLY);
    read_fails = false;
    assert(od_raw_app_read(0u, out));
    od_raw_app_release();

    manufacturer = 0xEF;
    const unsigned prior_serial_reads = serial_reads;
    assert(od_raw_app_acquire());
    assert(od_raw_app_probe().proof == OD_RAW_MEDIA_UNPROVEN);
    assert(serial_reads == prior_serial_reads);
    od_raw_app_release();
    manufacturer = 0x85;

    bad_board = true;
    assert(od_raw_app_acquire());
    assert(od_raw_app_probe().proof == OD_RAW_MEDIA_UNPROVEN);
    od_raw_app_release();
    bad_board = false;

    unstable_serial = true;
    assert(od_raw_app_acquire());
    assert(od_raw_app_probe().proof == OD_RAW_MEDIA_UNPROVEN);
    od_raw_app_release();
    unstable_serial = false;

    assert(od_raw_app_acquire());
    assert(od_raw_app_probe().proof == OD_RAW_MEDIA_ORDINARY_ONLY);
    mutation_busy_polls = 500u;
    assert(!od_raw_app_erase_sector(0u));
    assert(od_raw_app_probe().proof == OD_RAW_MEDIA_UNPROVEN);
    assert(!od_raw_app_erase_sector(OD_NOR_SECTOR_SIZE));
    od_raw_app_release();
}
