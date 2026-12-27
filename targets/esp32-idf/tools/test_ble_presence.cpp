#include "od_ble_presence.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

int main() {
    constexpr int again = 1, absent = 7;
    assert(!od_ble_adopt_failed_connect(again, again, true));
    assert(od_ble_adopt_failed_connect(26, again, true));
    assert(!od_ble_adopt_failed_connect(26, again, false));
    assert(od_ble_stale_instance(true, absent, absent));
    assert(!od_ble_stale_instance(true, 0, absent));  // handle reused
    assert(!od_ble_stale_instance(false, absent, absent));
    assert(!od_ble_stale_instance(true, 2, absent));
}
