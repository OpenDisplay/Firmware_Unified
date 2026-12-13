#include "fake_fatfs.h"

#include "ff.h"
#include "od_cardstore.h"
#include "od_claim_mode.h"
#include "od_odf.h"
#include "od_sd_esp.h"

#include <algorithm>
#include <cassert>
#include <cstring>

void od_claim_mode_tick_wait(void) {}

namespace fake_fatfs {
Volume *inserted;
uint32_t changes;
unsigned mounts, opens, directory_reads, abandoned_files;
bool fail_finish;
unsigned fail_call, short_read_call, call_count;
unsigned ignored_unlink_error_call, ignored_read_error_call;
void (*on_header_read)();
void (*on_payload_read)();
void (*on_create_error)();
std::vector<std::string> calls;
#if OD_SD_TRANSACTION_GUARD
bool guard_enabled, guard_unavailable;
unsigned loss_call, loss_after_call, partial_create_call, discards;
Volume *replacement;
std::vector<od_sd_mount_intent> intents, call_intents;
#endif

namespace {
Volume *mounted;
bool uploading;
bool io_failed;
unsigned open_files, open_dirs, mount_id;
#if OD_SD_TRANSACTION_GUARD
od_sd_mount_intent mount_intent;
bool guarded, poisoned;
uint32_t guard_changes;

void remove_card()
{
    ++changes;
    if (replacement != nullptr) inserted = replacement;
}
#endif

void validate(const FIL *file)
{
    assert(mounted != nullptr && file->entry != nullptr && file->mount_id == mount_id);
}

bool call(const char *name, bool mutating = false)
{
    assert(mounted != nullptr);
    calls.emplace_back(name);
    ++call_count;
#if OD_SD_TRANSACTION_GUARD
    assert(!mutating || !guard_enabled || guarded);
    call_intents.push_back(mount_intent);
    if (loss_call == call_count) remove_card();
    if (guarded && !od_sd_esp_check_continuity()) return false;
    if (loss_after_call == call_count) {
        remove_card();
        return true;
    }
#else
    (void)mutating;
#endif
    return call_count != fail_call && mounted == inserted;
}

std::string path(const char *name)
{
    assert(std::strncmp(name, "0:/", 3) == 0);
    return name + 2;
}

bool directory(const std::string &name)
{
    auto entry = mounted->files.find(name);
    return entry != mounted->files.end() && entry->second.directory;
}

bool parent_exists(const std::string &name)
{
    size_t slash = name.rfind('/');
    return slash == 0 || directory(name.substr(0, slash));
}

void fill(FILINFO *info, const std::string &name, const File &file)
{
    assert(name.size() < sizeof info->fname);
    std::strcpy(info->fname, name.c_str());
    info->fattrib = (file.directory ? AM_DIR : 0) | (file.read_only ? AM_RDO : 0);
    info->fsize = file.data.size();
}

size_t room()
{
    size_t used = 0;
    for (const auto &entry : mounted->files) used += entry.second.data.size();
    return used < mounted->writable ? mounted->writable - used : 0;
}
}

bool owns_bus() { return mounted != nullptr; }
bool transaction() { return uploading; }
void reset()
{
    assert(!owns_bus() && open_files == 0u && open_dirs == 0u);
    inserted = nullptr;
    mounts = opens = directory_reads = abandoned_files = 0;
    fail_finish = false;
    fail_call = short_read_call = call_count = 0;
    ignored_unlink_error_call = ignored_read_error_call = 0;
    on_header_read = on_payload_read = on_create_error = nullptr;
    calls.clear();
#if OD_SD_TRANSACTION_GUARD
    guard_enabled = guard_unavailable = false;
    loss_call = loss_after_call = partial_create_call = discards = 0u;
    replacement = nullptr;
    intents.clear();
    call_intents.clear();
#endif
}
} // namespace fake_fatfs

using namespace fake_fatfs;

const char *od_sd_esp_mount(od_sd_mount_intent intent, bool *no_store)
{
    assert(!owns_bus());
    ++mounts;
#if OD_SD_TRANSACTION_GUARD
    intents.push_back(intent);
    const bool require_guard = guard_enabled && intent != od_sd_mount_intent::ReadOnly;
    if (require_guard && guard_unavailable) {
        if (no_store != nullptr) *no_store = false;
        return nullptr;
    }
#endif
    if (no_store != nullptr) *no_store = inserted == nullptr || inserted->no_filesystem;
    if (inserted == nullptr || !inserted->usable || inserted->no_filesystem) return nullptr;
    ++mount_id;
    mounted = inserted;
    io_failed = mounted->mount_read_failed;
    uploading = intent == od_sd_mount_intent::Upload;
#if OD_SD_TRANSACTION_GUARD
    mount_intent = intent;
    guarded = require_guard;
    poisoned = false;
    guard_changes = changes;
#endif
    return "0:";
}

