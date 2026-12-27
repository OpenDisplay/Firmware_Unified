#include "device_control.h"
#include "display_service.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "fake_fatfs.h"
#include "od_config.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_flash_app.h"
#include "od_reply.h"
#include "od_odf.h"
#include "od_action_app.h"
#include "od_hal_adc.h"
#include "od_hal_crypto.h"
#include "od_hal_time.h"
#include "od_slideshow.h"
#include "od_xfer.h"
#include "od_flash_record.h"
#include "od_store_esp.h"
#include "od_watchdog_app.h"

#include <cstdlib>
#include "od_flash_nor.h"
#include "od_imgstore.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>

static constexpr size_t page_size = 256;
static constexpr size_t sector_size = 4096;
static constexpr size_t partition_size = 0x1e000;
static constexpr size_t full_partition_size = (OD_FLASH_SLOT_COUNT_MAX + 1u) * sector_size;
static constexpr size_t payload_size = sector_size - 32;
static constexpr uint8_t factory_byte = 0x5a;

static esp_partition_t spiffs = {0x3d0000, partition_size, false};
static uint8_t flash[0x36a000 + 0x2000]; // spiffs followed immediately by odfactory
static bool missing;
static bool io_error;
static bool track_partition_erase;
static size_t partition_erase_end;
static unsigned partition_erases;
static unsigned partition_accesses;
static unsigned partition_mutations;
static unsigned watchdog_services;
static size_t internal_available = payload_size;
static size_t psram_available;
static uint8_t store_reply[OD_TX_FRAME_MAX];
static uint16_t reply_len;

static unsigned slot_draws;
static bool slot_pending;

bool od_display_from_slot_arm(uint8_t index)
{
    assert(index == 0);
    ++slot_draws;
    slot_pending = true;
    return true;
}

void displayDropPendingSlot() { slot_pending = false; }
void ledActionFlash(uint8_t, uint8_t) { assert(false); }
void ledActionStop() { assert(false); }
float od_hal_adc_die_temp_c(void) { return -999.0f; }

bool od_xfer_active(void) { return false; }
void od_xfer_replace_active() { assert(false); }
bool od_action_app_display_busy(void) { return false; }

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    std::memset(buf, 0, len);
    return OD_HAL_CRYPTO_OK;
}

od_txq_status_t od_reply(od_tx_reservation_t *, const od_reply_t *,
                         const uint8_t *frame, uint16_t len)
{
    assert(len <= sizeof store_reply);
    reply_len = len;
    std::memcpy(store_reply, frame, len);
    return OD_TXQ_OK;
}


size_t heap_caps_get_largest_free_block(uint32_t caps)
{
    assert((caps & MALLOC_CAP_8BIT) != 0);
    return (caps & MALLOC_CAP_SPIRAM) != 0 ? psram_available : internal_available;
}

void *heap_caps_malloc(size_t size, uint32_t caps)
{
    return size <= heap_caps_get_largest_free_block(caps) ? std::malloc(size) : nullptr;
}

const esp_partition_t *esp_partition_find_first(esp_partition_type_t type,
                                                esp_partition_subtype_t subtype,
                                                const char *label)
{
    assert(type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_ANY);
    assert(std::strcmp(label, "spiffs") == 0);
    ++partition_accesses;
    return missing ? nullptr : &spiffs;
}

static void check_io(const esp_partition_t *partition, size_t offset, size_t size)
{
    assert(partition == &spiffs && !partition->encrypted);
    assert(offset < partition->size && size != 0 && size <= partition->size - offset);
    ++partition_accesses;
}

esp_err_t esp_partition_read(const esp_partition_t *partition, size_t offset,
                             void *dst, size_t size)
{
    check_io(partition, offset, size);
    assert(dst != nullptr);
    if (io_error) {
        return ESP_FAIL;
    }
    std::memcpy(dst, flash + offset, size);
    return ESP_OK;
}

esp_err_t esp_partition_write(const esp_partition_t *partition, size_t offset,
                              const void *src, size_t size)
{
    check_io(partition, offset, size);
    assert(src != nullptr && size <= page_size - offset % page_size);
    ++partition_mutations;
    if (io_error) {
        return ESP_FAIL;
    }
    const auto *bytes = static_cast<const uint8_t *>(src);
    for (size_t i = 0; i < size; i++) {
        flash[offset + i] &= bytes[i];
    }
    return ESP_OK;
}

