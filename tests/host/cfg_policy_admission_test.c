/* CONFIG_WRITE and PRELOAD with the production policy and index over RAM-backed NVS. */
#include "drive_fixture.h"
#include "od_check.h"

#include "od_cfg_index.h"
#include "od_cfg_policy.h"
#include "od_config.h"
#include "od_cmd_app.h"
#include "od_cmd_reply.h"
#include "od_cmd_test_ctx.h"
#include "od_flash_app.h"
#include "od_hal_crypto.h"
#include "od_sec2_app.h"
#include "od_reply.h"
#include "od_store.h"
#include "od_store_registry.h"
#include "opendisplay_ble.h"
#include "opendisplay_config_storage.h"
#include "opendisplay_display.h"

static uint8_t reply[4];
static uint16_t reply_len;
static unsigned reloads;
static unsigned store_queries;
enum { CARRIER_ID = 14u };

#if OD_STORE_CONFIG_BINDINGS
enum { LEGACY_ID = 3u };
static const od_store_binding_t legacy = {
    .id = LEGACY_ID, .kind = OD_STORE_KIND_SPI_NOR, .route = 0u, .chip_select = 25u,
    .length = 2u * 1024u * 1024u,
};
static const od_store_binding_t carrier = {
    .id = CARRIER_ID, .kind = OD_STORE_KIND_SPI_NOR, .route = 1u, .chip_select = 9u,
    .length = 4u * 1024u * 1024u,
};
static od_store_registry_t running;

static bool reload_bindings(od_store_registry_t *registry, od_span_t config)
{
    return od_store_registry_reload(registry, &legacy, 1u, LEGACY_ID, &carrier, 1u, config);
}

bool od_store_app_admit_bindings(od_span_t config)
{
    od_store_registry_t candidate = {0};
    return reload_bindings(&candidate, config);
}

static bool load_bindings(od_store_registry_t *registry)
{
    uint8_t stored[OD_CONFIG_MAX_SIZE];
    uint32_t len = sizeof stored;

    return od_config_store_load(stored, &len) == OD_CONFIG_STORE_OK &&
           reload_bindings(registry, od_span_make(stored, len));
}

#endif

bool opendisplay_display_config_busy(void) { return false; }
const struct od_config *od_ident_app_config(void) { return NULL; }
void od_sec2_app_key_screen_changed(void) { abort(); }

enum od_hal_crypto_status od_hal_crypto_cmac(const uint8_t key[16], const uint8_t *msg,
                                             uint32_t len, uint8_t out[16])
{
    (void)key;
    (void)msg;
    (void)len;
    (void)out;
    abort();
}

void opendisplay_ble_reload_config_from_nvm(void)
{
    ++reloads;
    (void)od_cfg_index_build();
#if OD_STORE_CONFIG_BINDINGS
    CHECK(load_bindings(&running));
#endif
}

bool saveConfig(uint8_t *data, uint32_t len)
{
    static uint8_t workspace[OD_CONFIG_STORE_MAX_RECORD];

    return od_cfg_policy_save(workspace, sizeof workspace, data, len) == OD_CONFIG_STORE_OK;
}

const od_store_info_t *od_store_status(void)
{
    static const od_store_info_t info = {.mounted = true, .slot_count = 2u};

    ++store_queries;
    return &info;
}

od_txq_status_t od_reply(od_tx_reservation_t *r, const od_reply_t *peer,
                         const uint8_t *frame, uint16_t len)
{
    (void)r;
    (void)peer;
    reply_len = len;
    if (len <= sizeof reply) {
        memcpy(reply, frame, len);
    }
    return OD_TXQ_OK;
}

od_txq_status_t od_cmd_reply(const od_cmd_ctx_t *ctx, const uint8_t *frame, uint16_t len)
{
    return od_reply(ctx->r, &ctx->rp, frame, len);
}

od_txq_status_t od_cmd_reply_refusal(const od_cmd_ctx_t *ctx, const uint8_t *frame, uint16_t len)
{
    return od_cmd_reply(ctx, frame, len);
}

static void expect_reply(uint8_t status, uint8_t opcode)
{
    const uint8_t expected[] = {status, opcode, 0u, 0u};

    CHECK(reply_len == sizeof expected && memcmp(reply, expected, sizeof expected) == 0);
    reply_len = 0u;
}

