#include "od_check.h"
#include "od_flash_nor.h"
#include "od_hal_time.h"
#include "od_imgstore.h"
#include "od_raw_recovery.h"

#include <assert.h>
#include <string.h>

#ifndef OD_IMGSTORE_WRITE_ONCE_HEADER
#define OD_IMGSTORE_WRITE_ONCE_HEADER 0
#endif

enum { SMALL, LARGE, CHIP_COUNT, LEGACY_CHIP = OD_IMGSTORE_WRITE_ONCE_HEADER ? LARGE : SMALL };
enum { SMALL_SIZE = 1u << 16, LARGE_SIZE = 1u << 18, PAYLOAD_MAX = 3900 };
enum { FRAME_BYTES = 173, GROUP_PASSES = 2, GROUP_BYTES = FRAME_BYTES * GROUP_PASSES };

typedef struct {
    od_flash_nor_device_t device;
    od_hal_spi_pins_t pins;
    uint8_t route;
    uint8_t capacity_code;
    uint16_t header;
    uint32_t size;
    uint32_t identity;
    uint32_t stride;
    uint8_t *bytes;
    uint8_t *page_programs;
    unsigned opens;
    unsigned mutations;
    uint32_t cut_address;
    bool asleep;
    bool write_enabled;
    bool dead;
} chip_t;

static uint8_t small_bytes[SMALL_SIZE], large_bytes[LARGE_SIZE];
static uint8_t small_pages[SMALL_SIZE / OD_NOR_PAGE_SIZE];
static uint8_t large_pages[LARGE_SIZE / OD_NOR_PAGE_SIZE];
static chip_t chips[CHIP_COUNT] = {
    [SMALL] = {.pins = {1u, 2u, 3u, 4u}, .route = 3u, .capacity_code = 16u,
               .header = 32u, .size = SMALL_SIZE, .identity = 0x12345678u,
               .stride = OD_NOR_SECTOR_SIZE, .bytes = small_bytes, .page_programs = small_pages},
    [LARGE] = {.pins = {1u, 2u, 3u, 5u}, .route = 7u, .capacity_code = 18u,
               .header = OD_NOR_PAGE_SIZE, .size = LARGE_SIZE, .identity = 0x87654321u,
               .stride = 2u * OD_NOR_SECTOR_SIZE, .bytes = large_bytes, .page_programs = large_pages},
};
static od_imgstore_ctx_t stores[CHIP_COUNT];
static const od_flash_nor_device_t *app_devices[CHIP_COUNT] = {
    &chips[SMALL].device, &chips[LARGE].device,
};
static const od_flash_nor_device_t *replacement;
static enum { NO_REDIRECT, REDIRECT_ON_CLOSE, REDIRECT_ON_RELEASE } redirect_small;
static chip_t *spi, *raw_owner;
static bool in_frame;
static uint8_t frame[4u + OD_NOR_PAGE_SIZE];
static uint32_t frame_len;

static chip_t *route_chip(uint8_t route)
{
    for (unsigned i = 0u; i < CHIP_COUNT; ++i) {
        if (chips[i].route == route) return &chips[i];
    }
    return NULL;
}

static int execute(const uint8_t *tx, uint32_t len, uint8_t *rx, uint32_t rx_len)
{
    assert(spi != NULL && len > 0u);
    if (spi->dead) return OD_HAL_SPI_EIO;
    assert(!spi->asleep || tx[0] == 0xABu);
    uint32_t addr = len >= 4u ? (uint32_t)tx[1] << 16 | (uint32_t)tx[2] << 8 | tx[3] : 0u;
    switch (tx[0]) {
    case 0xAB: spi->asleep = false; break;
    case 0xB9: spi->asleep = true; break;
    case 0x06: spi->write_enabled = true; break;
    case 0x05: rx[0] = 0u; break;
    case 0x9F:
        assert(rx_len == 3u);
        rx[0] = 0x85u;
        rx[1] = 0x60u;
        rx[2] = spi->capacity_code;
        break;
    case 0x03:
        assert(len == 4u && addr < spi->size && rx_len <= spi->size - addr);
        memcpy(rx, spi->bytes + addr, rx_len);
        break;
    case 0x20:
        assert(len == 4u && spi->write_enabled && addr < spi->size);
        assert(addr % OD_NOR_SECTOR_SIZE == 0u);
        spi->write_enabled = false;
        memset(spi->bytes + addr, 0xff, OD_NOR_SECTOR_SIZE);
        memset(spi->page_programs + addr / OD_NOR_PAGE_SIZE, 0,
               OD_NOR_SECTOR_SIZE / OD_NOR_PAGE_SIZE);
        ++spi->mutations;
        break;
    case 0x02: {
        assert(len > 4u && spi->write_enabled && addr < spi->size);
        assert(len - 4u <= OD_NOR_PAGE_SIZE - addr % OD_NOR_PAGE_SIZE);
        spi->write_enabled = false;
        ++spi->mutations;
        ++spi->page_programs[addr / OD_NOR_PAGE_SIZE];
        const uint32_t landed = addr == spi->cut_address ? 12u : len - 4u;
        assert(landed <= len - 4u);
        for (uint32_t i = 0u; i < landed; ++i) {
            spi->bytes[addr + i] &= tx[4u + i];
        }
        if (addr == spi->cut_address) {
            spi->dead = true;
            return OD_HAL_SPI_EIO;
        }
        break;
    }
    default: assert(false); return OD_HAL_SPI_EIO;
    }
    return OD_HAL_SPI_OK;
}