esp_err_t esp_partition_erase_range(const esp_partition_t *partition, size_t offset, size_t size)
{
    check_io(partition, offset, size);
    assert(offset % sector_size == 0 && size % sector_size == 0);
    ++partition_mutations;
    if (io_error) {
        return ESP_FAIL;
    }
    if (track_partition_erase) {
        assert(offset == partition_erase_end);
        assert(size <= 64u * 1024u);
        assert(partition_erases == watchdog_services);
        partition_erase_end += size;
        ++partition_erases;
    }
    std::memset(flash + offset, 0xff, size);
    return ESP_OK;
}

uint32_t od_hal_uptime_ms() { return 0; }

void od_watchdog_app_service(void)
{
    assert(track_partition_erase);
    assert(partition_erases == watchdog_services + 1);
    ++watchdog_services;
}

static void test_flash_contract()
{
    od_flash_nor_info_t nor;
    uint8_t data[page_size + 1] = {};
    assert(!od_flash_nor_read(0, data, 1));
    assert(od_flash_nor_init(nullptr, &nor));
    assert(nor.present && nor.size_bytes == partition_size);
    assert(od_flash_nor_read(partition_size - 1, data, 1));
    assert(!od_flash_nor_read(partition_size - 1, data, 2));
    assert(!od_flash_nor_read(UINT32_MAX, data, 2));
    assert(!od_flash_nor_read(0, nullptr, 1));
    assert(!od_flash_nor_program_page_sync(page_size - 1, data, 2, 20));
    assert(!od_flash_nor_program_page_sync(0, data, sizeof data, 20));
    assert(!od_flash_nor_program_page_sync(partition_size, data, 1, 20));
    assert(!od_flash_nor_erase_sector_sync(1, 400));
    assert(!od_flash_nor_erase_sector_sync(partition_size, 400));

    io_error = true;
    assert(!od_flash_nor_read(0, data, 1));
    assert(!od_flash_nor_program_page_sync(0, data, 1, 20));
    assert(!od_flash_nor_erase_sector_sync(0, 400));
    io_error = false;

    spiffs.encrypted = true;
    assert(!od_imgstore_mount(nullptr, 1, payload_size));
    assert(!od_imgstore_status()->mounted);
    assert(!od_flash_nor_read(0, data, 1));
    spiffs.encrypted = false;

    missing = true;
    assert(!od_flash_nor_init(nullptr, &nor));
    assert(!nor.present && nor.size_bytes == 0);
    missing = false;
}

static void test_last_slot()
{
    constexpr uint32_t geometry = 0x12345678;
    uint8_t payload[payload_size];
    uint8_t result[payload_size];
    for (size_t i = 0; i < sizeof payload; i++) {
        payload[i] = static_cast<uint8_t>(i ^ (i / page_size));
    }

    assert(od_imgstore_mount(nullptr, geometry, sizeof payload));
    const auto *info = od_imgstore_status();
    assert(info->capacity == partition_size && info->slot_stride == sector_size);
    assert(info->slot_count == partition_size / sector_size - 1);
    const uint8_t last = info->slot_count - 1;
    assert(od_imgstore_begin(last, 8, 8, 0, 1, sizeof payload));
    assert(od_imgstore_write(payload, sizeof payload));
    assert(od_imgstore_finish(nullptr));
    assert(flash[partition_size - 1] == payload[sizeof payload - 1]);
    const unsigned raw_before_unmount = partition_accesses;
    od_imgstore_unmount();
    assert(!od_flash_nor_read(0, result, 1) && partition_accesses == raw_before_unmount);

    assert(od_imgstore_mount(nullptr, geometry, sizeof payload));
    assert(od_imgstore_read(last, 0, result, sizeof result));
    assert(std::memcmp(payload, result, sizeof result) == 0);
    assert(od_imgstore_erase(last));
    assert(flash[partition_size - 1] == 0xff);
    assert(!od_imgstore_read(last, 0, result, sizeof result));
    od_imgstore_unmount();
}

static FlashConfig sd_record(uint8_t instance)
{
    FlashConfig record = {};
    record.instance_number = instance;
    record.flash_ic_type = OD_FLASH_IC_SD_CARD;
    record.mosi_pin = 4;
    record.sck_pin = 5;
    record.cs_pin = 6;
    record.miso_pin = 7;
    return record;
}

