#include "od_flash_nor_esp.h"

#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "od_sec2.h"
#include "od_smp.h"
#include "esp_system.h"
#include "od_health_app.h"
#include "od_health.h"
#include "esp_timer.h"
#include "esp_partition.h"
#include "od_flash_nor.h"
#include "od_imgstore.h"
#include "od_partition_esp.h"

#include <cassert>
#include <cstring>
#include <initializer_list>

static constexpr uint32_t expected_jedec_id = 0xef4016u;
static esp_flash_t main_flash = {expected_jedec_id};
static esp_flash_t external_flash;
esp_flash_t *esp_flash_default_chip = &main_flash;
static constexpr uint32_t default_capacity = 0x400000u;
static constexpr uint64_t default_uid = 0x123456789abcdef0u;
static esp_partition_t partition;
static esp_partition_t entries[4];
static unsigned matches;

extern "C" void _od_log(int, const char *, ...) {}
static uint32_t jedec_id;
static esp_err_t read_id_result;
static uint32_t physical_capacity;
static uint32_t usable_capacity;
static esp_err_t size_result;
static esp_err_t usable_result;
static unsigned uid_reads;
static esp_err_t uid_results[2];
static bool uid_untouched[2];
static uint64_t uids[2];
static esp_err_t read_result;
static unsigned reads;
static uint8_t raw_prefix[OD_IMGSTORE_PREFIX_SIZE];
static uint32_t raw_claim;

uint32_t od_imgstore_claimed_extent(od_span_t prefix)
{
    assert(prefix.n == sizeof raw_prefix && memcmp(prefix.p, raw_prefix, prefix.n) == 0);
    return raw_claim;
}
static bool mac_ok;
static bool ieee802154;
static uint8_t factory_mac[8];

struct esp_partition_iterator {
    unsigned index;
    bool live;
    int type;
    int subtype;
    const char *label;
};
static esp_partition_iterator iterator;

static const esp_partition_t *entry(unsigned index)
{
    return index == 0 ? &partition : &entries[index - 1u];
}

static esp_partition_iterator_t find_match()
{
    while (iterator.index < matches) {
        const auto *part = entry(iterator.index);
        if ((iterator.type == ESP_PARTITION_TYPE_ANY || iterator.type == part->type) &&
            (iterator.subtype == ESP_PARTITION_SUBTYPE_ANY || iterator.subtype == part->subtype) &&
            (iterator.label == nullptr || strcmp(iterator.label, part->label) == 0)) {
            return &iterator;
        }
        ++iterator.index;
    }
    esp_partition_iterator_release(&iterator);
    return nullptr;
}

esp_partition_iterator_t esp_partition_find(int type, int subtype, const char *label)
{
    assert(!iterator.live);
    iterator = {0u, true, type, subtype, label};
    return find_match();
}

esp_partition_iterator_t esp_partition_next(esp_partition_iterator_t it)
{
    assert(it->live);
    ++it->index;
    return find_match();
}

const esp_partition_t *esp_partition_get(esp_partition_iterator_t it)
{
    assert(it->live && it->index < matches);
    return entry(it->index);
}

void esp_partition_iterator_release(esp_partition_iterator_t it)
{
    assert(it->live);
    it->live = false;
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
    const unsigned read = uid_reads++;
    if (!uid_untouched[read]) *uid = uids[read];
    return uid_results[read];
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
    assert(part == &partition && offset == 0u && (len == 1u || len == sizeof raw_prefix));
    ++reads;
    memcpy(out, raw_prefix, len);
    return read_result;
}

static void reset()
{
    assert(!iterator.live);
    partition = {&main_flash, ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS,
                 0x3d0000u, 0x1e000u, OD_NOR_SECTOR_SIZE, "spiffs", false, false};
    entries[0] = partition;
    matches = 1u;
    jedec_id = expected_jedec_id;
    main_flash.chip_id = expected_jedec_id;
    read_id_result = ESP_OK;
    physical_capacity = default_capacity;
    usable_capacity = default_capacity;
    size_result = ESP_OK;
    usable_result = ESP_OK;
    uid_reads = 0u;
    uid_results[0] = uid_results[1] = ESP_OK;
    uid_untouched[0] = uid_untouched[1] = false;
    uids[0] = default_uid;
    uids[1] = default_uid;
    reads = 0u;
    memset(raw_prefix, 0xff, sizeof raw_prefix);
    raw_claim = 0u;
    read_result = ESP_OK;
    mac_ok = true;
    ieee802154 = true;
    const uint8_t sample[] = {0x60, 0x55, 0xf9, 0xff, 0xfe, 0xf7, 0x2c, 0xa2};
    memcpy(factory_mac, sample, sizeof factory_mac);
}

