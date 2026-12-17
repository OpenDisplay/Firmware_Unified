#include "records.h"
#include "od_hal_nvs.h"
#include "od_hal_secret.h"
#include "od_config_store.h"
#include "od_config_tlv.h"
#include <openssl/evp.h>

void save_bytes(const char *path, const void *data, size_t size)
{
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(data, 1, size, f) == size && fclose(f) == 0);
}

void read_bytes(const char *path, void *data, size_t size)
{
    FILE *f = fopen(path, "rb");
    assert(f && fread(data, 1, size, f) == size && fgetc(f) == EOF && fclose(f) == 0);
}

int od_hal_nvs_init(void) { return OD_HAL_NVS_OK; }
int od_hal_nvs_size(uint32_t *size)
{
    FILE *f = fopen("config", "rb");
    assert(f && fseek(f, 0, SEEK_END) == 0);
    *size = (uint32_t)ftell(f);
    assert(fclose(f) == 0);
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_read(uint32_t offset, void *buf, uint32_t len)
{
    FILE *f = fopen("config", "rb");
    assert(f && fseek(f, offset, SEEK_SET) == 0 && fread(buf, 1, len, f) == len && fclose(f) == 0);
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_write(const void *record, uint32_t len)
{
    save_bytes("config", record, len);
    return OD_HAL_NVS_OK;
}

/* Board zero selects the ESP32 socket. The old Nordic host omits the disabled carrier. */
void save_config(unsigned board, bool expanded)
{
    const struct SystemConfig system = {
        .pwr_pin = board ? 0x2b : 12, .pwr_pin_2 = HISTORICAL ? 0 : 0xff
    };
    const struct ManufacturerData manufacturer = {.manufacturer_id = 1, .board_type = board};
    const struct DisplayConfig display = {
        .data_pin = 4, .clk_pin = 5, .cs_pin = 10, .cs_pin_2 = 0xff,
        .pixel_width = 800, .pixel_height = 480, .color_scheme = OD_COLOR_SCHEME_MONO
    };
    const struct FlashConfig carrier = {
        .bus_instance = 0xff, .mosi_pin = 0x27, .sck_pin = 0x23, .cs_pin = 0x21,
        .power_pin = 0x2b, .power_active = 1, .miso_pin = 0x25, .wp_pin = 0xff, .hold_pin = 0xff
    };
    const struct FlashConfig sd = {
        .flash_ic_type = OD_FLASH_IC_SD_CARD, .mosi_pin = 4, .sck_pin = 5, .cs_pin = 6, .miso_pin = 7
    };
    const struct { uint8_t type; const void *data; size_t size; } packets[] = {
        {OD_PKT_SYSTEM, &system, sizeof system},
        {OD_PKT_MANUFACTURER, &manufacturer, sizeof manufacturer},
        {OD_PKT_DISPLAY, &display, sizeof display},
        {OD_PKT_FLASH, board ? &carrier : &sd, sizeof carrier}
    };
    uint8_t workspace[OD_CONFIG_STORE_MAX_RECORD];
    uint8_t payload[OD_CONFIG_MAX_SIZE] = {0, 0, 1};
    size_t n = 3;
    for (unsigned i = 0; i < (expanded ? 4u : 3u); ++i) {
        payload[n++] = 0;
        payload[n++] = packets[i].type;
        memcpy(payload + n, packets[i].data, packets[i].size);
        n += packets[i].size;
    }
    payload[0] = (uint8_t)(n + 2);
    payload[1] = (uint8_t)((n + 2) >> 8);
    uint16_t crc = od_config_tlv_crc16(od_span_make(payload, n));
    payload[n++] = (uint8_t)crc;
    payload[n++] = (uint8_t)(crc >> 8);
#if HISTORICAL
    save_bytes(expanded ? "host-sd" : "host-raw", payload, n);
#endif
    assert(od_config_store_save(workspace, sizeof workspace, payload, n) == OD_CONFIG_STORE_OK);
}

void host_rewrite(bool socket)
{
    uint8_t workspace[OD_CONFIG_STORE_MAX_RECORD];
    uint8_t payload[OD_CONFIG_MAX_SIZE];
    FILE *f = fopen(socket ? "host-sd" : "host-raw", "rb");
    assert(f);
    size_t len = fread(payload, 1, sizeof payload, f);
    assert(feof(f) && fclose(f) == 0);
    assert(od_config_store_save(workspace, sizeof workspace, payload, len) == OD_CONFIG_STORE_OK);
}

void load_config(struct od_config *config)
{
    uint8_t buf[OD_CONFIG_MAX_SIZE];
    uint32_t len = sizeof buf;
    assert(od_config_store_load(buf, &len) == OD_CONFIG_STORE_OK);
    assert(od_config_parse(config, od_span_make(buf, len), NULL) == OD_CFG_TLV_OK && config->loaded);
}

bool od_hal_secret_read(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
    assert(id == OD_HAL_SECRET_KEY || id == OD_HAL_SECRET_STATE);
    read_bytes(id == OD_HAL_SECRET_KEY ? "key" : "state", buf, len);
    return true;
}
bool od_hal_secret_write(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
    save_bytes(id == OD_HAL_SECRET_KEY ? "key" : "state", buf, len);
    return true;
}
void od_hal_crypto_key_clear(od_hal_crypto_slot_t slot) { (void)slot; }
void od_hal_crypto_ecdh_discard(void) {}
enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    static uint8_t seed;
    while (len--) *buf++ = ++seed;
    return OD_HAL_CRYPTO_OK;
}

/* Encode genuine OS2K/OS2S records with the historical codec. Change just the key to
 * challenge preference binding even when the generation and origin match. */
void owner(bool create, bool changed)
{
    struct od_sec2_key_rec k = {.origin = OD_SEC2_ORIGIN_CLAIMED, .gen = 7, .key = {1, 3, 5}};
    if (changed) k.key[0]++;
    if (create) {
        struct od_sec2_state_rec s = {.key_gen = k.gen};
        uint8_t key[OD_SEC2_OS2K_LEN], state[OD_SEC2_OS2S_LEN];
        od_sec2_os2k_encode(&k, key);
        od_sec2_os2s_encode(&s, state);
        assert(od_hal_secret_write(OD_HAL_SECRET_KEY, key, sizeof key));
        assert(od_hal_secret_write(OD_HAL_SECRET_STATE, state, sizeof state));
    }
    assert(od_sec2_boot(NULL) == OD_SEC2_CLAIMED && od_sec2_key_is(k.key));
}

static uint32_t digest(uint8_t fill, uint32_t size)
{
    static uint8_t data[48000];
    memset(data, fill, size);
    return od_imgstore_crc32(0, data, size);
}

void image_slot(uint8_t slot, uint8_t fill, uint32_t size, bool create)
{
    static uint8_t data[48000];
    od_store_slot_t meta;
    if (create) {
        memset(data, fill, size);
        assert(od_store_begin(slot, 800, 480, OD_COLOR_SCHEME_MONO, 1, size));
        assert(od_store_write(data, size) && od_store_finish(NULL));
    }
    assert(od_store_slot(slot, &meta) && meta.state == OD_SLOT_VALID);
    assert(meta.width == 800 && meta.height == 480 && meta.pass_count == 1);
    assert(meta.colour_scheme == OD_COLOR_SCHEME_MONO);
    assert(meta.payload_len == size && meta.digest == digest(fill, size));
    memset(data, 0, size);
    assert(od_store_read(slot, 0, data, size));
    for (unsigned i = 0; i < size; ++i) assert(data[i] == fill);
}

#if !HISTORICAL
enum od_hal_crypto_status od_hal_crypto_cmac(const uint8_t key[16], const uint8_t *msg,
                                            uint32_t len, uint8_t out[16])
{
    return EVP_Q_mac(NULL, "CMAC", NULL, "AES-128-CBC", NULL, key, 16, msg, len, out, 16, NULL)
        ? OD_HAL_CRYPTO_OK : OD_HAL_CRYPTO_ERROR;
}

int od_hal_nvs_slideshow_read(void *record, uint32_t len)
{
    FILE *f = fopen("preference", "rb");
    if (!f) return OD_HAL_NVS_ENOENT;
    assert(fclose(f) == 0);
    read_bytes("preference", record, len);
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_slideshow_write(const void *record, uint32_t len)
{
    save_bytes("preference", record, len);
    return OD_HAL_NVS_OK;
}
void preference(bool set, bool ordered)
{
    const od_slideshow_preference_t next = {.mode = OD_SLIDESHOW_MODE_ORDERED, .count = 2, .ids = {1, 2}};
    od_slideshow_preference_t actual;
    if (set) assert(od_slideshow_sources_set(&next) == 0);
    assert(od_slideshow_sources_get(&actual) == 0);
    assert(actual.mode == (ordered ? OD_SLIDESHOW_MODE_ORDERED : OD_SLIDESHOW_MODE_LEGACY));
    if (ordered) assert(actual.count == 2 && actual.ids[0] == 1 && actual.ids[1] == 2);
}

void inspect(uint8_t id, uint8_t fill, bool adopt)
{
    const od_store_binding_t *b = od_store_registry_find(od_store_inventory_app_registry(), id);
    od_store_inventory_snapshot_t s;
    od_store_slot_t slot;
    assert(b && od_store_inventory_app_snapshot(b, &s) == 0);
    if (adopt) {
        uint64_t proof;
        bool uncertain;
        assert(s.state == OD_STORE_STATE_READ_ONLY && (s.flags & OD_STORE_FLAG_ADOPT));
        assert(od_store_adopt(b, s.proof, true, true, &proof, &uncertain) == 0);
        assert(od_store_inventory_app_snapshot(b, &s) == 0 && s.proof == proof);
    }
    assert(s.state == OD_STORE_STATE_AVAILABLE);
    assert(od_store_inventory_app_open(b, s.proof) == 0);
    assert(od_store_inventory_app_slot(0, &slot) && od_store_inventory_app_close() == 0);
    assert(slot.state == OD_SLOT_VALID && slot.digest == digest(fill, 48000));
}
#endif

uint32_t od_sec2_app_now_ms(void) { return 0; }
uint32_t od_xfer_app_now_ms(void) { return 0; }
void od_action_slot_done(uint32_t now) { (void)now; }
void od_watchdog_app_service(void) {}
bool od_xfer_active(void) { return false; }
bool od_store_display_app_legacy_pending(void) { return false; }
int od_hal_nvs_slideshow_erase(void) { assert(false); }
uint16_t od_txq_depth(void) { return 0; }
void od_xfer_app_set_displayed_etag(uint32_t tag) { (void)tag; }
bool od_display_from_slot_arm(uint8_t slot)
{
    assert(HISTORICAL && slot == 0);
    return true;
}
bool od_action_app_display_busy(void) { return false; }
#if !HISTORICAL
bool od_store_initialize_authorized(const od_cmd_ctx_t *ctx) { return !ctx; }
#endif
bool od_action_busy(void) { return false; }
bool od_store_write_active(void) { return false; }
void od_xfer_replace_active(void) {}

#if !HISTORICAL
#include "od_cmd_app.h"
#include "od_reply.h"

bool od_store_write_bound_to(uint8_t id) { (void)id; return false; }
static bool acknowledged;
od_txq_status_t od_reply(od_tx_reservation_t *r, const od_reply_t *rp, const uint8_t *data, uint16_t len)
{
    (void)r;
    (void)rp;
    assert(len == 3 && data[0] == RESP_ACK && data[1] == CMD_FLASH_ERASE && data[2] == FLASH_ERASE_ALL);
    acknowledged = true;
    return OD_TXQ_OK;
}

void erase_visible(void)
{
    const uint8_t all = FLASH_ERASE_ALL;
    const od_cmd_ctx_t ctx = {.was_protected = true};
    assert(od_cmd_app_flash_erase(&ctx, od_span_make(&all, 1)) == OD_CMD_OK && acknowledged);
    preference(false, true);
}
#endif
