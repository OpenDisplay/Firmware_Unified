#include "drive_fixture.h"
#include "od_check.h"
#include "od_cfg_index.h"
#include "od_config_store.h"
#include "od_odf.h"
#include "od_raw_recovery.h"

#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
#include "od_cmd_test_ctx.h"
#include "od_gate.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#include "sec2_client.h"
#include "session_fake.h"

static bool lose_session_on_service;
static uint8_t cut_bits;
#endif

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define SECTOR 4096u
#define START SECTOR
#define SECTORS 7u
#define LENGTH (SECTORS * SECTOR)
#define PREFIX 32u

static uint8_t flash[LENGTH + 2u * SECTOR];

static void put32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static void superblock(uint8_t out[PREFIX], uint8_t version, uint8_t count,
                       uint32_t stride, uint32_t crc)
{
    memset(out, 0, PREFIX);
    memcpy(out, "IDIS", 4u);
    out[4] = version;
    out[5] = count;
    put32(out + 8u, stride);
    put32(out + 12u, crc);
}

static bool erased(uint32_t base, uint32_t len)
{
    for (uint32_t i = 0; i < len; ++i) {
        if (flash[base + i] != 0xffu) {
            return false;
        }
    }
    return true;
}

enum operation { REPLACE, ERASE, PROGRAM, CLEAR };
struct event {
    enum operation op;
    uint32_t address;
};

static const od_raw_media_t media_a = {
    .proof = OD_RAW_MEDIA_IDENTIFIED,
    .board = {0x11u, 0x22u, 0x33u},
    .serial = {0x55u, 0x66u, 0x77u},
    .medium = 1u,
    .start = START,
    .length = LENGTH,
    .capacity = sizeof flash,
    .continuity = 1u,
};
static od_raw_media_t media;
static od_raw_config_t cfg;
static const struct DisplayConfig *checked_display;
static enum od_cfg_executor_map executor_map;
static uint8_t key[OD_RAW_RECOVERY_KEY_SIZE], clearing[sizeof key], publishing[sizeof key];
static bool key_present, locked, dead, busy, key_wrong_size, config_incomplete;
static bool replace_error, clear_error, sticky_clear, silent_erase, silent_program;
static unsigned event_count, read_count, key_reads, probe_count, config_reads, service_count;
static unsigned cut_at, cut_bytes, read_error_at, key_error_at, flip_read_at;
static unsigned config_change_at, disconnect_at, change_probe_at;
static uint32_t erase_error_address;
static struct event events[16];
static unsigned replace_count, reset_key_warnings;
static bool foreign_warning;
static uint32_t read_bytes[SECTORS];

static void setup(void)
{
    memset(flash, 0xff, sizeof flash);
    flash[START - 1u] = 0x5au;
    flash[START + LENGTH] = 0xa5u;
    media = media_a;
    checked_display = NULL;
    cfg = (od_raw_config_t){ .generation = 1u, .legacy_crc = 0x12345678u,
        .checked_crc = 0x12345678u, .executor_crc = 0x12345678u,
        .stride = 2u * SECTOR, .count = 3u };
    key_present = locked = dead = busy = key_wrong_size = config_incomplete = false;
    replace_error = clear_error = sticky_clear = silent_erase = silent_program = false;
    event_count = read_count = key_reads = probe_count = config_reads = service_count = 0u;
    cut_at = cut_bytes = read_error_at = key_error_at = flip_read_at = 0u;
    config_change_at = disconnect_at = change_probe_at = erase_error_address = 0u;
    replace_count = reset_key_warnings = 0u;
    foreign_warning = false;
    memset(read_bytes, 0, sizeof read_bytes);
#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
    cut_bits = 0u;
#endif
}

static void reboot(void)
{
    CHECK(!locked);
    dead = false;
    cut_at = event_count = replace_count = 0u;
}

static void note(enum operation op, uint32_t address)
{
    if (event_count < sizeof events / sizeof events[0]) {
        events[event_count] = (struct event){ op, address };
    }
    ++event_count;
    if (event_count == cut_at) dead = true;
}

static bool in_range(uint32_t address, size_t len)
{
    return address >= media.start && address - media.start <= media.length &&
           len <= media.length - (address - media.start) &&
           address <= sizeof flash && len <= sizeof flash - address;
}

bool od_raw_app_acquire(void)
{
    CHECK(!locked);
    if (dead || busy) return false;
    locked = true;
    return true;
}

void od_raw_app_release(void)
{
    CHECK(locked);
    locked = false;
}

od_raw_media_t od_raw_app_probe(void)
{
    CHECK(locked);
    if (++probe_count == change_probe_at) ++media.continuity;
    return dead ? (od_raw_media_t){0} : media;
}

bool od_raw_app_config(od_raw_config_t *out)
{
    CHECK(locked);
    if (dead || config_incomplete) return false;
    if (++config_reads == config_change_at) ++cfg.generation;
    *out = cfg;
    if (checked_display != NULL) {
        od_cfg_frame_evidence_t evidence;
        if (!od_cfg_frame_evidence(checked_display, OD_CFG_LUT_MATCH_SLOT_ID, od_config_store_generation(),
                                   executor_map, &evidence)) {
            return false;
        }
        out->generation = evidence.generation;
        out->legacy_crc = evidence.legacy_crc;
        out->checked_crc = evidence.checked_crc;
        out->executor_crc = evidence.executor_crc;
        out->map_prefix_crc = evidence.map_prefix_crc;
        out->map_variable = evidence.map_variable;
    }
    return true;
}

od_raw_key_state_t od_raw_app_key_read(od_mut_span_t bytes)
{
    CHECK(locked && bytes.n == sizeof key);
    if (dead || ++key_reads == key_error_at) return OD_RAW_KEY_IO;
    if (key_wrong_size) return OD_RAW_KEY_MALFORMED;
    if (!key_present) return OD_RAW_KEY_CLEAN;
    memcpy(bytes.p, key, sizeof key);
    return OD_RAW_KEY_PRESENT;
}

bool od_raw_app_key_replace(od_span_t bytes)
{
    CHECK(locked && bytes.n == sizeof key);
    if (dead) return false;
    note(REPLACE, 0u);
    if (replace_error || (dead && cut_bytes == 0u)) return false;
    memcpy(key, bytes.p, sizeof key);
    key_present = true;
    key_wrong_size = false;
    if (++replace_count == 1u) memcpy(clearing, key, sizeof key);
    if (replace_count == 2u) memcpy(publishing, key, sizeof key);
    return !dead;
}

bool od_raw_app_key_clear(void)
{
    CHECK(locked);
    if (dead) return false;
    note(CLEAR, 0u);
    if (clear_error || (dead && cut_bytes == 0u)) return false;
    if (!sticky_clear) key_present = false;
    return !dead;
}

bool od_raw_app_read(uint32_t address, od_mut_span_t bytes)
{
    CHECK(locked && bytes.n > 0u && bytes.n < SECTOR && in_range(address, bytes.n));
    if (dead || !in_range(address, bytes.n) || ++read_count == read_error_at) return false;
    memcpy(bytes.p, flash + address, bytes.n);
    if (read_count == flip_read_at) bytes.p[0] ^= 1u;
    for (size_t i = 0; i < bytes.n; ++i) ++read_bytes[(address + i - media.start) / SECTOR];
    return true;
}

bool od_raw_app_erase_sector(uint32_t address)
{
    CHECK(locked && address % SECTOR == 0u && in_range(address, SECTOR));
    if (dead || !in_range(address, SECTOR)) return false;
    note(ERASE, address);
    if (address == erase_error_address) return false;
    size_t count = dead ? cut_bytes : SECTOR;
    if (silent_erase && count > 0u) --count;
    memset(flash + address, 0xff, count);
#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
    if (dead && count < SECTOR) flash[address + count] |= (uint8_t)((1u << cut_bits) - 1u);
#endif
    return !dead;
}