const char *od_sd_esp_mount(bool store_transaction, bool *no_store)
{
    return od_sd_esp_mount(store_transaction ? od_sd_mount_intent::Upload :
                                             od_sd_mount_intent::ReadOnly, no_store);
}

bool od_sd_esp_guard_available()
{
#if OD_SD_TRANSACTION_GUARD
    return guard_enabled;
#else
    return false;
#endif
}

bool od_sd_esp_guarded()
{
#if OD_SD_TRANSACTION_GUARD
    return owns_bus() && guarded;
#else
    return false;
#endif
}

bool od_sd_esp_check_continuity()
{
#if OD_SD_TRANSACTION_GUARD
    if (od_sd_esp_guarded()) {
        poisoned |= changes != guard_changes || inserted != mounted || io_failed;
        return !poisoned;
    }
#endif
    return od_sd_esp_mounted_present();
}

void od_sd_esp_discard()
{
    if (mounted == nullptr) return;
#if OD_SD_TRANSACTION_GUARD
    guarded = false;
    poisoned = true;
    ++discards;
#endif
    od_cardstore_discard_unmount();
    abandoned_files += open_files;
    open_files = open_dirs = 0;
    mounted = nullptr;
    uploading = false;
}

bool od_sd_esp_finish()
{
    if (mounted == nullptr) return true;
#if OD_SD_TRANSACTION_GUARD
    if (guarded && !od_sd_esp_check_continuity()) {
        od_sd_esp_discard();
        return false;
    }
#endif
    if (mounted != inserted) {
        od_sd_esp_discard();
        return false;
    }
    const bool closed = od_cardstore_before_unmount();
#if OD_SD_TRANSACTION_GUARD
    if (guarded && !od_sd_esp_check_continuity()) {
        od_sd_esp_discard();
        return false;
    }
#endif
    assert(open_dirs == 0);
    abandoned_files += open_files;
    open_files = 0;
    mounted = nullptr;
    uploading = false;
#if OD_SD_TRANSACTION_GUARD
    guarded = false;
#endif
    return closed && !io_failed && !fail_finish;
}

void od_sd_esp_yield() { (void)od_sd_esp_finish(); }

bool od_sd_esp_guard_quiesce()
{
    return !od_sd_esp_guarded();
}

void od_sd_esp_volume(uint64_t &capacity, uint32_t &serial)
{
    assert(owns_bus());
    capacity = mounted->capacity;
    serial = mounted->serial;
}

bool od_sd_esp_io_failed() { return owns_bus() && io_failed; }
bool od_sd_esp_mounted_present()
{
#if OD_SD_TRANSACTION_GUARD
    if (guarded) return od_sd_esp_check_continuity();
#endif
    return owns_bus() && mounted == inserted;
}
uint32_t od_sd_esp_card_changes() { return changes; }

FRESULT f_stat(const char *name, FILINFO *info)
{
    if (!call("stat")) return FR_DISK_ERR;
    auto full = path(name);
    auto entry = mounted->files.find(full);
    if (entry == mounted->files.end()) return parent_exists(full) ? FR_NO_FILE : FR_NO_PATH;
    fill(info, full.substr(full.rfind('/') + 1), entry->second);
    return FR_OK;
}

FRESULT f_open(FIL *file, const char *name, BYTE mode)
{
    ++opens;
    if (!call("open", (mode & FA_WRITE) != 0u)) return FR_DISK_ERR;
    auto full = path(name);
    if (!parent_exists(full)) return FR_NO_PATH;
    auto entry = mounted->files.find(full);
    if (mode == (FA_WRITE | FA_CREATE_NEW)) {
        if (entry != mounted->files.end()) return FR_EXIST;
        if (on_create_error != nullptr) {
            on_create_error();
            return FR_DISK_ERR;
        }
        entry = mounted->files.emplace(full, File{}).first;
#if OD_SD_TRANSACTION_GUARD
        if (call_count == partial_create_call) return FR_DENIED;
#endif
    }
    if (entry == mounted->files.end() || entry->second.directory) return FR_NO_FILE;
    ++open_files;
    *file = {&entry->second, 0, static_cast<FSIZE_t>(entry->second.data.size()), (mode & FA_WRITE) != 0, mount_id};
    return FR_OK;
}

FRESULT f_close(FIL *file)
{
    validate(file);
    assert(open_files != 0 && file->entry != nullptr);
    --open_files;
    file->entry = nullptr;
    return call("close", file->write) ? FR_OK : FR_DISK_ERR;
}