int od_hal_spi_open(const od_hal_spi_pins_t *pins)
{
    assert(spi == NULL && !in_frame);
    for (unsigned i = 0u; i < CHIP_COUNT; ++i) {
        if (pins->cs == chips[i].pins.cs) {
            spi = &chips[i];
            ++spi->opens;
            return OD_HAL_SPI_OK;
        }
    }
    return OD_HAL_SPI_ENODEV;
}

void od_hal_spi_close(void)
{
    assert(spi != NULL && !in_frame);
    if (spi == &chips[SMALL] && redirect_small == REDIRECT_ON_CLOSE) {
        app_devices[SMALL] = replacement;
        redirect_small = NO_REDIRECT;
    }
    spi = NULL;
}

int od_hal_spi_xfer(const uint8_t *tx, uint32_t len, uint8_t *rx, uint32_t rx_len)
{
    assert(!in_frame);
    return execute(tx, len, rx, rx_len);
}

int od_hal_spi_begin(void)
{
    assert(spi != NULL && !in_frame);
    in_frame = true;
    frame_len = 0u;
    return OD_HAL_SPI_OK;
}

int od_hal_spi_cont(const uint8_t *tx, uint32_t len)
{
    assert(in_frame && len <= sizeof frame - frame_len);
    memcpy(frame + frame_len, tx, len);
    frame_len += len;
    return OD_HAL_SPI_OK;
}

int od_hal_spi_end(void)
{
    assert(in_frame);
    in_frame = false;
    return frame_len != 0u ? execute(frame, frame_len, NULL, 0u) : OD_HAL_SPI_OK;
}

void od_hal_delay_us(uint32_t us) { (void)us; }

const od_flash_nor_device_t *od_imgstore_ctx_app_device(uint8_t route)
{
    const chip_t *chip = route_chip(route);
    return chip != NULL ? app_devices[chip - chips] : NULL;
}

bool od_raw_ctx_app_acquire(uint8_t route)
{
    if (raw_owner != NULL) return false;
    raw_owner = route_chip(route);
    return raw_owner != NULL;
}

static bool owned(uint8_t route)
{
    return raw_owner != NULL && raw_owner->route == route;
}

void od_raw_ctx_app_release(uint8_t route)
{
    assert(owned(route));
    (void)route;
    if (raw_owner == &chips[SMALL] && redirect_small == REDIRECT_ON_RELEASE) {
        app_devices[SMALL] = replacement;
        redirect_small = NO_REDIRECT;
    }
    raw_owner = NULL;
}

od_raw_media_t od_raw_ctx_app_probe(uint8_t route)
{
    if (!owned(route) || raw_owner->dead) return (od_raw_media_t){0};
    return (od_raw_media_t){
        .proof = OD_RAW_MEDIA_IDENTIFIED, .board = {0x43u}, .serial = {route},
        .medium = 1u, .length = raw_owner->size, .capacity = raw_owner->size,
        .continuity = 1u, .fixed = true,
    };
}

bool od_raw_ctx_app_read(uint8_t route, uint32_t addr, od_mut_span_t bytes)
{
    return owned(route) && od_flash_nor_device_read(&raw_owner->device, addr, bytes);
}

bool od_raw_ctx_app_erase_sector(uint8_t route, uint32_t addr)
{
    return owned(route) && od_flash_nor_device_erase_sector_sync(&raw_owner->device, addr, 400u);
}

bool od_raw_ctx_app_program_page(uint8_t route, uint32_t addr, od_span_t bytes)
{
    return owned(route) &&
           od_flash_nor_device_program_page_sync(&raw_owner->device, addr, bytes, 20u);
}

void od_raw_ctx_app_service(uint8_t route)
{
    assert(owned(route));
    (void)route;
}

bool od_raw_app_acquire(void) { return od_raw_ctx_app_acquire(chips[LEGACY_CHIP].route); }
void od_raw_app_release(void) { od_raw_ctx_app_release(chips[LEGACY_CHIP].route); }
od_raw_media_t od_raw_app_probe(void) { return od_raw_ctx_app_probe(chips[LEGACY_CHIP].route); }
bool od_raw_app_read(uint32_t addr, od_mut_span_t bytes)
{
    return owned(chips[LEGACY_CHIP].route) && od_flash_nor_read(addr, bytes.p, (uint32_t)bytes.n);
}

bool od_raw_app_erase_sector(uint32_t addr)
{
    return owned(chips[LEGACY_CHIP].route) && od_flash_nor_erase_sector_sync(addr, 400u);
}

