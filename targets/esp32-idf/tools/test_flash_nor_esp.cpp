#include "od_flash_nor_esp.h"

#include "esp_mac.h"
#include "esp_partition.h"
#include "od_flash_nor.h"

#include <cassert>
#include <cstring>

static constexpr uint32_t expected_jedec_id = 0xef4016u;
static esp_flash_t main_flash = {expected_jedec_id};
static esp_flash_t external_flash;
esp_flash_t *esp_flash_default_chip = &main_flash;
static constexpr uint32_t default_capacity = 0x400000u;
static constexpr uint64_t default_uid = 0x123456789abcdef0u;
static esp_partition_t partition;
static unsigned matches;
static uint32_t jedec_id;
static esp_err_t read_id_result;
static uint32_t physical_capacity;
static uint32_t usable_capacity;
static esp_err_t size_result;
static esp_err_t usable_result;
static unsigned uid_reads;
static esp_err_t uid_result;
static uint64_t uids[2];
static esp_err_t read_result;
static unsigned reads;
static bool mac_ok;
static bool ieee802154;
static uint8_t factory_mac[8];

struct esp_partition_iterator {
    unsigned index;
    bool live;
};
static esp_partition_iterator iterator;

esp_partition_iterator_t esp_partition_find(int type, int subtype, const char *label)
{
    assert(type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_ANY);
    assert(strcmp(label, "spiffs") == 0 && !iterator.live);
    if (matches == 0u) return nullptr;
    iterator = {0u, true};
    return &iterator;
}

esp_partition_iterator_t esp_partition_next(esp_partition_iterator_t it)
{
    assert(it->live);
    if (++it->index < matches) return it;
    esp_partition_iterator_release(it);
    return nullptr;
}

const esp_partition_t *esp_partition_get(esp_partition_iterator_t it)
{
    assert(it->live && it->index == 0u);
    return &partition;
}

void esp_partition_iterator_release(esp_partition_iterator_t it)
{
    assert(it->live);
    it->live = false;
}

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    auto it = esp_partition_find(type, subtype, label);
    if (it == nullptr) return nullptr;
    const auto *first = esp_partition_get(it);
    esp_partition_iterator_release(it);
    return first;
}

esp_err_t esp_flash_read_id(esp_flash_t *chip, uint32_t *id)
{
    assert(chip == partition.flash_chip && chip == &main_flash);
    *id = jedec_id;
    return read_id_result;
}

esp_err_t esp_flash_get_physical_size(esp_flash_t *chip, uint32_t *size)
{
    assert(chip == partition.flash_chip && chip == &main_flash);
    *size = physical_capacity;
    return size_result;
}

esp_err_t esp_flash_get_size(esp_flash_t *chip, uint32_t *size)
{
    assert(chip == partition.flash_chip && chip == &main_flash);
    *size = usable_capacity;
    return usable_result;
}

esp_err_t esp_flash_read_unique_chip_id(esp_flash_t *chip, uint64_t *uid)
{
    assert(chip == partition.flash_chip && chip == &main_flash && uid_reads < 2u);
    *uid = uids[uid_reads++];
    return uid_result;
}

esp_err_t esp_efuse_mac_get_default(uint8_t *mac)
{
    memcpy(mac, factory_mac, ieee802154 ? 8u : 6u);
    return mac_ok ? ESP_OK : ESP_FAIL;
}

size_t esp_mac_addr_len_get(esp_mac_type_t type)
{
    assert(type == ESP_MAC_IEEE802154);
    return ieee802154 ? 8u : 0u;
}

esp_err_t esp_partition_read(const esp_partition_t *part, size_t offset, void *out, size_t len)
{
    assert(part == &partition && offset == 0u && len == 1u);
    ++reads;
    memset(out, 0xff, len);
    return read_result;
}

esp_err_t esp_partition_write(const esp_partition_t *, size_t, const void *, size_t)
{
    assert(false);
    return ESP_FAIL;
}

esp_err_t esp_partition_erase_range(const esp_partition_t *, size_t, size_t)
{
    assert(false);
    return ESP_FAIL;
}

