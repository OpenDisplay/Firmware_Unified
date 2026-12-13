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
};
struct Volume {
    std::map<std::string, File> files;
    uint64_t capacity = 8ull * 1024 * 1024 * 1024;
    size_t writable = std::numeric_limits<size_t>::max();
    uint32_t serial = 1;
    bool usable = true;
    bool no_filesystem = false;
    bool mount_read_failed = false;
};

extern Volume *inserted;
extern uint32_t changes;
extern unsigned mounts, opens, directory_reads, abandoned_files;
extern bool fail_finish;
extern unsigned fail_call, short_read_call, call_count;
extern unsigned ignored_unlink_error_call, ignored_read_error_call;
extern void (*on_header_read)();
extern void (*on_payload_read)();
// Install a path occupant just before exclusive create reports a disk error.
extern void (*on_create_error)();
extern std::vector<std::string> calls;
#if OD_SD_TRANSACTION_GUARD
extern bool guard_enabled, guard_unavailable;
extern unsigned loss_call, loss_after_call, partial_create_call, discards;
extern Volume *replacement;
extern std::vector<od_sd_mount_intent> intents, call_intents;
#endif

bool owns_bus();
bool transaction();
void reset();
}