bool od_raw_app_program_page(uint32_t addr, od_span_t bytes)
{
    return owned(chips[LEGACY_CHIP].route) &&
           od_flash_nor_program_page_sync(addr, bytes.p, (uint32_t)bytes.n, 20u);
}

void od_raw_app_service(void) { od_raw_ctx_app_service(chips[LEGACY_CHIP].route); }

static uint32_t slot_addr(unsigned part, uint8_t slot)
{
    return OD_NOR_SECTOR_SIZE + slot * chips[part].stride;
}

static bool write_once(unsigned part) { return chips[part].header == OD_NOR_PAGE_SIZE; }

static uint8_t slot_count(unsigned part)
{
    return (uint8_t)((chips[part].size - OD_NOR_SECTOR_SIZE) / chips[part].stride);
}

static od_imgstore_inspection_t inspect(unsigned part)
{
    return od_imgstore_ctx_inspect(chips[part].route, chips[part].identity, PAYLOAD_MAX,
                                   write_once(part));
}

static bool mount(unsigned part)
{
    return od_imgstore_ctx_mount(&stores[part], chips[part].route, chips[part].identity,
                                  PAYLOAD_MAX, write_once(part));
}

static void put32(uint8_t *bytes, uint32_t word)
{
    for (unsigned i = 0u; i < 4u; ++i) bytes[i] = (uint8_t)(word >> (8u * i));
}

static void seed_superblock(unsigned part)
{
    chip_t *chip = &chips[part];
    memset(chip->bytes, 0, OD_RAW_SUPERBLOCK_SIZE);
    memcpy(chip->bytes, "IDIS", 4u);
    chip->bytes[4] = 2u;
    chip->bytes[5] = slot_count(part);
    put32(chip->bytes + 8u, chip->stride);
    put32(chip->bytes + 12u, chip->identity);
}

static const uint8_t legacy_data[333] = {0x4eu, [255] = 0x77u, [332] = 0x33u};
static const uint8_t payloads[CHIP_COUNT][333] = {
    [SMALL] = {0x81u, [128] = 0x09u, [221] = 0x5au, [332] = 0x33u},
    [LARGE] = {0x22u, [128] = 0x11u, [257] = 0xa1u, [332] = 0x44u},
};

static void check_image(unsigned part, uint8_t index, const uint8_t *data, uint32_t len)
{
    od_imgstore_slot_t slot = {0};
    uint8_t actual[sizeof legacy_data];
    assert(len <= sizeof actual);
    CHECK(od_imgstore_ctx_slot(&stores[part], index, &slot));
    CHECK(slot.state == OD_SLOT_VALID && slot.payload_len == len &&
          slot.digest == od_imgstore_crc32(0u, data, len));
    CHECK(od_imgstore_ctx_read(&stores[part], index, 0u, od_mut_span_make(actual, len)) &&
          memcmp(actual, data, len) == 0);
}

static void setup(void)
{
    CASE("read-only discovery and compatible mount preserve legacy media");
    const unsigned peer = LEGACY_CHIP == SMALL ? LARGE : SMALL;
    chip_t *legacy = &chips[LEGACY_CHIP];
    for (unsigned i = 0u; i < CHIP_COUNT; ++i) {
        memset(chips[i].bytes, 0xff, chips[i].size);
        chips[i].asleep = true;
        chips[i].cut_address = UINT32_MAX;
    }

    CHECK(od_imgstore_mount(&legacy->pins, legacy->identity, PAYLOAD_MAX));
    CHECK(od_imgstore_begin(0u, 30u, 30u, 0u, 1u, sizeof legacy_data));
    CHECK(od_imgstore_write(legacy_data, sizeof legacy_data));
    CHECK(od_imgstore_finish(NULL));
    od_imgstore_unmount();
    CHECK(spi == NULL && raw_owner == NULL);
    const unsigned legacy_mutations = legacy->mutations;

    for (unsigned i = 0u; i < CHIP_COUNT; ++i) {
        CHECK(od_flash_nor_device_init(&chips[i].device, &chips[i].pins));
    }
    CHECK(od_imgstore_ctx_inspect(0xffu, 0u, PAYLOAD_MAX, false) == OD_IMGSTORE_INSPECT_UNREADABLE);
    CHECK(inspect(peer) == OD_IMGSTORE_INSPECT_ERASED_PREFIX && !mount(peer));
    chips[peer].bytes[0] = 0xa5u;
    CHECK(inspect(peer) == OD_IMGSTORE_INSPECT_FOREIGN && !mount(peer));
    CHECK(chips[peer].bytes[0] == 0xa5u && chips[peer].mutations == 0u);
    seed_superblock(peer);

    for (unsigned i = 0u; i < CHIP_COUNT; ++i) {
        chip_t *chip = &chips[i];
        const uint32_t before = od_imgstore_crc32(0u, chip->bytes, chip->size);
        CHECK(od_imgstore_ctx_inspect(chip->route, chip->identity, PAYLOAD_MAX, !write_once(i)) ==
              OD_IMGSTORE_INSPECT_MISMATCH);
        CHECK(!od_imgstore_ctx_mount(&stores[i], chip->route, chip->identity + 1u,
                                     PAYLOAD_MAX, write_once(i)));
        CHECK(inspect(i) == OD_IMGSTORE_INSPECT_COMPATIBLE && mount(i));
        const od_imgstore_info_t *info = od_imgstore_ctx_status(&stores[i]);
        CHECK(info->mounted && info->capacity == chip->size && info->slot_stride == chip->stride &&
              info->slot_count == slot_count(i));
        CHECK(before == od_imgstore_crc32(0u, chip->bytes, chip->size));
    }
    CHECK(legacy->mutations == legacy_mutations && chips[peer].mutations == 0u);
    check_image(LEGACY_CHIP, 0u, legacy_data, sizeof legacy_data);
}