static void make_config(fx_cfg_t *c, unsigned fillers, uint16_t width, uint8_t timestamp,
                        bool swap_map)
{
    const struct DisplayConfig display = fx_display(0u, width, 32u, OD_COLOR_SCHEME_BWRY);
    const struct DisplayPanelHead panel = {
        .code_map = {0u, 1u, swap_map ? 3u : 2u, swap_map ? 2u : 3u}
    };
    const struct SystemConfig system = {0};
    const struct ManufacturerData manufacturer = {.simple_config_configured_at = {timestamp}};
    const struct PowerOption power = {0};
    const uint8_t action[] = {0u, 0u};

    fx_cfg_begin(c, 1u);
    fx_cfg_legacy(c, 0x01u, &system, sizeof system);
    fx_cfg_legacy(c, 0x02u, &manufacturer, sizeof manufacturer);
    fx_cfg_legacy(c, 0x04u, &power, sizeof power);
    fx_cfg_legacy(c, 0x20u, &display, sizeof display);
    for (unsigned i = 0u; i < fillers; ++i) {
        fx_cfg_ext(c, OD_PKT_ACTION_TABLE, action, sizeof action);
    }
    fx_cfg_ext(c, OD_PKT_DISPLAY_PANEL, &panel, sizeof panel);
    fx_cfg_finish(c);
}

static void expect_write(const od_cmd_ctx_t *ctx, const fx_cfg_t *cfg, bool accepted)
{
    if (cfg->n <= CONFIG_CHUNK_SIZE) {
        CHECK(od_cmd_app_config_write(ctx, od_span_make(cfg->b, cfg->n)) ==
              (accepted ? OD_CMD_OK : OD_CMD_NACK));
        expect_reply(accepted ? RESP_ACK : RESP_NACK, RESP_CONFIG_WRITE);
        return;
    }

    uint8_t first[CONFIG_CHUNK_SIZE_WITH_PREFIX] = {(uint8_t)cfg->n, (uint8_t)(cfg->n >> 8)};
    const uint32_t generation = od_config_store_generation();
    const unsigned writes = fx_nvs_writes;
    const unsigned prior_reloads = reloads;

    memcpy(first + 2u, cfg->b, CONFIG_CHUNK_SIZE);
    CHECK(od_cmd_app_config_write(ctx, od_span_make(first, sizeof first)) == OD_CMD_OK);
    expect_reply(RESP_ACK, RESP_CONFIG_WRITE);

    uint32_t off = CONFIG_CHUNK_SIZE;
    while (cfg->n - off > CONFIG_CHUNK_SIZE) {
        CHECK(od_cmd_app_config_chunk(ctx, od_span_make(cfg->b + off, CONFIG_CHUNK_SIZE)) == OD_CMD_OK);
        expect_reply(RESP_ACK, RESP_CONFIG_CHUNK);
        off += CONFIG_CHUNK_SIZE;
    }
    CHECK(fx_nvs_writes == writes && od_config_store_generation() == generation);
    CHECK(reloads == prior_reloads);

    od_span_t final = od_span_make(cfg->b + off, cfg->n - off);
    CHECK(od_cmd_app_config_chunk(ctx, final) == (accepted ? OD_CMD_OK : OD_CMD_NACK));
    expect_reply(accepted ? RESP_ACK : RESP_NACK, RESP_CONFIG_CHUNK);
    if (!accepted) {
        CHECK(od_cmd_app_config_chunk(ctx, final) == OD_CMD_NACK);
        expect_reply(RESP_NACK, RESP_CONFIG_CHUNK);
    }
}

static void check_commit(const od_cmd_ctx_t *ctx, const fx_cfg_t *candidate, bool accepted)
{
    uint8_t prior[OD_CONFIG_STORE_MAX_RECORD];
    const uint32_t prior_len = fx_nvs_len;
    const uint32_t generation = od_config_store_generation();
    const unsigned writes = fx_nvs_writes;
    const unsigned prior_reloads = reloads;
    const uint8_t slot = 1u;

    memcpy(prior, fx_nvs, prior_len);
    CHECK(od_cmd_app_flash_preload(ctx, od_span_make(&slot, sizeof slot)) == OD_CMD_OK);
    CHECK(reply_len == 3u && reply[0] == RESP_ACK && reply[1] == RESP_FLASH_PRELOAD && reply[2] == slot);
    reply_len = 0u;
    expect_write(ctx, candidate, accepted);

    if (accepted) {
        CHECK(fx_nvs_writes == writes + 1u && od_config_store_generation() == generation + 2u);
        CHECK(reloads == prior_reloads + 1u && od_cfg_index_current());
        CHECK(fx_nvs_len == OD_CONFIG_STORE_HEADER_SIZE + candidate->n);
        CHECK(memcmp(fx_nvs + OD_CONFIG_STORE_HEADER_SIZE, candidate->b, candidate->n) == 0);
        CHECK(od_cmd_flash_take_arm(&ctx->rp) == OD_FLASH_ARM_INVALID);
    } else {
        CHECK(fx_nvs_writes == writes && od_config_store_generation() == generation);
        CHECK(reloads == prior_reloads && od_cfg_index_current());
        CHECK(fx_nvs_len == prior_len && memcmp(fx_nvs, prior, prior_len) == 0);
        CHECK(od_cmd_flash_take_arm(&ctx->rp) == slot);
    }
}

