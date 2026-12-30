#include "od_cardstore.h"

#include <algorithm>
#include <cstring>
#include <new>

#include "ff.h"
#include "od_claim_mode.h"
#include "od_config_store.h"
#include "od_flash_app.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "od_odf.h"
#include "od_sd_esp.h"
#include "od_shuffle.h"
#include "od_slideshow.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"
#if OD_CAP_STORE_WRITE
#include "od_store_write.h"
#endif
#if OD_STORE_LEGACY_OWNER
#include "od_store_qualified_esp.h"
#endif

namespace {
constexpr uint32_t kIoChunk = 4096u;
constexpr uint32_t kPollMs = 1000u;
constexpr uint8_t kNoUpload = 0xffu;
constexpr od_store_info_t kUnmounted = {false, 0, OD_FLASH_BACKEND_SD_CARD, 0, 0};

const char *s_drive;
FIL *s_file;
od_store_info_t s_info;
unsigned s_access;
bool s_tried_mount;
bool s_discard_keeps_transfer;
bool s_file_close_failed;

uint8_t s_expected[OD_ODF_HEADER_SIZE];
uint32_t s_size;
uint8_t s_upload = kNoUpload;
uint32_t s_written;
uint32_t s_crc;
uint32_t s_last_probe;

uint8_t s_candidates[OD_SHUFFLE_BYTES(OD_FLASH_SLOT_COUNT_MAX)];
uint32_t s_serial;
uint32_t s_changes;
bool s_cache_valid;

bool read_slot(uint8_t index, od_store_slot_t &slot, bool direct = false);
#if OD_STORE_LEGACY_OWNER
od_legacy_mark_t open_mark();
#endif

void invalidate()
{
    s_cache_valid = false;
#if OD_CAP_SLIDESHOW
    od_slideshow_media_changed();
#endif
}

void candidate(uint8_t index, bool present)
{
    const uint8_t bit = 1u << (index & 7u);
    if (present) s_candidates[index >> 3] |= bit;
    else s_candidates[index >> 3] &= static_cast<uint8_t>(~bit);
}

void slot_changed(uint8_t index)
{
    candidate(index, false);
#if OD_CAP_SLIDESHOW
    od_slideshow_slot_changed(index);
#endif
}

bool close_card();

#if OD_SD_TRANSACTION_GUARD
bool guarded()
{
    return od_sd_esp_guarded();
}
#else
constexpr bool guarded() { return false; }
#endif

bool current_card()
{
    return !guarded() || (!od_sd_esp_io_failed() && od_sd_esp_check_continuity());
}

void discard_card(bool keep_transfer = false)
{
    // An in-flight DATA or END already owns its transfer's failure path.
    s_discard_keeps_transfer = keep_transfer;
    od_sd_esp_discard();
    s_discard_keeps_transfer = false;
}

bool open_card(od_sd_mount_intent intent, bool *no_store = nullptr)
{
#if OD_SD_TRANSACTION_GUARD
    if (s_drive != nullptr && intent != od_sd_mount_intent::ReadOnly &&
        od_sd_esp_guard_available() && !guarded() && !close_card()) {
        return false;
    }
#endif
    if (s_drive != nullptr) return !s_file_close_failed && current_card();
    if (s_tried_mount) return false;
    s_tried_mount = true;
    s_info = kUnmounted;
    s_drive = od_sd_esp_mount(intent, no_store);
    if (s_drive == nullptr) return false;

    uint64_t capacity;
    uint32_t serial;
    od_sd_esp_volume(capacity, serial);
    const uint32_t changes = od_sd_esp_card_changes();
    if (s_serial != serial || s_changes != changes) invalidate();
    s_serial = serial;
    s_changes = changes;

    if (s_size != 0u) {
        const uint64_t stride = (static_cast<uint64_t>(s_size) + 32u + 4095u) & ~UINT64_C(4095);
        if (stride <= UINT32_MAX && stride <= capacity) {
            s_info = {true, static_cast<uint8_t>(std::min<uint64_t>(capacity / stride, OD_STORE_SLOT_MAX)),
                      OD_FLASH_BACKEND_SD_CARD, static_cast<uint32_t>(stride),
                      static_cast<uint32_t>(std::min<uint64_t>(capacity, UINT32_MAX))};
        }
    }
#if OD_CAP_SLIDESHOW
    // The same FAT volume can hold a replacement for the panel slot.
    const uint8_t panel_slot = od_slideshow_panel_slot();
    if (panel_slot != OD_SLIDESHOW_NONE) {
        od_store_slot_t slot;
        const bool ok = panel_slot < s_info.slot_count && read_slot(panel_slot, slot);
        od_slideshow_observe_slot(panel_slot, ok ? &slot : nullptr);
    }
#endif
    return !s_file_close_failed && current_card();
}

bool close_card()
{
    const bool closed = s_drive == nullptr || od_sd_esp_finish();
    s_tried_mount = !closed && s_access != 0u;
    if (!closed) {
        s_info = kUnmounted;
        invalidate();
    }
    return closed;
}

bool finish_modification(bool ok)
{
    if (guarded() && !current_card()) {
        discard_card();
        return false;
    }
    return close_card() && ok;
}

struct Access {
    Access() { od_cardstore_wake(); }
    ~Access() { od_cardstore_sleep(); }

