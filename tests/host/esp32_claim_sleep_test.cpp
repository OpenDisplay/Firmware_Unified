#include "config_parser.h"
#include "device_control.h"
#include "od_cmd_reply.h"
#include "od_hal_sleep.h"
#include "od_hal_time.h"
#include "structs.h"

#include <cassert>

struct od_config globalConfig;
static bool held = true;
static unsigned sleeps, acks, refusals;
static uint32_t cycle = 180;
static uint8_t refusal = OD_SEC_ERR_BUSY;

bool claimBlocksDeepSleep() { return held; }
void enterDeepSleep(bool force, uint32_t seconds)
{
    assert(force && seconds == 90);
    ++sleeps;
}
uint32_t deepSleepRtcCycle() { return cycle; }
void deepSleepSetRtcCycle(uint32_t seconds) { cycle = seconds; }
void deepSleepClearRtcCycle() { cycle = 0; }
uint8_t *getConfigScratch() { assert(false); return nullptr; }
bool loadConfig(uint8_t *, uint32_t *) { assert(false); return false; }
bool saveConfig(uint8_t *, uint32_t) { assert(false); return false; }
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
    assert(n >= 3 && p[0] == RESP_NACK && p[1] == RESP_DEEP_SLEEP && p[2] == refusal);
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

    // Without a cycle in the config only the short form with a length is left: one sleep.
    globalConfig.power_option.deep_sleep_time_seconds = 0;
    refusal = OD_ERR_DEEP_SLEEP_DISABLED;
    assert(handleDeepSleepCommand(nullptr, req, 2) == OD_CMD_OK && sleeps == 3);
    assert(handleDeepSleepCommand(nullptr, nullptr, 0) == OD_CMD_NACK);
    assert(handleDeepSleepCommand(nullptr, req, sizeof req) == OD_CMD_NACK);
    assert(refusals == 6 && acks == 1 && sleeps == 3);
}