bool od_raw_app_program_page(uint32_t address, od_span_t bytes)
{
    CHECK(locked && address == media.start && bytes.n == PREFIX && in_range(address, bytes.n));
    if (dead || !in_range(address, bytes.n)) return false;
    CHECK(erased(address, SECTOR));
    note(PROGRAM, address);
    const size_t count = dead ? cut_bytes : bytes.n;
    for (size_t i = 0; i < count; ++i) flash[address + i] &= bytes.p[i];
#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
    if (dead && count < bytes.n) {
        const uint8_t untouched = (uint8_t)(0xffu << cut_bits);
        flash[address + count] &= bytes.p[count] | untouched;
    }
#endif
    if (silent_program) flash[address + PREFIX - 1u] |= 1u;
    return !dead;
}

void od_raw_app_warn_reset_key_replace(bool confirmed_foreign)
{
    CHECK(locked && event_count == 0u);
    ++reset_key_warnings;
    foreign_warning = confirmed_foreign;
}

void od_raw_app_service(void)
{
    CHECK(locked);
    if (++service_count == disconnect_at) media.proof = OD_RAW_MEDIA_UNPROVEN;
#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
    if (lose_session_on_service) {
        lose_session_on_service = false;
        od_sec2_disconnect();
        od_raw_reinit_invalidate();
    }
#endif
}

static void install_v2(void)
{
    superblock(flash + START, 2u, cfg.count, cfg.stride, cfg.executor_crc);
    for (unsigned i = 1u; i < SECTORS; ++i) {
        memcpy(flash + START + i * SECTOR, "ODSL", 4u);
        flash[START + (i + 1u) * SECTOR - 1u] = (uint8_t)i;
    }
}

static void change_identity(uint32_t crc)
{
    cfg.legacy_crc = cfg.checked_crc = cfg.executor_crc = crc;
}

static void check_mount(od_raw_recovery_status_t status)
{
    static uint8_t before[sizeof flash];
    memcpy(before, flash, sizeof before);
    const unsigned mutations = event_count;
    const od_raw_recovery_result_t result = od_raw_recovery_mount();
    CHECK(result.status == status);
    CHECK(!locked);
    CHECK(memcmp(flash, before, sizeof flash) == 0);
    for (unsigned i = mutations; i < event_count; ++i) {
        CHECK(i < sizeof events / sizeof events[0] && events[i].op == CLEAR);
    }
}

static void create_records(void)
{
    setup();
    install_v2();
    change_identity(0x87654321u);
    CHECK(od_raw_recovery_format().status == OD_RAW_FORMAT_DONE);
    CHECK(replace_count == 2u);
}

static void set_key(const uint8_t *bytes)
{
    memcpy(key, bytes, sizeof key);
    key_present = true;
}

static void check_inspection(od_raw_recovery_status_t status)
{
    static uint8_t before[sizeof flash];
    uint8_t saved_key[sizeof key];
    memcpy(before, flash, sizeof before);
    memcpy(saved_key, key, sizeof saved_key);
    const bool was_present = key_present;
    const unsigned mutations = event_count;
    CHECK(od_raw_recovery_inspect().status == status);
    CHECK(!locked && event_count == mutations);
    CHECK(memcmp(before, flash, sizeof flash) == 0);
    CHECK(key_present == was_present && memcmp(saved_key, key, sizeof key) == 0);
}

static void test_inspection(void)
{
    CASE("guarded inspection preserves blank, foreign, and corrupt media");
    setup();
    check_inspection(OD_RAW_FORMAT_REQUIRED);
    memcpy(flash + START, "OTHR", 4u);
    check_inspection(OD_RAW_DAMAGED);
    install_v2();
    flash[START + 5u] = 0u;
    check_inspection(OD_RAW_DAMAGED);

    CASE("guarded inspection reports compatible, mismatched and unreadable media");
    install_v2();
    check_inspection(OD_RAW_MOUNT_WRITABLE);
    cfg.stride = 3u * SECTOR;
    cfg.count = 2u;
    check_inspection(OD_RAW_FORMAT_REQUIRED);
    read_error_at = read_count + 1u;
    check_inspection(OD_RAW_RETRY);
    media.proof = OD_RAW_MEDIA_UNPROVEN;
    check_inspection(OD_RAW_MEDIA_UNAVAILABLE);
    busy = true;
    check_inspection(OD_RAW_RETRY);

    CASE("ordinary-only media without a fixed binding cannot proceed to format");
    setup();
    media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
    check_inspection(OD_RAW_MEDIA_UNAVAILABLE);

    CASE("read-only discovery preserves either eligible format retirement record");
    create_records();
    for (unsigned phase = 0u; phase < 2u; ++phase) {
        setup();
        set_key(phase == 0u ? clearing : publishing);
        check_inspection(OD_RAW_RETIREMENT_REQUIRED);
        cfg.checked_crc ^= 1u;
        check_inspection(OD_RAW_PENDING_CONFIG_REPAIR);
        cfg.checked_crc ^= 1u;
        install_v2();
        check_inspection(OD_RAW_RETIREMENT_REQUIRED);
        key_wrong_size = true;
        check_inspection(OD_RAW_CORRUPT_KEY);
        key_wrong_size = false;
        media.serial[0] ^= 1u;
        check_inspection(OD_RAW_MEDIA_MISMATCH);
        media = media_a;
        CHECK(od_raw_recovery_format().status == OD_RAW_RETRY && event_count == 0u);
        check_mount(OD_RAW_MOUNT_WRITABLE);
        CHECK(!key_present && event_count == 1u && events[0].op == CLEAR);
    }
}

static void test_clean_mount(void)
{
    CASE("same layout reads the entire superblock twice and performs no mutations");
    setup();
    install_v2();
    check_mount(OD_RAW_MOUNT_WRITABLE);
    CHECK(read_bytes[0] >= 2u * SECTOR);
    CHECK(event_count == 0u);

    CASE("only the proven legacy executor can expose its matching layout read-only");
    cfg.checked_crc ^= 1u;
    check_mount(OD_RAW_MOUNT_READ_ONLY);
    cfg.executor_crc = cfg.checked_crc;
    check_mount(OD_RAW_CONFIG_REPAIR);
    CHECK(event_count == 0u);

    CASE("the legacy CRC or an incomplete walk cannot authorize destructive format");
    cfg.executor_crc = cfg.legacy_crc;
    CHECK(od_raw_recovery_format().status == OD_RAW_MOUNT_READ_ONLY);
    config_incomplete = true;
    CHECK(od_raw_recovery_format().status == OD_RAW_CONFIG_REPAIR);
    CHECK(event_count == 0u);

    CASE("a clean erased superblock can require a new format with surviving slot data");
    setup();
    install_v2();
    memset(flash + START, 0xff, PREFIX);
    check_mount(OD_RAW_FORMAT_REQUIRED);
    CHECK(event_count == 0u && memcmp(flash + START + SECTOR, "ODSL", 4u) == 0);

    CASE("matched geometry is never inferred from partial, inconsistent, or failed reads");
    setup();
    install_v2();
    read_error_at = 3u;
    check_mount(OD_RAW_RETRY);
    flip_read_at = read_count + 2u;
    check_mount(OD_RAW_RETRY);
    CHECK(event_count == 0u);

    CASE("unsupported version byte is kept even when config evidence is unavailable");
    const uint8_t versions[] = {0u, 3u, 6u, 0x7eu};
    for (size_t i = 0; i < sizeof versions; ++i) {
        setup();
        install_v2();
        flash[START + 4u] = versions[i];
        config_incomplete = true;
        const od_raw_recovery_result_t result = od_raw_recovery_format();
        CHECK(result.status == OD_RAW_UNSUPPORTED_VERSION && result.arg == versions[i]);
        CHECK(event_count == 0u);
    }
    flash[START + 4u] = 0xffu;
    check_mount(OD_RAW_DAMAGED);
    flash[START + 4u] = 2u;
    flash[START + SECTOR - 1u] = 0u;
    check_mount(OD_RAW_DAMAGED);

    CASE("v1 migration remains possible with proven complete config");
    setup();
    install_v2();
    flash[START + 4u] = 1u;
    check_mount(OD_RAW_FORMAT_REQUIRED);
    CHECK(event_count == 0u);

    CASE("clean key with unproven selection stays unavailable");
    setup();
    media.proof = OD_RAW_MEDIA_UNPROVEN;
    check_mount(OD_RAW_MEDIA_UNAVAILABLE);
    CHECK(event_count == 0u);

    CASE("placeholder serial permits only ordinary admission with a proven clean key");
    setup();
    install_v2();
    media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
    memset(media.serial, 0xff, sizeof media.serial);
    const od_raw_recovery_result_t result = od_raw_recovery_mount();
    CHECK(result.status == OD_RAW_MOUNT_WRITABLE && result.ordinary_only);
    key_wrong_size = true;
    check_mount(OD_RAW_CORRUPT_KEY);
    key_error_at = key_reads + 1u;
    check_mount(OD_RAW_RETRY);
    CHECK(event_count == 0u);

    CASE("recordless format requires fixed media with live continuity");
    setup();
    media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
    CHECK(od_raw_recovery_format().status == OD_RAW_MEDIA_UNAVAILABLE);
    media.fixed = true;
    media.continuity = 0u;
    CHECK(od_raw_recovery_format().status == OD_RAW_MEDIA_UNAVAILABLE);
    CHECK(event_count == 0u);
}