static void expect_no_medium(unsigned expected_uid_reads = 0u)
{
    od_flash_nor_esp_media out = {};
    out.flash_uid = default_uid;
    out.has_flash_uid = true;
    assert(!od_flash_nor_esp_probe(&out));
    assert(out.length == 0u && out.flash_uid == 0u && !out.has_flash_uid);
    assert(!iterator.live && uid_reads == expected_uid_reads);
}

static unsigned begins, writes, selections, confirmations;
static uint8_t reply;
const esp_partition_t *esp_ota_get_running_partition() { return &entries[0]; }
const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *) { return &entries[1]; }
int esp_partition_get_sha256(const esp_partition_t *part, uint8_t *hash)
{
    memset(hash, part == &entries[0] ? 1 : 0, 32);
    return ESP_OK;
}
int esp_ota_begin(const esp_partition_t *part, int, esp_ota_handle_t *handle)
{
    assert(part == &entries[1]);
    *handle = 1;
    ++begins;
    return ESP_OK;
}
int esp_ota_write(esp_ota_handle_t, const void *, size_t) { ++writes; return ESP_OK; }
static const esp_partition_t *boot_partition = &entries[0];
static esp_ota_img_states_t run_state = ESP_OTA_IMG_PENDING_VERIFY;
static int select_result = ESP_OK;
const esp_partition_t *esp_ota_get_boot_partition() { return boot_partition; }
int esp_ota_get_state_partition(const esp_partition_t *, esp_ota_img_states_t *state)
{
    *state = run_state;
    return ESP_OK;
}
int esp_ota_set_boot_partition(const esp_partition_t *part)
{
    if (select_result != ESP_OK) return select_result;
    boot_partition = part;
    if (part == &entries[0]) run_state = ESP_OTA_IMG_NEW;
    ++selections;
    return ESP_OK;
}
static int confirm_result = ESP_OK;
int esp_ota_mark_app_valid_cancel_rollback()
{
    if (confirm_result != ESP_OK) return confirm_result;
    ++confirmations;
    run_state = ESP_OTA_IMG_VALID;
    return ESP_OK;
}
static unsigned rollbacks, reboots;
int esp_ota_mark_app_invalid_rollback() { ++rollbacks; return ESP_OK; }
void reboot() { ++reboots; }
extern "C" bool od_claim_mode_before_reboot() { return true; }
static enum od_sec2_state sec_state = OD_SEC2_UNCLAIMED;
enum od_sec2_state od_sec2_state() { return sec_state; }
bool od_smp_encryption_on() { return sec_state != OD_SEC2_UNCLAIMED; }
void od_smp_note_activity() {}
void od_ble_smp_fast_link(uint16_t) {}
int od_ble_smp_notify(uint16_t, const uint8_t *data, size_t len)
{
    reply = len == 13 ? data[12] : 0;
    return (int)len;
}

extern "C" bool od_claim_app_update_hold(bool acquire);

// The peer left and nobody came back for two minutes.
static void drop_upload()
{
    timer_result = ESP_FAIL;
    od_smp_link_lost();
    timer_result = ESP_OK;
    od_smp_link_lost(); // a timer that could not be made is tried again
    const unsigned starts = timer_starts;
    now_us += 60000000;
    od_smp_link_lost(); // a link without an SMP frame
    assert(timer_starts == starts);
    now_us += 60000000;
    timer_callback(nullptr);
}

/* An image that a peer selected before the claim: the claim keeps the running one, and the peer is
 * refused during the claim and after it. */
