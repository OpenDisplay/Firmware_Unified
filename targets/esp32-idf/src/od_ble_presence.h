#pragma once

// An absent handle is conclusive only on the host task, after GAP callbacks.
static inline bool od_ble_stale_instance(bool published, int lookup, int absent) {
    return published && lookup == absent;
}
