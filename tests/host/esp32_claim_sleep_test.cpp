#include "config_parser.h"
#include "device_control.h"
#include "od_cmd_reply.h"
#include "od_config_store.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "structs.h"

#include <cassert>
#include <cstring>

struct od_config globalConfig;
static bool held = true;
static unsigned sleeps, acks, refusals;
static uint32_t cycle = 180;

bool claimBlocksDeepSleep() { return held; }
void enterDeepSleep(bool force, uint32_t seconds)
{
    assert(force && seconds == 90);
    ++sleeps;
}
uint32_t deepSleepRtcCycle() { return cycle; }
void deepSleepSetRtcCycle(uint32_t seconds) { cycle = seconds; }
void deepSleepClearRtcCycle() { cycle = 0; }
/* A CONFIG_READ that has not sent everything yet still reads from the scratch. */
uint8_t *getConfigScratch() { assert(false); return nullptr; }
static uint8_t workspace[OD_CONFIG_STORE_MAX_RECORD];
uint8_t *getConfigWorkspace(uint32_t *cap) { *cap = sizeof workspace; return workspace; }
static uint16_t saved;
static const unsigned SECONDS_AT = 5 + offsetof(struct PowerOption, deep_sleep_time_seconds);
bool loadConfig(uint8_t *p, uint32_t *n)
{
    assert(*n == OD_CONFIG_MAX_SIZE);
    *n = 5 + sizeof(struct PowerOption) + 2;
    memset(p, 0, *n);
    p[2] = 1;
    p[4] = 0x04;
    return true;
}
bool saveConfig(uint8_t *p, uint32_t n)
{
    assert(n == 5 + sizeof(struct PowerOption) + 2);
    saved = (uint16_t)(p[SECONDS_AT] | p[SECONDS_AT + 1] << 8);
    return true;
}
uint32_t od_hal_uptime_ms() { return 0; }
void od_hal_delay_ms(uint32_t) { assert(false); }
od_txq_status_t od_txq_flush(uint32_t, uint32_t) { return OD_TXQ_OK; }
od_txq_status_t od_cmd_reply(const od_cmd_ctx_t *, const uint8_t *p, uint16_t n)
{
    assert(n == 7 && p[0] == RESP_ACK && p[1] == RESP_DEEP_SLEEP && p[3] == 120);
    ++acks;
    return OD_TXQ_OK;
}
od_txq_status_t od_cmd_reply_refusal(const od_cmd_ctx_t *, const uint8_t *p, uint16_t n)
{
    assert(n >= 3 && p[0] == RESP_NACK && p[1] == RESP_DEEP_SLEEP);
    assert(p[2] == (held ? OD_SEC_ERR_BUSY : OD_ERR_DEEP_SLEEP_NOT_BATTERY));
    ++refusals;
    return OD_TXQ_OK;
}

int main()
{
    globalConfig.power_option.power_mode = 1;
    globalConfig.power_option.deep_sleep_time_seconds = 300;
    uint8_t req[OD_DEEP_SLEEP_EXT_LEN] = {0, 90, OD_DEEP_SLEEP_EXT_VERSION, 0, 120};
    assert(handleDeepSleepCommand(nullptr, nullptr, 0) == OD_CMD_NACK);
    assert(handleDeepSleepCommand(nullptr, req, 2) == OD_CMD_NACK);
    assert(handleDeepSleepCommand(nullptr, req, sizeof req) == OD_CMD_NACK);
    req[3] = OD_DEEP_SLEEP_FLAG_PERSIST;
    assert(handleDeepSleepCommand(nullptr, req, sizeof req) == OD_CMD_NACK);
    assert(refusals == 4 && !acks && !sleeps && cycle == 180);

    held = false;
    assert(handleDeepSleepCommand(nullptr, req, 2) == OD_CMD_OK);
    assert(!acks && sleeps == 1 && cycle == 180);
    req[3] = 0;
    assert(handleDeepSleepCommand(nullptr, req, sizeof req) == OD_CMD_OK);
    assert(acks == 1 && sleeps == 2 && cycle == 120);
    req[3] = OD_DEEP_SLEEP_FLAG_PERSIST;
    assert(handleDeepSleepCommand(nullptr, req, sizeof req) == OD_CMD_OK);
    assert(acks == 2 && sleeps == 3 && cycle == 0 && saved == 120);

    globalConfig.power_option.power_mode = OD_POWER_MODE_SOLAR;
    assert(handleDeepSleepCommand(nullptr, req, 2) == OD_CMD_OK);
    assert(sleeps == 4 && refusals == 4);
    globalConfig.power_option.power_mode = OD_POWER_MODE_USB;
    assert(handleDeepSleepCommand(nullptr, req, 2) == OD_CMD_NACK);
    assert(sleeps == 4 && refusals == 5);
}