static void test_sd_selection()
{
    FlashConfig records[] = {sd_record(2), sd_record(1), sd_record(1)};
    const FlashConfig *selected;
    assert(od_sd_record_select(records, 0, &selected) == OD_SD_RECORD_NONE && !selected);
    assert(od_sd_record_select(records, 3, &selected) == OD_SD_RECORD_SELECTED);
    assert(selected->instance_number == 1);
    std::swap(records[0], records[2]);
    assert(od_sd_record_select(records, 3, &selected) == OD_SD_RECORD_SELECTED);
    assert(selected == &records[0]);
    records[0].cs_pin++;
    assert(od_sd_record_select(records, 3, &selected) == OD_SD_RECORD_CONFLICT && !selected);
    std::swap(records[0], records[1]);
    assert(od_sd_record_select(records, 3, &selected) == OD_SD_RECORD_CONFLICT && !selected);
    records[0].flash_ic_type = OD_FLASH_IC_AUTO;
    records[0].flags = OD_FLASH_FLAG_ENABLED;
    assert(od_sd_record_select(records, 3, &selected) == OD_SD_RECORD_SELECTED);
    assert(selected == &records[1]);
    records[1].flags = OD_FLASH_FLAG_ENABLED;
    assert(od_sd_record_select(records, 3, &selected) == OD_SD_RECORD_SELECTED);
    assert(selected == &records[2]);

    for (auto pin : {&FlashConfig::mosi_pin, &FlashConfig::sck_pin,
                     &FlashConfig::cs_pin, &FlashConfig::miso_pin}) {
        for (uint8_t unwired : {0, 255}) {
            records[2] = sd_record(2);
            records[2].*pin = unwired;
            assert(od_sd_record_select(records, 3, &selected) == OD_SD_RECORD_NONE);
        }
    }
    records[2] = sd_record(2);
    records[2].mode = 1;
    assert(od_sd_record_select(records, 3, &selected) == OD_SD_RECORD_NONE);
    records[2].mode = 0;
    records[2].power_pin = 8;
    records[2].power_active = 2;
    assert(od_sd_record_select(records, 3, &selected) == OD_SD_RECORD_NONE);
    records[2].power_pin = 0xff;
    assert(od_sd_record_select(records, 3, &selected) == OD_SD_RECORD_SELECTED);
}

