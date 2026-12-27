#pragma once

// A failed CONNECT may describe a usable link (e.g. status 26). EAGAIN from
// ble_gap_conn_broken is different: its record is deleted after the callback.
static inline bool od_ble_adopt_failed_connect(int status, int again, bool found) {
    return found && status != again;
}

static inline bool od_ble_stale_instance(bool published, int lookup, int absent) {
    return published && lookup == absent;
}
