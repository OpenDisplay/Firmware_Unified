#include "od_cfg_index.h"
#include "od_cfg_policy.h"
#include "od_check.h"
#include "od_claim_app.h"
#include "od_claim_crypto.h"
#include "od_config_asm.h"
#include "od_config_read.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_display.h"
#include "od_reply.h"
#include "od_sec2.h"
#include "od_tlsr_ble.h"
#include "od_tlsr_ota.h"
#include "od_tlsr_target.h"
#include "od_xfer.h"
#include "opendisplay_protocol.h"

#include <stddef.h>
#include <string.h>

static bool reading, needs_unlock;
static unsigned unlocks;
bool od_sec2_dfu_needs_unlock(void) { return needs_unlock; }
void od_tlsr_ota_unlock(void) { ++unlocks; }

bool od_config_read_active(void) { return reading; }

static bool upload_active, display_active, boot_pending;
static unsigned saves, clears, reloads;
static uint8_t response[4];

bool od_xfer_owns_hardware(void) { return upload_active; }
bool od_display_active(void) { return display_active; }

enum od_config_store_result od_config_store_init(void) { return OD_CONFIG_STORE_OK; }
enum od_config_store_result od_config_store_load(uint8_t *data, uint32_t *len)
{
    (void)data;
    (void)len;
    return OD_CONFIG_STORE_EMPTY;
}
uint8_t od_config_store_save_error(void) { return OD_ERR_CONFIG_WRITE_FAILED; }

enum od_config_store_result od_cfg_policy_save(void *work, uint32_t cap,
                                              const uint8_t *data, uint32_t len)
{
    (void)work;
    (void)cap;
    (void)data;
    (void)len;
    ++saves;
    return OD_CONFIG_STORE_OK;
}

enum od_config_store_result od_cfg_policy_clear_store(void)
{
    ++clears;
    return OD_CONFIG_STORE_OK;
}

int od_cfg_index_build(void) { return 0; }
void od_tlsr_display_init(void) { ++reloads; }
void od_tlsr_display_request_boot(void) { boot_pending = true; }
void od_tlsr_ble_refresh_adv(void) {}

od_txq_status_t od_reply(od_tx_reservation_t *r, const od_reply_t *rp,
                         const uint8_t *frame, uint16_t len)
{
    (void)r;
    (void)rp;
    CHECK(len == sizeof response || frame[1] == RESP_ENTER_DFU);
    if (len == sizeof response) {
        memcpy(response, frame, len);
    }
    return OD_TXQ_OK;
}

od_txq_status_t od_reply_refusal(od_tx_reservation_t *r, const od_reply_t *rp,
                                 const uint8_t *frame, uint16_t len)
{
    return od_reply(r, rp, frame, len);
}

static void expect_reply(uint8_t status, uint8_t opcode, uint8_t error)
{
    const uint8_t expected[] = {status, opcode, error, 0x00u};

    CHECK(memcmp(response, expected, sizeof expected) == 0);
    memset(response, 0xAB, sizeof response);
}