static void test_esp_store()
{
    od_config config = {};
    config.loaded = true;
    config.display_count = 1;
    auto &display = config.displays[0];
    display.pixel_width = 8;
    display.pixel_height = 2;
    display.color_scheme = OD_COLOR_SCHEME_MONO;
    const uint8_t frame[] = {0x12, 0x34};
    uint8_t readback[sizeof frame];
    od_store_slot_t slot;

    od_store_esp_reload(config, sizeof frame);
    assert(od_store_status()->mounted && od_store_status()->backend == 0);
    od_tx_reservation_t reservation = {};
    const auto ctx = od_test_cmd_ctx({OD_ORIGIN_BLE, 1}, &reservation, 2, false);
    const auto empty = od_span_make(nullptr, 0);
    assert(od_cmd_app_flash_info(&ctx, empty) == OD_CMD_OK);
    assert(reply_len == 12 && store_reply[0] == RESP_ACK && store_reply[2] == 1);
    assert(od_store_begin(0, 8, 2, display.color_scheme, 1, sizeof frame));
    assert(od_store_write(frame, sizeof frame) && od_store_finish(nullptr));
    od_store_esp_reload(config, sizeof frame);
    assert(od_store_read(0, 0, readback, sizeof readback));
    assert(std::memcmp(frame, readback, sizeof frame) == 0);

    // An ordinary remount preserves identity, including a valid zero CRC.
    constexpr unsigned crc_offset = sector_size + 16u;
    std::memset(flash + crc_offset, 0, sizeof slot.digest);
    od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT);
    assert(slot_draws == 1 && od_slideshow_cursor() == 0);
    od_slideshow_note_refresh(true, 0, 0);
    od_store_esp_reload(config, sizeof frame);
    od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT);
    assert(slot_draws == 1);

    // A different CRC at the same slot index invalidates the old panel image.
    flash[crc_offset] = 1;
    od_store_esp_reload(config, sizeof frame);
    od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE);
    assert(slot_draws == 2 && od_slideshow_cursor() == 0);

    assert(od_store_slot(0, &slot));
    od_slideshow_note_refresh(true, 0, slot.digest);
    assert(slot_pending);
    od_action_app_invalidate(false);
    assert(!slot_pending && od_slideshow_cursor() == 0);
    assert(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    assert(od_action_app_display_slot(0));
    od_action_app_invalidate(true);
    assert(!slot_pending && od_slideshow_cursor() == OD_SLIDESHOW_NONE);
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));

    display.row_order ^= 1;
    od_store_esp_reload(config, sizeof frame);
    assert(od_store_slot(0, &slot) && slot.state == OD_SLOT_FREE);

    uint32_t digest;
    assert(od_store_begin(0, 8, 2, display.color_scheme, 1, sizeof frame));
    assert(od_store_write(frame, sizeof frame) && od_store_finish(&digest));
    std::array<uint8_t, partition_size> before;
    std::memcpy(before.data(), flash, before.size());

    internal_available = sizeof frame - 1;
    od_store_esp_reload(config, sizeof frame);
    assert(od_store_status()->mounted);
    assert(od_cmd_app_flash_info(&ctx, empty) == OD_CMD_OK);
    assert(reply_len == 12 && store_reply[2] == 1);
    const uint8_t page[] = {0, 1};
    assert(od_cmd_app_flash_list(&ctx, od_span_make(page, sizeof page)) == OD_CMD_OK);
    assert(reply_len >= 9 && store_reply[0] == RESP_ACK && store_reply[1] == RESP_FLASH_LIST);
    assert(store_reply[3] == 0 && store_reply[4] == OD_SLOT_VALID);
    for (unsigned i = 0; i < sizeof digest; ++i) {
        assert(store_reply[5 + i] == static_cast<uint8_t>(digest >> (8u * i)));
    }
    assert(od_store_esp_alloc_frame(sizeof frame) == nullptr);
    assert(od_store_begin(1, 8, 2, display.color_scheme, 1, sizeof frame));  // needs no memory for the frame
    od_store_abort();
    std::memcpy(before.data(), flash, before.size());

    psram_available = sizeof frame;
    uint8_t *allocated = od_store_esp_alloc_frame(sizeof frame);
    assert(allocated != nullptr);
    std::free(allocated);
    psram_available = 0;
    assert(od_store_status()->mounted);
    internal_available = payload_size;
    assert(!od_store_begin(0, 8, 2, display.color_scheme, 1, sizeof frame + 1));
    assert(od_store_read(0, 0, readback, sizeof readback));
    assert(std::memcmp(frame, readback, sizeof frame) == 0);

    config.flash_configs[0] = sd_record(0);
    config.flash_config_count = 1;
    auto expect_unavailable_sd = [&]() {
        const unsigned raw_before = partition_accesses;
        od_store_esp_reload(config, sizeof frame);
        const auto *info = od_store_status();
        assert(!info->mounted && info->backend == OD_FLASH_BACKEND_SD_CARD);
        assert(od_cmd_app_flash_info(&ctx, empty) == OD_CMD_OK);
        const uint8_t expected[] = {RESP_ACK, RESP_FLASH_INFO, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                    OD_FLASH_BACKEND_SD_CARD};
        assert(reply_len == sizeof expected && std::memcmp(store_reply, expected, sizeof expected) == 0);
        assert(!od_store_read(0, 0, readback, sizeof readback));
        assert(!od_store_begin(0, 8, 2, display.color_scheme, 1, sizeof frame));
        assert(!od_store_erase(0) && !od_store_erase_all());
        assert(partition_accesses == raw_before && std::memcmp(before.data(), flash, before.size()) == 0);
    };
    expect_unavailable_sd();

    fake_fatfs::Volume card;
    card.files["/OD"] = {{}, true};
    card.files["/OD/000.ODF"] = {{0x5a}, false};
    config.flash_configs[1] = sd_record(0);
    config.flash_configs[1].cs_pin++;
    config.flash_config_count = 2;
#if defined(OD_STORE_REGISTRY) && OD_STORE_REGISTRY
    const unsigned sd_before_conflict = fake_fatfs::mounts;
    fake_fatfs::inserted = &card;
#endif
    expect_unavailable_sd();
#if defined(OD_STORE_REGISTRY) && OD_STORE_REGISTRY
    assert(fake_fatfs::mounts == sd_before_conflict);