    bool mounted(od_sd_mount_intent intent = od_sd_mount_intent::ReadOnly)
    {
        return open_card(intent) && s_info.mounted;
    }
};

struct Path {
    char name[14];

    explicit Path(uint8_t index = kNoUpload)
        : name{s_drive[0], ':', '/', 'O', 'D', '\0'}
    {
        if (index == kNoUpload) return;
        std::memcpy(name + 5, "/000.ODF", 9u);
        name[6] += index / 100u;
        name[7] += index / 10u % 10u;
        name[8] += index % 10u;
    }
};

int slot_index(const FILINFO &entry)
{
    const char *name = entry.fname;
    if ((entry.fattrib & AM_DIR) || std::strlen(name) != 7u ||
        std::strcmp(name + 3, ".ODF") != 0) return -1;
    for (unsigned i = 0; i < 3; ++i) {
        if (name[i] < '0' || name[i] > '9') return -1;
    }
    const int index = 100 * (name[0] - '0') + 10 * (name[1] - '0') + name[2] - '0';
    return index < static_cast<int>(OD_FLASH_SLOT_COUNT_MAX) ? index : -1;
}

bool missing(FRESULT result)
{
    return result == FR_NO_FILE || result == FR_NO_PATH;
}

bool alloc_file()
{
    if (s_file == nullptr) s_file = new (std::nothrow) FIL;
    return s_file != nullptr;
}

bool seek(FSIZE_t offset)
{
    od_watchdog_app_service();
    return !od_sd_esp_io_failed() && current_card() && f_lseek(s_file, offset) == FR_OK &&
           f_tell(s_file) == offset && !od_sd_esp_io_failed();
}

bool read_bytes(void *dst, UINT len)
{
    UINT got = 0;
    od_watchdog_app_service();
    return f_read(s_file, dst, len, &got) == FR_OK && got == len;
}

bool write_bytes(const void *data, UINT len)
{
    UINT wrote = 0;
    od_watchdog_app_service();
    return !od_sd_esp_io_failed() && current_card() && f_write(s_file, data, len, &wrote) == FR_OK &&
           wrote == len && !od_sd_esp_io_failed();
}

FRESULT close_file()
{
    const FRESULT result = current_card() ? f_close(s_file) : FR_DISK_ERR;
    if (result != FR_OK) s_file_close_failed = true;
    return result;
}

uint16_t le16(const uint8_t *p)
{
    return p[0] | (static_cast<uint16_t>(p[1]) << 8);
}

// A true return with a non-VALID state leaves no file open.
bool open_slot(uint8_t index, od_store_slot_t &slot, bool direct)
{
    const Path path(index);
    slot = {};
    if (!direct) {
        FILINFO entry;
        const FRESULT stat = f_stat(path.name, &entry);
        if (missing(stat) || (stat == FR_OK && (entry.fattrib & AM_DIR))) {
            slot.state = OD_SLOT_FREE;
            return true;
        }
        if (stat != FR_OK) return false;
        if (entry.fsize != static_cast<uint64_t>(s_size) + OD_ODF_HEADER_SIZE) return true;
    }
    if (!alloc_file()) return false;
    const FRESULT opened = f_open(s_file, path.name, FA_READ);
    // FatFs returns FR_NO_FILE for a directory opened as an existing file.
    if (direct && missing(opened)) {
        slot.state = OD_SLOT_FREE;
        return true;
    }
    if (opened != FR_OK) return false;
    if (direct && f_size(s_file) != static_cast<uint64_t>(s_size) + OD_ODF_HEADER_SIZE) {
        return close_file() == FR_OK;
    }

    uint8_t header[OD_ODF_HEADER_SIZE];
    OD_SLIDE(header());
    const bool read = read_bytes(header, sizeof header);
    if (read && od_odf_fits(od_span_make(header, sizeof header), f_size(s_file),
                           od_span_make(s_expected, sizeof s_expected), s_size, &slot.digest)) {
        slot.state = OD_SLOT_VALID;
        slot.width = le16(header + 4);
        slot.height = le16(header + 6);
        slot.colour_scheme = header[12];
        slot.pass_count = 1u;
        slot.payload_len = s_size;
        return true;
    }
    const FRESULT closed = close_file();
    return read && closed == FR_OK;
}

bool read_slot(uint8_t index, od_store_slot_t &slot, bool direct)
{
    return open_slot(index, slot, direct) && (slot.state != OD_SLOT_VALID || close_file() == FR_OK);
}

void observe(uint8_t index, const od_store_slot_t *slot)
{
    candidate(index, slot != nullptr && slot->state == OD_SLOT_VALID);
#if OD_CAP_SLIDESHOW
    od_slideshow_observe_slot(index, slot);
#endif
}

bool unlink_slot(const Path &path, BYTE attributes, bool automatic = false)
{
    if ((attributes & AM_RDO) != 0u &&
        (!current_card() || f_chmod(path.name, 0u, AM_RDO) != FR_OK)) return false;
    return (!automatic || !od_sd_esp_io_failed()) && current_card() &&
           f_unlink(path.name) == FR_OK && current_card();
}

// A named header is protected even when its length or contents are invalid.
bool replaceable_file(const Path &path)
{
    if (!current_card() || !alloc_file() || f_open(s_file, path.name, FA_READ) != FR_OK) return false;
    uint8_t bytes[4] = {};
    const UINT count = std::min<FSIZE_t>(f_size(s_file), sizeof bytes);
    const bool read = count == 0u || read_bytes(bytes, count);
    const FRESULT closed = close_file();
    const uint32_t magic = le16(bytes) | (static_cast<uint32_t>(le16(bytes + 2)) << 16);
    return read && closed == FR_OK && !od_sd_esp_io_failed() && current_card() &&
           magic != OD_ODF2_MAGIC && magic != OD_ODP2_MAGIC;
}

enum class RemoveMode { Explicit, Replace, Cleanup };

bool remove_file(uint8_t index, RemoveMode mode = RemoveMode::Explicit)
{
    const bool automatic = mode != RemoveMode::Explicit;
    if (!current_card() || (automatic && od_sd_esp_io_failed())) return false;
    const Path path(index);
    FILINFO entry;
    const FRESULT stat = f_stat(path.name, &entry);
    if (!current_card() || (automatic && od_sd_esp_io_failed())) return false;
    if (!missing(stat)) {
        if (stat != FR_OK) return false;
        if ((entry.fattrib & AM_DIR) == 0u) {
            if (automatic && !replaceable_file(path)) return false;
            const bool removed = mode == RemoveMode::Cleanup
                ? current_card() && f_unlink(path.name) == FR_OK && current_card()
                : unlink_slot(path, entry.fattrib, automatic);
            if (!removed) return false;
        }
    }
    if (mode != RemoveMode::Cleanup) slot_changed(index);
    return !automatic || !od_sd_esp_io_failed();
}

bool scan_slots(bool erase, uint8_t *names = s_candidates)
{
    if (!current_card()) return false;
    const Path root;
    FF_DIR dir;
    FILINFO entry;
    bool erased = true;
    FRESULT result = f_opendir(&dir, root.name);
    if (missing(result)) return current_card();
    if (result != FR_OK) return false;
    while ((result = f_readdir(&dir, &entry)) == FR_OK && entry.fname[0] != '\0') {
        od_watchdog_app_service();
        const int index = slot_index(entry);
        if (index < 0) continue;
        if (!erase) {
            // Names give the candidates. A pick still checks the file header.
            if (index < s_info.slot_count) names[index >> 3] |= 1u << (index & 7);
            continue;
        }
        const Path path(static_cast<uint8_t>(index));
        if (unlink_slot(path, entry.fattrib)) {
            slot_changed(static_cast<uint8_t>(index));
        } else {
            if (!current_card()) return false;
            erased = false;
        }
    }
    if (!current_card()) return false;
    const FRESULT closed = f_closedir(&dir);
    if (result != FR_OK || closed != FR_OK || !erased || !current_card()) return false;
    return true;
}

bool end_upload(bool committed, bool closed)
{
    const uint8_t index = s_upload;
    s_upload = kNoUpload;
    if (!committed) {
        if (guarded()) {
            if (!closed || !remove_file(index, RemoveMode::Cleanup)) return false;
        } else if (od_sd_esp_mounted_present()) {
            if (closed) (void)remove_file(index, RemoveMode::Cleanup);
        } else {
            invalidate();
        }
    }
    candidate(index, committed);
    return true;
}

bool abort_upload()
{
    return !od_sd_esp_io_failed() && (guarded() || od_sd_esp_mounted_present()) &&
           close_file() == FR_OK && current_card() && end_upload(false, true) &&
           !s_file_close_failed && !od_sd_esp_io_failed();
}

// A bound qualified upload ends through its own lease, which sees the lost card on its next step.
bool replaceable_transfer()
{
#if OD_CAP_STORE_WRITE
    return !od_store_write_active();
#else
    return true;
#endif
}

void forget_mount()
{
    delete s_file;
    s_file = nullptr;
    s_file_close_failed = false;
    s_drive = nullptr;
    s_tried_mount = false;
}
} // namespace