FRESULT f_lseek(FIL *file, FSIZE_t position)
{
    validate(file);
    if (!call("seek", file->write)) return FR_DISK_ERR;
    auto &data = static_cast<File *>(file->entry)->data;
    if (position > data.size() && file->write) {
        data.resize(data.size() + std::min(position - data.size(), room()), 0xcc);
    }
    file->pos = std::min<size_t>(position, data.size());
    file->size = data.size();
    return FR_OK;
}

FRESULT f_read(FIL *file, void *dst, UINT bytes, UINT *read)
{
    validate(file);
    *read = 0;
    const auto &entry = *static_cast<File *>(file->entry);
    if (!call("read") || entry.fail_read ||
        (entry.fail_payload_read && file->pos >= OD_ODF_HEADER_SIZE)) return FR_DISK_ERR;
    if (on_header_read != nullptr && file->pos == 0 && bytes == OD_ODF_HEADER_SIZE) on_header_read();
    if (on_payload_read != nullptr && file->pos >= OD_ODF_HEADER_SIZE) on_payload_read();
    const auto &data = entry.data;
    *read = std::min<size_t>(bytes, data.size() - file->pos);
    std::memcpy(dst, data.data() + file->pos, *read);
    // Leave matching bytes in the unread tail to exercise the length check independently of CRC.
    if (call_count == short_read_call && *read != 0) --*read;
    if (call_count == ignored_read_error_call) io_failed = true;
    file->pos += *read;
    return FR_OK;
}

FRESULT f_write(FIL *file, const void *src, UINT bytes, UINT *written)
{
    validate(file);
    *written = 0;
    if (!call("write", true)) return FR_DISK_ERR;
    assert(file->write);
    auto &data = static_cast<File *>(file->entry)->data;
    const size_t end = std::min(file->pos + static_cast<size_t>(bytes), data.size() + room());
    *written = end - file->pos;
    if (end > data.size()) data.resize(end);
    std::memcpy(data.data() + file->pos, src, *written);
    file->pos = end;
    file->size = data.size();
    return FR_OK;
}

FRESULT f_sync(FIL *file)
{
    validate(file);
    return call("sync", true) ? FR_OK : FR_DISK_ERR;
}

FRESULT f_mkdir(const char *name)
{
    if (!call("mkdir", true)) return FR_DISK_ERR;
    const auto result = mounted->files.emplace(path(name), File{{}, true});
    return result.second ? FR_OK : FR_EXIST;
}

FRESULT f_chmod(const char *name, BYTE attr, BYTE mask)
{
    assert(mask == AM_RDO);
    if (!call("chmod", true)) return FR_DISK_ERR;
    auto entry = mounted->files.find(path(name));
    if (entry == mounted->files.end()) return FR_NO_FILE;
    entry->second.read_only = (attr & AM_RDO) != 0;
    return FR_OK;
}

FRESULT f_unlink(const char *name)
{
    if (!call("unlink", true)) return FR_DISK_ERR;
    auto full = path(name);
    auto entry = mounted->files.find(full);
    if (entry == mounted->files.end()) return parent_exists(full) ? FR_NO_FILE : FR_NO_PATH;
    if (entry->second.read_only) return FR_DENIED;
    if (entry->second.directory &&
        mounted->files.lower_bound(full + "/") != mounted->files.lower_bound(full + "0")) {
        return FR_DENIED;
    }
    mounted->files.erase(entry);
    if (call_count == ignored_unlink_error_call) io_failed = true;
    return FR_OK;
}

FRESULT f_opendir(FF_DIR *dir, const char *name)
{
    if (!call("opendir")) return FR_DISK_ERR;
    const auto full = path(name);
    assert(full == "/OD");
    if (!directory(full)) return FR_NO_PATH;
    *dir = {};
    dir->open = true;
    ++open_dirs;
    return FR_OK;
}

FRESULT f_readdir(FF_DIR *dir, FILINFO *info)
{
    assert(dir->open);
    ++directory_reads;
    if (!call("readdir")) return FR_DISK_ERR;
    const std::string prefix = "/OD/";
    auto after = mounted->files.upper_bound(prefix + dir->after);
    *info = {};
    while (after != mounted->files.end() && after->first.compare(0, prefix.size(), prefix) == 0) {
        auto name = after->first.substr(prefix.size());
        if (name.find('/') == std::string::npos) {
            fill(info, name, after->second);
            std::strcpy(dir->after, info->fname);
            break;
        }
        ++after;
    }
    return FR_OK;
}

FRESULT f_closedir(FF_DIR *dir)
{
    assert(dir->open && open_dirs != 0);
    dir->open = false;
    --open_dirs;
    return call("closedir") ? FR_OK : FR_DISK_ERR;
}