static void ordinary_writes(void)
{
    CASE("same slot on independent devices with distinct header policies");
    for (unsigned i = 0u; i < CHIP_COUNT; ++i) {
        const unsigned peer = i == SMALL ? LARGE : SMALL;
        const unsigned peer_before = chips[peer].mutations;
        od_imgstore_ctx_t *store = &stores[i];
        const uint32_t addr = slot_addr(i, 1u);
        CHECK(od_imgstore_ctx_begin(store, 1u, 64u, 32u, 0u, 1u, sizeof payloads[i]));
        CHECK(od_imgstore_ctx_storing(store) && !od_imgstore_ctx_storing(&stores[peer]));
        CHECK(!od_imgstore_ctx_begin(&stores[peer], 1u, 64u, 32u, 0u, 1u, sizeof payloads[i]));
        CHECK(!od_imgstore_ctx_write(&stores[peer], od_span_make(payloads[peer], sizeof payloads[peer])));
        od_imgstore_ctx_abort(&stores[peer]);
        CHECK(!od_imgstore_ctx_unmount(store));
        CHECK(od_imgstore_ctx_write(store, od_span_make(payloads[i], sizeof payloads[i])));
        CHECK(od_imgstore_ctx_finish(store, NULL));
        /* The 32-byte header shares its page with the start of the payload. */
        CHECK(chips[i].page_programs[addr / OD_NOR_PAGE_SIZE] == (write_once(i) ? 1u : 4u));
        CHECK(memcmp(chips[i].bytes + addr + chips[i].header, payloads[i], sizeof payloads[i]) == 0);
        CHECK(chips[peer].mutations == peer_before);
    }

    for (unsigned i = 0u; i < CHIP_COUNT; ++i) {
        check_image(i, 1u, payloads[i], sizeof payloads[i]);
    }
}

static bool reprobe_after_cut(unsigned part)
{
    chip_t *chip = &chips[part];
    if (!od_imgstore_ctx_unmount(&stores[part])) return false;
    chip->device = (od_flash_nor_device_t){0};
    chip->dead = false;
    chip->asleep = true;
    chip->cut_address = UINT32_MAX;
    return od_flash_nor_device_init(&chip->device, &chip->pins) && mount(part);
}

static void interrupted_writes(void)
{
    CASE("partial ordinary transfer leaves the other store untouched");
    unsigned large_before = chips[LARGE].mutations;
    CHECK(od_imgstore_ctx_begin(&stores[SMALL], 2u, 64u, 32u, 0u, 1u, sizeof payloads[SMALL]));
    CHECK(od_imgstore_ctx_write(&stores[SMALL], od_span_make(payloads[SMALL], 19u)));
    CHECK(!od_imgstore_ctx_finish(&stores[SMALL], NULL));
    CHECK(!od_imgstore_ctx_storing(&stores[SMALL]));
    CHECK(od_imgstore_ctx_unmount(&stores[SMALL]) && mount(SMALL));
    od_imgstore_slot_t partial = {0};
    CHECK(od_imgstore_ctx_slot(&stores[SMALL], 2u, &partial) && partial.state == OD_SLOT_WRITING);
    uint8_t byte;
    CHECK(!od_imgstore_ctx_read(&stores[SMALL], 2u, 0u, od_mut_span_make(&byte, 1u)));
    CHECK(chips[LARGE].mutations == large_before);
    check_image(LARGE, 1u, payloads[LARGE], sizeof payloads[LARGE]);

    CASE("a torn write-once header stays unreadable after independent reprobe");
    const unsigned small_before = chips[SMALL].mutations;
    chip_t *large = &chips[LARGE];
    CHECK(od_imgstore_ctx_begin(&stores[LARGE], 2u, 64u, 32u, 0u, 1u, sizeof payloads[LARGE]));
    CHECK(od_imgstore_ctx_write(&stores[LARGE], od_span_make(payloads[LARGE], sizeof payloads[LARGE])));
    check_image(SMALL, 1u, payloads[SMALL], sizeof payloads[SMALL]);
    large->cut_address = slot_addr(LARGE, 2u);
    CHECK(!od_imgstore_ctx_finish(&stores[LARGE], NULL) && large->dead);
    CHECK(!od_imgstore_ctx_storing(&stores[LARGE]) && spi == NULL && raw_owner == NULL);
    check_image(SMALL, 1u, payloads[SMALL], sizeof payloads[SMALL]);
    CHECK(reprobe_after_cut(LARGE));
    CHECK(od_imgstore_ctx_slot(&stores[LARGE], 2u, &partial) && partial.state == OD_SLOT_BAD);
    CHECK(!od_imgstore_ctx_read(&stores[LARGE], 2u, 0u, od_mut_span_make(&byte, 1u)));
    CHECK(chips[SMALL].mutations == small_before);
    check_image(LARGE, 1u, payloads[LARGE], sizeof payloads[LARGE]);

    CASE("a failed payload program releases the transfer for the peer");
    chip_t *small = &chips[SMALL];
    large_before = large->mutations;
    CHECK(od_imgstore_ctx_begin(&stores[SMALL], 2u, 64u, 32u, 0u, 1u, sizeof payloads[SMALL]));
    small->cut_address = slot_addr(SMALL, 2u) + small->header;
    CHECK(!od_imgstore_ctx_write(&stores[SMALL], od_span_make(payloads[SMALL], sizeof payloads[SMALL])) &&
          small->dead);
    CHECK(!od_imgstore_ctx_storing(&stores[SMALL]) && spi == NULL && raw_owner == NULL);
    CHECK(large->mutations == large_before);
    CHECK(od_imgstore_ctx_begin(&stores[LARGE], 5u, 64u, 32u, 0u, 1u, sizeof payloads[LARGE]));
    od_imgstore_ctx_abort(&stores[LARGE]);
    CHECK(reprobe_after_cut(SMALL));
}