static void append_binding(fx_cfg_t *cfg)
{
    const uint8_t binding[] = {OD_STORE_BINDINGS_VERSION, 1u, CARRIER_ID};

    cfg->n -= OD_CFG_TLV_CRC_LEN;
    fx_cfg_ext(cfg, OD_PKT_STORE_BINDINGS, binding, sizeof binding);
    fx_cfg_finish(cfg);
}

#if OD_STORE_CONFIG_BINDINGS
static void check_no_carrier_before_commit(void)
{
    CHECK(od_store_registry_find(&running, CARRIER_ID) == NULL);
}

static void test_binding_write(const od_cmd_ctx_t *ctx)
{
    fx_cfg_t baseline;
    make_config(&baseline, 0u, 32u, 0u, false);
    fx_cfg_t selected = baseline;
    append_binding(&selected);

    CASE("binding admission publishes the registry only upon reload of the committed config");
    expect_write(ctx, &baseline, true);
    CHECK(od_store_registry_find(&running, CARRIER_ID) == NULL);
    fx_nvs_before_write = check_no_carrier_before_commit;
    expect_write(ctx, &selected, true);
    CHECK(fx_nvs_before_write == NULL);
    CHECK(od_store_registry_find(&running, CARRIER_ID) != NULL);
    CHECK(od_store_registry_legacy(&running) == od_store_registry_find(&running, LEGACY_ID));

    CASE("a failed NVS commit retains the running and stored binding");
    const unsigned prior_reloads = reloads;
    const unsigned writes = fx_nvs_writes;
    fx_nvs_write_fail = true;
    expect_write(ctx, &baseline, false);
    CHECK(fx_nvs_writes == writes + 1u);
    CHECK(reloads == prior_reloads);
    CHECK(od_store_registry_find(&running, CARRIER_ID) != NULL);
    CHECK(fx_nvs_len == OD_CONFIG_STORE_HEADER_SIZE + selected.n);
    CHECK(memcmp(fx_nvs + OD_CONFIG_STORE_HEADER_SIZE, selected.b, selected.n) == 0);
    CHECK(od_cfg_index_build() != 0u);

    CASE("an invalid binding write preserves the active endpoint and never reaches NVS");
    fx_cfg_t invalid = selected;
    append_binding(&invalid);
    check_commit(ctx, &invalid, false);
    CHECK(od_config_store_save_error() == OD_ERR_CONFIG_WRITE_FAILED);
    CHECK(od_store_registry_find(&running, CARRIER_ID) != NULL);

    CASE("boot refuses an invalid stored binding with only the implicit store registered");
    fx_cfg_store(&invalid);
    od_store_registry_t boot = {0};
    CHECK(od_store_registry_init(&boot, &legacy, 1u, LEGACY_ID));
    CHECK(!load_bindings(&boot));
    CHECK(od_store_registry_legacy(&boot) == &legacy);
    CHECK(od_store_registry_find(&boot, CARRIER_ID) == NULL);

    CASE("a valid old-host write without the binding removes only the added endpoint");
    expect_write(ctx, &baseline, true);
    CHECK(od_store_registry_find(&running, CARRIER_ID) == NULL);
    CHECK(od_store_registry_legacy(&running) == od_store_registry_find(&running, LEGACY_ID));
}