void od_cardstore_discard_unmount()
{
    const bool uploading = od_cardstore_storing();
    s_upload = kNoUpload;
    forget_mount();
    // An outer command may still hold Access. Only a later request may mount again.
    s_tried_mount = s_access != 0u;
    s_info = kUnmounted;
    invalidate();
    if (uploading && !s_discard_keeps_transfer && replaceable_transfer()) od_xfer_replace_active();
}

bool od_cardstore_before_unmount()
{
    const bool uploading = od_cardstore_storing();
    const bool closed = !s_file_close_failed && (!uploading || abort_upload());
    if (!closed) {
        s_upload = kNoUpload;
        s_info = kUnmounted;
        invalidate();
    }
    forget_mount();
    if (!closed) s_tried_mount = s_access != 0u;
    // End the wire transfer before a panel session can receive its DATA or END.
    if (uploading && replaceable_transfer()) od_xfer_replace_active();
    return closed;
}

void od_cardstore_reload(const DisplayConfig *display, uint32_t frame_size, bool)
{
#if OD_STORE_ORDERED_NAV
    uint8_t previous[sizeof s_expected];
    std::memcpy(previous, s_expected, sizeof previous);
    const uint32_t previous_size = s_size;
#endif
    s_size = od_odf_build(display, 0u, od_mut_span_make(s_expected, sizeof s_expected)) ? frame_size : 0u;
#if OD_STORE_ORDERED_NAV
    // Socket changes retire their own proof. A cache rescan alone preserves ordered navigation.
    if (!od_slideshow_legacy_mode() && s_size != 0u && s_size == previous_size &&
        std::memcmp(previous, s_expected, sizeof previous) == 0 && s_changes == od_sd_esp_card_changes()) {
        s_cache_valid = false;
        return;
    }
#endif
    // The detect counter starts at boot, and a FAT volume serial cannot prove continuity.
    invalidate();
}