static void test_pending_admission(void)
{
    create_records();
    for (unsigned phase = 0u; phase < 2u; ++phase) {
        const uint8_t *record = phase == 0u ? clearing : publishing;

        CASE("foreign, uncertain, relocated and corrupt pending records block the selected part");
        setup();
        set_key(record);
        install_v2();
        media.serial[0] ^= 1u;
        check_mount(OD_RAW_MEDIA_MISMATCH);
        CHECK(key_present && event_count == 0u && memcmp(key, record, sizeof key) == 0);
        media = media_a;
        media.board[0] ^= 1u;
        check_mount(OD_RAW_MEDIA_MISMATCH);
        media = media_a;
        ++media.medium;
        check_mount(OD_RAW_MEDIA_MISMATCH);
        media = media_a;
        media.start += SECTOR;
        media.length -= SECTOR;
        check_mount(OD_RAW_MEDIA_MISMATCH);
        media = media_a;
        media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
        check_mount(OD_RAW_MEDIA_MISMATCH);
        media.proof = OD_RAW_MEDIA_UNPROVEN;
        check_mount(OD_RAW_MEDIA_MISMATCH);
        key[sizeof key - 1u] ^= 1u;
        check_mount(OD_RAW_CORRUPT_KEY);
        CHECK(event_count == 0u);
        key_error_at = key_reads + 1u;
        check_mount(OD_RAW_RETRY);
        CHECK(key_present);

        CASE("an older writer can republish a currently mountable ordinary layout");
        setup();
        set_key(record);
        ++media.continuity;
        cfg.count = 2u;
        cfg.stride = 3u * SECTOR;
        install_v2();
        check_mount(OD_RAW_MOUNT_WRITABLE);
        CHECK(event_count == 1u && events[0].op == CLEAR && !key_present);
        CHECK(memcmp(flash + START + SECTOR, "ODSL", 4u) == 0);

        CASE("pending read-only mount retires the record with no NOR changes");
        setup();
        set_key(record);
        install_v2();
        cfg.checked_crc ^= 1u;
        check_mount(OD_RAW_MOUNT_READ_ONLY);
        CHECK(!key_present && event_count == 1u);

        CASE("format retirement requires a clean key readback");
        setup();
        set_key(record);
        install_v2();
        sticky_clear = true;
        check_mount(OD_RAW_RETRY);
        CHECK(key_present);

        CASE("isolated erased bits can leave recognizable but unresolved layouts");
        const struct {
            unsigned offset;
            uint8_t bits;
        } partial_erase[] = {{5u, 0x01u}, {9u, 0x10u}, {12u, 0x01u}};
        for (uint8_t version = 1u; version <= 2u; ++version) {
            for (size_t i = 0; i < sizeof partial_erase / sizeof partial_erase[0]; ++i) {
                setup();
                set_key(record);
                install_v2();
                superblock(flash + START, version, 2u, 2u * SECTOR, 0x44332210u);
                flash[START + partial_erase[i].offset] |= partial_erase[i].bits;
                check_mount(OD_RAW_DAMAGED);
                CHECK(key_present && event_count == 0u);
            }
        }
        flash[START + 4u] = 0x7eu;
        check_mount(OD_RAW_UNSUPPORTED_VERSION);
        CHECK(key_present && event_count == 0u);

        CASE("an erased sector retires the key only with consistent config evidence");
        setup();
        set_key(record);
        cfg.checked_crc ^= 1u;
        check_mount(OD_RAW_PENDING_CONFIG_REPAIR);
        CHECK(key_present && event_count == 0u);
        change_identity(cfg.legacy_crc);
        check_mount(OD_RAW_FORMAT_REQUIRED);
        CHECK(!key_present && event_count == 1u);
    }

    CASE("CLEARING over its exact original permits a fresh geometry decision");
    setup();
    set_key(clearing);
    install_v2();
    change_identity(0x87654321u);
    check_mount(OD_RAW_FORMAT_REQUIRED);
    CHECK(!key_present && event_count == 1u);

    CASE("an exact intended publication is isolated after a later geometry change");
    setup();
    set_key(publishing);
    change_identity(0x87654321u);
    install_v2();
    cfg.count = 2u;
    check_mount(OD_RAW_DAMAGED);
    CHECK(key_present && event_count == 0u);
}

static void test_map_restore(uint8_t scheme, uint16_t panel, uint8_t old_map)
{
    const struct DisplayConfig display = {
        .pixel_width = 400u, .pixel_height = 300u, .color_scheme = scheme, .panel_ic_type = panel,
    };
    uint8_t header[OD_ODF_HEADER_SIZE] = {0};
    CHECK(od_odf_build(&display, 0u, od_mut_span_make(header, sizeof header)));
    CHECK(header[18] == old_map);
    const uint32_t prefix_crc = od_config_store_crc32(header + 4u, 14u);
    const uint32_t old_crc = od_cfg_frame_identity(&display);
    CHECK(old_crc == od_odf_identity_crc(od_span_make(header, sizeof header)));
    CHECK(old_crc == od_config_store_crc32_update(prefix_crc, &old_map, 1u));
    header[18] = 0x39u;
    const uint32_t installed_crc = od_odf_identity_crc(od_span_make(header, sizeof header));

    CASE("create a record with an old map, then change only the map while CLEARING");
    setup();
    change_identity(old_crc);
    install_v2();
    change_identity(0x12345678u);
    cut_at = 1u;
    cut_bytes = 1u;
    CHECK(od_raw_recovery_format().status != OD_RAW_FORMAT_DONE && key_present);
    reboot();
    cfg.map_variable = true;
    cfg.map_prefix_crc = prefix_crc;
    change_identity(installed_crc);
    od_raw_recovery_result_t result = od_raw_recovery_mount();
    CHECK(result.status == OD_RAW_MAP_RESTORE && result.arg == old_map);
    CHECK(!key_present && event_count == 1u && events[0].op == CLEAR);

    CASE("a map-only mismatch during PUBLISHING keeps the key until config restoration");
    setup();
    install_v2();
    change_identity(old_crc);
    cut_at = 8u;
    cut_bytes = 0u;
    CHECK(od_raw_recovery_format().status != OD_RAW_FORMAT_DONE && key_present);
    reboot();
    cfg.map_variable = true;
    cfg.map_prefix_crc = prefix_crc;
    change_identity(installed_crc);
    result = od_raw_recovery_mount();
    CHECK(result.status == OD_RAW_MAP_RESTORE && result.arg == old_map);
    CHECK(key_present && event_count == 0u);
    change_identity(old_crc);
    check_mount(OD_RAW_MOUNT_WRITABLE);
    CHECK(!key_present && event_count == 1u);
}

static uint32_t mapped_panel_offset;
static uint32_t mapped_candidate_offset;

