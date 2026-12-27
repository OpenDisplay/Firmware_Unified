/* od_flash_nor.c -- see od_flash_nor.h. */
#include "od_flash_nor.h"

#include <string.h>

#include "od_hal_time.h"
#include "od_log.h"

#define CMD_WRITE_ENABLE   0x06u
#define CMD_READ_STATUS    0x05u
#define CMD_READ           0x03u
#define CMD_PAGE_PROGRAM   0x02u
#define CMD_SECTOR_ERASE   0x20u
#define CMD_JEDEC_ID       0x9Fu
#define CMD_POWER_DOWN     0xB9u
#define CMD_RELEASE_PD     0xABu

#define STATUS_WIP 0x01u

static od_flash_nor_info_t s_info;

static void addr3(uint8_t *p, uint32_t a)
{
    p[0] = (uint8_t)(a >> 16);
    p[1] = (uint8_t)(a >> 8);
    p[2] = (uint8_t)a;
}

static bool write_enable(void)
{
    const uint8_t c = CMD_WRITE_ENABLE;
    return od_hal_spi_xfer(&c, 1u, NULL, 0u) == OD_HAL_SPI_OK;
}

static bool ready(void)
{
    const uint8_t c = CMD_READ_STATUS;
    uint8_t sr = 0xFFu;

    if (od_hal_spi_xfer(&c, 1u, &sr, 1u) != OD_HAL_SPI_OK) {
        return false;
    }
    return (sr & STATUS_WIP) == 0u;
}

/* Bounded spin, NOT a deadline against the ambient clock. Shared code takes its time as a
 * parameter rather than reading od_hal_uptime_ms -- the policy tools/check.sh ratchets -- and
 * a blocking status poll has nowhere to take one from. Counting delays is honest about what
 * this is: it busy-waits, and the bound is the only thing keeping an unresponsive chip from
 * hanging the loop. */
#define WAIT_STEP_US 200u

static bool wait_ready(uint32_t timeout_ms)
{
    uint64_t steps = (uint64_t)timeout_ms * (1000u / WAIT_STEP_US);

    while (!ready()) {
        if (steps == 0u) {
            return false;
        }
        --steps;
        od_hal_delay_us(WAIT_STEP_US);
    }
    return true;
}

static bool open_bus(const od_hal_spi_pins_t *pins)
{
    if (od_hal_spi_open(pins) != OD_HAL_SPI_OK) {
        od_log_warn("nor: bus not available (pins, or no MISO)");
        return false;
    }
    return true;
}

static bool probe(od_flash_nor_info_t *info)
{
    uint8_t cmd;
    uint8_t id[3] = { 0, 0, 0 };

    /* A chip in deep power-down can return only 0xFF and look like an empty socket.
     * Pulse CS for MX25-style parts, then send the release and wait before reading JEDEC ID. */
    if (od_hal_spi_begin() != OD_HAL_SPI_OK) {
        return false;
    }
    od_hal_delay_us(20u);
    if (od_hal_spi_end() != OD_HAL_SPI_OK) {
        return false;
    }
    od_hal_delay_us(35u);
    cmd = CMD_RELEASE_PD;
    if (od_hal_spi_xfer(&cmd, 1u, NULL, 0u) != OD_HAL_SPI_OK) {
        return false;
    }
    od_hal_delay_us(50u);

    cmd = CMD_JEDEC_ID;
    if (od_hal_spi_xfer(&cmd, 1u, id, sizeof id) != OD_HAL_SPI_OK) {
        return false;
    }
    /* 0x00 and 0xFF are what a floating or held bus reads as. Neither is a valid JEDEC
     * manufacturer, so neither is allowed to look like a chip. */
    if (id[0] == 0x00u || id[0] == 0xFFu) {
        od_log_warn("nor: no answer (id %02X %02X %02X)",
                    (unsigned)id[0], (unsigned)id[1], (unsigned)id[2]);
        return false;
    }

    info->manufacturer = id[0];
    info->mem_type = id[1];
    info->capacity_code = id[2];
    /* Codes outside this range are not a size. Refusing is better than deriving a capacity
     * that would let the store address past the end of the part. The ceiling is 0x18 (16 MiB)
     * because every opcode here sends a 3-byte address: on a 32 MiB+ part an address at or
     * above 16 MiB aliases onto the bottom of the array, where the superblock lives. Such a
     * part is refused rather than clamped, since some boot in 4-byte address mode, where
     * no 3-byte command addresses what it names. */
    if (id[2] >= 0x10u && id[2] <= 0x18u) {
        info->size_bytes = 1uL << id[2];
        info->present = true;
    } else {
        od_log_warn("nor: id %02X %02X %02X has no usable capacity code",
                    (unsigned)id[0], (unsigned)id[1], (unsigned)id[2]);
    }
    od_log_info("nor: %02X %02X %02X, %u bytes",
                (unsigned)id[0], (unsigned)id[1], (unsigned)id[2],
                (unsigned)info->size_bytes);

    return info->present;
}

