/* silabs_adv2: both finding networks on the production BG22 advertising sets, over a stack that
 * refuses to stop one for a while. */
#include "od_check.h"

#include "od_hal_adv2.h"
#include "od_net_a.h"
#include "od_net_g.h"
#include "sl_bt_api.h"

#include <string.h>

#define SL_STATUS_BUSY          ((sl_status_t)100u)
#define SL_STATUS_INVALID_STATE ((sl_status_t)101u)

typedef struct { uint8_t addr[6]; } bd_addr;
enum {
    sl_bt_gap_static_address,
    sl_bt_advertiser_advertising_data_packet,
    sl_bt_legacy_advertiser_non_connectable,
};

/* The stack's sets. The networks get theirs in the order in which they are first used. */
static bool on_air[OD_HAL_ADV2_SETS];
static bd_addr address[OD_HAL_ADV2_SETS];
static bool busy;

sl_status_t sl_bt_advertiser_create_set(uint8_t *handle)
{
    static uint8_t sets;
    *handle = sets++;
    return SL_STATUS_OK;
}

/* The vendor rule: a set that is on air keeps its address. */
static sl_status_t sl_bt_advertiser_set_random_address(uint8_t set, uint8_t type, bd_addr want,
                                                       bd_addr *applied)
{
    (void)type;
    if (on_air[set]) return SL_STATUS_INVALID_STATE;
    address[set] = *applied = want;
    return SL_STATUS_OK;
}

static sl_status_t sl_bt_advertiser_set_timing(uint8_t set, uint32_t min, uint32_t max,
                                               uint16_t duration, uint8_t events)
{
    (void)set;
    (void)min;
    (void)max;
    (void)duration;
    (void)events;
    return SL_STATUS_OK;
}

static sl_status_t sl_bt_legacy_advertiser_set_data(uint8_t set, uint8_t type, size_t len,
                                                    const uint8_t *data)
{
    (void)set;
    (void)type;
    (void)len;
    (void)data;
    return SL_STATUS_OK;
}

static sl_status_t sl_bt_legacy_advertiser_start(uint8_t set, uint8_t mode)
{
    (void)mode;
    on_air[set] = true;
    return SL_STATUS_OK;
}

static sl_status_t sl_bt_advertiser_stop(uint8_t set)
{
    if (busy) return SL_STATUS_BUSY;
    on_air[set] = false;
    return SL_STATUS_OK;
}

#include "../../targets/efr32bg22-slc/od_hal_adv2.c"

static void set_keys(struct FindMyConfig *cfg, uint8_t value)
{
    memset(cfg->net_a_adv_key, value, sizeof cfg->net_a_adv_key);
    memset(cfg->advertisement_key, value, sizeof cfg->advertisement_key);
}

static void test_refused_stop(uint8_t set, void (*invalidate)(void),
                              void (*sync)(const struct FindMyConfig *cfg))
{
    struct FindMyConfig cfg = { .flags = OD_FINDMY_FLAG_NET_A_ENABLE | OD_FINDMY_FLAG_FMDN_ENABLE };

    CASE("a stop refused once: the next pass changes the key");
    set_keys(&cfg, 1u);
    sync(&cfg);
    set_keys(&cfg, 2u);
    invalidate();
    busy = true;
    sync(&cfg);
    CHECK(on_air[set] && address[set].addr[0] == 1u);
    busy = false;
    sync(&cfg);
    CHECK(on_air[set] && address[set].addr[0] == 2u);

    CASE("a stop refused once: the next pass takes a removed tracker off the air");
    invalidate();
    busy = true;
    sync(NULL);
    CHECK(on_air[set]);
    busy = false;
    sync(NULL);
    CHECK(!on_air[set]);
}

int main(void)
{
    test_refused_stop(0u, od_net_a_invalidate, od_net_a_sync);
    test_refused_stop(1u, od_net_g_invalidate, od_net_g_sync);
    return OD_CHECK_REPORT("silabs_adv2");
}