void od_cardstore_wake()
{
    ++s_access;
}

void od_cardstore_sleep()
{
    if (--s_access == 0u && !od_cardstore_storing()) close_card();
}

const od_store_info_t *od_cardstore_status()
{
    const Access access;
    if (od_cardstore_storing()) {
        if (guarded() ? !current_card() : !od_sd_esp_mounted_present()) {
            if (guarded()) discard_card();
            else invalidate();
            return &kUnmounted;
        }
        return &s_info;
    }
    return open_card(od_sd_mount_intent::ReadOnly) ? &s_info : &kUnmounted;
}

bool od_cardstore_slot(uint8_t index, od_store_slot_t *out, bool direct)
{
    Access access;
    if (od_cardstore_storing() || !access.mounted() || index >= s_info.slot_count) return false;

    const bool ok = read_slot(index, *out, direct);
    observe(index, ok ? out : nullptr);
    return ok;
}

uint8_t od_cardstore_playable(od_mut_span_t mask)
{
    Access access;
    if (od_cardstore_storing() || !access.mounted() ||
        !od_mut_span_valid(mask) || mask.n < OD_SHUFFLE_BYTES(s_info.slot_count)) return 0u;
    if (!s_cache_valid) {
        std::memset(s_candidates, 0, sizeof s_candidates);
        if (!scan_slots(false)) return 0u;
        s_cache_valid = true;
    }
    std::memcpy(mask.p, s_candidates, OD_SHUFFLE_BYTES(s_info.slot_count));
    return s_info.slot_count;
}

bool od_cardstore_erase(uint8_t index)
{
    Access access;
    if (od_cardstore_storing()) return false;
    const bool erased = access.mounted(od_sd_mount_intent::Modify) &&
                        index < s_info.slot_count && remove_file(index);
    return finish_modification(erased);
}

bool od_cardstore_erase_all()
{
    Access access;
    if (od_cardstore_storing()) return false;
    const bool erased = access.mounted(od_sd_mount_intent::Modify) && scan_slots(true);
    if (!finish_modification(erased)) return false;
    std::memset(s_candidates, 0, sizeof s_candidates);
    return true;
}

bool od_cardstore_storing()
{
    return s_upload != kNoUpload;
}