static void reset()
{
    assert(!iterator.live);
    partition = {&main_flash, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, 0x3d0000u, 0x1e000u,
                 OD_NOR_SECTOR_SIZE, false, false};
    matches = 1u;
    jedec_id = expected_jedec_id;
    main_flash.chip_id = expected_jedec_id;
    read_id_result = ESP_OK;
    physical_capacity = default_capacity;
    usable_capacity = default_capacity;
    size_result = ESP_OK;
    usable_result = ESP_OK;
    uid_reads = 0u;
    uid_result = ESP_OK;
    uids[0] = default_uid;
    uids[1] = default_uid;
    reads = 0u;
    read_result = ESP_OK;
    mac_ok = true;
    ieee802154 = true;
    const uint8_t sample[] = {0x60, 0x55, 0xf9, 0xff, 0xfe, 0xf7, 0x2c, 0xa2};
    memcpy(factory_mac, sample, sizeof factory_mac);
}

static void expect_no_medium()
{
    od_flash_nor_esp_media out = {};
    out.flash_uid = default_uid;
    out.has_flash_uid = true;
    assert(!od_flash_nor_esp_probe(&out));
    assert(out.length == 0u && out.flash_uid == 0u && !out.has_flash_uid);
    assert(!iterator.live && uid_reads == 0u);
}

int main()
{
    reset();
    od_flash_nor_esp_media out = {};
    assert(od_flash_nor_esp_probe(&out));
    assert(out.start == partition.address && out.length == partition.size);
    assert(out.capacity == default_capacity && reads == 1u && uid_reads == 2u);
    assert(out.jedec_id == expected_jedec_id);
    assert(out.has_flash_uid && out.flash_uid == default_uid);
    assert(out.board_mac_len == 8u && memcmp(out.board_mac, factory_mac, out.board_mac_len) == 0);

    reset();
    ieee802154 = false;
    assert(od_flash_nor_esp_probe(&out) && out.board_mac_len == 6u);
    assert(memcmp(out.board_mac, factory_mac, out.board_mac_len) == 0);
    assert(out.board_mac[6] == 0u && out.board_mac[7] == 0u);

    reset();
    matches = 0;
    expect_no_medium();
    reset();
    matches = 2;
    expect_no_medium();
    reset();
    partition.subtype = 0x83;
    expect_no_medium();
    reset();
    partition.encrypted = true;
    expect_no_medium();
    reset();
    partition.readonly = true;
    expect_no_medium();
    reset();
    partition.flash_chip = &external_flash;
    expect_no_medium();
    reset();
    partition.address++;
    expect_no_medium();
    reset();
    partition.erase_size *= 2u;
    expect_no_medium();
    reset();
    partition.size--;
    expect_no_medium();
    reset();
    partition.address = 0xfffff000u;
    expect_no_medium();
    reset();
    physical_capacity = partition.address;
    expect_no_medium();
    reset();
    usable_capacity = partition.address + partition.size - 1u;
    expect_no_medium();
    reset();
    jedec_id ^= 1u;
    expect_no_medium();
    reset();
    read_id_result = ESP_FAIL;
    expect_no_medium();
    reset();
    jedec_id = main_flash.chip_id = 0u;
    expect_no_medium();
    reset();
    jedec_id = main_flash.chip_id = 0xffffffu;
    expect_no_medium();
    reset();
    size_result = ESP_FAIL;
    expect_no_medium();
    reset();
    usable_result = ESP_FAIL;
    expect_no_medium();
    reset();
    read_result = ESP_FAIL;
    expect_no_medium();

    reset();
    uid_result = ESP_ERR_NOT_SUPPORTED;
    assert(od_flash_nor_esp_probe(&out) && !out.has_flash_uid);
    reset();
    uid_result = ESP_FAIL;
    assert(od_flash_nor_esp_probe(&out) && !out.has_flash_uid);
    reset();
    uids[1] ^= 1u;
    assert(od_flash_nor_esp_probe(&out) && !out.has_flash_uid);
    reset();
    uids[0] = uids[1] = UINT64_MAX;
    assert(od_flash_nor_esp_probe(&out) && !out.has_flash_uid);
    reset();
    uids[0] = uids[1] = 0u;
    assert(od_flash_nor_esp_probe(&out) && !out.has_flash_uid);
    reset();
    mac_ok = false;
    assert(od_flash_nor_esp_probe(&out) && out.board_mac_len == 0u);
    reset();
    factory_mac[0] |= 1u;
    assert(od_flash_nor_esp_probe(&out) && out.board_mac_len == 0u);
    reset();
    memset(factory_mac, 0, sizeof factory_mac);
    assert(od_flash_nor_esp_probe(&out) && out.board_mac_len == 0u);
    assert(!iterator.live);
}