static void store_mapped_display(const struct DisplayConfig *display, unsigned preceding)
{
    const struct DisplayPanelHead panel = {
        .panel_flags = OD_PANEL_FLAG_GRAY4_MAP,
        .code_map = {1u, 2u, 3u, 0u},
    };
    const struct DisplayCandidateHead candidate = {0};
    fx_cfg_t config;
    uint8_t workspace[OD_CONFIG_STORE_MAX_RECORD];

    fx_cfg_begin(&config, 1u);
    fx_cfg_legacy(&config, OD_PKT_DISPLAY, display, sizeof *display);
    for (unsigned i = 0u; i < preceding; ++i) {
        fx_cfg_ext(&config, OD_PKT_ACTION_TABLE, "\x00\x00", 2u);
    }
    mapped_panel_offset = OD_CONFIG_STORE_HEADER_SIZE + config.n + 4u;
    fx_cfg_ext(&config, OD_PKT_DISPLAY_PANEL, &panel, sizeof panel);
    mapped_candidate_offset = OD_CONFIG_STORE_HEADER_SIZE + config.n + 4u;
    fx_cfg_ext(&config, OD_PKT_DISPLAY_CANDIDATE, &candidate, sizeof candidate);
    fx_cfg_finish(&config);
    CHECK(od_config_store_save(workspace, sizeof workspace, config.b, config.n) == OD_CONFIG_STORE_OK);
}

static void test_config_identity_recovery(uint8_t scheme, uint16_t panel_ic, uint8_t fallback_map)
{
    const struct DisplayConfig display = {
        .pixel_width = 400u, .pixel_height = 300u, .color_scheme = scheme, .panel_ic_type = panel_ic,
    };

    setup();
    checked_display = &display;
    executor_map = OD_CFG_EXECUTOR_INDEXED;
    store_mapped_display(&display, OD_CFG_INDEX_MAX - 1u);
    const uint32_t indexed_generation = od_config_store_generation();
    const uint32_t custom_crc = od_cfg_frame_identity(&display);
    change_identity(custom_crc);
    install_v2();

    CASE("matching complete evidence mounts a custom map at index 32 without erase");
    check_mount(OD_RAW_MOUNT_WRITABLE);

    CASE("a failed B1 head read cannot authorize format with the fallback");
    fx_nvs_fail_offset = mapped_panel_offset;
    fx_nvs_fail_length = sizeof(struct DisplayPanelHead);
    check_mount(OD_RAW_CONFIG_REPAIR);
    CHECK(od_raw_recovery_format().status == OD_RAW_CONFIG_REPAIR);

    CASE("an unreadable B4 body cannot establish the executor identity");
    fx_nvs_fail_offset = mapped_candidate_offset;
    fx_nvs_fail_length = sizeof(struct DisplayCandidateHead);
    check_mount(OD_RAW_CONFIG_REPAIR);
    fx_nvs_fail_offset = UINT32_MAX;

    CASE("a B1 at index 33 cannot replace a stored custom map with the legacy fallback");
    store_mapped_display(&display, OD_CFG_INDEX_MAX);
    check_mount(OD_RAW_CONFIG_REPAIR);
    CHECK(od_raw_recovery_format().status == OD_RAW_CONFIG_REPAIR);
    od_cfg_frame_evidence_t evidence;
    CHECK(!od_cfg_frame_evidence(&display, OD_CFG_LUT_MATCH_SLOT_ID, indexed_generation,
                                executor_map, &evidence));

    CASE("overflow can mount read-only only when the proven executor agrees");
    executor_map = OD_CFG_EXECUTOR_FULL;
    check_mount(OD_RAW_MOUNT_READ_ONLY);
    executor_map = OD_CFG_EXECUTOR_UNKNOWN;
    check_mount(OD_RAW_CONFIG_REPAIR);
    executor_map = OD_CFG_EXECUTOR_INDEXED;
    const uint32_t fallback_crc = od_cfg_frame_identity(&display);
    CHECK(fallback_crc != custom_crc);
    change_identity(fallback_crc);
    install_v2();
    check_mount(OD_RAW_MOUNT_READ_ONLY);

    CASE("moving B1 into the index preserves a store written with the fallback");
    store_mapped_display(&display, OD_CFG_INDEX_MAX - 1u);
    const od_raw_recovery_result_t restored = od_raw_recovery_mount();
    CHECK(restored.status == OD_RAW_MAP_RESTORE && restored.arg == fallback_map);
    CHECK(event_count == 0u && memcmp(flash + START + cfg.stride, "ODSL", 4u) == 0);
    checked_display = NULL;
    CHECK(od_hal_nvs_erase() == OD_HAL_NVS_OK);
}

static void test_format_sequence(void)
{
    CASE("both phases enclose verified erases and the prefix is programmed once");
    create_records();
    CHECK(event_count == 8u && read_bytes[0] >= 5u * SECTOR);
    CHECK(events[0].op == REPLACE && events[5].op == REPLACE);
    CHECK(events[6].op == PROGRAM && events[6].address == START);
    CHECK(events[7].op == CLEAR && !key_present);
    for (unsigned i = 0u; i < 4u; ++i) {
        const uint32_t sector = i == 0u ? 0u : 2u * i - 1u;
        CHECK(events[i + 1u].op == ERASE && events[i + 1u].address == START + sector * SECTOR);
        CHECK(read_bytes[sector] >= SECTOR);
        if (sector != 0u) CHECK(erased(START + sector * SECTOR, SECTOR));
    }
    CHECK(memcmp(flash + START + 2u * SECTOR, "ODSL", 4u) == 0);
    CHECK(flash[START - 1u] == 0x5au && flash[START + LENGTH] == 0xa5u);
    check_mount(OD_RAW_MOUNT_WRITABLE);
    CHECK(event_count == 8u);

    CASE("ownership, config generation and media are checked before mutation");
    setup();
    install_v2();
    change_identity(0x87654321u);
    busy = true;
    CHECK(od_raw_recovery_format().status == OD_RAW_RETRY && event_count == 0u);
    busy = false;
    config_change_at = 2u;
    CHECK(od_raw_recovery_format().status != OD_RAW_FORMAT_DONE && event_count == 0u);
    change_probe_at = probe_count + 2u;
    CHECK(od_raw_recovery_format().status != OD_RAW_FORMAT_DONE && event_count == 0u);
}

static void test_format_cuts(void)
{
    for (unsigned recorded = 0u; recorded <= 1u; ++recorded) {
        const unsigned operations = recorded ? 8u : 5u;
        const unsigned first_erase = recorded ? 2u : 1u;
        const unsigned program = operations - recorded;
        for (unsigned op = 1u; op <= operations; ++op) {
            unsigned length = 1u;
            if (op >= first_erase && op < first_erase + 4u) length = SECTOR;
            if (op == program) length = PREFIX;
            CASE("cut around key operations and erases and at each byte of the superblock prefix");
            for (unsigned bytes = 0u;; bytes += bytes == PREFIX ? length - PREFIX : 1u) {
                setup();
                install_v2();
                change_identity(0x87654321u);
                if (!recorded) {
                    media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
                    media.fixed = true;
                }
                cut_at = op;
                cut_bytes = bytes;
                CHECK(od_raw_recovery_format().status != OD_RAW_FORMAT_DONE && dead);
                reboot();

                od_raw_recovery_status_t expected = OD_RAW_FORMAT_REQUIRED;
                if ((op == first_erase && bytes > 0u && bytes < PREFIX) ||
                    (op == program && bytes > 0u && bytes < PREFIX)) expected = OD_RAW_DAMAGED;
                if ((op == program && bytes == PREFIX) || op > program) expected = OD_RAW_MOUNT_WRITABLE;
                check_mount(expected);
                if (!recorded) CHECK(!key_present && key_reads > 0u && event_count == 0u);
                if (bytes == length) break;
            }
        }
    }
}