static bool begin(uint8_t index, uint32_t len, const bool *legacy_protected)
{
    if (od_cardstore_storing() || len != s_size) return false;
    bool ok = false;
    if (!open_card(od_sd_mount_intent::Upload) || !s_info.mounted ||
        index >= s_info.slot_count || od_sd_esp_io_failed() || !alloc_file()) {
        goto cleanup;
    }
#if OD_STORE_LEGACY_OWNER
    if (legacy_protected != nullptr &&
        (!guarded() || !od_cmd_flash_owner_allows(open_mark(), *legacy_protected) || !current_card())) {
        goto cleanup;
    }
#else
    (void)legacy_protected;
#endif
    {
        const Path root;
        const Path path(index);
        const FRESULT mkdir = f_mkdir(root.name);
        if ((mkdir != FR_OK && mkdir != FR_EXIST) ||
            !remove_file(index, RemoveMode::Replace) || !current_card()) goto cleanup;
        const FRESULT created = f_open(s_file, path.name, FA_WRITE | FA_CREATE_NEW);
        if (created != FR_OK) {
            if (created != FR_EXIST && (guarded() ? current_card() : od_sd_esp_mounted_present())) {
                (void)remove_file(index, RemoveMode::Replace);
            }
            goto cleanup;
        }
        s_upload = index;
        if (od_sd_esp_io_failed()) goto cleanup;
        s_written = s_crc = 0u;
        const uint8_t incomplete[OD_ODF_HEADER_SIZE] = {};
        ok = write_bytes(incomplete, sizeof incomplete) &&
             seek(static_cast<FSIZE_t>(OD_ODF_HEADER_SIZE) + len) &&
             seek(OD_ODF_HEADER_SIZE) && current_card() &&
             f_sync(s_file) == FR_OK && !od_sd_esp_io_failed() && current_card();
        s_last_probe = od_hal_uptime_ms();
    }

cleanup:
    if (!ok) {
        if (!current_card()) discard_card(true);
        else if (od_cardstore_storing()) od_cardstore_abort();
        else if (s_access == 0u) close_card();
    }
    return ok;
}

bool od_cardstore_begin(uint8_t index, uint32_t len)
{
    return begin(index, len, nullptr);
}

bool od_cardstore_write(const uint8_t *data, uint32_t len)
{
    if (!od_cardstore_storing() || data == nullptr || len > s_size - s_written) return false;
    while (len != 0u) {
        const uint32_t step = std::min(len, kIoChunk);
        if (!write_bytes(data, step)) {
            if (!current_card()) discard_card(true);
            return false;
        }
        s_crc = od_config_store_crc32_update(s_crc, data, step);
        s_written += step;
        data += step;
        len -= step;
    }
    if (!current_card()) {
        discard_card(true);
        return false;
    }
    return true;
}

bool od_cardstore_finish(uint32_t *digest_out)
{
    if (!od_cardstore_storing()) return false;
    uint8_t header[OD_ODF_HEADER_SIZE];
    std::memcpy(header, s_expected, sizeof header);
    for (unsigned i = 0; i < 4u; ++i) {
        header[20 + i] = static_cast<uint8_t>(s_crc >> (8u * i));
    }
    const bool written = s_written == s_size && seek(0u) && write_bytes(header, sizeof header);
    const bool closed = !od_sd_esp_io_failed() && close_file() == FR_OK;
    if (guarded() && (!closed || !current_card())) {
        discard_card(true);
        return false;
    }
    const bool written_and_closed = written && closed && !od_sd_esp_io_failed();
    if (!end_upload(written_and_closed, closed)) {
        discard_card(true);
        return false;
    }
    const bool ok = close_card() && written_and_closed;
    if (ok && digest_out != nullptr) *digest_out = s_crc;
    return ok;
}

void od_cardstore_abort()
{
    if (!od_cardstore_storing()) return;
    // A still-proven card stays mounted for a holder's wake, as in od_cardstore_sleep(): its
    // qualified write lease then reports the failure instead of a lost medium.
    if (abort_upload()) {
        if (s_access == 0u) close_card();
    } else {
        discard_card(true);
    }
}

bool od_cardstore_upload_lost(uint32_t now)
{
    if (!od_cardstore_storing() || now - s_last_probe < kPollMs) return false;
    s_last_probe = now;
    if (!guarded()) return !od_sd_esp_mounted_present();
    if (current_card()) return false;
    discard_card(true);
    return true;
}

