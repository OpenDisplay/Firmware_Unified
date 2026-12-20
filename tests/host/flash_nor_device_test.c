#include "od_flash_nor.h"
#include "od_hal_time.h"

#include <assert.h>
#include <string.h>

#define SMALL_SIZE (1u << 16)
#define LARGE_SIZE (1u << 18)

static const od_hal_spi_pins_t small_pins = {1u, 2u, 3u, 4u};
static const od_hal_spi_pins_t large_pins = {1u, 2u, 3u, 5u};

typedef struct {
    uint8_t id[3];
    uint32_t size;
    uint32_t busy;
    uint32_t mutation_polls;
    uint32_t last_addr;
    unsigned wakes;
    unsigned sleeps;
    unsigned reads;
    unsigned erases;
    unsigned programs;
    unsigned enables;
    bool asleep;
    bool selected;
    bool write_enabled;
} fake_chip_t;

static fake_chip_t small = {.id = {0x85u, 0x60u, 0x10u}, .size = SMALL_SIZE, .asleep = true};
static fake_chip_t large = {.id = {0xC2u, 0x20u, 0x12u}, .size = LARGE_SIZE, .asleep = true};
static fake_chip_t *active;
static unsigned open_attempts;
static unsigned opens;
static unsigned closes;
static unsigned end_calls;
static uint64_t delay_us;
static bool lease_denied;
static bool fail_begin;
static bool fail_end;
static uint8_t fail_command;
static unsigned fail_chunk;
static unsigned chunks;
static uint8_t frame[4u + OD_NOR_PAGE_SIZE];
static uint32_t frame_len;

static void bus_released(void)
{
    assert(active == NULL && !small.selected && !large.selected && opens == closes);
}

static void select_chip(void)
{
    assert(active != NULL && !small.selected && !large.selected);
    active->selected = true;
}