static void reject_redirected_upload(const od_flash_nor_device_t *device, bool finish)
{
    od_imgstore_ctx_t *store = &stores[SMALL];
    const od_span_t data = od_span_make(payloads[SMALL], sizeof payloads[SMALL]);
    CHECK(od_imgstore_ctx_begin(store, 2u, 64u, 32u, 0u, 1u, (uint32_t)data.n));
    if (finish) CHECK(od_imgstore_ctx_write(store, data));
    const unsigned small_ops = chips[SMALL].mutations, large_ops = chips[LARGE].mutations;
    const unsigned small_opens = chips[SMALL].opens, large_opens = chips[LARGE].opens;

    app_devices[SMALL] = device;
    CHECK(!(finish ? od_imgstore_ctx_finish(store, NULL) : od_imgstore_ctx_write(store, data)));
    CHECK(!od_imgstore_ctx_storing(store) && raw_owner == NULL && spi == NULL);
    uint8_t byte;
    CHECK(!od_imgstore_ctx_read(store, 1u, 0u, od_mut_span_make(&byte, 1u)));
    CHECK(!od_imgstore_ctx_erase(store, 1u) && !od_imgstore_ctx_erase_all(store));
    CHECK(chips[SMALL].opens == small_opens && chips[LARGE].opens == large_opens);
    CHECK(chips[SMALL].mutations == small_ops && chips[LARGE].mutations == large_ops);
    CHECK(raw_owner == NULL && spi == NULL);
    app_devices[SMALL] = &chips[SMALL].device;
    check_image(SMALL, 1u, payloads[SMALL], sizeof payloads[SMALL]);
}

static void route_continuity(void)
{
    CASE("a missing mounted route stops a mid-transfer program");
    reject_redirected_upload(NULL, false);
    CASE("a different bound device cannot receive header publication");
    reject_redirected_upload(&chips[LARGE].device, true);

    CASE("a missing route after the header read cannot serve the payload read");
    uint8_t byte;
    unsigned small_opens = chips[SMALL].opens;
    const unsigned large_opens = chips[LARGE].opens;
    replacement = NULL;
    redirect_small = REDIRECT_ON_CLOSE;
    CHECK(!od_imgstore_ctx_read(&stores[SMALL], 1u, 0u, od_mut_span_make(&byte, 1u)));
    CHECK(redirect_small == NO_REDIRECT && chips[SMALL].opens == small_opens + 1u &&
          chips[LARGE].opens == large_opens);
    app_devices[SMALL] = &chips[SMALL].device;

    CASE("a new device after erase admission cannot receive the erase");
    const unsigned small_ops = chips[SMALL].mutations, large_ops = chips[LARGE].mutations;
    small_opens = chips[SMALL].opens;
    replacement = &chips[LARGE].device;
    redirect_small = REDIRECT_ON_RELEASE;
    CHECK(!od_imgstore_ctx_erase(&stores[SMALL], 1u));
    CHECK(redirect_small == NO_REDIRECT && chips[SMALL].opens == small_opens + 1u &&
          chips[LARGE].opens == large_opens);
    CHECK(chips[SMALL].mutations == small_ops && chips[LARGE].mutations == large_ops);
    CHECK(raw_owner == NULL && spi == NULL);
    app_devices[SMALL] = &chips[SMALL].device;

    CASE("an independently probed device with the same capacity still changes the binding");
    chip_t *large = &chips[LARGE];
    CHECK(od_imgstore_ctx_unmount(&stores[LARGE]) && od_flash_nor_device_deinit(&large->device));
    const uint8_t capacity_code = large->capacity_code;
    large->capacity_code = chips[SMALL].capacity_code;
    CHECK(od_flash_nor_device_init(&large->device, &large->pins));
    CHECK(large->device.info.size_bytes == chips[SMALL].device.info.size_bytes);
    reject_redirected_upload(&large->device, false);
    CHECK(od_flash_nor_device_deinit(&large->device));
    large->capacity_code = capacity_code;
    CHECK(od_flash_nor_device_init(&large->device, &large->pins) && mount(LARGE));
    check_image(LARGE, 1u, payloads[LARGE], sizeof payloads[LARGE]);
    CHECK(od_imgstore_ctx_begin(&stores[LARGE], 2u, 64u, 32u, 0u, 1u, sizeof payloads[LARGE]));
    od_imgstore_ctx_abort(&stores[LARGE]);
    CHECK(!od_imgstore_ctx_storing(&stores[LARGE]) && raw_owner == NULL && spi == NULL);
}