bool od_cardstore_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len,
                       od_store_slot_t *loaded)
{
    Access access;
    if (od_cardstore_storing() || !access.mounted() || index >= s_info.slot_count ||
        dst == nullptr || offset != 0u || len != s_size) return false;
    od_store_slot_t slot;
    if (!open_slot(index, slot, loaded != nullptr) || slot.state != OD_SLOT_VALID) {
        observe(index, nullptr);
        return false;
    }

    uint32_t crc = 0u;
    while (len != 0u) {
        const uint32_t step = std::min(len, kIoChunk);
        if (!read_bytes(dst, step)) break;
        crc = od_config_store_crc32_update(crc, dst, step);
        od_claim_mode_tick_wait();
        dst += step;
        len -= step;
    }
    const FRESULT closed = close_file();
    const bool ok = len == 0u && crc == slot.digest && closed == FR_OK;
    if (ok && loaded != nullptr) *loaded = slot;
    observe(index, ok ? &slot : nullptr);
    return ok;
}

#if OD_STORE_LEGACY_OWNER
namespace {
struct MarkPath {
    char name[2u + sizeof OD_STORE_MARK_FILE];

    MarkPath()
        : name{s_drive[0], ':'}
    {
        std::memcpy(name + 2, OD_STORE_MARK_FILE, sizeof OD_STORE_MARK_FILE);
    }
};

// The open card's mark file: 1 with its bytes, 0 when there is none or it is not exactly one
// mark long, -1 when it cannot be read. Uses the shared FIL, so only with no file open.
int read_mark(uint8_t (&out)[OD_STORE_MARK_SIZE])
{
    if (s_drive == nullptr || !current_card() || !alloc_file()) return -1;
    const MarkPath path;
    FILINFO entry;
    const FRESULT stat = f_stat(path.name, &entry);
    if (!current_card()) return -1;
    if (missing(stat)) return 0;
    if (stat != FR_OK) return -1;
    if ((entry.fattrib & AM_DIR) != 0u || entry.fsize != OD_STORE_MARK_SIZE) return 0;
    if (f_open(s_file, path.name, FA_READ) != FR_OK) return -1;
    const bool read = read_bytes(out, OD_STORE_MARK_SIZE);
    const FRESULT closed = close_file();
    return read && closed == FR_OK && !od_sd_esp_io_failed() && current_card() ? 1 : -1;
}

// The mounted card as qualified evidence: its card ID, size and the layout it is read under.
// The FAT serial is part of the layout, so a reformatted card is a different layout.
bool describe(od_cardstore_medium &out)
{
    if (s_drive == nullptr || !od_sd_esp_card_identity(out.id)) return false;
    od_sd_esp_volume(out.capacity, out.serial);
    out.changes = od_sd_esp_card_changes();
    uint32_t layout = 0u;
    if (s_size != 0u) {
        uint8_t serial[4];
        for (unsigned i = 0; i < 4u; ++i) serial[i] = static_cast<uint8_t>(out.serial >> (8u * i));
        layout = od_config_store_crc32_update(0u, s_expected, sizeof s_expected);
        layout = od_config_store_crc32_update(layout, serial, sizeof serial);
    }
    out.layout = layout;
    out.frame_bytes = s_info.mounted ? s_size : 0u;
    out.slot_count = s_info.slot_count;
    out.compatible = s_info.mounted;
    out.guarded = guarded();
    return true;
}

od_legacy_mark_t open_mark()
{
    od_cardstore_medium medium = {};
    uint8_t mark[OD_STORE_MARK_SIZE];
    if (!describe(medium) || !medium.compatible || !od_sd_esp_begin_legacy_mark()) {
        return OD_LEGACY_MARK_UNPROVEN;
    }
    const int found = read_mark(mark);
    const bool failed = found < 0 || od_sd_esp_io_failed() || s_file_close_failed;
    if (!od_sd_esp_end_legacy_mark(s_file_close_failed)) return OD_LEGACY_MARK_UNPROVEN;
    s_file_close_failed = false;
    return failed ? OD_LEGACY_MARK_UNREADABLE
                  : od_store_qualified_esp_card_mounted(medium, found == 1 ? mark : nullptr);
}

#if OD_CAP_STORE_INVENTORY
// Set while the open card is closed for a panel handoff. Any later mount must be the same card,
// by card ID, size and FAT serial; a different one breaks the hold for good.
bool s_handed_off;
bool s_handoff_broken;
uint32_t s_handoff_changes;
od_cardstore_medium s_held_medium;

bool same_held_card()
{
    od_cardstore_medium now = {};
    return describe(now) && std::memcmp(now.id, s_held_medium.id, sizeof now.id) == 0 &&
           now.capacity == s_held_medium.capacity && now.serial == s_held_medium.serial &&
           now.layout == s_held_medium.layout;
}
#endif
} // namespace