static void test_claim_ends_an_update()
{
    const uint8_t select[48] = {2,0,0,40,0,1,0,0, 0xa1,0x64,'h','a','s','h',0x58,32};
    const uint8_t begin[] = {2,0,0,18,0,1,0,1, 0xa3,0x63,'o','f','f',0,0x63,'l','e','n',2,
                             0x64,'d','a','t','a',0x41,0xe9};

    const uint32_t otadata = entries[2].address;

    for (auto state : {ESP_OTA_IMG_VALID, ESP_OTA_IMG_PENDING_VERIFY}) {
        sec_state = OD_SEC2_UNCLAIMED;
        run_state = state;
        boot_partition = &entries[0];
        selections = 0;
        od_smp_rx(1, select, sizeof select);
        od_smp_rx(1, select, sizeof select);
        assert(reply == 0 && boot_partition == &entries[1] && selections == 1);
        select_result = ESP_FAIL;
        assert(!od_claim_app_update_hold(true));
        select_result = ESP_OK;
        entries[2].address = partition.address; // the store would overwrite the boot selection
        assert(!od_claim_app_update_hold(true) && boot_partition == &entries[1]);
        entries[2].address = otadata;
        begins = 0;
        od_smp_rx(1, begin, sizeof begin);
        assert(begins == 1); // the refused claim let go of the updater
        drop_upload();
        confirm_result = ESP_FAIL;
        assert(!od_claim_app_update_hold(true) && boot_partition == &entries[0]);
        assert(!od_claim_app_update_hold(true)); // still on trial
        confirm_result = ESP_OK;
        assert(od_claim_app_update_hold(true) && run_state == ESP_OTA_IMG_VALID);
        confirmations = selections = 0;
        assert(od_claim_app_update_hold(true) && !confirmations && !selections);
        od_smp_rx(1, select, sizeof select);
        assert(boot_partition == &entries[0]);
        od_smp_unlock(); // not the owner's
        sec_state = OD_SEC2_CLAIMED;
        assert(od_claim_app_update_hold(false));
        reply = 0;
        od_smp_rx(1, select, sizeof select);
        assert(reply == 11 && boot_partition == &entries[0]);
    }

    // Nothing selected, but the running image is on trial.
    sec_state = OD_SEC2_UNCLAIMED;
    for (auto state : {ESP_OTA_IMG_NEW, ESP_OTA_IMG_PENDING_VERIFY}) {
        run_state = state;
        confirm_result = ESP_FAIL;
        assert(!od_claim_app_update_hold(true));
        confirm_result = ESP_OK;
        assert(od_claim_app_update_hold(true) && run_state == ESP_OTA_IMG_VALID);
    }
    // Two entries for it: the first says aborted, the other may be on trial or missing.
    run_state = ESP_OTA_IMG_ABORTED;
    confirm_result = ESP_FAIL;
    assert(od_claim_app_update_hold(true));
    confirm_result = ESP_OK;
    assert(od_claim_app_update_hold(true) && run_state == ESP_OTA_IMG_VALID);
    assert(od_claim_app_update_hold(false));

    // The owner's unlock ends with the ownership.
    const uint8_t params[] = {0,0,0,1,0,0,0,6, 0xa0};
    od_smp_unlock();
    reply = 0;
    od_smp_rx(1, params, sizeof params);
    assert(reply != 11);
    sec_state = OD_SEC2_LOCKED;
    od_smp_rx(1, params, sizeof params);
    assert(reply == 11);
    sec_state = OD_SEC2_UNCLAIMED;
    assert(od_claim_app_update_hold(true) && od_claim_app_update_hold(false));
    sec_state = OD_SEC2_CLAIMED;
    reply = 0;
    od_smp_rx(1, params, sizeof params);
    assert(reply == 11);
    sec_state = OD_SEC2_UNCLAIMED;

    begins = 0;
    od_smp_rx(1, begin, sizeof begin);
    assert(begins == 1 && !od_claim_app_update_hold(true)); // an upload runs

    drop_upload();
    assert(od_claim_app_update_hold(true) && od_claim_app_update_hold(false));
}

// Without a timer the restart comes at once, and a claim waits for it.
static void test_restart()
{
    const uint8_t restart[] = {2,0,0,1,0,0,0,5, 0xa0};

    boot_partition = &entries[0];
    run_state = ESP_OTA_IMG_VALID;
    assert(od_claim_app_update_hold(true) && od_claim_app_update_hold(false));
    timer_result = ESP_FAIL;
    od_smp_rx(1, restart, sizeof restart);
    assert(restarts == 1 && !od_claim_app_update_hold(true));
}