static const uint8_t group_data[GROUP_BYTES] = {0x42u, [FRAME_BYTES] = 0x94u, [GROUP_BYTES - 1] = 7u};

static od_imgstore_group_step_t scan_group(od_imgstore_ctx_t *store, uint32_t lease, bool match)
{
    uint8_t scratch[157];
    size_t offset = 0u;
    for (;;) {
        od_imgstore_group_chunk_t chunk;
        const od_imgstore_group_step_t step =
            od_imgstore_ctx_group_next(store, lease, od_mut_span_make(scratch, sizeof scratch), &chunk);
        if (step != OD_IMGSTORE_GROUP_CHUNK) {
            CHECK(offset == GROUP_BYTES);
            return step;
        }
        CHECK(chunk.offset == offset && chunk.pass == offset / FRAME_BYTES);
        if (chunk.bytes.n == 0u || chunk.bytes.n > GROUP_BYTES - offset) {
            CHECK(false);
            return OD_IMGSTORE_GROUP_ERROR;
        }
        if (match) CHECK(memcmp(chunk.bytes.p, group_data + offset, chunk.bytes.n) == 0);
        if (!od_imgstore_ctx_group_accept(store, lease, true)) {
            CHECK(false);
            return OD_IMGSTORE_GROUP_ERROR;
        }
        offset += chunk.bytes.n;
    }
}

static void commit_group(od_imgstore_ctx_t *store, uint32_t lease)
{
    CHECK(od_imgstore_ctx_group_write(store, lease, od_span_make(group_data, sizeof group_data)));
    CHECK(od_imgstore_ctx_group_verify_begin(store, lease));
    CHECK(scan_group(store, lease, true) == OD_IMGSTORE_GROUP_DONE);
    uint8_t scratch[83];
    CHECK(od_imgstore_ctx_group_finish(store, lease, od_mut_span_make(scratch, sizeof scratch)) ==
          OD_IMGSTORE_GROUP_COMMITTED);
}

static void confirm_group_hint(unsigned part, const od_imgstore_group_t *group)
{
    od_imgstore_ctx_t *store = &stores[part];
    uint8_t *payload = chips[part].bytes + slot_addr(part, group->head) + chips[part].header;
    uint32_t lease = 0u;
    *payload ^= 1u;
    CHECK(od_imgstore_ctx_group_replay_begin(store, group, &lease));
    CHECK(scan_group(store, lease, false) == OD_IMGSTORE_GROUP_CONFIRM);
    CHECK(scan_group(store, lease, false) == OD_IMGSTORE_GROUP_ERROR);
    *payload ^= 1u;
}

