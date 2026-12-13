#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <vector>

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
extern unsigned fail_call, short_read_call, call_count;
extern unsigned ignored_unlink_error_call, ignored_read_error_call;
extern void (*on_payload_read)();
// Install a path occupant just before exclusive create reports a disk error.
extern void (*on_create_error)();
extern std::vector<std::string> calls;

bool owns_bus();
bool transaction();
void reset();
}