static void check_smp(bool upload, bool confirm)
{
    boot_partition = &entries[0];
    run_state = ESP_OTA_IMG_PENDING_VERIFY;
    const uint8_t image[] = {2,0,0,18,0,1,0,1, 0xa3,0x63,'o','f','f',0,0x63,'l','e','n',1,
                             0x64,'d','a','t','a',0x41,0xe9};
    const uint8_t select[48] = {2,0,0,40,0,1,0,0, 0xa1,0x64,'h','a','s','h',0x58,32};
    const uint8_t keep[] = {2,0,0,10,0,1,0,0, 0xa1,0x67,'c','o','n','f','i','r','m',0xf5};
    begins = writes = selections = confirmations = 0;
    reply = 0xff;
    od_smp_rx(1, image, sizeof image);
    assert(reply == (upload ? 0 : 8) && begins == upload && writes == upload);
    od_smp_rx(1, select, sizeof select);
    assert(reply == (upload ? 0 : 3) && selections == upload);
    od_smp_rx(1, keep, sizeof keep);
    assert(reply == (confirm ? 0 : 6) && confirmations == confirm);

    od_health_app_boot();
    od_health_app_tick(); // Consume any SMP confirmation.
    run_state = ESP_OTA_IMG_PENDING_VERIFY;
    od_health_app_boot();
    confirmations = rollbacks = reboots = 0;
    od_health_app_served();
    od_health_app_tick();
    assert(confirmations == confirm);
    run_state = ESP_OTA_IMG_PENDING_VERIFY;
    od_health_app_boot();
    for (unsigned i = 0; i < OD_HEALTH_DEAD_LINKS; ++i) {
        od_health_app_link_opened();
        now_us += OD_HEALTH_DEAD_LINK_MS * 1000;
        od_health_app_link_closed();
        od_health_app_tick();
    }
    assert(rollbacks == confirm && reboots == confirm);
}

static void test_installed_layouts()
{
    reset();
    matches = 5;
    physical_capacity = 0x2000000u;
    for (bool large : {false, true}) {
        usable_capacity = large ? physical_capacity : 0x1000000u;
        const uint32_t slot_size = large ? 0x280000u : 0x640000u;
        partition.address = 0x10000u + 2u * slot_size;
        partition.size = large ? 0x1ace000u : 0x34e000u;
        entries[0] = {&main_flash, ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_MIN,
                      0x10000u, slot_size, OD_NOR_SECTOR_SIZE, "app0", false, false};
        entries[1] = entries[0];
        entries[1].address += slot_size;
        entries[1].subtype++;
        std::strcpy(entries[1].label, "app1");
        entries[2] = {&main_flash, ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA,
                      0xe000u, 0x2000u, OD_NOR_SECTOR_SIZE, "otadata", false, false};
        entries[3] = {&main_flash, ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS,
                      partition.address + partition.size, 0x10000u, OD_NOR_SECTOR_SIZE,
                      "odstore", false, false};
        assert(od_partition_esp_raw() == &partition && (od_partition_esp_settings_state() == OD_ESP_SETTINGS_READY));
        const auto *next = od_partition_esp_ota(&entries[0], &entries[1]);
        assert(next == &entries[1] && next->size == slot_size);
        assert(!od_partition_esp_ota(&entries[0], &entries[0]));
        assert((0x300000u <= next->size) == !large);
        if (!large) {
            // 71 x 49,152-byte slots would reach into the new settings partition.
            raw_claim = 0x1000u + 71u * 49152u;
            assert(od_partition_esp_settings_state() == OD_ESP_SETTINGS_INVALID);
            std::strcpy(entries[3].label, "nvs");
            assert(!od_partition_esp_nvs_writable());
            entries[3].address = partition.address + raw_claim;
            assert(od_partition_esp_nvs_writable());
            raw_claim = UINT32_MAX;
            assert(!od_partition_esp_nvs_writable());
            entries[3].address = 0x9000u;
            entries[3].size = 0x5000u;
            assert(od_partition_esp_nvs_writable());
            check_smp(true, true);
            test_claim_ends_an_update();
            raw_claim = 0x1000u + 71u * 49152u;
            check_smp(true, true);
            // Move RAW between the apps. The table is disjoint, but the retained tail
            // reaches into the next slot or OTA metadata.
            partition.address = 0x300000u;
            entries[0].size = 0x2f0000u;
            entries[1].address = 0x650000u;
            check_smp(false, true);
            entries[1].address += 0x10000u;
            check_smp(true, true);
            entries[2].address = partition.address + partition.size;
            check_smp(false, false);
            entries[2].address = partition.address + raw_claim;
            check_smp(true, true);
            raw_claim = UINT32_MAX;
            check_smp(false, false);
            entries[2].address = 0xe000u;
            check_smp(false, true);
            entries[2].address = 0x655000u;
            entries[3].address = 0xfde000u;
            std::strcpy(entries[3].label, "odstore");
            assert(od_partition_esp_settings_state() == OD_ESP_SETTINGS_INVALID);
            raw_claim = 0u;
            read_result = ESP_FAIL;
            check_smp(false, false);
            read_result = ESP_OK;
        }
    }

    --matches; // Older, otherwise compatible layout without playback settings.
    assert(od_partition_esp_settings_state() == OD_ESP_SETTINGS_ABSENT);
    assert(od_partition_esp_raw() == &partition);
    assert(od_partition_esp_ota(&entries[0], &entries[1]) == &entries[1]);
    ++matches;

    entries[3].address -= OD_NOR_SECTOR_SIZE;
    assert(!od_partition_esp_raw() && !(od_partition_esp_settings_state() == OD_ESP_SETTINGS_READY));
    assert(!od_partition_esp_ota(&entries[0], &entries[1]));
    entries[3].address += OD_NOR_SECTOR_SIZE;
    physical_capacity = 0x1000000u;
    assert(!od_partition_esp_raw() && !(od_partition_esp_settings_state() == OD_ESP_SETTINGS_READY));
    assert(!od_partition_esp_ota(&entries[0], &entries[1]));
    assert(!iterator.live);
}