static void erases_and_hints(const od_imgstore_group_t *group)
{
    CASE("ordinary and group erases stay within the selected store");
    const unsigned part = LEGACY_CHIP == SMALL ? LARGE : SMALL;
    const uint8_t head = group->head;
    const uint8_t member = (uint8_t)(head + 1u);
    od_imgstore_ctx_t *store = &stores[part];
    od_imgstore_ctx_t *peer = &stores[LEGACY_CHIP];
    confirm_group_hint(LARGE, group);
    const unsigned peer_before = chips[LEGACY_CHIP].mutations;
    const unsigned before = chips[part].mutations;
    od_imgstore_slot_t slot = {0};
    CHECK(!od_imgstore_ctx_erase(store, member) && chips[part].mutations == before);
    CHECK(od_imgstore_ctx_erase(store, 1u));
    CHECK(od_imgstore_ctx_slot(store, 1u, &slot) && slot.state == OD_SLOT_FREE);
    CHECK(od_imgstore_ctx_group_inspect_playable(store, head, false, NULL) == OD_IMGSTORE_GROUP_BAD);
    CHECK(od_imgstore_ctx_erase(store, head));
    CHECK(od_imgstore_ctx_slot(store, head, &slot) && slot.state == OD_SLOT_FREE);
    CHECK(od_imgstore_ctx_group_inspect(store, member, NULL) == OD_IMGSTORE_GROUP_ORPHAN);
    CHECK(!od_slot_hint_ctx_contains(&store->hints, head, group->digest, group->key));

    CASE("erase-all clears the selected store's hints and keeps the peer's hints");
    uint32_t lease = 0u;
    CHECK(od_imgstore_ctx_group_begin(store, group, &lease));
    commit_group(store, lease);
    confirm_group_hint(part, group);
    CHECK(od_imgstore_ctx_group_inspect_playable(store, head, false, NULL) == OD_IMGSTORE_GROUP_BAD);
    CHECK(od_imgstore_ctx_erase_all(store));
    for (uint8_t index = 0u; index < slot_count(part); ++index) {
        CHECK(od_imgstore_ctx_slot(store, index, &slot) && slot.state == OD_SLOT_FREE);
    }
    CHECK(!od_slot_hint_ctx_contains(&store->hints, head, group->digest, group->key));
    CHECK(od_imgstore_ctx_group_inspect_playable(peer, head, false, NULL) == OD_IMGSTORE_GROUP_BAD);
    CHECK(chips[LEGACY_CHIP].mutations == peer_before);
    check_image(LEGACY_CHIP, 1u, payloads[LEGACY_CHIP], sizeof payloads[LEGACY_CHIP]);
    CHECK(od_imgstore_ctx_begin(store, 1u, 64u, 32u, 0u, 1u, sizeof payloads[part]));
    od_imgstore_ctx_abort(store);
    CHECK(raw_owner == NULL && spi == NULL);
}

static void groups_and_hints(void)
{
    const od_imgstore_group_t group = {
        .frame_bytes = FRAME_BYTES, .digest = od_imgstore_crc32(0u, group_data, sizeof group_data),
        .key = 0x81818181u, .width = 88u, .height = 2u, .head = 3u, .mode = 1u,
        .passes = GROUP_PASSES, .scheme = 0u,
    };
    uint32_t lease[CHIP_COUNT] = {0};

    CASE("group ownership cannot be transferred to the other route");
    CHECK(od_imgstore_ctx_begin(&stores[SMALL], 2u, 64u, 32u, 0u, 1u, sizeof payloads[SMALL]));
    CHECK(!od_imgstore_ctx_group_begin(&stores[LARGE], &group, &lease[LARGE]));
    od_imgstore_ctx_abort(&stores[SMALL]);

    for (unsigned i = 0u; i < CHIP_COUNT; ++i) {
        const unsigned peer = i == SMALL ? LARGE : SMALL;
        const unsigned peer_before = chips[peer].mutations;
        od_imgstore_ctx_t *store = &stores[i];
        uint32_t rejected = 0u;
        CHECK(od_imgstore_ctx_group_begin(store, &group, &lease[i]) && raw_owner == &chips[i]);
        CHECK(!od_imgstore_ctx_group_begin(&stores[peer], &group, &rejected));
        CHECK(!od_imgstore_ctx_group_write(&stores[peer], lease[i],
                                            od_span_make(group_data, sizeof group_data)));
        od_imgstore_ctx_group_abort(&stores[peer], lease[i]);
        CHECK(!od_imgstore_ctx_unmount(store));
        CHECK(!od_imgstore_ctx_begin(&stores[peer], 2u, 64u, 32u, 0u, 1u, sizeof payloads[peer]));
        if (i == LARGE) {
            CHECK(lease[SMALL] != lease[LARGE]);
            CHECK(!od_imgstore_ctx_group_write(store, lease[SMALL],
                                                od_span_make(group_data, sizeof group_data)));
        }
        commit_group(store, lease[i]);
        CHECK(raw_owner == NULL && spi == NULL && chips[peer].mutations == peer_before);
    }

    CASE("peer group inspection succeeds without releasing the in-flight upload");
    const unsigned large_before_upload = chips[LARGE].mutations;
    CHECK(od_imgstore_ctx_begin(&stores[SMALL], 2u, 64u, 32u, 0u, 1u, sizeof payloads[SMALL]));
    od_imgstore_slot_t slot = {0};
    od_imgstore_group_kind_t kind = OD_IMGSTORE_GROUP_IO;
    CHECK(od_imgstore_ctx_slot_inspect(&stores[LARGE], group.head, &slot, &kind, NULL) &&
          kind == OD_IMGSTORE_GROUP_HEAD && slot.digest == group.digest);
    CHECK(od_imgstore_ctx_slot(&stores[LARGE], group.head, &slot) && slot.digest == group.digest);
    CHECK(od_imgstore_ctx_group_inspect_playable(&stores[LARGE], group.head, false, NULL) ==
          OD_IMGSTORE_GROUP_HEAD);
    CHECK(raw_owner == NULL && spi == NULL && od_imgstore_ctx_storing(&stores[SMALL]));
    CHECK(!od_imgstore_ctx_begin(&stores[LARGE], 2u, 64u, 32u, 0u, 1u, sizeof payloads[LARGE]));
    CHECK(!od_imgstore_ctx_group_replay_begin(&stores[LARGE], &group, &lease[LARGE]));
    CHECK(chips[LARGE].mutations == large_before_upload);
    CHECK(od_imgstore_ctx_write(&stores[SMALL], od_span_make(payloads[SMALL], sizeof payloads[SMALL])));
    CHECK(od_imgstore_ctx_finish(&stores[SMALL], NULL));

    CASE("matching head and continuation on opposite chips cannot form a group");
    uint8_t *small_tail = chips[SMALL].bytes + slot_addr(SMALL, group.head + 1u);
    uint8_t *large_head = chips[LARGE].bytes + slot_addr(LARGE, group.head);
    uint8_t tail_header[32], head_header[32];
    memcpy(tail_header, small_tail, sizeof tail_header);
    memcpy(head_header, large_head, sizeof head_header);
    memset(small_tail, 0xff, sizeof tail_header);
    memset(large_head, 0xff, sizeof head_header);
    CHECK(od_imgstore_ctx_group_inspect(&stores[SMALL], group.head, NULL) == OD_IMGSTORE_GROUP_BAD);
    CHECK(od_imgstore_ctx_group_inspect(&stores[LARGE], group.head + 1u, NULL) ==
          OD_IMGSTORE_GROUP_ORPHAN);
    CHECK(!od_imgstore_ctx_group_replay_begin(&stores[SMALL], &group, &lease[SMALL]));
    CHECK(!od_imgstore_ctx_group_replay_begin(&stores[LARGE], &group, &lease[LARGE]));
    memcpy(small_tail, tail_header, sizeof tail_header);
    memcpy(large_head, head_header, sizeof head_header);

    CASE("confirmed volatile hints stay bound to the failing store");
    const unsigned small_before = chips[SMALL].mutations, large_before = chips[LARGE].mutations;
    confirm_group_hint(SMALL, &group);
    CHECK(od_imgstore_ctx_group_inspect_playable(&stores[SMALL], group.head, false, NULL) ==
          OD_IMGSTORE_GROUP_BAD);
    CHECK(od_imgstore_ctx_group_inspect_playable(&stores[LARGE], group.head, false, NULL) ==
          OD_IMGSTORE_GROUP_HEAD);
    CHECK(od_imgstore_ctx_group_replay_begin(&stores[LARGE], &group, &lease[LARGE]));
    CHECK(scan_group(&stores[LARGE], lease[LARGE], true) == OD_IMGSTORE_GROUP_DONE);
    od_imgstore_ctx_group_abort(&stores[LARGE], lease[LARGE]);
    CHECK(od_imgstore_ctx_group_inspect_playable(&stores[SMALL], group.head, false, NULL) ==
          OD_IMGSTORE_GROUP_BAD);
    CHECK(od_imgstore_ctx_group_inspect_playable(&stores[SMALL], group.head, true, NULL) ==
          OD_IMGSTORE_GROUP_HEAD);
    CHECK(chips[SMALL].mutations == small_before && chips[LARGE].mutations == large_before);
    erases_and_hints(&group);
}