static void test_format_faults(void)
{
    CASE("unverified marker replacement, erase, program and clear keep the store offline");
    for (unsigned fault = 0u; fault < 4u; ++fault) {
        const unsigned mutations[] = {1u, 3u, 7u, 8u};
        setup();
        install_v2();
        change_identity(0x87654321u);
        key_error_at = fault == 0u ? 2u : 0u;
        silent_erase = fault == 1u;
        silent_program = fault == 2u;
        clear_error = fault == 3u;
        CHECK(od_raw_recovery_format().status == OD_RAW_RETRY);
        CHECK(event_count == mutations[fault] && key_present);
    }
    check_mount(OD_RAW_RETRY);
    CHECK(key_present);
}

static void check_full_scrub(void)
{
    CHECK(erased(START, LENGTH));
    CHECK(flash[START - 1u] == 0x5au && flash[START + LENGTH] == 0xa5u);
    CHECK(service_count >= SECTORS);
    CHECK(!locked);
    for (unsigned i = 0u; i < SECTORS; ++i) CHECK(read_bytes[i] >= SECTOR);
}

static void test_scrub_keys(void)
{
    create_records();
    setup();
    install_v2();
    set_key(clearing);
    media.serial[0] ^= 1u;
    od_raw_media_t bound = media;

    CASE("retry cannot overwrite a foreign key even if selection still matches its binding");
    CHECK(od_raw_recovery_scrub(false, &bound) == OD_RAW_SCRUB_INCOMPLETE);
    CHECK(event_count == 0u && key_present && memcmp(key, clearing, sizeof key) == 0);

    CASE("fresh reset cannot select an ambiguous part, range or owner");
    media.proof = OD_RAW_MEDIA_UNPROVEN;
    CHECK(od_raw_recovery_scrub(true, &bound) == OD_RAW_SCRUB_INCOMPLETE);
    media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
    CHECK(od_raw_recovery_scrub(true, &bound) == OD_RAW_SCRUB_INCOMPLETE);
    media = media_a;
    media.serial[0] ^= 1u;
    ++media.length;
    CHECK(od_raw_recovery_scrub(true, &bound) == OD_RAW_SCRUB_INCOMPLETE);
    media = media_a;
    media.serial[0] ^= 1u;
    busy = true;
    CHECK(od_raw_recovery_scrub(true, &bound) == OD_RAW_SCRUB_INCOMPLETE);
    CHECK(event_count == 0u && key_present && memcmp(key, clearing, sizeof key) == 0);
    busy = false;

    CASE("fresh physical reset can replace the foreign record for the actual selection");
    CHECK(od_raw_recovery_scrub(true, &bound) == OD_RAW_SCRUB_DONE);
    CHECK(!key_present && event_count == SECTORS + 2u);
    CHECK(reset_key_warnings == 1u && foreign_warning);
    CHECK(events[0].op == REPLACE && events[SECTORS + 1u].op == CLEAR);
    for (unsigned i = 0u; i < SECTORS; ++i) {
        CHECK(events[i + 1u].op == ERASE && events[i + 1u].address == START + i * SECTOR);
    }
    check_full_scrub();

    CASE("scrub continues on each key fault and distinguishes verified blank");
    for (unsigned fault = 0u; fault < 7u; ++fault) {
        setup();
        install_v2();
        replace_error = fault == 0u;
        clear_error = fault == 1u;
        sticky_clear = fault == 2u;
        if (fault >= 3u) key_error_at = fault - 2u;
        CHECK(od_raw_recovery_scrub(true, &bound) == OD_RAW_SCRUB_KEY_FAILURE);
        check_full_scrub();
        CHECK(reset_key_warnings == (fault == 3u ? 1u : 0u) && !foreign_warning);
    }

    CASE("failed replacement never clears the foreign record even after verified scrub");
    create_records();
    setup();
    install_v2();
    set_key(clearing);
    media.serial[0] ^= 1u;
    replace_error = true;
    CHECK(od_raw_recovery_scrub(true, &bound) == OD_RAW_SCRUB_KEY_FAILURE);
    check_full_scrub();
    CHECK(key_present && memcmp(key, clearing, sizeof key) == 0);
    CHECK(event_count == SECTORS + 1u);
}

static void test_fixed_scrub(void)
{
    create_records();
    setup();
    install_v2();
    set_key(clearing);
    media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
    media.fixed = true;
    memset(media.serial, 0xff, sizeof media.serial);
    od_raw_media_t bound = {0};

    CASE("fixed ordinary NOR can scrub in the live reset without modifying a pending key");
    CHECK(od_raw_recovery_scrub(true, &bound) == OD_RAW_SCRUB_KEY_FAILURE);
    check_full_scrub();
    CHECK(key_present && memcmp(key, clearing, sizeof key) == 0);
    CHECK(event_count == SECTORS && reset_key_warnings == 0u);
    for (unsigned i = 0u; i < SECTORS; ++i) CHECK(events[i].op == ERASE);

    CASE("a recordless reset cannot continue after interruption without live binding");
    reboot();
    od_raw_media_t boot_bound = {0};
    CHECK(od_raw_recovery_scrub(false, &boot_bound) == OD_RAW_SCRUB_INCOMPLETE);
    ++media.continuity;
    CHECK(od_raw_recovery_scrub(false, &bound) == OD_RAW_SCRUB_INCOMPLETE);
    CHECK(event_count == 0u && key_present);
}

static void test_scrub_reopen(void)
{
    CASE("a local erase fault leaves RESET and the scrub continues to later sectors");
    setup();
    install_v2();
    erase_error_address = START + SECTOR;
    od_raw_media_t bound = {0};
    CHECK(od_raw_recovery_scrub(true, &bound) == OD_RAW_SCRUB_INCOMPLETE);
    CHECK(key_present && event_count == SECTORS + 1u);
    CHECK(!erased(START + SECTOR, SECTOR) && erased(START + 2u * SECTOR, LENGTH - 2u * SECTOR));
    reboot();
    check_inspection(OD_RAW_RESET_PENDING);
    check_mount(OD_RAW_RESET_PENDING);
    CHECK(event_count == 0u);
    erase_error_address = 0u;
    od_raw_media_t boot_bound = {0};
    media.serial[0] ^= 1u;
    CHECK(od_raw_recovery_scrub(false, &boot_bound) == OD_RAW_SCRUB_INCOMPLETE);
    CHECK(od_raw_recovery_scrub(false, &bound) == OD_RAW_SCRUB_INCOMPLETE);
    CHECK(event_count == 0u && key_present);
    media = media_a;
    CHECK(od_raw_recovery_scrub(false, &boot_bound) == OD_RAW_SCRUB_DONE);
    CHECK(!key_present);
    check_full_scrub();

    CASE("lost continuity stops the scrub while more sectors still contain data");
    setup();
    install_v2();
    disconnect_at = 2u;
    CHECK(od_raw_recovery_scrub(true, &bound) == OD_RAW_SCRUB_INCOMPLETE);
    CHECK(key_present && event_count == 2u);
    CHECK(!erased(START + SECTOR, SECTOR));
}

static void test_scrub_cuts(void)
{
    for (unsigned op = 1u; op <= SECTORS + 2u; ++op) {
        CASE("after a power cut mounting never restarts the reset");
        setup();
        install_v2();
        cut_at = op;
        cut_bytes = 1u;
        od_raw_media_t bound = {0};
        CHECK(od_raw_recovery_scrub(true, &bound) != OD_RAW_SCRUB_DONE && dead);
        reboot();
        if (op == SECTORS + 2u) {
            check_mount(OD_RAW_FORMAT_REQUIRED);
            CHECK(!key_present && erased(START, LENGTH));
        } else {
            check_mount(OD_RAW_RESET_PENDING);
            CHECK(key_present && event_count == 0u);
            CHECK(od_raw_recovery_scrub(false, &bound) == OD_RAW_SCRUB_DONE);
            CHECK(!key_present);
            check_full_scrub();
        }
    }
}

#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
static const od_reply_t BLE = { OD_ORIGIN_BLE, 17u };
static const od_reply_t OTHER = { OD_ORIGIN_BLE, 18u };
static const od_reply_t LAN = { OD_ORIGIN_LAN_TLS, 17u };
static struct sec2c client;
static struct od_sec2_claim_mode claim_mode;
static uint32_t now_ms, reserve_delay, gate_delay;
static uint16_t att_mtu;
static bool qualified, reserve_ok, mount_ok, radio_live, drop_send;
static unsigned reserves, invalidations, remounts;
static uint8_t sent[OD_TX_FRAME_MAX];
static uint16_t sent_size;