#endif

    fake_fatfs::inserted = &card;
    config.flash_config_count = 1;
    config.flash_configs[0].flags = OD_FLASH_FLAG_ENABLED;
    const unsigned sd_before_inactive = fake_fatfs::mounts;
    const unsigned files_before_inactive = fake_fatfs::call_count;
    od_store_esp_reload(config, sizeof frame);
    assert(od_store_status()->mounted && od_store_status()->backend == 0);
    const unsigned raw_before_wake = partition_accesses;
    od_flash_store_wake();
    assert(partition_accesses == raw_before_wake);
    assert(od_store_read(0, 0, readback, sizeof readback));
    assert(std::memcmp(frame, readback, sizeof frame) == 0);
    assert(std::memcmp(before.data(), flash, before.size()) == 0);

    assert(od_store_begin(1, 8, 2, display.color_scheme, 1, sizeof frame));
    assert(od_store_write(frame, 1));
    io_error = true;
    assert(!od_store_write(frame + 1, 1));
    io_error = false;
    const unsigned raw_before_abort = partition_accesses;
    od_store_abort();
    assert(!od_store_storing() && partition_accesses == raw_before_abort);
    od_flash_store_sleep();
    assert(partition_accesses == raw_before_abort);
    assert(!od_store_read(1, 0, readback, sizeof readback));
    assert(od_store_read(0, 0, readback, sizeof readback));
    assert(std::memcmp(frame, readback, sizeof frame) == 0);
    assert(!fake_fatfs::owns_bus() && !fake_fatfs::transaction());
    assert(fake_fatfs::mounts == sd_before_inactive && fake_fatfs::call_count == files_before_inactive);
    const auto &file = card.files.at("/OD/000.ODF").data;
    assert(file.size() == 1 && file.front() == 0x5a);
    fake_fatfs::inserted = nullptr;

    std::memset(flash, 0, partition_size);
    track_partition_erase = true;
    assert(od_store_esp_erase_partition());
    assert(od_slideshow_cursor() == OD_SLIDESHOW_NONE);
    track_partition_erase = false;
    assert(partition_erase_end == partition_size);
    assert(partition_erases == 2 && watchdog_services == partition_erases);
    assert(std::all_of(flash, flash + partition_size, [](uint8_t byte) { return byte == 0xff; }));
}

static void test_full_store()
{
    spiffs.size = full_partition_size;
    std::memset(flash, 0xff, full_partition_size);
    od_config config = {};
    config.loaded = true;
    config.display_count = 1;
    auto &display = config.displays[0];
    display.pixel_width = 8;
    display.pixel_height = 2;
    display.color_scheme = OD_COLOR_SCHEME_MONO;
    const uint8_t frame[] = {0xa5, 0x5a};

    od_store_esp_reload(config, sizeof frame);
    const auto *info = od_store_status();
    assert(info->mounted && info->slot_count == 240 && info->capacity == full_partition_size);
    assert(od_store_begin(239, 8, 2, display.color_scheme, 1, sizeof frame));
    assert(od_store_write(frame, sizeof frame) && od_store_finish(nullptr));
    od_store_esp_reload(config, sizeof frame);
    uint8_t readback[sizeof frame];
    assert(od_store_read(239, 0, readback, sizeof readback));
    assert(std::memcmp(frame, readback, sizeof frame) == 0);

    const unsigned raw_before = partition_accesses;
    od_store_slot_t slot;
    assert(!od_store_slot(240, &slot));
    assert(!od_store_read(240, 0, readback, sizeof readback));
    assert(!od_store_begin(240, 8, 2, display.color_scheme, 1, sizeof frame));
    assert(!od_store_erase(240) && partition_accesses == raw_before);
    assert(std::all_of(flash + full_partition_size, flash + sizeof flash,
                       [](uint8_t byte) { return byte == factory_byte; }));
}

#if OD_ESP32_STORE_COEXISTENCE
static bool mount_refused;

extern "C" bool __real_od_imgstore_mount_existing(const od_hal_spi_pins_t *, uint32_t, uint32_t, bool);

extern "C" bool __wrap_od_imgstore_mount_existing(const od_hal_spi_pins_t *pins, uint32_t identity,
                                                 uint32_t frame_size, bool observe_legacy)
{
    return !mount_refused && __real_od_imgstore_mount_existing(pins, identity, frame_size, observe_legacy);
}

