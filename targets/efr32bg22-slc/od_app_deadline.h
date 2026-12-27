#ifndef OD_APP_DEADLINE_H
#define OD_APP_DEADLINE_H

#include "od_action.h"

static inline uint32_t od_app_sleep_delay(uint32_t now_ms, bool slot_pending,
                                          uint32_t max_timer_ms)
{
    if (slot_pending) {
        return 0u;
    }
    const uint32_t delay = od_action_next_delay(now_ms);
    return delay == OD_ACTION_IDLE || delay < max_timer_ms ? delay : max_timer_ms;
}

#endif
