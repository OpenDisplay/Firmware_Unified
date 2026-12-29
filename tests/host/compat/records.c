#include "records.h"
#include "od_cmd_app.h"
#include "od_cmd_reply.h"
#include "../od_cmd_test_ctx.h"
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

/* Count the underlying commits as well as comparing the bytes after reboot. */
static const char *expected_write;
void record_write(const char *path)
{
    assert(expected_write && !strcmp(path, expected_write));
    expected_write = NULL;
}

static const od_reply_t owner_link = {OD_ORIGIN_BLE, 1u};
static bool ack;
od_txq_status_t od_cmd_reply(const od_cmd_ctx_t *ctx, const uint8_t *frame, uint16_t len)
{
    assert(od_reply_same(&ctx->rp, &owner_link) && ctx->r->remaining == 1);
    assert(ctx->was_protected && len == 4 && frame[0] == RESP_ACK && frame[1] == RESP_CONFIG_WRITE);
    ack = true;
    return OD_TXQ_OK;
}
od_txq_status_t od_cmd_reply_refusal(const od_cmd_ctx_t *ctx, const uint8_t *frame, uint16_t len)
{
    (void)ctx; (void)frame; (void)len;
    assert(false);
}
od_txq_status_t od_cmd_reply_plain(const od_cmd_ctx_t *ctx, const uint8_t *frame, uint16_t len)
{
    return od_cmd_reply_refusal(ctx, frame, len);
}
void od_cmd_flush_before_refresh(void) {}
void od_sec2_app_key_screen_changed(void) { assert(false); }

static void commit(uint8_t *payload, size_t n)
{
    assert(n <= CONFIG_CHUNK_SIZE);
    od_tx_reservation_t reservation;
    assert(od_txq_reserve(1, &reservation) == OD_TXQ_OK);
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(owner_link, &reservation,
                                              (uint16_t)(2u + OD_SEC2_H2D_MIN + n), true);
#if OD_COMPAT_SD
    expected_write = "nvs.opendisplay.config";
#else
    expected_write = "config";
#endif
    ack = false;
    assert(od_cmd_app_config_write(&ctx, od_span_make(payload, n)) == OD_CMD_OK && ack && !expected_write);
    od_txq_release(&reservation);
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
    commit(payload, n);
}

void host_rewrite(bool socket)
{
    uint8_t payload[OD_CONFIG_MAX_SIZE];
    FILE *f = fopen(socket ? "host-sd" : "host-raw", "rb");
    assert(f);
    size_t len = fread(payload, 1, sizeof payload, f);
    assert(feof(f) && fclose(f) == 0);
    commit(payload, len);
}

void od_hal_crypto_key_clear(od_hal_crypto_slot_t slot) { (void)slot; }
void od_hal_crypto_ecdh_discard(void) {}
enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    static uint8_t seed;
    while (len--) *buf++ = ++seed;
    return OD_HAL_CRYPTO_OK;
}

/* Use the old firmware's own boot writer. A different owner is provisioned
 * from the same origin and generation so only the key distinguishes it. */
void owner(bool create, bool changed)
{
    struct SecurityConfig sec = {.encryption_enabled = 1, .encryption_key = {1, 3, 5}};
    if (changed) sec.encryption_key[0]++;
    if (create) {
        assert(HISTORICAL);
        if (changed) assert(od_hal_secret_erase(OD_HAL_SECRET_KEY));
        assert(od_sec2_boot(&sec) == OD_SEC2_CLAIMED);
    }
    assert(od_sec2_boot(NULL) == OD_SEC2_CLAIMED && od_sec2_key_is(sec.encryption_key));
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

enum od_hal_crypto_status od_hal_crypto_cmac(const uint8_t key[16], const uint8_t *msg,
                                            uint32_t len, uint8_t out[16])
{
    return EVP_Q_mac(NULL, "CMAC", NULL, "AES-128-CBC", NULL, key, 16, msg, len, out, 16, NULL)
        ? OD_HAL_CRYPTO_OK : OD_HAL_CRYPTO_ERROR;
}

#if !HISTORICAL
#if OD_COMPAT_SD
const char *preference_path = "odstore.od_store.slideshow";
#else
const char *preference_path = "od_records";
#endif
void preference(bool set, bool ordered)
{
    const od_slideshow_preference_t next = {.mode = OD_SLIDESHOW_MODE_ORDERED, .count = 2, .ids = {1, 2}};
    od_slideshow_preference_t actual;
    if (set) {
        expected_write = preference_path;
        assert(od_slideshow_sources_set(&next) == 0 && !expected_write);
    }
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
void od_action_slot_done(uint32_t now) { (void)now; }
void od_watchdog_app_service(void) {}
bool od_xfer_active(void) { return false; }
#if !OD_COMPAT_SD
uint32_t od_xfer_app_now_ms(void) { return 0; }
bool od_store_display_app_legacy_pending(void) { return false; }
void od_xfer_app_set_displayed_etag(uint32_t tag) { (void)tag; }
#endif
static uint8_t expected_slot, expected_fill;
static bool queued;
void expect_legacy(uint8_t slot, uint8_t fill)
{
    expected_slot = slot;
    expected_fill = fill;
    queued = false;
}
bool legacy_queued(void) { return queued; }
bool od_display_from_slot_arm(uint8_t slot)
{
    assert(HISTORICAL && !queued && slot == expected_slot);
    image_slot(slot, expected_fill, 48000, false);
    queued = true;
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
#include "od_reply.h"

bool od_store_write_bound_to(uint8_t id) { (void)id; return false; }
static bool acknowledged;
od_txq_status_t od_reply(od_tx_reservation_t *r, const od_reply_t *rp, const uint8_t *data, uint16_t len)
{
    assert(od_reply_same(rp, &owner_link) && r->remaining == 1);
    assert(len == 3 && data[0] == RESP_ACK && data[1] == CMD_FLASH_ERASE && data[2] == FLASH_ERASE_ALL);
    acknowledged = true;
    return OD_TXQ_OK;
}

void erase_visible(void)
{
    const uint8_t all = FLASH_ERASE_ALL;
    od_tx_reservation_t reservation;
    assert(od_txq_reserve(1, &reservation) == OD_TXQ_OK);
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(owner_link, &reservation,
                                              (uint16_t)(2u + OD_SEC2_H2D_MIN + sizeof all), true);
    assert(od_cmd_app_flash_erase(&ctx, od_span_make(&all, 1)) == OD_CMD_OK && acknowledged);
    od_txq_release(&reservation);
    preference(false, true);
}
#endif