static void legacy_remount(void)
{
    CASE("legacy mount preserves both the original and the explicit-route image");
    for (unsigned i = 0u; i < CHIP_COUNT; ++i) {
        CHECK(od_imgstore_ctx_unmount(&stores[i]));
        CHECK(od_flash_nor_device_deinit(&chips[i].device));
    }

    chip_t *legacy = &chips[LEGACY_CHIP];
    const unsigned before = legacy->mutations;
    const uint32_t media_crc = od_imgstore_crc32(0u, legacy->bytes, legacy->size);
    CHECK(od_imgstore_mount(&legacy->pins, legacy->identity, PAYLOAD_MAX));
    const od_imgstore_info_t *info = od_imgstore_status();
    CHECK(info->slot_count == slot_count(LEGACY_CHIP) && info->slot_stride == legacy->stride);

    uint8_t bytes[sizeof legacy_data];
    for (uint8_t slot = 0u; slot < 2u; ++slot) {
        const uint8_t *expected = slot == 0u ? legacy_data : payloads[LEGACY_CHIP];
        od_imgstore_slot_t status = {0};
        CHECK(od_imgstore_slot(slot, &status) &&
              status.digest == od_imgstore_crc32(0u, expected, sizeof bytes));
        CHECK(od_imgstore_read(slot, 0u, bytes, sizeof bytes) &&
              memcmp(bytes, expected, sizeof bytes) == 0);
    }
    od_imgstore_unmount();
    CHECK(legacy->mutations == before && media_crc == od_imgstore_crc32(0u, legacy->bytes, legacy->size));
    CHECK(spi == NULL && raw_owner == NULL);
}

int main(void)
{
    setup();
    ordinary_writes();
    route_continuity();
    interrupted_writes();
    groups_and_hints();
    legacy_remount();
    return OD_CHECK_REPORT("imgstore_context");
}
