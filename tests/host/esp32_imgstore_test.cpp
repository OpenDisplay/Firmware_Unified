#include "esp_partition.h"
#include "od_flash_nor.h"
#include "od_imgstore.h"

#include <algorithm>
#include <cassert>
#include <cstring>

static constexpr size_t page_size = 256;
static constexpr size_t sector_size = 4096;
static constexpr size_t partition_size = 0x1e000;
static constexpr size_t payload_size = sector_size - 32;
static constexpr uint8_t factory_byte = 0x5a;

static esp_partition_t spiffs = {0x3d0000, partition_size, false};
static uint8_t flash[partition_size + 0x2000]; // spiffs followed immediately by odfactory
static bool missing;
static bool io_error;

const esp_partition_t *esp_partition_find_first(esp_partition_type_t type,
                                                esp_partition_subtype_t subtype,
                                                const char *label)
{
    assert(type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_ANY);
    assert(std::strcmp(label, "spiffs") == 0);
    return missing ? nullptr : &spiffs;
}

static void check_io(const esp_partition_t *partition, size_t offset, size_t size)
{
    assert(partition == &spiffs && !partition->encrypted);
    assert(offset < partition->size && size != 0 && size <= partition->size - offset);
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
    assert(offset % sector_size == 0 && size == sector_size);
    if (io_error) {
        return ESP_FAIL;
    }
    std::memset(flash + offset, 0xff, size);
    return ESP_OK;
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
    od_imgstore_unmount();
    assert(!od_flash_nor_read(0, result, 1));

    assert(od_imgstore_mount(nullptr, geometry, sizeof payload));
    assert(od_imgstore_read(last, 0, result, sizeof result));
    assert(std::memcmp(payload, result, sizeof result) == 0);
    assert(od_imgstore_erase(last));
    assert(flash[partition_size - 1] == 0xff);
    assert(!od_imgstore_read(last, 0, result, sizeof result));
    od_imgstore_unmount();
}

int main()
{
    std::memset(flash + partition_size, factory_byte, sizeof flash - partition_size);
    test_flash_contract();
    test_last_slot();
    assert(std::all_of(flash + partition_size, flash + sizeof flash,
                       [](uint8_t byte) { return byte == factory_byte; }));
}