uint32_t od_sec2_app_now_ms(void) { return now_ms; }
void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, UID, 8u); }
uint8_t od_sec2_app_dflags(void) { return 0u; }
const struct SecurityConfig *od_sec2_app_security(void) { return &g_sec; }
void od_sec2_app_claim_mode(struct od_sec2_claim_mode *out) { *out = claim_mode; }
void od_sec2_app_claim_event(enum od_sec2_claim_event ev, uint32_t arg) { (void)ev; (void)arg; }
bool od_sec2_app_scrub(void) { return false; }
void od_sec2_app_rest_sync(void) { }

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
    (void)origin;
    (void)tag;
    return radio_live;
}

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag,
                                    const uint8_t *frame, uint16_t len)
{
    (void)origin;
    (void)tag;
    CHECK(sent_size == 0u && len <= sizeof sent);
    if (!drop_send) {
        memcpy(sent, frame, len);
        sent_size = len;
    }
    return OD_RADIO_SENT;
}

bool sec2c_radio_pop(uint8_t *buf, uint16_t *len)
{
    if (sent_size == 0u) return false;
    memcpy(buf, sent, sent_size);
    *len = sent_size;
    sent_size = 0u;
    return true;
}

void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{
    (void)rp;
    (void)len;
    (void)why;
}

bool od_raw_app_reinit_ready(const od_reply_t *owner, uint16_t *mtu)
{
    CHECK(locked && owner->origin == OD_ORIGIN_BLE);
    *mtu = att_mtu;
    return qualified;
}

bool od_raw_app_reinit_reserve(const od_raw_media_t *bound, unsigned count, uint32_t budget_ms)
{
    CHECK(locked && bound->start == media.start && count == cfg.count + 1u && budget_ms == 130000u);
    ++reserves;
    now_ms += reserve_delay;
    return reserve_ok;
}

void od_raw_app_reinit_invalidate_store(void)
{
    CHECK(locked && reserves == 1u && event_count == 0u);
    ++invalidations;
}

bool od_raw_app_reinit_mount_empty(void)
{
    CHECK(locked && !key_present && invalidations == 1u);
    ++remounts;
    uint8_t expected[PREFIX];
    superblock(expected, 2u, cfg.count, cfg.stride, cfg.checked_crc);
    CHECK(memcmp(flash + START, expected, sizeof expected) == 0);
    for (unsigned slot = 0; slot < cfg.count; ++slot) {
        CHECK(erased(START + SECTOR + slot * cfg.stride, SECTOR));
    }
    return mount_ok;
}

static void reinit_setup(bool claimed, uint16_t timeout)
{
    setup();
    install_v2();
    flash[START + 4u] = 0x7eu;
    flash[START + SECTOR - 1u] = 0x5au;
    fake_reset();
    sec_init(timeout);
    od_txq_reset();
    od_raw_reinit_invalidate();
    now_ms = 1000u;
    att_mtu = 31u;
    qualified = reserve_ok = mount_ok = radio_live = true;
    drop_send = lose_session_on_service = false;
    reserves = invalidations = remounts = reserve_delay = gate_delay = 0u;
    sent_size = 0u;
    claim_mode = (struct od_sec2_claim_mode){0};
    CHECK(od_sec2_boot(claimed ? &g_sec : NULL) ==
          (claimed ? OD_SEC2_CLAIMED : OD_SEC2_UNCLAIMED));
    sec2c_init(&client, MASTER, UID);
    if (claimed) CHECK(sec2c_auth(&client, &BLE) == 0);
}

static uint16_t reinit_send(const od_reply_t *owner, bool sealed,
                            const uint8_t *body, uint16_t len, uint8_t *response)
{
    uint8_t wire[40], opened[16];
    od_span_t gated_body = od_span_make(body, len);
    uint16_t wire_len = (uint16_t)(len + 2u);
    if (sealed) {
        wire_len = sec2c_seal(&client, CMD_FLASH_REINITIALIZE, body, len, wire);
        gated_body = od_span_make(wire + 2u, wire_len - 2u);
    }
    od_tx_reservation_t reservation;
    CHECK(od_txq_reserve(1u, &reservation) == OD_TXQ_OK);
    const od_gate_result_t gate = od_gate_admit(&reservation, owner, CMD_FLASH_REINITIALIZE,
                                               gated_body, opened, sizeof opened);
    if (gate.outcome == OD_FRAME_ACCEPTED) {
        now_ms += gate_delay;
        const od_cmd_ctx_t ctx = od_test_cmd_ctx(*owner, &reservation, wire_len, gate.sealed);
        (void)od_raw_reinit_command(&ctx, gate.body);
    }
    od_txq_release(&reservation);
    (void)od_txq_process();
    CHECK(!locked);
    if (sent_size == 0u) return 0u;
    uint16_t response_size = 0u;
    if (sent[0] == OD_SEC2_SEALED_STATUS) {
        CHECK(sec2c_open(&client, sent, sent_size, response, &response_size));
    } else {
        response_size = sent_size;
        memcpy(response, sent, sent_size);
    }
    sent_size = 0u;
    return response_size;
}

static bool prepare(uint8_t reason, uint8_t arg, uint8_t confirm[9])
{
    const uint8_t request[] = { 0u, reason, arg };
    uint8_t response[32];
    const uint16_t n = reinit_send(&BLE, true, request, sizeof request, response);
    CHECK(event_count == 0u && reserves == 0u && invalidations == 0u);
    if (n == 11u && memcmp(response, "\x00\x4f\x00", 3u) == 0) {
        confirm[0] = 1u;
        memcpy(confirm + 1u, response + 3u, 8u);
        return true;
    }
    CHECK(n == 2u && memcmp(response, "\xff\x4f", 2u) == 0);
    return false;
}

static void confirm(const uint8_t *request, uint16_t length, bool expect_ack)
{
    uint8_t response[32];
    const uint16_t n = reinit_send(&BLE, true, request, length, response);
    if (expect_ack) {
        CHECK(n == 3u && memcmp(response, "\x00\x4f\x01", 3u) == 0);
    } else {
        CHECK(n == 2u && memcmp(response, "\xff\x4f", 2u) == 0);
    }
}

static void test_reinit_gates(void)
{
    uint8_t response[32], request[9] = { 0u, 8u, 0x7eu };

    CASE("existing gates and the guard refuse plaintext, unclaimed, LAN, claim mode and lock");
    reinit_setup(false, 0u);
    CHECK(reinit_send(&BLE, false, request, 3u, response) == 2u && response[0] == 0xffu);
    reinit_setup(true, 0u);
    CHECK(reinit_send(&BLE, false, request, 3u, response) == 3u);
    CHECK(reinit_send(&LAN, false, request, 3u, response) == 2u && response[0] == 0xffu);
    claim_mode.active = true;
    CHECK(reinit_send(&BLE, true, request, 3u, response) == 3u && response[0] == 0xffu);
    claim_mode.active = false;
    claim_mode.quarantined = true;
    CHECK(!prepare(8u, 0x7eu, request));
    od_sec2_force_locked();
    CHECK(reinit_send(&BLE, false, request, 3u, response) == 3u && response[2] == RESP_AUTH_REQUIRED);
    CHECK(event_count == 0u && reserves == 0u);

    CASE("SEC2 expiry between CCM open and the handler cannot emit plaintext");
    reinit_setup(true, 130u);
    gate_delay = 130000u;
    const uint8_t prepare_request[] = { 0u, 8u, 0x7eu };
    CHECK(reinit_send(&BLE, true, prepare_request, sizeof prepare_request, response) == 0u);
    CHECK(event_count == 0u);
}