static bool power_down(void)
{
    const uint8_t c = CMD_POWER_DOWN;
    return od_hal_spi_xfer(&c, 1u, NULL, 0u) == OD_HAL_SPI_OK;
}

static bool in_range(const od_flash_nor_info_t *info, uint32_t addr, size_t len)
{
    return info->present && len != 0u && addr < info->size_bytes &&
           len <= info->size_bytes - addr;
}

static bool sector_valid(const od_flash_nor_info_t *info, uint32_t addr)
{
    return addr % OD_NOR_SECTOR_SIZE == 0u && in_range(info, addr, OD_NOR_SECTOR_SIZE);
}

static bool page_valid(const od_flash_nor_info_t *info, uint32_t addr, od_span_t src)
{
    /* A page program wraps to the start of the same page if its data crosses the boundary. */
    return od_span_valid(src) && in_range(info, addr, src.n) &&
           src.n <= OD_NOR_PAGE_SIZE - addr % OD_NOR_PAGE_SIZE;
}

static bool read_bytes(uint32_t addr, od_mut_span_t dst)
{
    uint8_t hdr[4];

    hdr[0] = CMD_READ;
    addr3(&hdr[1], addr);
    return od_hal_spi_xfer(hdr, sizeof hdr, dst.p, (uint32_t)dst.n) == OD_HAL_SPI_OK;
}

static bool erase_sector(uint32_t addr)
{
    uint8_t hdr[4];

    if (!write_enable()) {
        return false;
    }
    hdr[0] = CMD_SECTOR_ERASE;
    addr3(&hdr[1], addr);
    return od_hal_spi_xfer(hdr, sizeof hdr, NULL, 0u) == OD_HAL_SPI_OK;
}

static bool program_page(uint32_t addr, od_span_t src)
{
    uint8_t hdr[4];
    bool ok = false;

    if (!write_enable()) {
        return false;
    }
    hdr[0] = CMD_PAGE_PROGRAM;
    addr3(&hdr[1], addr);

    /* One CS assertion for opcode, address and data: dropping CS between them makes the chip
     * discard the write while the status register still reports success. */
    if (od_hal_spi_begin() != OD_HAL_SPI_OK) {
        return false;
    }
    if (od_hal_spi_cont(hdr, sizeof hdr) != OD_HAL_SPI_OK ||
        od_hal_spi_cont(src.p, (uint32_t)src.n) != OD_HAL_SPI_OK) {
        goto cleanup;
    }
    ok = true;

cleanup:
    return od_hal_spi_end() == OD_HAL_SPI_OK && ok;
}

bool od_flash_nor_init(const od_hal_spi_pins_t *pins, od_flash_nor_info_t *out)
{
    if (s_info.present) {
        od_hal_spi_close();
    }
    memset(&s_info, 0, sizeof s_info);
    if (open_bus(pins) && !probe(&s_info)) {
        od_hal_spi_close();
    }
    if (out != NULL) {
        *out = s_info;
    }
    return s_info.present;
}

void od_flash_nor_deinit(void)
{
    if (s_info.present) {
        (void)power_down();
        od_hal_spi_close();
        memset(&s_info, 0, sizeof s_info);
    }
}

const od_flash_nor_info_t *od_flash_nor_info(void) { return &s_info; }

bool od_flash_nor_ready(void)
{
    return s_info.present && ready();
}