od_legacy_mark_t od_cardstore_legacy_mark(bool erase)
{
    if (od_cardstore_storing()) return OD_LEGACY_MARK_UNPROVEN;
    if (erase) {
        // The command owns a wake through the erase. Keep this guarded mount through mutation.
        if (s_access == 0u || !open_card(od_sd_mount_intent::Modify) || !guarded() || !s_info.mounted) {
            return OD_LEGACY_MARK_UNPROVEN;
        }
        return open_mark();
    }
    Access access;
    return access.mounted() ? open_mark() : OD_LEGACY_MARK_UNPROVEN;
}

bool od_cardstore_begin_legacy(uint8_t index, uint32_t len, bool was_protected)
{
    return begin(index, len, &was_protected);
}
#endif

#if OD_ESP32_STORE_COEXISTENCE && OD_CAP_STORE_INVENTORY
od_cardstore_open od_cardstore_medium_open(od_sd_mount_intent intent, od_cardstore_medium &out)
{
    if (od_cardstore_storing()) return od_cardstore_open::Busy;
    od_cardstore_wake();
    s_handed_off = s_handoff_broken = false;
    const bool guard = intent != od_sd_mount_intent::ReadOnly;
    bool no_store = false;
    const bool opened = open_card(intent, &no_store);
    if (!opened || (guard && !guarded()) || !describe(out)) {
        if (s_drive != nullptr && guarded() && !current_card()) discard_card();
        od_cardstore_sleep();
        return !opened && no_store ? od_cardstore_open::Absent : od_cardstore_open::Failed;
    }
    s_held_medium = out;
    return od_cardstore_open::Ok;
}

bool od_cardstore_medium_current()
{
    if (s_handed_off) {
        // Any removal detected since the handoff ends the hold for good, even for the same card.
        if (s_handoff_broken || od_sd_esp_card_changes() != s_handoff_changes ||
            (s_drive != nullptr && !same_held_card())) {
            s_handoff_broken = true;
            return false;
        }
        // Unmounted, nothing can be read from any card; the next mount is checked above.
        if (s_drive == nullptr) return true;
    }
    if (s_drive == nullptr || s_file_close_failed) return false;
    return guarded() ? current_card() : od_sd_esp_mounted_present();
}

#if OD_STORE_SHUFFLE_LIST
bool od_cardstore_medium_list(od_mut_span_t mask)
{
    if (mask.n == 0u) return !od_sd_esp_io_failed() || od_sd_esp_recheck_mark_read();
    return mask.n >= OD_SHUFFLE_BYTES(s_info.slot_count) && scan_slots(false, mask.p) &&
           !od_sd_esp_io_failed();
}
#endif

bool od_cardstore_medium_slot(uint8_t index, od_store_slot_t *out, bool direct)
{
    if (!s_handed_off) return od_cardstore_medium_current() && od_cardstore_slot(index, out, direct);
    // Mount again only to prove the card and read; the panel gets the bus back afterwards.
    if (s_handoff_broken || (s_drive == nullptr && !open_card(od_sd_mount_intent::ReadOnly))) return false;
    const bool read = od_cardstore_medium_current() && od_cardstore_slot(index, out, direct) &&
                      od_cardstore_medium_current();
    return close_card() && read;
}

bool od_cardstore_medium_continuous()
{
    if (!s_handed_off) return od_cardstore_medium_current();
    if (!od_cardstore_medium_current()) return false;
    // Between detect polls: the socket must still report a card now.
    if (!od_sd_esp_card_present_now()) {
        s_handoff_broken = true;
        return false;
    }
    return true;
}

bool od_cardstore_medium_handoff()
{
    if (s_handed_off || od_cardstore_storing() || !od_cardstore_medium_current()) return false;
    const uint32_t changes = od_sd_esp_card_changes();
    if (!close_card()) return false;
    s_handed_off = true;
    s_handoff_changes = changes;
    return true;
}

bool od_cardstore_medium_close(bool only_read)
{
    // No file on a read-only mount has pending writes. If the card is still proven,
    // unmount it even when a failed read left the read handle unusable.
    bool ok;
    if (only_read && !guarded() && (s_file_close_failed || od_sd_esp_io_failed())) {
        ok = od_sd_esp_recheck_mark_read();
        if (ok) s_file_close_failed = false;
    } else {
        ok = od_cardstore_medium_current();
    }
    if (!ok && !s_handed_off && s_drive != nullptr && guarded()) discard_card();
    s_handed_off = s_handoff_broken = false;
    if (--s_access == 0u && !od_cardstore_storing()) ok = close_card() && ok;
    return ok;
}

void od_cardstore_medium_discard()
{
    if (s_drive != nullptr) discard_card(true);
}