static void test_reinit_prepare_failures(void)
{
    uint8_t request[9], response[32];
    for (unsigned fault = 0u; fault < 22u; ++fault) {
        CASE("preparation requires qualification, coherent diagnostic, valid key and stable reads");
        reinit_setup(true, 0u);
        uint8_t reason = 8u, arg = 0x7eu;
        switch (fault) {
        case 0: att_mtu = 30u; break;
        case 1: qualified = false; break;
        case 2: busy = true; break;
        case 3: key_error_at = 1u; break;
        case 4: key_wrong_size = true; break;
        case 5: media.proof = OD_RAW_MEDIA_UNPROVEN; break;
        case 6: media.length = UINT32_MAX; break;
        case 7: ++media.start; break;
        case 8: cfg.legacy_crc ^= 1u; break;
        case 9: cfg.executor_crc ^= 1u; break;
        case 10: config_incomplete = true; break;
        case 11: cfg.count = 0u; break;
        case 12: read_error_at = 98u; break;
        case 13: flip_read_at = 128u; break;
        case 14: arg = 0x7fu; break;
        case 15: reason = 0x04u; arg = 0x05u; break;
        case 16: reason = 0x03u; break;
        case 17: media.proof = OD_RAW_MEDIA_ORDINARY_ONLY; break;
        case 18: change_probe_at = 2u; break;
        case 19: install_v2(); flash[START + SECTOR - 1u] = 0xffu; break;
        case 20: cfg.stride = 7u * SECTOR; break;
        case 21: reason = 0x02u; arg = 0xe4u; break;
        }
        CHECK(!prepare(reason, arg, request));
        CHECK(event_count == 0u && reserves == 0u);
    }

    CASE("prepare request lengths and a failed queue commit");
    reinit_setup(true, 0u);
    const uint8_t malformed[4] = { 0u, 8u, 0x7eu, 0u };
    CHECK(reinit_send(&BLE, true, malformed, 0u, response) == 2u);
    CHECK(reinit_send(&BLE, true, malformed, 2u, response) == 2u);
    CHECK(reinit_send(&BLE, true, malformed, 4u, response) == 2u);
    CASE("a prepare ACK sealing error sends no plaintext and leaves no pending consent");
    CHECK(prepare(8u, 0x7eu, request));
    g_force_status = OD_HAL_CRYPTO_ERROR;
    /* One CCM open, 64 sector chunks and six token permutation rounds. */
    g_force_after = (int32_t)g_hal_calls + 71;
    g_force_once = true;
    CHECK(reinit_send(&BLE, true, malformed, 3u, response) == 0u);
    confirm(request, sizeof request, false);
    const uint8_t bad_op[3] = { 2u, 8u, 0x7eu };
    CHECK(reinit_send(&BLE, true, bad_op, sizeof bad_op, response) == 2u);
    g_force_status = OD_HAL_CRYPTO_ERROR;
    g_force_after = (int32_t)g_hal_calls + 1;
    g_force_once = true;
    CHECK(reinit_send(&BLE, true, malformed, 3u, response) == 2u);
    radio_live = false;
    CHECK(reinit_send(&BLE, true, malformed, 3u, response) == 0u);
    radio_live = true;
    memset(request, 0, sizeof request);
    request[0] = 1u;
    confirm(request, sizeof request, false);
    CHECK(event_count == 0u);
}

static void test_reinit_stale(void)
{
    uint8_t request[9], bad[sizeof request];
    for (unsigned fault = 0u; fault < 20u; ++fault) {
        CASE("changed evidence or failed first confirmation consumes consent without writes");
        reinit_setup(true, 0u);
        CHECK(prepare(8u, 0x7eu, request));
        memcpy(bad, request, sizeof bad);
        uint16_t len = sizeof bad;
        switch (fault) {
        case 0: bad[8] ^= 1u; break;
        case 1: --len; break;
        case 2: now_ms += 30000u; break;
        case 3: ++cfg.generation; break;
        case 4: ++media.continuity; break;
        case 5: media.serial[0] ^= 1u; break;
        case 6: flash[START + SECTOR - 1u] ^= 1u; break;
        case 7: flash[START + 4u] ^= 1u; break;
        case 8: media.proof = OD_RAW_MEDIA_ORDINARY_ONLY; media.fixed = true; break;
        case 9: key_error_at = key_reads + 1u; break;
        case 10: read_error_at = read_count + 128u; break;
        case 11: busy = true; break;
        case 12: att_mtu = 30u; break;
        case 13: reserve_ok = false; break;
        case 14: od_raw_reinit_invalidate(); break;
        case 15: cfg.executor_crc ^= 1u; break;
        case 16: key_wrong_size = true; break;
        case 17: reserve_delay = 30000u; break;
        case 18: --media.capacity; break;
        case 19: config_change_at = config_reads + 2u; break;
        }
        confirm(bad, len, false);
        busy = false;
        att_mtu = 31u;
        reserve_ok = true;
        confirm(request, sizeof request, false);
        CHECK(event_count == 0u && remounts == 0u);
    }

    CASE("replacement yields a distinct token and a non-owner request cannot consume it");
    reinit_setup(true, 0u);
    CHECK(prepare(8u, 0x7eu, request));
    CHECK(prepare(8u, 0x7eu, bad));
    CHECK(memcmp(request, bad, sizeof request) != 0);
    uint8_t response[32];
    CHECK(reinit_send(&OTHER, true, bad, sizeof bad, response) == 3u && response[2] == RESP_AUTH_REQUIRED);
    confirm(bad, sizeof bad, true);
    CHECK(event_count == 8u);

    CASE("even on the same link, a fresh SEC2 generation cannot confirm old consent");
    reinit_setup(true, 0u);
    CHECK(prepare(8u, 0x7eu, request));
    od_sec2_disconnect();
    CHECK(sec2c_auth(&client, &BLE) == 0);
    confirm(request, sizeof request, false);
    CHECK(event_count == 0u);

    CASE("reservation must leave the full confirm budget in the SEC2 lifetime");
    for (unsigned i = 0; i < 2u; ++i) {
        reinit_setup(true, i ? 130u : 129u);
        CHECK(prepare(8u, 0x7eu, request));
        reserve_delay = 1u;
        confirm(request, sizeof request, false);
        CHECK(event_count == 0u && reserves == i && invalidations == 0u);
    }
}

static void test_reinit_records(void)
{
    uint8_t request[9], record[sizeof key];
    create_records();
    memcpy(record, clearing, sizeof record);

    CASE("matching format record may be replaced, RESET and foreign or corrupt records are preserved");
    for (unsigned variant = 0u; variant < 8u; ++variant) {
        reinit_setup(true, 0u);
        set_key(record);
        if (variant == 1u) media.serial[0] ^= 1u;
        if (variant == 2u) key[0] ^= 1u;
        if (variant == 3u) {
            key[5] = 3u;
            memset(key + 48u, 0, 64u);
            put32(key + 112u, od_config_store_crc32(key, 112u));
        }
        if (variant == 4u) {
            media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
            media.fixed = true;
        }
        if (variant == 7u) {
            memcpy(flash + START, record + 48u, PREFIX);
            flash[START + SECTOR - 1u] = 0xffu;
        }
        if ((variant > 0u && variant < 5u) || variant == 7u) {
            CHECK(!prepare(8u, 0x7eu, request) && key_present);
        } else {
            CHECK(prepare(8u, 0x7eu, request));
            if (variant == 5u) set_key(publishing);
            if (variant == 6u) key_present = false;
            confirm(request, sizeof request, variant == 0u);
            CHECK(event_count == (variant == 0u ? 8u : 0u));
        }
    }
}