static uint32_t address(const uint8_t *bytes)
{
    return (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
}

static int execute(const uint8_t *tx, uint32_t n, uint8_t *rx, uint32_t rn)
{
    assert(active != NULL && active->selected);
    if (tx[0] == fail_command) {
        return OD_HAL_SPI_EIO;
    }
    assert(!active->asleep || tx[0] == 0xABu);
    assert(active->busy == 0u || tx[0] == 0x05u);
    switch (tx[0]) {
    case 0xAB:
        assert(n == 1u && rn == 0u);
        active->asleep = false;
        ++active->wakes;
        break;
    case 0x9F:
        assert(n == 1u && rn == sizeof active->id);
        memcpy(rx, active->id, sizeof active->id);
        break;
    case 0x05:
        assert(n == 1u && rn == 1u);
        rx[0] = active->busy != 0u;
        if (active->busy != 0u && active->busy != UINT32_MAX) {
            --active->busy;
        }
        break;
    case 0x03:
        assert(n == 4u && rn > 0u && address(tx) + rn <= active->size);
        active->last_addr = address(tx);
        memset(rx, active->id[0], rn);
        ++active->reads;
        break;
    case 0x06:
        assert(n == 1u && rn == 0u);
        active->write_enabled = true;
        ++active->enables;
        break;
    case 0x20:
        assert(n == 4u && rn == 0u && active->write_enabled);
        assert(address(tx) % OD_NOR_SECTOR_SIZE == 0u && address(tx) < active->size);
        active->last_addr = address(tx);
        active->write_enabled = false;
        active->busy = active->mutation_polls;
        ++active->erases;
        break;
    case 0x02:
        assert(n > 4u && rn == 0u && chunks == 2u && active->write_enabled);
        assert(address(tx) % OD_NOR_PAGE_SIZE + n - 4u <= OD_NOR_PAGE_SIZE);
        assert(address(tx) + n - 4u <= active->size);
        active->last_addr = address(tx);
        active->write_enabled = false;
        active->busy = active->mutation_polls;
        ++active->programs;
        break;
    case 0xB9:
        assert(n == 1u && rn == 0u);
        active->asleep = true;
        ++active->sleeps;
        break;
    default:
        assert(false);
    }
    return OD_HAL_SPI_OK;
}

int od_hal_spi_open(const od_hal_spi_pins_t *pins)
{
    ++open_attempts;
    if (lease_denied) {
        return OD_HAL_SPI_EIO;
    }
    assert(active == NULL && pins->mosi == 1u && pins->sck == 3u);
    if (pins->miso == 0xFFu) {
        return OD_HAL_SPI_ENODEV;
    }
    assert(pins->miso == 2u);
    assert(pins->cs == small_pins.cs || pins->cs == large_pins.cs);
    active = pins->cs == small_pins.cs ? &small : &large;
    ++opens;
    return OD_HAL_SPI_OK;
}

void od_hal_spi_close(void)
{
    assert(active != NULL && !lease_denied);
    assert(!active->selected || fail_end);
    active->selected = false;
    active = NULL;
    ++closes;
}

int od_hal_spi_xfer(const uint8_t *tx, uint32_t n, uint8_t *rx, uint32_t rn)
{
    select_chip();
    const int rc = execute(tx, n, rx, rn);
    active->selected = false;
    return rc;
}

int od_hal_spi_begin(void)
{
    if (fail_begin) {
        return OD_HAL_SPI_EIO;
    }
    select_chip();
    chunks = 0;
    frame_len = 0;
    return OD_HAL_SPI_OK;
}

int od_hal_spi_cont(const uint8_t *tx, uint32_t n)
{
    assert(active->selected && frame_len + n <= sizeof frame);
    if (++chunks == fail_chunk) {
        return OD_HAL_SPI_EIO;
    }
    memcpy(frame + frame_len, tx, n);
    frame_len += n;
    return OD_HAL_SPI_OK;
}

int od_hal_spi_end(void)
{
    assert(active->selected);
    ++end_calls;
    if (fail_end) {
        return OD_HAL_SPI_EIO;
    }
    const int rc = frame_len > 4u ? execute(frame, frame_len, NULL, 0u) : OD_HAL_SPI_OK;
    active->selected = false;
    return rc;
}

void od_hal_delay_us(uint32_t us) { delay_us += us; }

static void alternate_devices(void)
{
    od_flash_nor_device_t a = {0}, b = {0};
    od_hal_spi_pins_t route = small_pins;
    uint8_t bytes[4];
    const od_mut_span_t dst = od_mut_span_make(bytes, sizeof bytes);
    const od_span_t src = od_span_make(bytes, sizeof bytes);

    assert(od_flash_nor_device_init(&a, &route));
    bus_released();
    route.cs = large_pins.cs;
    assert(od_flash_nor_device_init(&b, &route));
    bus_released();
    assert(a.info.size_bytes == SMALL_SIZE && b.info.size_bytes == LARGE_SIZE);
    assert(small.wakes == 1u && large.wakes == 1u);

    const unsigned before = open_attempts;
    assert(!od_flash_nor_device_init(&a, &large_pins));
    assert(!od_flash_nor_device_read(&a, 0u, od_mut_span_make(bytes, 0u)));
    assert(!od_flash_nor_device_program_page(&a, 0u, od_span_make(bytes, 0u)));
    assert(!od_flash_nor_device_read(&a, SMALL_SIZE - 1u, dst));
    assert(!od_flash_nor_device_read(&b, UINT32_MAX, dst));
    assert(!od_flash_nor_device_read(&b, 0u, od_mut_span_make(bytes, SIZE_MAX)));
    assert(!od_flash_nor_device_erase_sector(&a, SMALL_SIZE));
    assert(!od_flash_nor_device_erase_sector(&b, 1u));
    assert(!od_flash_nor_device_program_page(&a, SMALL_SIZE - 1u, src));
    assert(!od_flash_nor_device_program_page(&b, OD_NOR_PAGE_SIZE - 1u, src));
    assert(open_attempts == before);

    assert(od_flash_nor_device_read(&a, SMALL_SIZE - sizeof bytes, dst) && bytes[0] == small.id[0]);
    assert(small.last_addr == SMALL_SIZE - sizeof bytes);
    assert(od_flash_nor_device_read(&b, SMALL_SIZE, dst) && bytes[0] == large.id[0]);
    assert(large.last_addr == SMALL_SIZE);

    small.mutation_polls = UINT32_MAX;
    assert(od_flash_nor_device_erase_sector(&a, SMALL_SIZE - OD_NOR_SECTOR_SIZE));
    assert(!od_flash_nor_device_ready(&a));
    assert(od_flash_nor_device_ready(&b));
    assert(!od_flash_nor_device_read(&a, 0u, dst));
    assert(!od_flash_nor_device_program_page(&a, 0u, src));
    assert(!od_flash_nor_device_deinit(&a));
    assert(a.info.present && small.sleeps == 0u && small.enables == 1u);
    assert(od_flash_nor_device_program_page_sync(&b, LARGE_SIZE - sizeof bytes, src, 1u));
    assert(large.programs == 1u && large.last_addr == LARGE_SIZE - sizeof bytes);
    assert(od_flash_nor_device_deinit(&b));
    assert(!b.info.present && large.asleep && large.sleeps == 1u && !small.asleep);
    assert(!od_flash_nor_device_read(&b, 0u, dst));
    small.busy = 0u;
    assert(od_flash_nor_device_deinit(&a));
    assert(!a.info.present && small.asleep && small.sleeps == 1u);
    bus_released();
}

static void timeouts_and_failures(void)
{
    od_flash_nor_device_t a = {0}, b = {0};
    const uint8_t bytes[4] = {1u, 2u, 3u, 4u};
    const od_span_t src = od_span_make(bytes, sizeof bytes);

    fail_command = 0x9Fu;
    assert(!od_flash_nor_device_init(&a, &small_pins));
    assert(!a.info.present);
    bus_released();
    fail_command = 0u;
    assert(od_flash_nor_device_init(&a, &small_pins));
    large.id[2] = 0x19u;
    assert(!od_flash_nor_device_init(&b, &large_pins));
    assert(!b.info.present && b.info.size_bytes == 0u);
    assert(large.sleeps == 1u);
    bus_released();
    large.id[2] = 0x12u;
    assert(od_flash_nor_device_init(&b, &large_pins));

    const uint64_t start = delay_us;
    assert(!od_flash_nor_device_erase_sector_sync(&a, 0u, 1u));
    assert(delay_us - start == 1000u && small.busy == UINT32_MAX && a.info.present);
    bus_released();
    assert(od_flash_nor_device_ready(&b));
    large.mutation_polls = 2u;
    const uint64_t large_start = delay_us;
    assert(od_flash_nor_device_program_page_sync(&b, 0u, src, UINT32_MAX / 1000u + 1u));
    assert(delay_us - large_start == 400u);
    bus_released();

    const unsigned finished = end_calls;
    const unsigned programs = large.programs;
    fail_chunk = 2u;
    assert(!od_flash_nor_device_program_page(&b, 0u, src));
    assert(end_calls == finished + 1u && large.programs == programs);
    bus_released();
    fail_chunk = 0u;
    fail_command = 0x05u;
    assert(!od_flash_nor_device_erase_sector(&b, 0u));
    assert(!od_flash_nor_device_deinit(&b) && b.info.present);
    bus_released();
    fail_command = 0xB9u;
    assert(!od_flash_nor_device_deinit(&b) && b.info.present && !large.asleep);
    bus_released();
    fail_command = 0u;
    assert(od_flash_nor_device_deinit(&b));
    small.busy = 0u;
    assert(od_flash_nor_device_deinit(&a));
    bus_released();
}

static void preserve_singleton_and_leases(void)
{
    od_flash_nor_device_t dev = {0}, other = {0};
    od_flash_nor_info_t info;
    uint8_t byte;
    const od_mut_span_t dst = od_mut_span_make(&byte, 1u);

    assert(od_flash_nor_device_init(&dev, &large_pins));
    assert(od_flash_nor_init(&small_pins, &info) && info.size_bytes == SMALL_SIZE);
    const unsigned before = open_attempts;
    assert(!od_flash_nor_device_read(&dev, 0u, dst));
    assert(!od_flash_nor_device_deinit(&dev));
    assert(!od_flash_nor_device_init(&other, &large_pins));
    assert(open_attempts == before && active == &small && dev.info.present);
    assert(od_flash_nor_read(0u, &byte, 1u) && byte == small.id[0]);
    od_flash_nor_deinit();
    assert(!od_flash_nor_info()->present);
    bus_released();
    assert(od_flash_nor_device_read(&dev, 0u, dst) && byte == large.id[0]);

    lease_denied = true;
    assert(!od_flash_nor_init(&small_pins, &info) && !info.present);
    od_flash_nor_deinit();
    assert(!od_flash_nor_device_read(&dev, 0u, dst));
    assert(!od_flash_nor_device_deinit(&dev) && dev.info.present);
    lease_denied = false;
    bus_released();

    assert(od_flash_nor_init(&small_pins, &info) && info.present);
    fail_command = 0xABu;
    assert(!od_flash_nor_init(&small_pins, &info) && !info.present);
    bus_released();
    od_flash_nor_deinit();
    fail_command = 0u;
    assert(od_flash_nor_device_read(&dev, 0u, dst));
    assert(od_flash_nor_device_deinit(&dev));
    bus_released();
}

static void page_and_sector_edges(void)
{
    od_flash_nor_device_t dev = {0};
    const uint8_t page[OD_NOR_PAGE_SIZE] = {0xA5u};
    const uint32_t page_addr = SMALL_SIZE - OD_NOR_PAGE_SIZE;
    const uint32_t sector_addr = SMALL_SIZE - OD_NOR_SECTOR_SIZE;

    assert(od_flash_nor_device_init(&dev, &small_pins));
    const unsigned programs = small.programs;
    const unsigned erases = small.erases;
    small.mutation_polls = 1u;
    assert(od_flash_nor_device_erase_sector_sync(&dev, sector_addr, 1u));
    assert(small.erases == erases + 1u && small.last_addr == sector_addr);
    assert(od_flash_nor_device_program_page_sync(&dev, page_addr, od_span_make(page, sizeof page),
                                                  1u));
    assert(small.programs == programs + 1u && small.last_addr == page_addr);
    assert(od_flash_nor_device_program_page_sync(&dev, SMALL_SIZE - 1u, od_span_make(page, 1u),
                                                  1u));
    assert(small.programs == programs + 2u && small.last_addr == SMALL_SIZE - 1u);
    assert(od_flash_nor_device_deinit(&dev));
    bus_released();
}

static void wake_and_transaction_failures(void)
{
    od_flash_nor_device_t dev = {0};
    od_flash_nor_info_t info;
    od_hal_spi_pins_t no_miso = small_pins;
    const uint8_t byte = 0xA5u;
    const od_span_t src = od_span_make(&byte, 1u);

    const unsigned attempts = open_attempts;
    assert(!od_flash_nor_device_init(&dev, NULL));
    assert(open_attempts == attempts);
    no_miso.miso = 0xFFu;
    assert(!od_flash_nor_device_init(&dev, &no_miso));
    bus_released();

    const unsigned wakes = small.wakes;
    fail_begin = true;
    assert(!od_flash_nor_init(&small_pins, &info) && !info.present);
    assert(small.wakes == wakes);
    bus_released();
    fail_begin = false;

    fail_end = true;
    assert(!od_flash_nor_init(&small_pins, &info) && !info.present);
    assert(small.wakes == wakes);
    bus_released();
    fail_end = false;
    assert(od_flash_nor_init(&small_pins, &info) && info.present);
    od_flash_nor_deinit();
    bus_released();

    assert(od_flash_nor_device_init(&dev, &small_pins));
    const unsigned programs = small.programs;
    const unsigned ends = end_calls;
    fail_begin = true;
    assert(!od_flash_nor_device_program_page(&dev, 0u, src));
    assert(end_calls == ends && small.programs == programs);
    bus_released();
    fail_begin = false;
    fail_end = true;
    assert(!od_flash_nor_device_program_page(&dev, 0u, src));
    assert(end_calls == ends + 1u && small.programs == programs);
    bus_released();
    fail_end = false;
    assert(od_flash_nor_device_deinit(&dev));
    bus_released();
}

int main(void)
{
    alternate_devices();
    timeouts_and_failures();
    preserve_singleton_and_leases();
    page_and_sector_edges();
    wake_and_transaction_failures();
    return 0;
}