bool od_flash_nor_read(uint32_t addr, uint8_t *dst, uint32_t len)
{
    return dst != NULL && in_range(&s_info, addr, len) &&
           read_bytes(addr, od_mut_span_make(dst, len));
}

bool od_flash_nor_erase_sector(uint32_t addr)
{
    return sector_valid(&s_info, addr) && erase_sector(addr);
}

bool od_flash_nor_program_page(uint32_t addr, const uint8_t *src, uint32_t len)
{
    const od_span_t bytes = od_span_make(src, len);
    return page_valid(&s_info, addr, bytes) && program_page(addr, bytes);
}

bool od_flash_nor_erase_sector_sync(uint32_t addr, uint32_t timeout_ms)
{
    return od_flash_nor_erase_sector(addr) && wait_ready(timeout_ms);
}

bool od_flash_nor_program_page_sync(uint32_t addr, const uint8_t *src, uint32_t len,
                                    uint32_t timeout_ms)
{
    return od_flash_nor_program_page(addr, src, len) && wait_ready(timeout_ms);
}

static bool device_open(const od_flash_nor_device_t *dev)
{
    return dev->info.present && !s_info.present && open_bus(&dev->pins);
}

bool od_flash_nor_device_init(od_flash_nor_device_t *dev, const od_hal_spi_pins_t *pins)
{
    if (pins == NULL || dev->info.present || s_info.present || !open_bus(pins)) {
        return false;
    }
    memset(&dev->info, 0, sizeof dev->info);
    const bool ok = probe(&dev->info);
    if (ok) {
        dev->pins = *pins;
    }
    od_hal_spi_close();
    return ok;
}

bool od_flash_nor_device_deinit(od_flash_nor_device_t *dev)
{
    if (!dev->info.present) {
        return true;
    }
    if (!device_open(dev)) {
        return false;
    }
    const bool ok = ready() && power_down();
    od_hal_spi_close();
    if (ok) {
        memset(dev, 0, sizeof *dev);
    }
    return ok;
}

bool od_flash_nor_device_ready(const od_flash_nor_device_t *dev)
{
    if (!device_open(dev)) {
        return false;
    }
    const bool ok = ready();
    od_hal_spi_close();
    return ok;
}

bool od_flash_nor_device_read(const od_flash_nor_device_t *dev, uint32_t addr, od_mut_span_t dst)
{
    if (!od_mut_span_valid(dst) || !in_range(&dev->info, addr, dst.n) || !device_open(dev)) {
        return false;
    }
    const bool ok = ready() && read_bytes(addr, dst);
    od_hal_spi_close();
    return ok;
}

static bool device_erase(const od_flash_nor_device_t *dev, uint32_t addr,
                         bool sync, uint32_t timeout_ms)
{
    if (!sector_valid(&dev->info, addr) || !device_open(dev)) {
        return false;
    }
    const bool ok = ready() && erase_sector(addr) && (!sync || wait_ready(timeout_ms));
    od_hal_spi_close();
    return ok;
}

static bool device_program(const od_flash_nor_device_t *dev, uint32_t addr, od_span_t src,
                           bool sync, uint32_t timeout_ms)
{
    if (!page_valid(&dev->info, addr, src) || !device_open(dev)) {
        return false;
    }
    const bool ok = ready() && program_page(addr, src) && (!sync || wait_ready(timeout_ms));
    od_hal_spi_close();
    return ok;
}

bool od_flash_nor_device_erase_sector(const od_flash_nor_device_t *dev, uint32_t addr)
{
    return device_erase(dev, addr, false, 0u);
}

bool od_flash_nor_device_program_page(const od_flash_nor_device_t *dev, uint32_t addr, od_span_t src)
{
    return device_program(dev, addr, src, false, 0u);
}

bool od_flash_nor_device_erase_sector_sync(const od_flash_nor_device_t *dev, uint32_t addr,
                                           uint32_t timeout_ms)
{
    return device_erase(dev, addr, true, timeout_ms);
}

bool od_flash_nor_device_program_page_sync(const od_flash_nor_device_t *dev, uint32_t addr,
                                           od_span_t src, uint32_t timeout_ms)
{
    return device_program(dev, addr, src, true, timeout_ms);
}