static void test_reinit_format(void)
{
    uint8_t request[9], response[32];

    for (unsigned mode = 0u; mode < 6u; ++mode) {
        CASE("authorized map mismatch, damage, or exact unknown version formats an empty store");
        reinit_setup(true, 0u);
        uint8_t reason = 8u, arg = 0x7eu;
        if (mode == 1u) {
            flash[START] = 'X';
            reason = 4u;
            arg = 5u;
            CHECK(!prepare(reason, 4u, request));
        }
        if (mode == 2u) {
            const uint8_t old_map = 0xe4u;
            cfg.map_variable = true;
            cfg.map_prefix_crc = 0x12c5d5bdu;
            const uint32_t old_crc = od_config_store_crc32_update(cfg.map_prefix_crc, &old_map, 1u);
            superblock(flash + START, 2u, cfg.count, cfg.stride, old_crc);
            flash[START + SECTOR - 1u] = 0xffu;
            reason = 2u;
            arg = old_map;
            CHECK(!prepare(reason, 0xe5u, request));
        }
        if (mode == 3u) {
            media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
            media.fixed = true;
        }
        if (mode >= 4u) {
            arg = mode == 4u ? 3u : 6u;
            superblock(flash + START, arg, cfg.count, cfg.stride, cfg.checked_crc);
        }
        CHECK(prepare(reason, arg, request));
        confirm(request, sizeof request, true);
        CHECK(reserves == 1u && invalidations == 1u && remounts == 1u);
        CHECK(event_count == (mode == 3u ? 5u : 8u) && !key_present);
        CHECK(flash[START + 2u * SECTOR] == 'O' && flash[START - 1u] == 0x5au &&
              flash[START + LENGTH] == 0xa5u);
        check_mount(OD_RAW_MOUNT_WRITABLE);
        confirm(request, sizeof request, false);
        CHECK(remounts == 1u);
    }

    CASE("disconnect after admission finishes locally with no ACK");
    reinit_setup(true, 0u);
    CHECK(prepare(8u, 0x7eu, request));
    lose_session_on_service = true;
    CHECK(reinit_send(&BLE, true, request, sizeof request, response) == 0u);
    CHECK(event_count == 8u && remounts == 1u);
    CHECK(sec2c_auth(&client, &BLE) == 0);
    confirm(request, sizeof request, false);

    CASE("lost confirmation reply cannot permit replay");
    reinit_setup(true, 0u);
    CHECK(prepare(8u, 0x7eu, request));
    drop_send = true;
    CHECK(reinit_send(&BLE, true, request, sizeof request, response) == 0u);
    drop_send = false;
    confirm(request, sizeof request, false);
    CHECK(event_count == 8u && remounts == 1u);

    CASE("failed empty remount refuses ACK even after publication");
    reinit_setup(true, 0u);
    CHECK(prepare(8u, 0x7eu, request));
    mount_ok = false;
    confirm(request, sizeof request, false);
    confirm(request, sizeof request, false);
    CHECK(event_count == 8u && remounts == 1u);
}

static void test_reinit_format_failures(void)
{
    uint8_t request[9];
    const unsigned writes[] = {1u, 1u, 2u, 3u, 6u, 7u, 7u, 8u, 8u};
    for (unsigned fault = 0u; fault < sizeof writes / sizeof writes[0]; ++fault) {
        CASE("verification failures refuse ACK and do not permit a second confirmation");
        reinit_setup(true, 0u);
        CHECK(prepare(8u, 0x7eu, request));
        switch (fault) {
        case 0: replace_error = true; break;
        case 1: key_error_at = key_reads + 2u; break;
        case 2: erase_error_address = START; break;
        case 3: erase_error_address = START + SECTOR; break;
        case 4: key_error_at = key_reads + 3u; break;
        case 5: silent_program = true; break;
        case 6: read_error_at = read_count + 128u + 4u * 64u + 1u; break;
        case 7: clear_error = true; break;
        case 8: sticky_clear = true; break;
        }
        confirm(request, sizeof request, false);
        CHECK(remounts == 0u && event_count == writes[fault]);
        confirm(request, sizeof request, false);
        CHECK(event_count == writes[fault]);
    }
}

static void reinit_cut(bool recorded, unsigned op, unsigned bits)
{
    uint8_t request[9];
    reinit_setup(true, 0u);
    if (!recorded) {
        media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
        media.fixed = true;
    }
    CHECK(prepare(8u, 0x7eu, request));
    cut_at = op;
    cut_bytes = bits / 8u;
    cut_bits = (uint8_t)(bits % 8u);
    confirm(request, sizeof request, false);
    CHECK(dead && remounts == 0u);
    reboot();
    od_sec2_disconnect();
    od_raw_reinit_invalidate();
    CHECK(sec2c_auth(&client, &BLE) == 0);
    confirm(request, sizeof request, false);
    CHECK(event_count == 0u);
    const unsigned first_erase = recorded ? 2u : 1u;
    const unsigned program = recorded ? 7u : 5u;
    od_raw_recovery_status_t expected = OD_RAW_FORMAT_REQUIRED;
    uint8_t version = 0u;
    if (op < first_erase || (op == first_erase && bits <= 1u)) {
        expected = OD_RAW_UNSUPPORTED_VERSION;
        version = 0x7eu;
    } else if (op == first_erase && bits < SECTOR * 8u) {
        expected = OD_RAW_DAMAGED;
    } else if (op == program && bits > 1u && bits < PREFIX * 8u) {
        expected = OD_RAW_DAMAGED;
        if (bits > 32u && bits < 40u) {
            expected = OD_RAW_UNSUPPORTED_VERSION;
            version = (uint8_t)((0xffu << (bits - 32u)) | 2u);
        }
    } else if (op > program || (op == program && bits == PREFIX * 8u)) {
        expected = OD_RAW_MOUNT_WRITABLE;
    }
    const bool retire = key_present &&
                        (expected == OD_RAW_FORMAT_REQUIRED || expected == OD_RAW_MOUNT_WRITABLE);
    const bool retained = key_present && !retire;
    const od_raw_recovery_result_t mounted = od_raw_recovery_mount();
    CHECK(mounted.status == expected && mounted.arg == version && key_present == retained);
    CHECK(event_count == (retire ? 1u : 0u));
    if (retire) CHECK(events[0].op == CLEAR);
}

static void test_reinit_cuts(void)
{
    for (unsigned recorded = 0u; recorded < 2u; ++recorded) {
        const unsigned first_erase = recorded ? 2u : 1u;
        const unsigned program = recorded ? 7u : 5u;
        CASE("each bit in IDIS and each mutation boundary preserve the crash rules");
        for (unsigned bit = 0u; bit <= PREFIX * 8u; ++bit) {
            reinit_cut(recorded != 0u, first_erase, bit);
            reinit_cut(recorded != 0u, program, bit);
        }
        for (unsigned bit = (SECTOR - 1u) * 8u; bit <= SECTOR * 8u; ++bit) {
            reinit_cut(recorded != 0u, first_erase, bit);
        }
        for (unsigned op = 1u; op <= (recorded ? 8u : 5u); ++op) {
            if (op == first_erase || op == program) continue;
            reinit_cut(recorded != 0u, op, 0u);
            reinit_cut(recorded != 0u, op, 1u << 3u);
        }
    }
}
#endif

int main(void)
{
    test_inspection();
    test_clean_mount();
    test_pending_admission();
    test_map_restore(OD_COLOR_SCHEME_BWRY, 0u, 0xe4u);
    test_map_restore(OD_COLOR_SCHEME_GRAY4, 0u, 0x27u);
    test_map_restore(OD_COLOR_SCHEME_GRAY4, 0x0028u, 0x1bu);
    test_config_identity_recovery(OD_COLOR_SCHEME_BWRY, 0u, 0xe4u);
    test_config_identity_recovery(OD_COLOR_SCHEME_GRAY4, 0u, 0x27u);
    test_config_identity_recovery(OD_COLOR_SCHEME_GRAY4, 0x0028u, 0x1bu);
    test_format_sequence();
    test_format_cuts();
    test_format_faults();
    test_scrub_keys();
    test_scrub_reopen();
    test_fixed_scrub();
    test_scrub_cuts();
#if defined(OD_RAW_REINIT) && OD_RAW_REINIT
    test_reinit_gates();
    test_reinit_prepare_failures();
    test_reinit_stale();
    test_reinit_records();
    test_reinit_format();
    test_reinit_format_failures();
    test_reinit_cuts();
#endif
    return OD_CHECK_REPORT_NONEMPTY("raw image-store recovery", 250u);
}
