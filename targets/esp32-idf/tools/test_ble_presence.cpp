#include "od_ble_presence.h"
#include "../../../tests/host/od_check.h"

int main() {
    constexpr int absent = 7;
    CHECK(od_ble_stale_instance(true, absent, absent));
    CHECK(!od_ble_stale_instance(true, 0, absent));
    CHECK(!od_ble_stale_instance(false, absent, absent));
    CHECK(!od_ble_stale_instance(true, 2, absent));
    return OD_CHECK_REPORT("ble_presence");
}