int main()
{
    test_installed_layouts();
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
    uid_untouched[0] = uid_untouched[1] = true;
    uid_results[0] = uid_results[1] = ESP_ERR_NOT_SUPPORTED;
    assert(od_flash_nor_esp_probe(&out) && !out.has_flash_uid && out.flash_uid == 0u);
    assert(uid_reads == 2u && out.jedec_id == expected_jedec_id && out.length == partition.size);
    reset();
    uid_untouched[0] = uid_untouched[1] = true;
    uid_results[0] = ESP_ERR_NOT_SUPPORTED;
    uid_results[1] = ESP_FAIL;
    expect_no_medium(2u);
    reset();
    uid_untouched[0] = true;
    uid_results[0] = ESP_ERR_NOT_SUPPORTED;
    expect_no_medium(2u);
    reset();
    uid_untouched[1] = true;
    uid_results[1] = ESP_ERR_NOT_SUPPORTED;
    expect_no_medium(2u);

    // The generic driver writes an empty response before returning NOT_SUPPORTED.
    const uint64_t empty[] = {0u, UINT64_MAX};
    for (uint64_t value : empty) {
        reset();
        uids[0] = value;
        uid_results[0] = ESP_ERR_NOT_SUPPORTED;
        expect_no_medium(1u);
        reset();
        uid_untouched[0] = true;
        uid_results[0] = ESP_ERR_NOT_SUPPORTED;
        uids[1] = value;
        uid_results[1] = ESP_ERR_NOT_SUPPORTED;
        expect_no_medium(2u);
    }
    reset();
    uid_results[0] = ESP_FAIL;
    expect_no_medium(1u);
    reset();
    uid_results[1] = ESP_FAIL;
    expect_no_medium(2u);
    reset();
    uid_results[1] = ESP_ERR_NOT_SUPPORTED;
    expect_no_medium(2u);
    reset();
    uids[1] ^= 1u;
    expect_no_medium(2u);
    reset();
    uids[0] = uids[1] = UINT64_MAX;
    expect_no_medium(2u);
    reset();
    uids[0] = uids[1] = 0u;
    expect_no_medium(2u);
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
    test_restart();
}