#else
static void test_binding_write(const od_cmd_ctx_t *ctx)
{
    fx_cfg_t baseline;
    make_config(&baseline, 0u, 32u, 0u, false);
    fx_cfg_t selected = baseline;
    append_binding(&selected);

    CASE("a build without bindings commits the opaque packet and parses the same legacy config");
    const unsigned prior_queries = store_queries;
    struct od_config expected, actual;
    CHECK(od_config_parse(&expected, od_span_make(baseline.b, baseline.n), NULL) == OD_CFG_TLV_OK);
    expect_write(ctx, &selected, true);
    CHECK(fx_nvs_len == OD_CONFIG_STORE_HEADER_SIZE + selected.n);
    CHECK(memcmp(fx_nvs + OD_CONFIG_STORE_HEADER_SIZE, selected.b, selected.n) == 0);
    CHECK(od_config_parse(&actual, od_span_make(fx_nvs + OD_CONFIG_STORE_HEADER_SIZE, selected.n),
                          NULL) == OD_CFG_TLV_OK);
    CHECK(expected.loaded && expected.display_count == 1u);
    CHECK(memcmp(&expected, &actual, sizeof actual) == 0);
    CHECK(store_queries == prior_queries);
}
#endif

int main(void)
{
    const od_reply_t peer = {.origin = OD_ORIGIN_BLE, .tag = 1u};
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(peer, NULL, 0u, false);
    fx_cfg_t cfg;

    test_binding_write(&ctx);

    CASE("ordinary CONFIG_WRITE commits with coverage");
    make_config(&cfg, 0u, 32u, 0u, false);
    check_commit(&ctx, &cfg, true);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) != NULL);

    CASE("malformed single write preserves the committed panel and arm");
    fx_cfg_begin(&cfg, 1u);
    fx_cfg_ext_len(&cfg, OD_PKT_DISPLAY_PANEL, "\x00", 1u, 0xFFFFu);
    fx_cfg_finish(&cfg);
    check_commit(&ctx, &cfg, false);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) != NULL);

    CASE("chunked write cannot newly evict the first panel record");
    make_config(&cfg, OD_CFG_INDEX_MAX, 32u, 0u, false);
    check_commit(&ctx, &cfg, false);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) != NULL);

    /* Seed an oversized record written by firmware without checked admission. */
    fx_cfg_store(&cfg);
    CHECK(od_cfg_index_build() == OD_CFG_INDEX_MAX);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) == NULL);

    CASE("unrelated edit preserves overflow bytes and both frame identities");
    make_config(&cfg, OD_CFG_INDEX_MAX, 32u, 1u, false);
    check_commit(&ctx, &cfg, true);

    CASE("an unreadable committed panel beyond index capacity blocks an unrelated edit");
    make_config(&cfg, OD_CFG_INDEX_MAX, 32u, 2u, false);
    /* The B1 body ends immediately before the config CRC. */
    fx_nvs_fail_offset = fx_nvs_len - OD_CFG_TLV_CRC_LEN - sizeof(struct DisplayPanelHead);
    fx_nvs_fail_length = sizeof(struct DisplayPanelHead);
    check_commit(&ctx, &cfg, false);
    fx_nvs_fail_offset = UINT32_MAX;

    CASE("changed overflow bytes are refused");
    make_config(&cfg, OD_CFG_INDEX_MAX, 32u, 1u, true);
    check_commit(&ctx, &cfg, false);

    CASE("shifted overflow ordinal is refused");
    make_config(&cfg, OD_CFG_INDEX_MAX + 1u, 32u, 1u, false);
    check_commit(&ctx, &cfg, false);

    CASE("changed frame identity with unchanged overflow bytes is refused");
    make_config(&cfg, OD_CFG_INDEX_MAX, 64u, 1u, false);
    check_commit(&ctx, &cfg, false);

    CASE("restoring coverage permits a changed frame identity");
    make_config(&cfg, OD_CFG_INDEX_MAX - 1u, 64u, 1u, false);
    check_commit(&ctx, &cfg, true);
    CHECK(od_cfg_find(OD_PKT_DISPLAY_PANEL, 0u) != NULL);

    CASE("new overflow without a lost identity record is allowed");
    const uint8_t extra_action[] = {0u, 0u};
    cfg.n -= OD_CFG_TLV_CRC_LEN;
    fx_cfg_ext(&cfg, OD_PKT_ACTION_TABLE, extra_action, sizeof extra_action);
    fx_cfg_finish(&cfg);
    check_commit(&ctx, &cfg, true);

    CASE("already unindexed nonidentity record must retain its bytes");
    cfg.n -= OD_CFG_TLV_CRC_LEN;
    cfg.b[cfg.n - 1u] ^= 1u;
    fx_cfg_finish(&cfg);
    check_commit(&ctx, &cfg, false);

    return OD_CHECK_REPORT("cfg_policy_admission");
}