uint8_t od_cardstore_medium_check(uint8_t index)
{
    if (s_drive == nullptr || !guarded() || !current_card()) return 2u;
    const Path path(index);
    FILINFO entry;
    const FRESULT stat = f_stat(path.name, &entry);
    if (!current_card()) return 2u;
    if (missing(stat)) return 0u;
    if (stat != FR_OK) return 2u;
    return (entry.fattrib & AM_DIR) != 0u ? 1u : 0u;
}

bool od_cardstore_medium_erase(uint8_t index)
{
    return s_drive != nullptr && guarded() && !od_cardstore_storing() &&
           index < s_info.slot_count && remove_file(index) && current_card();
}

bool od_cardstore_medium_erase_all()
{
    if (s_drive == nullptr || !guarded() || od_cardstore_storing() || !scan_slots(true)) return false;
    std::memset(s_candidates, 0, sizeof s_candidates);
    return current_card();
}

int od_cardstore_medium_mark(uint8_t (&out)[OD_STORE_MARK_SIZE])
{
    if (s_handed_off || od_cardstore_storing()) return -1;
    return read_mark(out);
}

bool od_cardstore_medium_mark_write(const uint8_t (&mark)[OD_STORE_MARK_SIZE])
{
    if (s_drive == nullptr || s_handed_off || !guarded() || od_cardstore_storing() ||
        !current_card() || !alloc_file()) {
        return false;
    }
    const Path root;
    const MarkPath path;
    FILINFO entry;
    const FRESULT stat = f_stat(path.name, &entry);
    if (!current_card()) return false;
    if (!missing(stat)) {
        // A directory under the mark's name is not the device's to remove.
        if (stat != FR_OK || (entry.fattrib & AM_DIR) != 0u) return false;
        if ((entry.fattrib & AM_RDO) != 0u && f_chmod(path.name, 0u, AM_RDO) != FR_OK) return false;
        if (!current_card() || f_unlink(path.name) != FR_OK || !current_card()) return false;
    }
    const FRESULT made = f_mkdir(root.name);
    if ((made != FR_OK && made != FR_EXIST) || !current_card() ||
        f_open(s_file, path.name, FA_WRITE | FA_CREATE_NEW) != FR_OK) {
        return false;
    }
    const bool wrote = write_bytes(mark, OD_STORE_MARK_SIZE) && f_sync(s_file) == FR_OK;
    if (close_file() != FR_OK || !wrote || od_sd_esp_io_failed() || !current_card()) return false;
    // Read back from the card, not from a cache, on the same guarded card.
    uint8_t back[OD_STORE_MARK_SIZE];
    return od_sd_esp_remount_volume() && current_card() && same_held_card() && read_mark(back) == 1 &&
           std::memcmp(back, mark, sizeof back) == 0 && current_card();
}

#if OD_CAP_STORE_WRITE
bool od_cardstore_medium_publish(uint32_t *digest_out)
{
    if (!od_cardstore_storing() || !guarded()) return false;
    const uint8_t index = s_upload;
    uint8_t header[OD_ODF_HEADER_SIZE];
    std::memcpy(header, s_expected, sizeof header);
    for (unsigned i = 0; i < 4u; ++i) {
        header[20 + i] = static_cast<uint8_t>(s_crc >> (8u * i));
    }
    const uint8_t incomplete[OD_ODF_HEADER_SIZE] = {};
    // Everything but the VALID header reaches the card first: a card lost before the header's
    // sync never holds a VALID header over incomplete data.
    const bool staged = s_written == s_size && seek(0u) && write_bytes(incomplete, sizeof incomplete) &&
                        f_sync(s_file) == FR_OK && seek(0u) && !od_sd_esp_io_failed() && current_card();
    UINT wrote = 0;
    const bool published = staged && f_write(s_file, header, sizeof header, &wrote) == FR_OK &&
                           wrote == sizeof header && f_sync(s_file) == FR_OK && !od_sd_esp_io_failed() &&
                           current_card();
    if (staged && !published && current_card()) {
        (void)(seek(0u) && write_bytes(incomplete, sizeof incomplete) && f_sync(s_file) == FR_OK);
    }
    const bool closed = !od_sd_esp_io_failed() && close_file() == FR_OK;
    if (!closed || !current_card() || !end_upload(published, closed)) {
        discard_card(true);
        return false;
    }
    // Success is a reread VALID slot carrying this digest; anything less is removed again.
    od_store_slot_t slot;
    bool verified = published && read_slot(index, slot) && slot.state == OD_SLOT_VALID &&
                    slot.digest == s_crc && current_card();
    if (published && !verified && current_card()) (void)remove_file(index, RemoveMode::Cleanup);
    observe(index, verified ? &slot : nullptr);
    verified = close_card() && verified;
    if (!verified) return false;
    if (digest_out != nullptr) *digest_out = s_crc;
    return true;
}
#endif

#endif
