#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "od_sd_esp.h"

namespace fake_fatfs {
struct File {
    std::vector<uint8_t> data;
    bool directory = false;
    bool read_only = false;
    bool fail_read = false;
    bool fail_payload_read = false;
    bool fail_disk_read = false;
    bool fail_payload_disk_read = false;
};
struct Volume {
    std::map<std::string, File> files;
    uint64_t capacity = 8ull * 1024 * 1024 * 1024;
    size_t writable = std::numeric_limits<size_t>::max();
    uint32_t serial = 1;
    uint8_t cid = 1;
    bool usable = true;
    bool no_filesystem = false;
    bool mount_read_failed = false;
};

extern Volume *inserted;
extern uint32_t changes;
#if OD_ESP32_STORE_COEXISTENCE
// Detect-pin insertions the socket reports.
extern uint32_t insertions;
#endif
extern unsigned mounts, opens, directory_reads, abandoned_files;
extern bool fail_finish;
extern unsigned fail_call, short_read_call, call_count;
// Card-ID transactions the code under test asked for, outside the fake's own per-call check.
extern unsigned continuity_checks;
extern unsigned ignored_unlink_error_call, ignored_read_error_call;
extern void (*on_header_read)();
extern void (*on_payload_read)();
// Install a path occupant just before exclusive create reports a disk error.
extern void (*on_create_error)();
// Called with each FatFs call's name before it takes effect.
extern void (*on_call)(const char *name);
// Called at the start of each mount request.
extern void (*on_mount)();
// Called with the bytes of each f_write and the file offset they land at, before they land.
extern void (*on_write)(const uint8_t *src, size_t len, size_t pos);
// Called from each od_claim_mode_tick_wait(), as while the panel is being written.
extern void (*on_tick_wait)();
extern std::vector<std::string> calls;
#if OD_SD_TRANSACTION_GUARD
extern bool guard_enabled, guard_unavailable, panel_busy;
// The panel is powered idle: a qualified mount must not send it to sleep.
extern bool panel_warm;
// The display lease and its removal latch: armed on a card unless latch_unavailable, tripped by an
// empty socket or by a removal edge, which a test sets for a swap or a remove and reinsert.
extern bool latch_unavailable, latch_armed, latch_edge, lease_open;
extern unsigned latch_arms;
extern unsigned loss_call, loss_after_call, partial_create_call, discards;
// Volume remounts the code under test asked for; fail_remount refuses the next ones.
extern unsigned remounts;
extern bool fail_remount;
extern Volume *replacement;
extern std::vector<od_sd_mount_intent> intents, call_intents;
#endif

bool owns_bus();
bool transaction();
void reset();
}