static void test_coexistence_discovery()
{
    od_config config = {};
    config.loaded = true;
    config.display_count = 1;
    auto &display = config.displays[0];
    display.pixel_width = 8;
    display.pixel_height = 2;
    display.color_scheme = OD_COLOR_SCHEME_MONO;
    config.flash_configs[0] = sd_record(0);
    constexpr uint8_t frame[] = {0xa5, 0x5a};
    constexpr uint8_t partition_id = 1;
    constexpr uint8_t socket_id = 2;

    const auto check_discovery = [&](bool mounted) {
        const unsigned mutations = partition_mutations;
        od_store_esp_reload(config, sizeof frame);

        const auto *registry = od_store_esp_registry();
        const auto *partition = od_store_registry_find(registry, partition_id);
        const auto *socket = od_store_registry_find(registry, socket_id);
        assert(partition != nullptr && partition->kind == OD_STORE_KIND_INTERNAL);
        assert(socket != nullptr && socket->kind == OD_STORE_KIND_SD);
        const bool card_selected = config.flash_config_count != 0u;
        assert(od_store_registry_legacy(registry) == (card_selected ? socket : partition));

        od_store_info_t status = {};
        assert(od_store_esp_status(partition_id, status) && status.mounted == mounted);
        assert(status.capacity == (mounted ? partition_size : 0u));
        assert(od_store_status()->mounted == (mounted && !card_selected));
        assert(!od_store_esp_status(OD_STORE_ID_NONE, status));
        assert(partition_mutations == mutations);
    };

    std::memset(flash, 0xff, partition_size);
    std::memset(flash + partition_size, factory_byte, sizeof flash - partition_size);
    flash[sector_size] = factory_byte;
    for (uint8_t marker : {uint8_t{0xff}, factory_byte}) {
        flash[0] = marker;
        for (auto count : {0, 1}) {
            config.flash_config_count = count;
            check_discovery(false);
            assert(flash[0] == marker && flash[sector_size] == factory_byte);
        }
    }

    // Prepare compatible media through the explicit legacy fixture path.
    uint8_t header[OD_ODF_HEADER_SIZE];
    assert(od_odf_build(&display, 0u, od_mut_span_make(header, sizeof header)));
    const uint32_t identity = od_odf_identity_crc(od_span_make(header, sizeof header));
    assert(od_imgstore_mount(nullptr, identity, sizeof frame));
    assert(od_imgstore_begin(0u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    assert(od_imgstore_write(frame, sizeof frame) && od_imgstore_finish(nullptr));
    od_imgstore_unmount();

    uint8_t &version = flash[4];
    const uint8_t supported = version;
    for (auto count : {0, 1}) {
        config.flash_config_count = count;
        check_discovery(true);

        // A busy mount can return before touching the previous backend state.
        mount_refused = true;
        check_discovery(false);
        assert(od_imgstore_status()->mounted);
        assert(!od_store_begin(0u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
        assert(!od_store_erase(0u) && !od_store_erase_all());
        mount_refused = false;
        check_discovery(true);

        display.row_order ^= 1u;
        check_discovery(false);
        display.row_order ^= 1u;
        check_discovery(true);

        for (uint8_t invalid : {static_cast<uint8_t>(supported + 1u), uint8_t{0xff}}) {
            version = invalid;
            check_discovery(false);
            assert(version == invalid);
        }
        version = supported;
        check_discovery(true);
    }
    assert(std::all_of(flash + partition_size, flash + sizeof flash,
                       [](uint8_t byte) { return byte == factory_byte; }));
}
#endif

static void test_71_slot_upgrade()
{
    constexpr uint32_t original_size = 0x35e000;
    constexpr uint32_t coexistence_size = 0x34e000;
    constexpr uint32_t stride = 49152;
    static uint8_t payload[48000];
    static uint8_t readback[sizeof payload];
    std::memset(payload, 0x5a, sizeof payload);

    od_config config = {};
    config.loaded = true;
    config.display_count = 1;
    auto &display = config.displays[0];
    display.pixel_width = 800u;
    display.pixel_height = 480u;
    display.color_scheme = OD_COLOR_SCHEME_MONO;
    uint8_t odf[OD_ODF_HEADER_SIZE];
    assert(od_odf_build(&display, 0u, od_mut_span_make(odf, sizeof odf)));
    const uint32_t identity = od_odf_identity_crc(od_span_make(odf, sizeof odf));
    spiffs.address = 0xc90000u;

    for (bool occupied : {false, true}) {
        spiffs.size = original_size;
        std::memset(flash, 0xff, sizeof flash);
        assert(od_imgstore_mount(nullptr, identity, sizeof payload));
        assert(od_imgstore_status()->slot_stride == stride);
        assert(od_imgstore_status()->slot_count == 71u);
        assert(od_imgstore_claimed_extent(od_span_make(flash, OD_IMGSTORE_PREFIX_SIZE)) == sector_size + 71u * stride);
        if (occupied) {
            assert(od_imgstore_begin(70u, 800u, 480u, OD_COLOR_SCHEME_MONO, 1u, sizeof payload));
            assert(od_imgstore_write(payload, sizeof payload) && od_imgstore_finish(nullptr));
        }
        od_imgstore_unmount();

        const uint32_t before = od_imgstore_crc32(0u, flash, sizeof flash);
        const unsigned mutations = partition_mutations;
        spiffs.size = coexistence_size;
        od_store_esp_reload(config, sizeof payload);
        assert(!od_store_status()->mounted);
        assert(!od_imgstore_read(70u, 0u, readback, sizeof readback));
        assert(partition_mutations == mutations);

        assert(!od_imgstore_mount(nullptr, identity ^ 1u, sizeof payload));
        assert(!od_imgstore_mount(nullptr, identity, sizeof payload / 2u));
        assert(!od_imgstore_mount(nullptr, identity ^ 1u, sizeof payload / 2u));
        assert(partition_mutations == mutations);

        spiffs.size = sizeof flash - 0x2000;
        assert(!od_imgstore_mount(nullptr, identity ^ 1u, sizeof payload / 2u));
        od_store_esp_reload(config, sizeof payload);
        assert(!od_store_status()->mounted && partition_mutations == mutations);

        spiffs.size = original_size;
        const uint8_t version = flash[4];
        const auto prefix = od_span_make(flash, OD_IMGSTORE_PREFIX_SIZE);
        flash[5] = 0u;
        assert(od_imgstore_claimed_extent(prefix) == UINT32_MAX);
        assert(!od_imgstore_mount(nullptr, identity, sizeof payload));
        flash[5] = 71u;
        flash[4] = version + 1u;
        assert(od_imgstore_claimed_extent(prefix) == UINT32_MAX);
        od_store_esp_reload(config, sizeof payload);
        assert(!od_store_status()->mounted && partition_mutations == mutations);
        flash[4] = version;
        od_store_esp_reload(config, sizeof payload);
        assert(od_store_status()->mounted && od_store_status()->slot_count == 71u);
        if (occupied) {
            assert(od_imgstore_read(70u, 0u, readback, sizeof readback));
            assert(std::memcmp(readback, payload, sizeof payload) == 0);
        }
        assert(od_imgstore_crc32(0u, flash, sizeof flash) == before);
        od_imgstore_unmount();
    }

    // The same app can mount an independently formatted compatible table at another offset.
    spiffs.address = 0x510000u;
    spiffs.size = coexistence_size;
    std::memset(flash, 0xff, sizeof flash);
    assert(od_imgstore_mount(nullptr, identity, sizeof payload));
    od_imgstore_unmount();
    const unsigned mutations = partition_mutations;
    od_store_esp_reload(config, sizeof payload);
    assert(od_store_status()->mounted && od_store_status()->slot_count == 70u);
    assert(partition_mutations == mutations);
    od_imgstore_unmount();
}

int main(int argc, char **argv)
{
#if OD_ESP32_STORE_COEXISTENCE
    if (argc == 2 && std::strcmp(argv[1], "coexistence") == 0) {
        test_coexistence_discovery();
        test_71_slot_upgrade();
        return 0;
    }
#else
    (void)argv;
#endif
    assert(argc == 1);
    std::memset(flash + partition_size, factory_byte, sizeof flash - partition_size);
    test_flash_contract();
    test_last_slot();
    test_sd_selection();
    test_esp_store();
    assert(std::all_of(flash + partition_size, flash + sizeof flash,
                       [](uint8_t byte) { return byte == factory_byte; }));
    test_full_store();
    test_71_slot_upgrade();
}