int main(void)
{
    const od_reply_t peer = { .origin = OD_ORIGIN_BLE, .tag = 1u };
    const od_cmd_ctx_t ctx = od_test_cmd_ctx(peer, NULL, 0u, false);
    const uint8_t first[CONFIG_CHUNK_SIZE_WITH_PREFIX] = {
        (2u * CONFIG_CHUNK_SIZE + 1u) & 0xFFu, (2u * CONFIG_CHUNK_SIZE + 1u) >> 8
    };
    const uint8_t middle[CONFIG_CHUNK_SIZE] = {0u};
    const uint8_t last[] = {0u};
    const od_span_t first_chunk = od_span_make(first, sizeof first);
    const od_span_t middle_chunk = od_span_make(middle, sizeof middle);
    const od_span_t single = od_span_make(last, sizeof last);
    const od_span_t empty = od_span_make(NULL, 0u);

    CASE("claim scratch outlives link teardown and excludes a streaming config read");
    uint32_t cap;
    uint8_t *record = od_claim_app_workspace(&cap);
    struct slot { char byte; struct od_claim_scratch work; };
    size_t align = offsetof(struct slot, work);
    size_t offset = offsetof(struct od_config_asm, buffer);
    offset += (align - (uintptr_t)(record + offset) % align) % align;
    CHECK(offset + sizeof(struct od_claim_scratch) <= cap);
    memset(record + offset, 0x5a, sizeof(struct od_claim_scratch));
    od_tlsr_cmd_reset();
    for (size_t i = 0; i < sizeof(struct od_claim_scratch); ++i)
        CHECK(record[offset + i] == 0x5a);
    reading = true;
    CHECK(od_claim_app_workspace_busy());
    reading = false;
    CHECK(!od_claim_app_workspace_busy());

    CASE("ENTER_DFU unlocks the updater only where it is locked: the unlock would outlast a claim");
    CHECK(od_cmd_app_enter_dfu(&ctx, empty) == OD_CMD_OK && unlocks == 0u);
    CHECK(!od_tlsr_ota_app_needs_unlock());
    needs_unlock = true;
    CHECK(od_cmd_app_enter_dfu(&ctx, empty) == OD_CMD_OK && unlocks == 1u);
    CHECK(od_tlsr_ota_app_needs_unlock());

    upload_active = true;
    CASE("active upload refuses single write and clear");
    CHECK(od_cmd_app_config_write(&ctx, single) == OD_CMD_NACK);
    expect_reply(0xFFu, 0x41u, 0x01u);
    CHECK(od_cmd_app_config_clear(&ctx, empty) == OD_CMD_NACK);
    expect_reply(0xFFu, 0x45u, 0x01u);

    CASE("active upload accepts staging and refuses the final chunk");
    CHECK(od_cmd_app_config_write(&ctx, first_chunk) == OD_CMD_OK);
    expect_reply(RESP_ACK, 0x41u, 0x00u);
    CHECK(od_claim_app_workspace_busy());
    CHECK(od_cmd_app_config_chunk(&ctx, middle_chunk) == OD_CMD_OK);
    expect_reply(RESP_ACK, 0x42u, 0x00u);
    CHECK(od_cmd_app_config_chunk(&ctx, single) == OD_CMD_NACK);
    expect_reply(0xFFu, 0x42u, 0x01u);
    CHECK(!od_tlsr_config_assembling());
    CHECK(saves == 0u && clears == 0u && reloads == 0u);

    upload_active = false;
    CASE("a refused final chunk requires a new start");
    CHECK(od_cmd_app_config_chunk(&ctx, single) == OD_CMD_NACK);
    expect_reply(0xFFu, 0x42u, 0x00u);
    CHECK(od_cmd_app_config_write(&ctx, first_chunk) == OD_CMD_OK);
    CHECK(od_cmd_app_config_chunk(&ctx, middle_chunk) == OD_CMD_OK);
    CHECK(od_cmd_app_config_chunk(&ctx, single) == OD_CMD_OK);
    expect_reply(RESP_ACK, 0x42u, 0x00u);
    CHECK(saves == 1u && reloads == 1u);

    CASE("active display blocks clear");
    display_active = true;
    CHECK(od_cmd_app_config_clear(&ctx, empty) == OD_CMD_NACK);
    expect_reply(0xFFu, 0x45u, 0x01u);
    CHECK(clears == 0u && reloads == 1u);

    CASE("waiting boot screen allows a commit");
    display_active = false;
    CHECK(boot_pending);
    CHECK(od_cmd_app_config_clear(&ctx, empty) == OD_CMD_OK);
    expect_reply(RESP_ACK, 0x45u, 0x00u);
    CHECK(clears == 1u && reloads == 2u);

    return OD_CHECK_REPORT("tlsr_config_busy");
}
