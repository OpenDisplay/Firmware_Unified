#include "ble_transport.h"
#include "communication.h"
#include "config_parser.h"
#include "boot_screen.h"
#include "display_native.h"
#include "display_service.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "fake_fatfs.h"
#include "link_owner.h"
#include "od_action.h"
#include "od_action_app.h"
#include "od_claim_mode.h"
#include "od_dispatch.h"
#include "od_log.h"
#include "od_sec2.h"
#include "od_sensor_bq27220.h"
#include "od_sensor_sht40.h"
#include "od_cmd_app.h"
#include "od_cmd_test_ctx.h"
#include "od_config.h"
#include "od_config_store.h"
#include "od_config_read.h"
#include "od_controller_esp.h"
#include "od_core.h"
#include "od_display.h"
#include "od_display_esp.h"
#include "od_drive_app.h"
#include "od_epd.h"
#include "od_epd_cfg.h"
#include "od_epd_esp.h"
#include "od_flash_app.h"
#include "od_hal_crypto.h"
#include "od_hal_secret.h"
#include "od_hal_time.h"
#include "od_hal_sleep.h"
#include "od_odf.h"
#if OD_ESP32_STORE_COEXISTENCE
#include "od_imgstore.h"
#endif
#if OD_STORE_LEGACY_OWNER
#include "od_cardstore.h"
#include "od_flash_nor_esp.h"
#include "od_hal_nvs.h"
#include "od_sec2_app.h"
#include "od_store_adopt.h"
#include "od_store_display.h"
#include "od_store_inventory_app.h"
#include "od_store_write.h"
#endif
#if OD_STORE_ORDERED_NAV
#include "od_sec2_app.h"
#include "od_store_qualified_esp.h"
#endif
#include "od_pipe.h"
#include "od_reply.h"
#include "od_slideshow.h"
#include "od_sd_esp.h"
#include "od_spi_raw_app.h"
#include "od_store_esp.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"
#include "od_zlib_pump.h"
#include "session_guard.h"
#include "od_claim_app.h"
#include "od_rxq.h"
#include "touch_input.h"
#include "wake_action.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <set>
#include <cstdio>
#include <cstring>
#include <new>
#include <utility>

using namespace fake_fatfs;
using Bytes = std::vector<uint8_t>;

struct od_config globalConfig;
uint32_t displayed_etag;
volatile uint8_t pwrmgmState;
uint32_t pwrmgmOffDeadlineMs;
uint8_t decompressionChunk[OPENDISPLAY_DECOMPRESSION_CHUNK_SIZE];

namespace {
constexpr uint8_t frame[] = {0x81, 0x42};
constexpr char slot3[] = "/OD/003.ODF";
constexpr size_t partition_size = 0x1e000;

Volume card;
std::vector<Bytes> replies;
const od_reply_t owner = {OD_ORIGIN_BLE, linkIdWord({OWNER_BLE, 1, 1})};
uint32_t now_ms;
bool display_active, reject_reply, no_memory, no_file_memory;
size_t internal_available, psram_available;
unsigned frame_allocations, slot_completions;
bool fault_after_panel_draw;
bool radio_retry;
// Commands arrive in a protected session: an adopted legacy store refuses PRELOAD otherwise.
bool session_protected;
bool no_partition, fail_partition_erase;
bool fail_partition_payload_read, fail_partition_header_read;
bool raw_spi_open, upload_touch_suspended;
unsigned panel_aborts, refresh_attempts;
enum class SlotPanelFault { None, Stage, Refresh };
SlotPanelFault slot_panel_fault;
unsigned boot_draws;
unsigned draws, cfg_saves;
unsigned draw_starts;
bool wake_request, wake_slot;
od_action_stats_t action_stats;
void (*on_panel_write)();
struct od_controller_desc controller;
Bytes panel_frame;  // what the panel is to receive
std::array<uint8_t, sizeof frame> parallel_frame;
unsigned watchdog_feeds;
uint32_t random_seed;
enum class DriveResult { None, Success, Timeout, RestoreFault };
DriveResult drive_result;
esp_partition_t partition = {0, partition_size, false};
std::array<uint8_t, partition_size> flash;

using Handler = od_cmd_result_t (*)(const od_cmd_ctx_t *, od_span_t);

void idle()
{
    assert(!od_store_storing() && !owns_bus() && !transaction());
}

od_cmd_result_t command(Handler handler, std::initializer_list<uint8_t> body = {})
{
    replies.clear();
    od_tx_reservation_t reservation = {};
    assert(od_txq_reserve(3, &reservation) == OD_TXQ_OK);
    const auto ctx = od_test_cmd_ctx(owner, &reservation, body.size() + 2u, session_protected);
    const auto rc = handler(&ctx, od_span_make(body.begin(), body.size()));
    od_txq_release(&reservation);
    (void)od_txq_process();
    return rc;
}

void expect(Handler handler, std::initializer_list<uint8_t> body, const Bytes &reply)
{
    command(handler, body);
    assert(!replies.empty() && replies.back() == reply);
}

Bytes image(const uint8_t (&pixels)[sizeof frame] = frame)
{
    Bytes file(OD_ODF_HEADER_SIZE);
    assert(od_odf_build(&globalConfig.displays[0], od_config_store_crc32(pixels, sizeof pixels),
                        od_mut_span_make(file.data(), file.size())));
    file.insert(file.end(), std::begin(pixels), std::end(pixels));
    return file;
}

void put(const char *name, Bytes file)
{
    card.files["/OD"] = {{}, true};
    card.files[name] = {std::move(file), false};
}

void setup()
{
    idle();
    session_protected = false;
    od_xfer_reset();
    od_cmd_flash_clear_arm(&owner);
    od_slideshow_reset();
    displayDropPendingSlot();
    reset();
#if OD_STORE_LEGACY_OWNER
    guard_enabled = true;
#endif
    no_partition = fail_partition_erase = false;
    fail_partition_header_read = false;
    raw_spi_open = upload_touch_suspended = false;
    panel_aborts = refresh_attempts = 0u;
    slot_panel_fault = SlotPanelFault::None;
    card = {};
    inserted = &card;
    on_panel_write = nullptr;
    controller = {};
    panel_frame.assign(std::begin(frame), std::end(frame));
    parallel_frame.fill(0u);
    now_ms = 0;
    linkRelease(linkOwnerId());
    assert(linkClaim(linkUnpackWord(owner.tag)));
    wake_request = wake_slot = false;
    action_stats = {};
    action_stats.tables = 1u;
    draws = boot_draws = cfg_saves = watchdog_feeds = 0;
    draw_starts = frame_allocations = slot_completions = 0;
    internal_available = psram_available = 1024 * 1024;
    flash.fill(0xff);
    globalConfig = {};
    globalConfig.loaded = true;
    globalConfig.display_count = 1;
    auto &display = globalConfig.displays[0];
    display.pixel_width = 8u;
    display.pixel_height = 2u;
    display.color_scheme = OD_COLOR_SCHEME_MONO;
    display.transmission_modes = OD_TRANSMISSION_MODE_STREAMING_DECOMPRESSION;

    globalConfig.flash_config_count = 1;
    auto &sd = globalConfig.flash_configs[0];
    sd.flash_ic_type = OD_FLASH_IC_SD_CARD;
    sd.mosi_pin = 9;
    sd.sck_pin = 7;
    sd.cs_pin = 14;
    sd.miso_pin = 8;
    displayReloadStore();
}

void info_unmounted()
{
    expect(od_cmd_app_flash_info, {}, {0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});
    idle();
}

uint8_t state(uint8_t index)
{
    od_store_slot_t slot;
    assert(od_store_slot(index, &slot));
    idle();
    return slot.state;
}

void list()
{
    setup();
    assert(command(od_cmd_app_flash_info) == OD_CMD_OK);
    assert((replies.back() == Bytes{0, 0x47, 1, 240, 0, 16, 0, 0, 255, 255, 255, 255, 1}));
    assert(mounts == 1 && opens == 0);
    idle();

    auto valid = image();
    put("/OD/032.ODF", valid);
    put("/OD/239.ODF", valid);
    auto bad = valid;
    bad[18] ^= 1;
    put("/OD/033.ODF", bad);
    put("/OD/1.ODF", {1});
    put("/OD/100.TXT", {2});
    put("/OD/240.ODF", {3});
    card.files["/OD/034.ODF"] = {{}, true};
    card.files["/OD/034.ODF/KEEP.TXT"] = {{4}, false};

    unsigned before = mounts;
    assert(command(od_cmd_app_flash_list, {32, 7}) == OD_CMD_OK);
    const auto &page = replies.back();
    assert(page.size() == 195 && page[2] == 32 && page[3] == 32);
    assert(page[4] == OD_SLOT_VALID);
    assert(std::memcmp(page.data() + 5, valid.data() + 20, 4) == 0);
    assert(page[10] == OD_SLOT_BAD && page[16] == OD_SLOT_FREE && page[22] == OD_SLOT_FREE);
    assert(page[194] == 0 && mounts == before + 1u && opens <= 32u);
    idle();
    assert(command(od_cmd_app_flash_list) == OD_CMD_OK && replies.back()[3] == 0);
    assert(command(od_cmd_app_flash_list, {224}) == OD_CMD_OK && replies.back().size() == 99);
    expect(od_cmd_app_flash_list, {240}, {0, 0x48, 0});
    expect(od_cmd_app_flash_list, {255}, {0, 0x48, 0});
    assert(state(239) == OD_SLOT_VALID);
    od_store_slot_t out;
    assert(!od_store_slot(240, &out));
    idle();

    for (unsigned i = 0; i < 19u; ++i) {
        auto changed = valid;
        changed[i] ^= 1;
        put(slot3, changed);
        assert(state(3) == OD_SLOT_BAD);
    }
    for (size_t len : {size_t{23}, valid.size() - 1, valid.size() + 1}) {
        bad = valid;
        bad.resize(len);
        put(slot3, bad);
        const unsigned files_opened = opens;
        assert(state(3) == OD_SLOT_BAD && opens == files_opened);
    }
    auto reserved = valid;
    reserved[19] = 0xff;
    put(slot3, reserved);
    assert(state(3) == OD_SLOT_VALID);

    fail_call = call_count + 2;  // Slot 0 is absent, and the following stat fails.
    assert(command(od_cmd_app_flash_list) == OD_CMD_OK);
    assert(replies.back().size() == 9 && replies.back()[2] == 1);
    idle();

    card.capacity = 2 * 4096 + 512;
    assert(command(od_cmd_app_flash_info) == OD_CMD_OK);
    assert((replies.back() == Bytes{0, 0x47, 1, 2, 0, 16, 0, 0, 0, 34, 0, 0, 1}));
    expect(od_cmd_app_flash_preload, {2}, {255, 0x4a});
    expect(od_cmd_app_flash_erase, {2}, {255, 0x49});
    expect(od_cmd_app_flash_display, {2}, {255, 0x4b});
    expect(od_cmd_app_flash_erase, {255}, {0, 0x49, 255});
    assert(!card.files.count("/OD/239.ODF") && !card.files.count("/OD/032.ODF"));
    assert(card.files.count("/OD/1.ODF") && card.files.count("/OD/100.TXT") &&
           card.files.count("/OD/240.ODF") && card.files.count("/OD/034.ODF/KEEP.TXT"));

    card.capacity = 4095u;
    info_unmounted();
    card.capacity = UINT64_C(1) << 33;
    card.usable = false;
    info_unmounted();
    card.usable = true;
    inserted = nullptr;
    info_unmounted();
    expect(od_cmd_app_flash_list, {}, {255, 0x48});
    expect(od_cmd_app_flash_preload, {0}, {255, 0x4a});
    before = mounts;
    expect(od_cmd_app_flash_preload, {255}, {0, 0x4a});
    assert(mounts == before);
    idle();
}

void drive_end_runtime()
{
    for (auto result : {DriveResult::RestoreFault, DriveResult::Timeout, DriveResult::Success}) {
        setup();
        controller.cls = OD_CTRL_CLASS_PARALLEL;
        on_panel_write = [] {};
        drive_result = result;
        displayed_etag = 0u;
        const uint8_t waveform = result == DriveResult::RestoreFault ? OD_DRIVE_NATIVE_LOAD_STATE : 2u;
        od_color_geometry_t geom{};
        assert(od_color_display_geometry(&globalConfig.displays[0], OD_COLOR_SCHEME_MONO,
                                         &geom) == OD_COLOR_OK);
        assert(od_drive_app_native_adopt(&geom, OD_COLOR_SCHEME_MONO, OD_DRIVE_NATIVE_NONE,
                                         waveform, nullptr, nullptr));
        assert(od_xfer_adopt_full(&owner, &geom, geom.total_bytes, false, od_span_none(), nullptr));
        expect(od_xfer_data, {frame[0], frame[1]}, {0x00, 0x71});
        replies.clear();
        const auto rc = command(od_xfer_end, {0, 0x12, 0x34, 0x56, 0x78});
        const Bytes completion = result == DriveResult::RestoreFault ? Bytes{0xff, 0x72}
                               : result == DriveResult::Timeout ? Bytes{0x00, 0x74}
                                                               : Bytes{0x00, 0x73};
        assert((replies == std::vector<Bytes>{{0x00, 0x72}, completion}));
        assert(rc == (result == DriveResult::RestoreFault ? OD_CMD_NACK : OD_CMD_OK));
        assert(displayed_etag == (result == DriveResult::Success ? 0x12345678u : 0u));
        idle();
    }
    drive_result = DriveResult::None;

    setup();
    displayed_etag = 0u;
    od_color_geometry_t geom{};
    assert(od_color_display_geometry(&globalConfig.displays[0], OD_COLOR_SCHEME_MONO,
                                     &geom) == OD_COLOR_OK);
    assert(od_display_begin_full(&geom) == OD_DISPLAY_OK);
    assert(od_xfer_adopt_full(&owner, &geom, geom.total_bytes, false, od_span_none(), nullptr));
    expect(od_xfer_data, {frame[0], frame[1]}, {0x00, 0x71});
    replies.clear();
    fault_after_panel_draw = true;
    assert(command(od_xfer_end, {0, 0x12, 0x34, 0x56, 0x78}) == OD_CMD_NACK);
    assert((replies == std::vector<Bytes>{{0x00, 0x72}, {0xff, 0x72}}));
    assert(draws == 1u && displayed_etag == 0u);
    fault_after_panel_draw = false;
    idle();
}

struct Transfer {
    bool pipe;
    bool compressed = false;

    uint8_t start_op() const { return pipe ? 0x80 : 0x70; }
    od_cmd_result_t start() const
    {
        return pipe ? command(od_pipe_start, {PIPE_VERSION, static_cast<uint8_t>(compressed ? PIPE_FLAG_COMPRESSED : 0u),
                                               1, 1, 244, 0, 2, 0, 0, 0})
                    : command(od_xfer_direct_start);
    }
    od_cmd_result_t data(bool short_frame = false) const
    {
        if (short_frame) return pipe ? command(od_pipe_data, {0, 0x18})
                                     : command(od_xfer_data, {frame[0]});
        if (compressed) {
            return command(od_pipe_data, {0, 0x18, 0x95, 0x6b, 0x74, 0x02, 0, 1, 0x46, 0, 0xc4});
        }
        return pipe ? command(od_pipe_data, {0, frame[0], frame[1]})
                    : command(od_xfer_data, {frame[0], frame[1]});
    }
    void end(uint8_t completion) const
    {
        command(pipe ? od_pipe_end : od_xfer_end);
        assert(!replies.empty() && (replies.back() == Bytes{0, completion}));
        idle();
    }
};

void preload()
{
    expect(od_cmd_app_flash_preload, {3}, {0, 0x4a, 3});
    idle();
}

#if OD_STORE_LEGACY_OWNER && !OD_CAP_STORE_ADOPT
bool fail_mark_read;
bool fail_raw_probe;
uint64_t raw_uid;

void production_owner(bool sd)
{
    setup();
    od_store_mark_t mark = {};
    mark.nonce = 17u;
    od_store_mark_device(mark.device);
    if (sd) {
        put(slot3, image());
        mark.medium[0] = card.cid;
        mark.medium[15] = 0x41u;
        mark.bind = od_store_mark_bind_sd(card.capacity, card.serial);
    } else {
        globalConfig.flash_config_count = 0u;
        displayReloadStore();
        mark.medium[8] = 0x20u;
        mark.medium[9] = 0x40u;
        mark.medium[10] = 0x18u;
        mark.bind = od_store_mark_bind_raw(flash.data(), partition.address, partition.size);
    }
    Bytes bytes(OD_STORE_MARK_SIZE);
    for (unsigned mismatch = 0; mismatch < 4u; ++mismatch) {
        auto other = mark;
        if (mismatch == 0u) ++other.device[0];
        if (mismatch == 1u) ++other.medium[0];
        if (mismatch == 2u) ++other.bind;
        od_store_mark_encode(&other, bytes.data());
        if (sd) put(OD_STORE_MARK_FILE, bytes);
        else std::copy(bytes.begin(), bytes.end(), flash.begin() + OD_STORE_MARK_PAGE_SIZE);
        displayReloadStore();
        if (mismatch < 3u) {
            preload();
            assert(od_cmd_flash_take_arm(&owner) == 3);
        }
    }
    if (!sd) {
        // A retained mark on a chip with a UID must stay protected if the next probe fails.
        expect(od_cmd_app_flash_preload, {3}, {0, 0x4a, RESP_AUTH_REQUIRED});
        raw_uid = UINT64_C(0x0123456789abcdef);
        for (unsigned i = 0; i < 8u; ++i) mark.medium[i] = static_cast<uint8_t>(raw_uid >> (8u * i));
        od_store_mark_encode(&mark, bytes.data());
        std::copy(bytes.begin(), bytes.end(), flash.begin() + OD_STORE_MARK_PAGE_SIZE);
        const auto before = flash;
        for (bool protected_session : {false, true}) {
            for (const Transfer transfer : {Transfer{false}, Transfer{true, true}}) {
                fail_raw_probe = false;
                displayReloadStore();
                session_protected = true;
                preload();
                fail_raw_probe = true;
                displayReloadStore();
                session_protected = protected_session;
                assert(transfer.start() == OD_CMD_NACK && !od_store_storing());
                assert((replies.back() == Bytes{255, transfer.start_op(), OD_ERR_STORE_FAILED, 0}));
                expect(od_cmd_app_flash_preload, {3}, {255, 0x4a});
                expect(od_cmd_app_flash_erase, {3}, {255, 0x49});
                expect(od_cmd_app_flash_erase, {255}, {255, 0x49});
                assert(flash == before);
            }
        }
        fail_raw_probe = false;
    }
    for (bool unreadable : {false, true}) {
        if (sd) card.files.at(OD_STORE_MARK_FILE).fail_disk_read = unreadable;
        else fail_mark_read = unreadable;
        displayReloadStore();
        session_protected = false;
        expect(od_cmd_app_flash_preload, {3}, {0, 0x4a, RESP_AUTH_REQUIRED});
        expect(od_cmd_app_flash_erase, {3}, {0, 0x49, RESP_AUTH_REQUIRED});
        expect(od_cmd_app_flash_erase, {255}, {0, 0x49, RESP_AUTH_REQUIRED});
        for (const Transfer transfer : {Transfer{false}, Transfer{true, true}}) {
            session_protected = true;
            preload();
            session_protected = false;
            assert(transfer.start() == OD_CMD_NACK && !od_store_storing());
            assert((replies.back() == Bytes{255, transfer.start_op(), OD_ERR_STORE_FAILED, 0}));
            session_protected = true;
            preload();
            assert(transfer.start() == OD_CMD_OK && transfer.data() == OD_CMD_OK);
            transfer.end(0x73u);
        }
        expect(od_cmd_app_flash_erase, {3}, {0, 0x49, 3});
        expect(od_cmd_app_flash_erase, {255}, {0, 0x49, 255});
        if (sd) assert(card.files.at(OD_STORE_MARK_FILE).data == bytes);
        else assert(std::equal(bytes.begin(), bytes.end(), flash.begin() + OD_STORE_MARK_PAGE_SIZE));
        idle();
    }
}
#endif

void upload()
{
    for (const auto transfer : {Transfer{false}, Transfer{true, true}}) {
        setup();
        put(slot3, image());
        preload();
        const unsigned preload_calls = call_count;
        assert(transfer.start() == OD_CMD_OK && transaction() && od_store_storing());
        assert(card.files.at(slot3).data.size() == image().size());
        assert(card.files.at(slot3).data[0] == 0);
        const unsigned start_calls = call_count;
        const auto unlink = std::find(calls.begin(), calls.end(), "unlink");
        assert(unlink != calls.end());
        const unsigned unlink_call = static_cast<unsigned>(unlink - calls.begin()) + 1u;
        const unsigned mount_count = mounts;
        assert(command(od_cmd_app_flash_info) == OD_CMD_OK && replies.back()[2] == 1);
        expect(od_cmd_app_flash_list, {}, {255, 0x48});
        expect(od_cmd_app_flash_erase, {3}, {255, 0x49});
        assert(mounts == mount_count && transaction());
        assert(transfer.data() == OD_CMD_OK && transaction());
        const unsigned data_calls = call_count;
        transfer.end(0x73);
        const unsigned end_calls = call_count;
        assert(draws == 0 && card.files.at(slot3).data == image());

        for (unsigned failure = preload_calls + 1u; failure <= end_calls; ++failure) {
            setup();
            put(slot3, image());
            preload();
            fail_call = failure;
            const auto started = transfer.start();
            if (failure <= start_calls) {
                assert(started == OD_CMD_NACK);
                assert((replies.back() == Bytes{255, transfer.start_op(), OD_ERR_STORE_FAILED, 0}));
                if (failure <= unlink_call) {
                    assert(card.files.at(slot3).data == image());
                } else {
                    assert(!card.files.count(slot3));
                }
            } else {
                assert(started == OD_CMD_OK);
                const auto accepted = transfer.data();
                if (failure > data_calls) {
                    assert(accepted == OD_CMD_OK);
                    transfer.end(0x74);
                }
                if (failure == end_calls) {
                    // A failed close does not authorize further operations on the path.
                    assert(calls.back() == "close" && card.files.at(slot3).data == image());
                } else {
                    assert(!card.files.count(slot3));
                }
            }
            idle();
            assert(draws == 0);
        }

        setup();
        card.writable = OD_ODF_HEADER_SIZE + sizeof frame - 1;
        preload();
        assert(transfer.start() == OD_CMD_NACK);
        assert((replies.back() == Bytes{255, transfer.start_op(), OD_ERR_STORE_FAILED, 0}));
        assert(!card.files.count(slot3));
        idle();
        assert(command(od_cmd_app_flash_info) == OD_CMD_OK && replies.back()[2] == 1);
        assert(transfer.start() == OD_CMD_OK && display_active);
        od_xfer_reset();

        setup();
        put(slot3, image());
        preload();
        no_file_memory = true;
        assert(transfer.start() == OD_CMD_NACK);
        no_file_memory = false;
        assert((replies.back() == Bytes{255, transfer.start_op(), OD_ERR_STORE_FAILED, 0}));
        assert(card.files.at(slot3).data == image());
        idle();

        setup();
        preload();
        inserted = nullptr;
        assert(transfer.start() == OD_CMD_NACK);
        assert((replies.back() == Bytes{255, transfer.start_op(), OD_ERR_STORE_FAILED, 0}));
        idle();

        setup();
        preload();
        assert(transfer.start() == OD_CMD_OK && transfer.data() == OD_CMD_OK);
        inserted = nullptr;
        transfer.end(0x74);
        inserted = &card;
        assert(state(3) == OD_SLOT_BAD);

        for (unsigned ending = 0; ending < 8; ++ending) {
            setup();
            preload();
            if (ending == 7) reject_reply = true;
            const auto started = transfer.start();
            reject_reply = false;
            if (ending == 7) {
                assert(started == OD_CMD_NACK && !card.files.count(slot3));
                idle();
                continue;
            }
            assert(started == OD_CMD_OK);
            assert(transfer.data(true) == OD_CMD_OK);
            if (ending == 0) {
                od_xfer_reset();
            } else if (ending == 1) {
                abortToKnownState("owner disconnected", false, linkOwnerId());
                assert(linkOwnerId().who == OWNER_NONE);
            } else if (ending == 2) {
                inserted = nullptr;
                expect(od_cmd_app_flash_info, {}, {0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});
                now_ms += 1000;
                checkTransferTimeouts();
                assert(!od_xfer_active());
                assert(card.files.at(slot3).data[0] == 0);
                inserted = &card;
                assert(state(3) == OD_SLOT_BAD);
            } else if (ending == 3) {
                now_ms = 900001;
                checkTransferTimeouts();
                assert(linkOwnerId().who == OWNER_NONE && !od_xfer_active());
            } else if (ending == 4) {
                assert(command(transfer.pipe ? od_pipe_end : od_xfer_end) == OD_CMD_NACK);
            } else if (ending == 5) {
                fail_call = call_count + 6;  // Close, stat, open, read, close, then fail unlink.
                od_xfer_reset();
                assert(state(3) == OD_SLOT_BAD);
            } else {
                inserted = nullptr;
                command(transfer.pipe ? od_pipe_end : od_xfer_end);
                assert(std::find(replies.begin(), replies.end(), Bytes{0, 0x73}) == replies.end());
                inserted = &card;
                assert(state(3) == OD_SLOT_BAD);
            }
            idle();
            if (ending != 2 && ending != 5 && ending != 6) assert(!card.files.count(slot3));
        }
    }

    setup();
    const Transfer plain_pipe{true};
    preload();
    assert(plain_pipe.start() == OD_CMD_OK);
    assert(plain_pipe.data() == OD_CMD_OK && (replies.back() == Bytes{0, 0x73}));
    assert(card.files.at(slot3).data == image() && draws == 0);
    idle();
}

Bytes protected_image(uint32_t magic, size_t size)
{
    assert(size >= 4u);
    Bytes file(size, 0xccu);
    for (unsigned i = 0; i < 4u; ++i) {
        file[i] = static_cast<uint8_t>(magic >> (8u * i));
    }
    return file;
}

void assert_file_unchanged(const Bytes &file, bool read_only)
{
    const auto &current = card.files.at(slot3);
    assert(current.data == file && current.read_only == read_only);
    for (const char *operation : {"write", "unlink", "chmod"}) {
        assert(std::find(calls.begin(), calls.end(), operation) == calls.end());
    }
    idle();
}

void upload_magic()
{
    for (const auto transfer : {Transfer{false}, Transfer{true}}) {
        for (uint32_t magic : {OD_ODF2_MAGIC, OD_ODP2_MAGIC}) {
            for (size_t size : {size_t{4u}, OD_ODF_HEADER_SIZE + sizeof frame, size_t{47u}}) {
                for (bool read_only : {false, true}) {
                    setup();
                    const auto file = protected_image(magic, size);
                    put(slot3, file);
                    card.files.at(slot3).read_only = read_only;
                    preload();
                    calls.clear();
                    assert(transfer.start() == OD_CMD_NACK);
                    assert((replies.back() == Bytes{255, transfer.start_op(), OD_ERR_STORE_FAILED, 0}));
                    assert_file_unchanged(file, read_only);
                }
            }
        }
    }

    // A failure inspecting even a valid ODF1 cannot authorize replacing it.
    setup();
    const Transfer direct{false};
    put(slot3, protected_image(OD_ODF2_MAGIC, 4u));
    preload();
    calls.clear();
    assert(direct.start() == OD_CMD_NACK);
    const auto inspect = calls;
    const auto ordinary = image();
    for (const char *operation : {"stat", "open", "read", "close"}) {
        const auto found = std::find(inspect.begin(), inspect.end(), operation);
        assert(found != inspect.end());
        const unsigned step = static_cast<unsigned>(found - inspect.begin()) + 1u;
        enum class ProbeFailure { Error, ShortRead, StickyRead };
        for (auto failure : {ProbeFailure::Error, ProbeFailure::ShortRead, ProbeFailure::StickyRead}) {
            if (failure != ProbeFailure::Error && std::strcmp(operation, "read") != 0) continue;
            setup();
            put(slot3, ordinary);
            card.files.at(slot3).read_only = true;
            preload();
            calls.clear();
            const unsigned failure_call = call_count + step;
            switch (failure) {
            case ProbeFailure::Error: fail_call = failure_call; break;
            case ProbeFailure::ShortRead: short_read_call = failure_call; break;
            case ProbeFailure::StickyRead: ignored_read_error_call = failure_call; break;
            }
            assert(direct.start() == OD_CMD_NACK);
            assert((replies.back() == Bytes{255, direct.start_op(), OD_ERR_STORE_FAILED, 0}));
            assert_file_unchanged(ordinary, true);
        }
    }

    for (uint32_t magic : {OD_ODF2_MAGIC, OD_ODP2_MAGIC}) {
        // Bytes visible after a failed create still need to be classified before cleanup.
        setup();
        preload();
        on_create_error = magic == OD_ODF2_MAGIC
            ? +[] { put(slot3, protected_image(OD_ODF2_MAGIC, 4u)); }
            : +[] { put(slot3, protected_image(OD_ODP2_MAGIC, 4u)); };
        calls.clear();
        assert(direct.start() == OD_CMD_NACK);
        on_create_error = nullptr;
        assert((replies.back() == Bytes{255, direct.start_op(), OD_ERR_STORE_FAILED, 0}));
        assert_file_unchanged(protected_image(magic, 4u), false);

        // Fault injection makes a protected magic visible at the path before abort.
        setup();
        preload();
        assert(direct.start() == OD_CMD_OK && transaction());
        const auto file = protected_image(magic, 4u);
        card.files.at(slot3).data = file;
        calls.clear();
        od_xfer_reset();
        assert_file_unchanged(file, false);
    }

    setup();
    preload();
    assert(direct.start() == OD_CMD_OK);
    const auto incomplete = card.files.at(slot3).data;
    card.files.at(slot3).fail_read = true;
    calls.clear();
    od_xfer_reset();
    assert_file_unchanged(incomplete, false);

    setup();
    put(slot3, ordinary);
    preload();
    card.mount_read_failed = true;
    calls.clear();
    assert(direct.start() == OD_CMD_NACK);
    assert((replies.back() == Bytes{255, direct.start_op(), OD_ERR_STORE_FAILED, 0}));
    assert_file_unchanged(ordinary, false);

    setup();
    const uint8_t previous[] = {0x12, 0x34};
    put(slot3, image(previous));
    preload();
    assert(direct.start() == OD_CMD_OK && direct.data() == OD_CMD_OK);
    direct.end(0x73);
    assert(card.files.at(slot3).data == ordinary);
}

void erase_magic()
{
    constexpr char slot4[] = "/OD/004.ODF";
    constexpr char notes[] = "/OD/NOTES.TXT";
    for (bool reset : {false, true}) {
        setup();
        put(slot3, protected_image(OD_ODF2_MAGIC, 4u));
        put(slot4, protected_image(OD_ODP2_MAGIC, 47u));
        put(notes, protected_image(OD_ODF2_MAGIC, 4u));
        card.files.at(slot3).read_only = card.files.at(slot4).read_only = true;
        if (!reset) {
            expect(od_cmd_app_flash_erase, {3}, {0, 0x49, 3});
            assert(!card.files.count(slot3) && card.files.count(slot4));
            put(slot3, protected_image(OD_ODF2_MAGIC, 4u));
            expect(od_cmd_app_flash_erase, {255}, {0, 0x49, 255});
            assert(!card.files.count(slot3) && !card.files.count(slot4));
        } else {
            assert(od_store_esp_erase_partition());
            assert(card.files.count(slot3) && card.files.count(slot4));
            assert(card.files.at(slot3).read_only && card.files.at(slot4).read_only);
        }
        assert(card.files.at(notes).data == protected_image(OD_ODF2_MAGIC, 4u));
        idle();
    }
}

#if OD_SD_TRANSACTION_GUARD
void guard_setup(bool readonly = false)
{
    setup();
    guard_enabled = true;
    put(slot3, image());
    card.files.at(slot3).read_only = readonly;
}

Volume replacement_card()
{
    Volume other;
    other.serial = card.serial;
    other.files["/OD"] = {{}, true};
    other.files[slot3] = {{0x91, 0x27, 0x4d}, false, true};
    return other;
}

void guard_discarded(size_t loss)
{
    assert(loss <= calls.size());
    for (size_t i = loss; i < calls.size(); ++i) {
        const auto &name = calls[i];
        assert(name != "close" && name != "sync" && name != "unlink" &&
               name != "write" && name != "mkdir" && name != "chmod");
    }
    if (discards != 1 || od_xfer_active() || draws != 0) {
        std::fprintf(stderr, "loss after FatFs call %zu (%s), %u discards, active %d, draws %u\n",
                     loss, loss != 0u ? calls[loss - 1u].c_str() : "none", discards,
                     od_xfer_active(), draws);
    }
    assert(discards == 1 && !od_xfer_active() && draws == 0);
    idle();
}

void guard_transfer_loss()
{
    for (const auto transfer : {Transfer{false}, Transfer{true, true}}) {
        guard_setup(true);
        preload();
        const size_t first = calls.size();
        const auto mount_count = mounts;
        assert(transfer.start() == OD_CMD_OK && transaction());
        assert(od_sd_esp_check_continuity() && !od_sd_esp_guard_quiesce());
        const size_t after_start = calls.size();
        assert(transfer.data() == OD_CMD_OK && transaction());
        const size_t after_data = calls.size();
        transfer.end(0x73);
        assert(od_sd_esp_guard_quiesce());
        const auto clean = calls;
        const auto phase_intents = call_intents;
        assert(mounts == mount_count + 1u && discards == 0u);
        assert(card.files.at(slot3).data == image());
        assert(first < after_start && after_start < after_data && after_data < clean.size());
        for (size_t i = first; i < clean.size(); ++i) {
            assert(phase_intents[i] == od_sd_mount_intent::Upload);
        }

        // Lose the lease before every FatFs operation in START, DATA, and END.
        for (size_t fail = first; fail < clean.size(); ++fail) {
            for (bool swap_card : {false, true}) {
                guard_setup(true);
                preload();
                Volume other = replacement_card();
                if (swap_card) replacement = &other;
                const auto before_mount = mounts;
                loss_call = static_cast<unsigned>(fail + 1u);
                const auto started = transfer.start();
                if (fail < after_start) {
                    assert(started == OD_CMD_NACK);
                } else {
                    assert(started == OD_CMD_OK);
                    const auto accepted = transfer.data();
                    if (fail >= after_data) {
                        assert(accepted == OD_CMD_OK);
                        transfer.end(0x74);
                    } else {
                        assert(accepted == OD_CMD_NACK && !od_xfer_owns_hardware());
                        assert(command(transfer.pipe ? od_pipe_end : od_xfer_end) == OD_CMD_NACK);
                    }
                }
                assert(calls.at(fail) == clean.at(fail));
                assert(mounts == before_mount + 1u);
                assert(std::find(replies.begin(), replies.end(), Bytes{0, 0x73}) == replies.end());
                guard_discarded(fail + 1u);
                assert((other.files.at(slot3).data == Bytes{0x91, 0x27, 0x4d}));
                assert(other.files.at(slot3).read_only && other.files.size() == 2);
            }
        }

        // A close can return OK just as the last removable-media lease is revoked.
        guard_setup(true);
        preload();
        Volume other = replacement_card();
        replacement = &other;
        assert(transfer.start() == OD_CMD_OK && transfer.data() == OD_CMD_OK);
        const auto last_close = std::find(clean.rbegin(), clean.rend(), "close");
        assert(last_close != clean.rend());
        loss_after_call = static_cast<unsigned>(clean.rend() - last_close);
        transfer.end(0x74);
        guard_discarded(loss_after_call);
        const auto after_loss_mounts = mounts;
        assert(command(od_cmd_app_flash_info) == OD_CMD_OK && replies.back()[2] == 1u);
        assert(mounts == after_loss_mounts + 1u && intents.back() == od_sd_mount_intent::ReadOnly);
        assert((other.files.at(slot3).data == Bytes{0x91, 0x27, 0x4d}));
        idle();
    }
}

enum class GuardErase { Slot, All };

bool erase_request(GuardErase intent)
{
    return command(od_cmd_app_flash_erase,
                   {static_cast<uint8_t>(intent == GuardErase::Slot ? 3u : 0xffu)}) == OD_CMD_OK;
}

void guard_erase_loss()
{
    constexpr char slot7[] = "/OD/007.ODF";
    for (auto intent : {GuardErase::Slot, GuardErase::All}) {
        guard_setup(true);
        put(slot7, image());
        assert(erase_request(intent));
        assert(card.files.count(slot3) == 0u);
        assert(card.files.count(slot7) == (intent == GuardErase::Slot ? 1u : 0u));
        assert(card.files.count("/OD") == 1u);
        assert(discards == 0u);
        idle();
        const auto clean = calls;
        const auto phase_intents = call_intents;
        const auto mount_count = mounts;
        assert(std::count(intents.begin(), intents.end(), od_sd_mount_intent::Modify) == 1);
        for (size_t fail = 0; fail < clean.size(); ++fail) {
            if (phase_intents[fail] != od_sd_mount_intent::Modify) continue;
            guard_setup(true);
            put(slot7, image());
            Volume other = replacement_card();
            replacement = &other;
            loss_call = static_cast<unsigned>(fail + 1u);
            assert(!erase_request(intent));
            assert(calls.at(fail) == clean.at(fail));
            assert(mounts == mount_count);
            guard_discarded(fail + 1u);
            assert((other.files.at(slot3).data == Bytes{0x91, 0x27, 0x4d}));
            assert(other.files.at(slot3).read_only && other.files.size() == 2);
        }

        // FatFs can swallow the failed secondary FAT or FSInfo write and return FR_OK.
        for (size_t fail = 0; fail < clean.size(); ++fail) {
            if (clean[fail] != "unlink") continue;
            guard_setup(true);
            put(slot7, image());
            ignored_unlink_error_call = static_cast<unsigned>(fail + 1u);
            assert(!erase_request(intent));
            guard_discarded(fail + 1u);
        }

        guard_setup(true);
        guard_unavailable = true;
        assert(!erase_request(intent) && card.files.at(slot3).data == image());
        assert(card.files.at(slot3).read_only && discards == 0u);
        assert(std::find(calls.begin(), calls.end(), "unlink") == calls.end());
        idle();
    }
}

void guard_abort()
{
    const Transfer direct{false};
    for (bool yield : {false, true}) {
        for (unsigned stage : {0u, 1u, 2u}) {
            guard_setup();
            preload();
            assert(direct.start() == OD_CMD_OK && direct.data() == OD_CMD_OK);
            const auto before = calls.size();
            if (stage == 1u) ++changes;  // Same card present after a removed/inserted edge.
            if (stage == 2u) loss_call = call_count + 1u;  // Loss at the cleanup close.
            if (yield) {
                od_sd_esp_yield();
            } else {
                od_xfer_reset();
            }
            if (stage == 0u) {
                assert(discards == 0u && !card.files.count(slot3));
                assert(calls.at(before) == "close" && calls.back() == "unlink");
                idle();
            } else {
                guard_discarded(before + (stage == 2u ? 1u : 0u));
                assert(card.files.count(slot3));
            }
        }
    }

    // A failed create can leave a directory entry, even though no FIL was returned.
    guard_setup();
    preload();
    assert(direct.start() == OD_CMD_OK);
    const auto create = std::find(calls.rbegin(), calls.rend(), "open");
    assert(create != calls.rend());
    const auto create_at = static_cast<unsigned>(calls.rend() - create);
    od_xfer_reset();

    guard_setup();
    preload();
    partial_create_call = create_at;
    assert(direct.start() == OD_CMD_NACK && !card.files.count(slot3));
    assert(calls.back() == "unlink" && discards == 0u);
    idle();

    guard_setup();
    preload();
    guard_unavailable = true;
    assert(direct.start() == OD_CMD_NACK && card.files.at(slot3).data == image());
    assert(std::find(calls.begin(), calls.end(), "mkdir") == calls.end());
    idle();
}

void guard_magic_loss()
{
    const Transfer direct{false};
    for (bool cleanup : {false, true}) {
        for (uint32_t magic : {0u, OD_ODF2_MAGIC, OD_ODP2_MAGIC}) {
            const bool ordinary = magic == 0u;
            unsigned read_at = 0u;
            for (unsigned fault : {0u, 1u, 2u}) {
                for (bool swap_card : {false, true}) {
                    if (fault == 0u && swap_card) continue;
                    guard_setup(!cleanup);
                    const auto file = ordinary ? image() : protected_image(magic, 4u);
                    preload();
                    if (cleanup) {
                        assert(direct.start() == OD_CMD_OK && direct.data() == OD_CMD_OK);
                    }
                    card.files.at(slot3).data = file;
                    Volume other = replacement_card();
                    if (swap_card) replacement = &other;
                    const auto first = calls.size();
                    const auto before_mounts = mounts;
                    if (fault == 1u) loss_call = read_at;
                    if (fault == 2u) loss_after_call = read_at;

                    if (cleanup) {
                        od_xfer_reset();
                    } else if (fault == 0u && ordinary) {
                        assert(direct.start() == OD_CMD_OK);
                    } else {
                        assert(direct.start() == OD_CMD_NACK);
                        assert((replies.back() == Bytes{255, direct.start_op(), OD_ERR_STORE_FAILED, 0}));
                    }

                    const auto read = std::find(calls.begin() + first, calls.end(), "read");
                    assert(read != calls.end());
                    const auto step = static_cast<unsigned>(read - calls.begin() + 1u);
                    if (fault == 0u) {
                        read_at = step;
                        assert(std::find(read + 1, calls.end(), "read") == calls.end());
                        assert(discards == (cleanup && !ordinary ? 1u : 0u));
                        assert((card.files.count(slot3) != 0u) == (!cleanup || !ordinary));
                        if (!ordinary) assert(card.files.at(slot3).data == file);
                        if (!cleanup && ordinary) od_xfer_reset();
                        idle();
                    } else {
                        assert(step == read_at && call_intents[step - 1u] == od_sd_mount_intent::Upload);
                        assert(mounts == before_mounts + (cleanup ? 0u : 1u));
                        guard_discarded(step);
                        assert(card.files.at(slot3).data == file &&
                               card.files.at(slot3).read_only == !cleanup);
                        assert((other.files.at(slot3).data == Bytes{0x91, 0x27, 0x4d}));
                        assert(other.files.at(slot3).read_only && other.files.size() == 2u);
                    }
                }
            }
        }
    }
}
#endif

void display_waits_for_reply()
{
    setup();
    put(slot3, image());
    static const std::vector<Bytes> display_reply = {{0x00, 0x4b, 3}};
    on_payload_read = [] {
        assert(replies == display_reply);
    };

    radio_retry = true;
    assert(command(od_cmd_app_flash_display, {3}) == OD_CMD_OK);
    const auto calls_before_draw = call_count;
    for (unsigned pass = 0; pass < 2; ++pass) {
        assert(od_txq_process() == 0u);
        displayServicePendingSlot();
        assert(od_txq_depth() == 1u && replies.empty() && displaySlotPending());
        assert(call_count == calls_before_draw && draw_starts == 0u && draws == 0u);
        assert(!display_active);
        idle();
    }

    radio_retry = false;
    assert(od_txq_process() == 1u && od_txq_depth() == 0u);
    assert(replies == display_reply && displaySlotPending());
    assert(call_count == calls_before_draw && draw_starts == 0u && draws == 0u);
    assert(!display_active);

    displayServicePendingSlot();
    assert(!displaySlotPending() && draws == 1u && od_slideshow_panel_slot() == 3u);
    const auto calls_after_draw = call_count;
    displayServicePendingSlot();
    assert(!displaySlotPending());
    assert(call_count == calls_after_draw && draw_starts == 1u && draws == 1u && !display_active);
    assert(od_txq_depth() == 0u && od_txq_process() == 0u && replies == display_reply);
    on_payload_read = nullptr;
    idle();
}

void display()
{
    setup();
    put(slot3, image());
    unsigned before = mounts;
    expect(od_cmd_app_flash_display, {3}, {0, 0x4b, 3});
    assert(draws == 0 && displaySlotPending() && mounts == before + 1);
    idle();
    displayServicePendingSlot();
    assert(draws == 1 && mounts == before + 2 && !displaySlotPending());
    idle();

    card.files.at(slot3).data.back() ^= 1;
    expect(od_cmd_app_flash_display, {3}, {0, 0x4b, 3});
    displayServicePendingSlot();
    assert(draws == 1 && state(3) == OD_SLOT_VALID);

    put(slot3, image());
    expect(od_cmd_app_flash_display, {3}, {0, 0x4b, 3});
    short_read_call = call_count + 8;  // Payload read after checking the header on replay.
    displayServicePendingSlot();
    assert(draws == 1 && call_count > short_read_call);
    idle();

    expect(od_cmd_app_flash_display, {3}, {0, 0x4b, 3});
    no_memory = true;
    displayServicePendingSlot();
    no_memory = false;
    assert(draws == 1);
    idle();

    card.files.at(slot3).data[0] = 0;
    expect(od_cmd_app_flash_display, {3}, {255, 0x4b});
    idle();

    display_waits_for_reply();
}

void wake_admission()
{
    enum class Phase { ArmLookup, Load, SerialWrite, ParallelWrite };
    struct Admission { uint8_t kind; bool brief; };
    static Admission admission;
    static unsigned header_reads;
    static constexpr auto admit = [] {
        assert(linkOwnerId().who == OWNER_NONE);
        const LinkId owner = {admission.kind, 2u, linkNextEpoch()};
        assert(linkClaim(owner));
        if (admission.brief) linkRelease(owner);
    };
    for (const auto phase : {Phase::ArmLookup, Phase::Load, Phase::SerialWrite, Phase::ParallelWrite}) {
        for (const auto session : {Admission{OWNER_BLE, false}, Admission{OWNER_BLE, true},
                                   Admission{OWNER_LAN, true}}) {
            setup();
            linkRelease(linkOwnerId());
            admission = session;
            if (phase == Phase::ParallelWrite) controller.cls = OD_CTRL_CLASS_PARALLEL;
            put(slot3, image());
            WakeActions wake;
            wake.start(WakeCause::NativeTimer);
            wake.postIfExpired(1000u, 1000u, false);
            od_slideshow_restore(1u);
            if (phase == Phase::ArmLookup) {
                header_reads = 0u;
                on_header_read = [] {
                    // The candidate check reads the first header. The arm reopens the slot.
                    if (++header_reads == 2u) {
                        assert(!wake_slot && !displaySlotPending());
                        admit();
                    }
                };
            }
            WakeActions::serviceActions(1000u);
            if (phase == Phase::ArmLookup) {
                assert(header_reads == 2u && !wake_slot && !displaySlotPending());
                assert(draw_starts == 0u && slot_completions == 0u && od_slideshow_cursor() == 1u);
                assert(linkOwnerId().who == (session.brief ? uint8_t{OWNER_NONE} : session.kind));
                idle();
                continue;
            }
            assert(wake_slot && displaySlotPending() && od_slideshow_cursor() == 3u);
            displayed_etag = 0x1234u;
            if (phase == Phase::Load) {
                on_payload_read = admit;
            } else {
                on_panel_write = admit;
            }

            displayServicePendingSlot();
            idle();
            assert(linkOwnerId().who == (session.brief ? OWNER_NONE : OWNER_BLE));
            assert(!wake_slot && slot_completions == 1u);
            assert(od_slideshow_cursor() == 3u && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
            assert(!displaySlotPending() && !display_active && draws == 0u);
            if (phase == Phase::Load) {
                assert(draw_starts == 0u && displayed_etag == 0x1234u);
            } else {
                assert(draw_starts == 1u && displayed_etag == 0u);
                if (phase == Phase::ParallelWrite) {
                    assert(std::equal(parallel_frame.begin(), parallel_frame.end(), frame));
                }
                const auto partial = command(od_xfer_partial_start,
                                             {0, 0, 0, 0x12, 0x34, 0, 0, 0x56, 0x78,
                                              0, 0, 0, 0, 0, 8, 0, 1});
                assert(partial == OD_CMD_NACK);
                assert((replies.back() == Bytes{RESP_NACK, CMD_PARTIAL_WRITE_START,
                                                 OD_ERR_PARTIAL_ETAG_MISMATCH, 0}));
                assert(!od_xfer_active());
            }
        }
    }
}

void nor_read_failure()
{
    setup();
    globalConfig.flash_config_count = 0u;
    displayReloadStore();
    for (uint8_t slot : {0u, 1u}) {
        assert(od_store_begin(slot, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
        assert(od_store_write(frame, sizeof frame) && od_store_finish(nullptr));
    }
    expect(od_cmd_app_flash_display, {0}, {0, 0x4b, 0});
    displayServicePendingSlot();
    assert(draws == 1u && od_slideshow_panel_slot() == 0u);

    // An unreadable payload in another slot leaves the displayed slot known.
    uint8_t pixels[sizeof frame] = {};
    fail_partition_payload_read = true;
    assert(!od_store_read(1u, 0u, pixels, sizeof pixels) && pixels[0] == frame[0]);
    assert(od_slideshow_panel_slot() == 0u);

    assert(!od_store_read(0u, 0u, nullptr, sizeof pixels));
    assert(!od_store_read(0u, 0u, pixels, 0u));
    assert(!od_store_read(0u, 1u, pixels, sizeof pixels));
    assert(od_slideshow_panel_slot() == 0u);

    assert(od_display_from_slot_arm(0u));
    displayServicePendingSlot();
    assert(draws == 1u && !display_active && !displaySlotPending());
    assert(state(0u) == OD_SLOT_VALID && od_slideshow_cursor() == 0u);
    assert(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    fail_partition_payload_read = false;
    assert(od_store_read(0u, 0u, pixels, sizeof pixels));
    assert(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);

    // A payload that no longer matches its digest reaches the panel, but not the glass.
    const auto payload = std::search(flash.begin(), flash.end(), std::begin(frame), std::end(frame));
    *payload ^= 1u;
    panel_frame[0] ^= 1u;
    draw_starts = 0u;
    assert(state(0u) == OD_SLOT_VALID && od_display_from_slot_arm(0u));
    displayServicePendingSlot();
    assert(draw_starts == 1u && draws == 1u && !display_active && !displaySlotPending());
    assert(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
}

// A picture in the partition is drawn in pieces, without memory for the whole of it.
void nor_slot_pieces()
{
    setup();
    globalConfig.flash_config_count = 0u;
    globalConfig.displays[0].pixel_width = 400u;
    globalConfig.displays[0].pixel_height = 300u;
    panel_frame.resize(15000u);
    for (size_t i = 0u; i < panel_frame.size(); ++i) panel_frame[i] = static_cast<uint8_t>(i ^ (i >> 8));
    displayReloadStore();
    internal_available = psram_available = 0u;
    assert(od_store_begin(3u, 400u, 300u, OD_COLOR_SCHEME_MONO, 1u, panel_frame.size()));
    assert(od_store_write(panel_frame.data(), panel_frame.size()) && od_store_finish(nullptr));

    static unsigned pieces;
    pieces = 0u;
    on_panel_write = [] { ++pieces; };
    expect(od_cmd_app_flash_display, {3}, {RESP_ACK, CMD_FLASH_DISPLAY, 3});
    displayServicePendingSlot();
    assert(pieces == 8u && draws == 1u && od_slideshow_panel_slot() == 3u && frame_allocations == 0u);
    idle();
}

void nor_slot_revalidate()
{
    for (bool erase_after_ack : {false, true}) {
        setup();
        globalConfig.flash_config_count = 0u;
        displayReloadStore();
        assert(od_store_begin(3u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
        assert(od_store_write(frame, sizeof frame) && od_store_finish(nullptr));

        expect(od_cmd_app_flash_display, {3}, {RESP_ACK, CMD_FLASH_DISPLAY, 3});
        displayServicePendingSlot();
        assert(draws == 1u && od_slideshow_panel_slot() == 3u);

        expect(od_cmd_app_flash_display, {3}, {RESP_ACK, CMD_FLASH_DISPLAY, 3});
        assert(displaySlotPending() && od_slideshow_panel_slot() == 3u);
        // Simulate a busy SPI owner to check queueing and service gates.
        raw_spi_open = true;
        expect(od_cmd_app_flash_display, {3}, {RESP_NACK, CMD_FLASH_DISPLAY});
        displayServicePendingSlot();
        assert(displaySlotPending() && slot_completions == 1u && draws == 1u);
        raw_spi_open = false;

        if (erase_after_ack) {
            expect(od_cmd_app_flash_erase, {3}, {RESP_ACK, CMD_FLASH_ERASE, 3});
        } else {
            fail_partition_header_read = true;
        }
        const auto last_reply = replies;
        const auto stored = flash;
        constexpr uint32_t base_etag = 0x12345678u;
        displayed_etag = base_etag;
        pwrmgmState = PWR_WARM;
        pwrmgmOffDeadlineMs = 100u;
        assert(displaySlotPending());
        displayServicePendingSlot();
        displayServicePendingSlot();

        assert(!displaySlotPending() && !display_active && !epdRefreshInProgress);
        assert(slot_completions == 2u && frame_allocations == 0u && draw_starts == 1u && draws == 1u);
        assert(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE && od_slideshow_cursor() == 3u);
        assert(displayed_etag == base_etag && pwrmgmState == PWR_WARM && pwrmgmOffDeadlineMs == 100u);
        assert(replies == last_reply && od_txq_depth() == 0u && flash == stored && mounts == 0u);
        fail_partition_header_read = false;
        assert(state(3u) == (erase_after_ack ? OD_SLOT_FREE : OD_SLOT_VALID));
        if (erase_after_ack) {
            assert(od_store_begin(3u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
            assert(od_store_write(frame, sizeof frame) && od_store_finish(nullptr));
        }
        expect(od_cmd_app_flash_display, {3}, {RESP_ACK, CMD_FLASH_DISPLAY, 3});
        displayServicePendingSlot();
        assert(draws == 2u && od_slideshow_panel_slot() == 3u && slot_completions == 3u);
        idle();
    }
}

void nor_slot_panel_failure(bool native)
{
    for (const auto fault : {SlotPanelFault::Stage, SlotPanelFault::Refresh}) {
        setup();
        globalConfig.flash_config_count = 0u;
        if (native) controller.cls = OD_CTRL_CLASS_PARALLEL;
        displayReloadStore();
        assert(displayUsesNativeDriver() == native);
        on_panel_write = [] { assert(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE); };
        assert(od_store_begin(3u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
        assert(od_store_write(frame, sizeof frame) && od_store_finish(nullptr));
        const auto stored = flash;

        expect(od_cmd_app_flash_display, {3}, {RESP_ACK, CMD_FLASH_DISPLAY, 3});
        displayServicePendingSlot();
        assert(draws == 1u && od_slideshow_panel_slot() == 3u);
        bool boot_pending = true;
        displayServiceDeferredStartup(boot_pending);
        assert(!boot_pending && boot_draws == 0u);

        expect(od_cmd_app_flash_display, {3}, {RESP_ACK, CMD_FLASH_DISPLAY, 3});
        const auto accepted = replies;
        assert(displaySlotPending() && od_slideshow_panel_slot() == 3u);
        slot_panel_fault = fault;
        displayed_etag = 0x12345678u;
        pwrmgmState = PWR_WARM;
        pwrmgmOffDeadlineMs = 100u;
        displayServicePendingSlot();
        displayServicePendingSlot();

        assert(slot_completions == 2u && frame_allocations == 0u);
        assert(draw_starts == 2u && draws == 1u);
        assert(refresh_attempts == (fault == SlotPanelFault::Stage ? 1u : 2u));
        assert(panel_aborts == (!native && fault == SlotPanelFault::Stage ? 1u : 0u));
        if (native) assert(std::equal(parallel_frame.begin(), parallel_frame.end(), frame));
        assert(!displayConfigBusy() && !upload_touch_suspended);
        assert(pwrmgmState == PWR_OFF && pwrmgmOffDeadlineMs == 0u && displayed_etag == 0u);
        assert(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE && od_slideshow_cursor() == 3u);
        assert(replies == accepted && od_txq_depth() == 0u && flash == stored && mounts == 0u);
        assert(state(3u) == OD_SLOT_VALID);

        slot_panel_fault = SlotPanelFault::None;
        expect(od_cmd_app_flash_display, {3}, {RESP_ACK, CMD_FLASH_DISPLAY, 3});
        displayServicePendingSlot();
        assert(draws == 2u && od_slideshow_panel_slot() == 3u && slot_completions == 3u);
        assert(!upload_touch_suspended);
        idle();
    }
}

void nor_upload_warm()
{
    for (const auto transfer : {Transfer{false}, Transfer{true, true}}) {
        setup();
        globalConfig.flash_config_count = 0u;
        displayReloadStore();
        constexpr uint32_t deadline = 5000u;
        pwrmgmState = PWR_WARM;
        pwrmgmOffDeadlineMs = deadline;

        preload();
        fail_partition_erase = true;
        assert(transfer.start() == OD_CMD_NACK);
        assert((replies.back() == Bytes{255, transfer.start_op(), OD_ERR_STORE_FAILED, 0}));
        assert(pwrmgmState == PWR_WARM && pwrmgmOffDeadlineMs == deadline);
        idle();

        fail_partition_erase = false;
        preload();
        assert(transfer.start() == OD_CMD_OK && od_store_storing());
        assert(pwrmgmState == PWR_WARM && pwrmgmOffDeadlineMs == deadline);
        assert(transfer.data() == OD_CMD_OK);
        transfer.end(0x73);
        assert(pwrmgmState == PWR_WARM && pwrmgmOffDeadlineMs == deadline);
        assert(state(3) == OD_SLOT_VALID && draws == 0 && mounts == 0);
    }
}

bool playable(unsigned index)
{
    uint8_t mask[30];
    assert(od_store_playable(od_mut_span_make(mask, sizeof mask)) == 240);
    idle();
    return (mask[index / 8] & (1u << (index % 8))) != 0;
}

void list_valid_slot3()
{
    assert(command(od_cmd_app_flash_list, {3}) == OD_CMD_OK);
    const auto &page = replies.back();
    assert(page.size() >= 9 && page[3] == 3 && page[4] == OD_SLOT_VALID);
    idle();
}

void cache_payload_error()
{
    for (const auto effect : {OD_ACTION_EFF_DISPLAY_NEXT, OD_ACTION_EFF_DISPLAY_SHUFFLE}) {
        setup();
        put(slot3, image());
        put("/OD/004.ODF", image());
        card.files.at(slot3).fail_payload_read = true;
        assert(od_slideshow_step(effect) && od_slideshow_cursor() == 3);
        displayServicePendingSlot();
        assert(draws == 0 && !playable(3));
        assert(od_slideshow_step(effect) && od_slideshow_cursor() == 4);
        displayServicePendingSlot();
        for (unsigned step = 0; step < 3; ++step) {
            assert(!od_slideshow_step(effect) && !displaySlotPending());
        }
        assert(draws == 1);

        // PREV can check the dropped slot through history. Its failed draw drops it again.
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV) && od_slideshow_cursor() == 3);
        assert(!od_slideshow_step(effect) && displaySlotPending());
        displayServicePendingSlot();
        assert(draws == 1 && !playable(3));
        assert(od_slideshow_step(effect) && od_slideshow_cursor() == 4);
        displayServicePendingSlot();
        assert(draws == 2 && !od_slideshow_step(effect));

        card.files.at(slot3).fail_payload_read = false;
        const unsigned scans = directory_reads;
        list_valid_slot3();
        assert(od_slideshow_step(effect) && od_slideshow_cursor() == 3);
        displayServicePendingSlot();
        assert(draws == 3 && directory_reads == scans);
        idle();
    }
}

void cache_listed_slot()
{
    for (const auto effect : {OD_ACTION_EFF_DISPLAY_NEXT, OD_ACTION_EFF_DISPLAY_SHUFFLE}) {
        setup();
        assert(!playable(3));
        const unsigned scans = directory_reads;
        put(slot3, image());
        assert(!od_slideshow_step(effect));
        list_valid_slot3();
        assert(od_slideshow_step(effect) && od_slideshow_cursor() == 3);
        displayServicePendingSlot();
        assert(draws == 1 && directory_reads == scans);
        idle();
    }
}

void cache_many_read_errors()
{
    constexpr unsigned count = 16;
    for (const auto effect : {OD_ACTION_EFF_DISPLAY_NEXT, OD_ACTION_EFF_DISPLAY_SHUFFLE}) {
        setup();
        for (unsigned index = 0; index < count; ++index) {
            char path[sizeof slot3];
            std::snprintf(path, sizeof path, "/OD/%03u.ODF", index);
            put(path, image());
            card.files.at(path).fail_read = true;
        }
        assert(playable(0));
        const unsigned scans = directory_reads;
        for (const unsigned expected : {count, 0u, 0u}) {
            calls.clear();
            assert(!od_slideshow_step(effect) && !displaySlotPending());
            assert(std::count(calls.begin(), calls.end(), "read") == expected);
            assert(directory_reads == scans);
            idle();
        }
    }
}

void cache()
{
    setup();
    put(slot3, image());
    assert(playable(3) && directory_reads == 2);
    unsigned scans = directory_reads;
    put("/OD/004.ODF", image());
    assert(!playable(4) && directory_reads == scans);

    Volume swapped = card;
    swapped.serial++;
    inserted = &swapped;
    assert(playable(4) && directory_reads > scans);
    scans = directory_reads;
    swapped.files.erase("/OD/004.ODF");
    ++changes;
    assert(!playable(4) && directory_reads > scans);
    scans = directory_reads;

    inserted = &card;
    card.serial = swapped.serial;
    displayReloadStore();  // Config reload and boot/wake use the same entry point.
    assert(playable(4) && directory_reads > scans);
    scans = directory_reads;
    card.files.at(slot3).data[0] = 0;
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    assert(od_slideshow_cursor() == 4 && !playable(3) && directory_reads == scans);
    displayServicePendingSlot();
    assert(draws == 1);

    const Transfer direct{false};
    preload();
    assert(direct.start() == OD_CMD_OK && direct.data() == OD_CMD_OK);
    direct.end(0x73);
    assert(playable(3) && directory_reads == scans);
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE));
    assert(od_slideshow_cursor() == 3);
    displayServicePendingSlot();
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV));
    assert(od_slideshow_cursor() == 4);
    displayServicePendingSlot();
    assert(draws == 3);
    expect(od_cmd_app_flash_erase, {3}, {0, 0x49, 3});
    assert(!playable(3) && directory_reads == scans);
    expect(od_cmd_app_flash_erase, {255}, {0, 0x49, 255});
    scans = directory_reads;  // ERASE_ALL walks the directory itself.
    assert(!playable(4) && directory_reads == scans);
    idle();
}

void remount()
{
    for (const auto effect : {OD_ACTION_EFF_DISPLAY_NEXT, OD_ACTION_EFF_DISPLAY_SHUFFLE}) {
        setup();
        put(slot3, image());
        assert(od_slideshow_step(effect));
        displayServicePendingSlot();
        assert(draws == 1);
        idle();

        const unsigned mount_count = mounts;
        calls.clear();
        assert(!od_slideshow_step(effect));
        const std::vector<std::string> unchanged_calls = calls;
        assert(mounts == mount_count + 1);
        idle();

        const uint8_t replacement[] = {0x81, 0x43};
        put(slot3, image(replacement));
        assert(od_slideshow_step(effect));
        assert(displaySlotPending() && od_slideshow_cursor() == 3 && mounts == mount_count + 2);
        std::vector<std::string> expected_calls;
        expected_calls.insert(expected_calls.end(), {"stat", "open", "read", "close"});
        assert(unchanged_calls == expected_calls);
        idle();
    }
}

void sleep_identity()
{
    setup();
    changes = 7;
    put(slot3, image());
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    displayServicePendingSlot();
    assert(draws == 1 && od_slideshow_panel_slot() == 3);

    changes = 0;
    const unsigned before = mounts;
    displayReloadStore(true);
    assert(mounts == before && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    assert(od_slideshow_cursor() == 3);
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE) && od_slideshow_cursor() == 3);
    displayServicePendingSlot();
    assert(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    assert(draws == 2 && od_slideshow_panel_slot() == 3);

    put("/OD/004.ODF", image());
    ++changes;
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && od_slideshow_cursor() == 4);
    displayServicePendingSlot();
    changes = 0;
    displayReloadStore(true);
    assert(od_slideshow_cursor() == 4 && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV) && od_slideshow_cursor() == 3);
    displayServicePendingSlot();
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && od_slideshow_cursor() == 4);
    displayServicePendingSlot();

    // A replacement with the same FAT serial may have entirely different slots.
    Volume replacement = card;
    replacement.files.erase(slot3);
    inserted = &replacement;
    assert(playable(3));
    const unsigned scans = directory_reads;
    displayReloadStore(true);
    assert(!playable(3) && playable(4) && directory_reads > scans);
    assert(od_slideshow_cursor() == 4 && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    inserted = &card;
    idle();
}

#if OD_STORE_REGISTRY && OD_STORE_REGISTRY_SD
void legacy_erase_scope()
{
    setup();
    const auto card_image = image();
    put(slot3, card_image);

    globalConfig.flash_config_count = 0u;
    displayReloadStore();
    assert(od_store_begin(3u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    assert(od_store_write(frame, sizeof frame) && od_store_finish(nullptr));
    assert(state(3) == OD_SLOT_VALID);
    const auto raw_before = flash;

    globalConfig.flash_config_count = 1u;
    displayReloadStore();
    expect(od_cmd_app_flash_erase, {FLASH_ERASE_ALL}, {RESP_ACK, CMD_FLASH_ERASE, FLASH_ERASE_ALL});
    assert(state(3) == OD_SLOT_FREE && card.files.count(slot3) == 0u);
    assert(flash == raw_before);
    put(slot3, card_image);

    globalConfig.flash_config_count = 0u;
    displayReloadStore();
    assert(state(3) == OD_SLOT_VALID);
    const unsigned calls_before = call_count;
    expect(od_cmd_app_flash_erase, {FLASH_ERASE_ALL}, {RESP_ACK, CMD_FLASH_ERASE, FLASH_ERASE_ALL});
    assert(state(3) == OD_SLOT_FREE && flash != raw_before);
    assert(call_count == calls_before && card.files.at(slot3).data == card_image);
    idle();
}

#if OD_ESP32_STORE_COEXISTENCE
void coexistence_lifetimes()
{
    setup();
    constexpr uint8_t partition_id = 1;
    constexpr uint8_t socket_id = 2;
    constexpr uint8_t raw_frame[] = {0xa5, 0x5a};
    const auto header = image(raw_frame);
    const uint32_t identity = od_odf_identity_crc(od_span_make(header.data(), OD_ODF_HEADER_SIZE));
    assert(od_imgstore_mount(nullptr, identity, sizeof raw_frame));
    assert(od_imgstore_begin(3u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof raw_frame));
    assert(od_imgstore_write(raw_frame, sizeof raw_frame) && od_imgstore_finish(nullptr));
    od_imgstore_unmount();
    const auto raw_before = flash;

    displayReloadStore();
    od_store_info_t raw = {}, sd = {};
    assert(od_store_esp_status(partition_id, raw) && raw.mounted);
    assert(raw.capacity == partition_size && mounts == 0u && call_count == 0u);

    put(slot3, image());
    assert(od_store_esp_status(socket_id, sd) && sd.mounted);
    assert(intents.size() == 1u && intents.front() == od_sd_mount_intent::ReadOnly);
    idle();

    od_flash_store_wake();
    od_flash_store_wake();
    assert(od_store_esp_status(socket_id, sd) && sd.mounted && owns_bus());
    assert(intents.size() == 2u && intents.back() == od_sd_mount_intent::ReadOnly);
    const unsigned held_mounts = mounts;
    const unsigned held_calls = call_count;
    assert(od_store_esp_status(partition_id, raw) && raw.mounted);
    assert(owns_bus() && mounts == held_mounts && call_count == held_calls);
    od_flash_store_sleep();
    assert(owns_bus());
    od_flash_store_sleep();
    idle();
    assert(od_store_esp_status(partition_id, raw) && raw.mounted);

    constexpr char upload_path[] = "/OD/004.ODF";
    guard_enabled = true;
    assert(od_store_begin(4u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    assert(od_store_write(frame, 1u) && transaction());
    const unsigned upload_mounts = mounts;
    const unsigned upload_calls = call_count;
    assert(od_store_esp_status(partition_id, raw) && raw.mounted);
    assert(od_store_esp_status(socket_id, sd) && sd.mounted && transaction());
    assert(mounts == upload_mounts && call_count == upload_calls);
    inserted = nullptr;
    ++changes;
    od_sd_esp_yield();
    idle();
    assert(card.files.at(upload_path).data[0] == 0u && flash == raw_before);
    assert(od_store_esp_status(partition_id, raw) && raw.mounted);
    assert(od_store_esp_status(socket_id, sd) && !sd.mounted);
    info_unmounted();
    uint8_t pixels[sizeof frame] = {};
    assert(!od_store_read(3u, 0u, pixels, sizeof pixels));
    assert(!od_store_begin(3u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof pixels));
    assert(!od_store_erase(3u) && !od_store_erase_all() && flash == raw_before);

    inserted = &card;
    for (uint32_t magic : {OD_ODF2_MAGIC, OD_ODP2_MAGIC}) {
        const auto file = protected_image(magic, 4u);
        put(slot3, file);
        card.files.at(slot3).read_only = true;
        calls.clear();
        preload();
        assert(Transfer{false}.start() == OD_CMD_NACK);
        assert_file_unchanged(file, true);
        assert(flash == raw_before);
    }

    no_partition = true;
    displayReloadStore();
    assert(od_store_esp_status(partition_id, raw) && !raw.mounted);
    put(slot3, image());
    assert(od_store_read(3u, 0u, pixels, sizeof pixels));
    assert(std::memcmp(pixels, frame, sizeof pixels) == 0 && flash == raw_before);
    idle();

    no_partition = false;
    globalConfig.flash_config_count = 0u;
    displayReloadStore();
    const unsigned inactive_mounts = mounts;
    const unsigned inactive_calls = call_count;
    assert(od_store_read(3u, 0u, pixels, sizeof pixels));
    assert(std::memcmp(pixels, raw_frame, sizeof pixels) == 0 && flash == raw_before);
    assert(mounts == inactive_mounts && call_count == inactive_calls);
    idle();

    // Even matching slot digests cannot preserve panel evidence across a source change.
    const auto refresh = [] {
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && displaySlotPending());
        od_store_slot_t slot;
        assert(od_store_slot(3u, &slot));
        od_slideshow_note_refresh(true, 3u, slot.digest);
        displayDropPendingSlot();
        assert(od_slideshow_cursor() == 3 && od_slideshow_panel_slot() == 3);
    };
    refresh();
    put(slot3, image(raw_frame));
    globalConfig.flash_config_count = 1u;
    displayReloadStore();
    assert(od_store_esp_status(partition_id, raw) && raw.mounted);
    assert(od_slideshow_cursor() == 3 && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    refresh();

    displayReloadStore();
    assert(od_slideshow_cursor() == 3 && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    refresh();

    const unsigned retained_mounts = mounts;
    displayReloadStore(true);
    assert(od_slideshow_cursor() == 3 && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    assert(mounts == retained_mounts && flash == raw_before);
    idle();
}
#endif

void conflict_reload()
{
    for (bool retained : {false, true}) {
        setup();
        const auto file = image();
        put(slot3, file);
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
        displayServicePendingSlot();
        assert(draws == 1 && od_slideshow_panel_slot() == 3);
        if (!retained) {
            od_flash_store_wake();
            assert(od_store_status()->mounted && owns_bus());
            // Config replacement yields the existing SD mount before applying new pins.
            od_sd_esp_yield();
            od_flash_store_sleep();
        }
        idle();

        const auto raw_before = flash;
        const unsigned mounts_before = mounts;
        const unsigned calls_before = call_count;
        globalConfig.flash_configs[1] = globalConfig.flash_configs[0];
        ++globalConfig.flash_configs[1].cs_pin;
        globalConfig.flash_config_count = 2;
        displayReloadStore(retained);
        assert(!owns_bus());
        assert(od_slideshow_cursor() == 3 && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);

        info_unmounted();
        expect(od_cmd_app_flash_list, {}, {255, 0x48});
        expect(od_cmd_app_flash_erase, {255}, {255, 0x49});
        assert(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && !displaySlotPending());
        assert(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
        assert(mounts == mounts_before && call_count == calls_before);
        assert(flash == raw_before && card.files.at(slot3).data == file);

        if (!retained) {
            // Model the physical adapter's refusal to open a conflicting socket.
            card.usable = false;
            flash.front() = 0;
            assert(od_store_esp_erase_partition());
            assert(flash.front() == 0xff && call_count == calls_before);
            assert(card.files.at(slot3).data == file);
            card.usable = true;
            idle();
        }

        globalConfig.flash_config_count = 1;
        displayReloadStore(retained);
        assert(state(3) == OD_SLOT_VALID);
        idle();
    }
}
#endif

od_cmd_result_t config_write()
{
    return command([](const od_cmd_ctx_t *ctx, od_span_t) {
        uint8_t packet = 0x20;
        return handleWriteConfig(ctx, &packet, 1);
    });
}

void sleep_identity_dropped()
{
    enum Drop { Digest, Header, NoSlot, ReadError, MountError, NoCard, OtherCard,
                DetectedRemoval, ColdBoot, ConfigCommit };
    for (const auto drop : {Digest, Header, NoSlot, ReadError, MountError, NoCard, OtherCard,
                            DetectedRemoval, ColdBoot, ConfigCommit}) {
        setup();
        put(slot3, image());
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
        displayServicePendingSlot();
        assert(od_slideshow_panel_slot() == 3);

        Volume replacement = card;
        ++replacement.serial;
        const unsigned before = mounts;
        displayReloadStore(drop != ColdBoot);
        assert(mounts == before);
        switch (drop) {
        case Digest: {
            const uint8_t pixels[] = {0x81, 0x43};
            put(slot3, image(pixels));
            break;
        }
        case Header: card.files.at(slot3).data[0] ^= 1; break;
        case NoSlot: card.files.erase(slot3); break;
        case ReadError: fail_call = call_count + 3; break;  // stat, open, read
        case MountError: card.usable = false; break;
        case NoCard: inserted = nullptr; break;
        case OtherCard: inserted = &replacement; break;
        case DetectedRemoval: ++changes; break;
        case ColdBoot: assert(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE); break;
        case ConfigCommit:
            assert(config_write() == OD_CMD_OK && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
            break;
        }
        (void)od_store_status();
        assert(od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
        assert(od_slideshow_cursor() == 3);
        inserted = &card;
        card.usable = true;
        put(slot3, image());
        assert(od_store_status()->mounted && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
        idle();
    }
}

void reset_store()
{
    setup();
    put(slot3, image());
    put("/OD/007.ODF", {0});
    put("/OD/239.ODF", {1});
    put("/OD/240.ODF", {2});
    put("/OD/NOTES.TXT", {3});
    put("/OD/OWNER.ODM", {4});
    expect(od_cmd_app_flash_preload, {7}, {0, 0x4a, 7});
    const Transfer direct{false};
    assert(direct.start() == OD_CMD_OK);
    assert(config_write() == OD_CMD_NACK);
    assert((replies.back() == Bytes{255, 0x41, OD_ERR_CONFIG_WRITE_BUSY, 0}));
    assert(cfg_saves == 0 && transaction() && card.files.count(slot3));
    od_xfer_reset();
    preload();
    assert(config_write() == OD_CMD_OK && cfg_saves == 1);
    assert(state(3) == OD_SLOT_BAD && card.files.count(slot3));
    assert(direct.start() == OD_CMD_NACK);
    assert((replies.back() == Bytes{255, 0x70, OD_ERR_STORE_FAILED, 0}));
    idle();

    const auto files = card.files;
    const auto preserved = [&]() {
        assert(card.files.size() == files.size());
        for (const auto &[path, file] : files) {
            const auto &actual = card.files.at(path);
            assert(actual.data == file.data && actual.read_only == file.read_only &&
                   actual.directory == file.directory);
        }
    };
    const unsigned before_mounts = mounts, before_calls = call_count;
    for (const bool present : {true, false}) {
        inserted = present ? &card : nullptr;
        flash.fill(0);
        assert(od_store_esp_erase_partition());
        assert(std::all_of(flash.begin(), flash.end(), [](uint8_t v) { return v == 0xff; }));
        assert(mounts == before_mounts && call_count == before_calls);
        preserved();
        idle();
    }
    inserted = &card;
    no_partition = true;
    assert(od_store_esp_erase_partition());
    no_partition = false;
    fail_partition_erase = true;
    assert(!od_store_esp_erase_partition());
    assert(mounts == before_mounts && call_count == before_calls);
    preserved();
    idle();
}

void shutdown_failure()
{
    setup();
    put(slot3, image());
    put("/OD/004.ODF", image());
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    displayServicePendingSlot();
    assert(od_slideshow_panel_slot() == 3);
    fail_finish = true;
    expect(od_cmd_app_flash_erase, {4}, {255, 0x49});
    assert(!card.files.count("/OD/004.ODF") && card.files.count(slot3));
    assert(od_slideshow_cursor() == 3 && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
    idle();

    fail_finish = false;
    put("/OD/005.ODF", image());
    assert(playable(5));

    const Transfer direct{false};
    setup();
    preload();
    assert(direct.start() == OD_CMD_OK && direct.data() == OD_CMD_OK);
    fail_finish = true;
    direct.end(0x74);
    assert(card.files.at(slot3).data == image());
    idle();

    for (bool removed : {false, true}) {
        setup();
        preload();
        assert(direct.start() == OD_CMD_OK && direct.data(true) == OD_CMD_OK);
        const unsigned before = call_count;
        if (removed) inserted = nullptr;
        else fail_call = before + 1u;
        assert(!od_sd_esp_finish() && !od_xfer_active());
        assert(call_count == before + (removed ? 0u : 1u));
        assert(card.files.at(slot3).data[0] == 0);
        idle();
    }
}

void panel_interrupts_upload()
{
    for (const auto transfer : {Transfer{false}, Transfer{true, true}}) {
        setup();
        preload();
        assert(transfer.start() == OD_CMD_OK && transfer.data(true) == OD_CMD_OK);
        initDisplay();
        const bool ended = !od_xfer_active();
        assert(transfer.data() == OD_CMD_NACK);
        assert(command(transfer.pipe ? od_pipe_end : od_xfer_end) == OD_CMD_NACK);
        const uint8_t end_op = transfer.pipe ? 0x82 : 0x72;
        assert((replies.back() == Bytes{255, end_op}));
        assert(ended && boot_draws == 1);
        assert(abandoned_files == 0u && state(3) == OD_SLOT_FREE);
        preload();
        assert(transfer.start() == OD_CMD_OK && transfer.data() == OD_CMD_OK);
        transfer.end(0x73);
        assert(state(3) == OD_SLOT_VALID);
    }
}

void deferred_boot()
{
    for (bool abandon : {false, true}) {
        setup();
        const Transfer direct{false};
        preload();
        assert(direct.start() == OD_CMD_OK && direct.data(true) == OD_CMD_OK);

        bool pending = true;
        displayServiceDeferredStartup(pending);
        assert(pending && boot_draws == 0 && transaction());
        if (abandon) {
            now_ms += 900001;
            checkTransferTimeouts();
            assert(linkOwnerId().who == OWNER_NONE && state(3) == OD_SLOT_FREE);
        } else {
            expect(od_xfer_data, {frame[1]}, {0, 0x71});
            direct.end(0x73);
        }
        displayServiceDeferredStartup(pending);
        assert(!pending && boot_draws == 1);
        displayServiceDeferredStartup(pending);
        assert(boot_draws == 1);
    }

    setup();
    const Transfer direct{false};
    assert(direct.start() == OD_CMD_OK && od_xfer_active() && !od_store_storing());
    bool pending = true;
    displayServiceDeferredStartup(pending);
    assert(pending && boot_draws == 0);
    od_xfer_reset();
    displayServiceDeferredStartup(pending);
    assert(!pending && boot_draws == 1);

    setup();
    pending = true;
    assert(direct.start() == OD_CMD_OK && direct.data() == OD_CMD_OK);
    direct.end(0x73);
    displayServiceDeferredStartup(pending);
    assert(!pending && draws == 1 && boot_draws == 0);
}

void erase_read_only()
{
    setup();
    put(slot3, image());
    expect(od_cmd_app_flash_erase, {255}, {0, 0x49, 255});
    assert(card.files.size() == 1 && card.files.at("/OD").directory);
    idle();

    setup();
    put(slot3, image());
    card.files.at(slot3).read_only = true;
    expect(od_cmd_app_flash_erase, {3}, {0, 0x49, 3});
    assert(state(3) == OD_SLOT_FREE);

    put(slot3, image());
    card.files.at(slot3).read_only = true;
    const Transfer direct{false};
    preload();
    assert(direct.start() == OD_CMD_OK && direct.data() == OD_CMD_OK);
    direct.end(0x73);
    assert(state(3) == OD_SLOT_VALID && !card.files.at(slot3).read_only);

    setup();
    put(slot3, image());
    card.files.at("/OD").read_only = true;
    expect(od_cmd_app_flash_erase, {255}, {0, 0x49, 255});
    assert(card.files.size() == 1 && card.files.at("/OD").read_only);
    idle();

    for (unsigned fail : {0u, 3u, 4u}) { // No failure, f_chmod failure, f_unlink failure.
        setup();
        put(slot3, image());
        put("/OD/007.ODF", image());
        put("/OD/NOTES.TXT", {0x77});
        for (auto &entry : card.files) {
            if (!entry.second.directory) entry.second.read_only = true;
        }
        if (fail != 0u) fail_call = call_count + fail;
        if (fail) {
            expect(od_cmd_app_flash_erase, {255}, {255, 0x49});
        } else {
            expect(od_cmd_app_flash_erase, {255}, {0, 0x49, 255});
        }
        assert(card.files.count(slot3) == (fail ? 1u : 0u));
        if (fail != 0u) assert(card.files.at(slot3).read_only == (fail == 3u));
        assert(!card.files.count("/OD/007.ODF"));
        assert(card.files.at("/OD/NOTES.TXT").read_only);
        idle();
    }
}

void slideshow_heap()
{
    constexpr char slot4[] = "/OD/004.ODF";
    for (bool sd : {false, true}) {
        setup();
        const auto file = image();
        if (sd) {
            put(slot3, file);
            put(slot4, file);
        } else {
            globalConfig.flash_config_count = 0u;
            displayReloadStore();
            for (uint8_t slot : {3u, 4u}) {
                assert(od_store_begin(slot, 8, 2, OD_COLOR_SCHEME_MONO, 1, sizeof frame));
                assert(od_store_write(frame, sizeof frame) && od_store_finish(nullptr));
            }
        }
        const auto nor_before = flash;

        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
        displayServicePendingSlot();
        assert(draws == 1 && od_slideshow_cursor() == 3 && od_slideshow_panel_slot() == 3);
        const unsigned allocated = frame_allocations;

        internal_available = psram_available = 0;
        if (!sd) {
            assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
            displayServicePendingSlot();
            assert(draws == 2 && od_slideshow_panel_slot() == 4 && frame_allocations == 0u);
            continue;
        }
        assert(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
        assert(!displaySlotPending() && draws == 1 && slot_completions == 1);
        assert(od_slideshow_cursor() == 3 && od_slideshow_panel_slot() == 3);
        idle();

        internal_available = sizeof frame;
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
        assert(displaySlotPending() && od_slideshow_cursor() == 4);
        internal_available = 0;
        displayServicePendingSlot();
        assert(!displaySlotPending() && draws == 1 && slot_completions == 2);
        assert(frame_allocations == allocated);
        assert(od_slideshow_cursor() == 4 && od_slideshow_panel_slot() == OD_SLIDESHOW_NONE);
        idle();

        // Resume after the accepted cursor and revisit the missed slot on the next step.
        internal_available = sizeof frame;
        for (uint8_t slot : {3u, 4u}) {
            assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
            assert(od_slideshow_cursor() == slot);
            displayServicePendingSlot();
            assert(od_slideshow_panel_slot() == slot);
        }
        assert(draws == 3 && slot_completions == 4);
        assert(flash == nor_before && card.files.at(slot3).data == file && card.files.at(slot4).data == file);
        idle();
    }
}

void display_heap()
{
    for (bool sd : {false, true}) {
        setup();
        const auto file = image();
        if (sd) {
            put(slot3, file);
        } else {
            globalConfig.flash_config_count = 0u;
            displayReloadStore();
            assert(od_store_begin(3, 8, 2, OD_COLOR_SCHEME_MONO, 1, sizeof frame));
            assert(od_store_write(frame, sizeof frame) && od_store_finish(nullptr));
        }
        const auto nor_before = flash;

        assert(command(od_cmd_app_flash_info) == OD_CMD_OK && replies.back()[2] == 1);
        const auto info = replies.back();
        assert(command(od_cmd_app_flash_list, {3}) == OD_CMD_OK);
        const auto listing = replies.back();
        assert(listing[3] == 3 && listing[4] == OD_SLOT_VALID);

        constexpr uint32_t before_etag = 0x12345678;
        displayed_etag = before_etag;
        internal_available = sizeof frame - 1;
        psram_available = 0;
        expect(od_cmd_app_flash_info, {}, info);
        expect(od_cmd_app_flash_list, {3}, listing);

        if (!sd) {
            const Transfer transfer{false};
            preload();
            assert(transfer.start() == OD_CMD_OK && transfer.data() == OD_CMD_OK);
            transfer.end(0x73);
            expect(od_cmd_app_flash_display, {3}, {0, 0x4b, 3});
            displayServicePendingSlot();
            assert(draws == 1 && od_slideshow_panel_slot() == 3 && frame_allocations == 0u);
            continue;
        }

        for (const auto transfer : {Transfer{false}, Transfer{true}}) {
            preload();
            assert(transfer.start() == OD_CMD_NACK);
            assert((replies.back() == Bytes{255, transfer.start_op(), OD_ERR_STORE_FAILED, 0}));
            assert(od_cmd_flash_take_arm(&owner) == OD_FLASH_ARM_NONE);
            idle();
        }
        expect(od_cmd_app_flash_display, {3}, {255, 0x4b});
        assert(!displaySlotPending() && slot_completions == 0);

        // Low memory at service discards the accepted request once.
        internal_available = sizeof frame;
        expect(od_cmd_app_flash_display, {3}, {0, 0x4b, 3});
        assert(displaySlotPending());
        internal_available = sizeof frame - 1;
        expect(od_cmd_app_flash_display, {3}, {255, 0x4b});
        assert(displaySlotPending());
        displayServicePendingSlot();
        assert(!displaySlotPending() && slot_completions == 1 && frame_allocations == 0);
        assert(draws == 0 && draw_starts == 0 && displayed_etag == before_etag && !display_active);
        assert(flash == nor_before && card.files.at(slot3).data == file);
        expect(od_cmd_app_flash_info, {}, info);
        expect(od_cmd_app_flash_list, {3}, listing);
        idle();

        // An ordinary upload and draw can use internal RAM on a board without PSRAM.
        internal_available = sizeof frame;
        displayServicePendingSlot();
        assert(draws == 0 && slot_completions == 1);
        const Transfer transfer{false};
        preload();
        assert(transfer.start() == OD_CMD_OK && transfer.data() == OD_CMD_OK);
        transfer.end(0x73);
        expect(od_cmd_app_flash_display, {3}, {0, 0x4b, 3});
        displayServicePendingSlot();
        assert(draws == 1 && draw_starts == 1 && slot_completions == 2 && !displaySlotPending());
        assert(od_slideshow_panel_slot() == 3);
        idle();
    }

    // An ordinary 192,000-byte frame still enumerates with a 64 KiB PSRAM block.
    setup();
    auto &display = globalConfig.displays[0];
    display.pixel_width = 1600;
    display.pixel_height = 960;
    constexpr size_t large_frame_size = 192000;
    Bytes file(OD_ODF_HEADER_SIZE + large_frame_size, 0x15);
    assert(od_odf_build(&display,
                        od_config_store_crc32(file.data() + OD_ODF_HEADER_SIZE, large_frame_size),
                        od_mut_span_make(file.data(), OD_ODF_HEADER_SIZE)));
    put(slot3, file);
    internal_available = 0;
    psram_available = 64 * 1024;
    displayReloadStore();

    assert(command(od_cmd_app_flash_info) == OD_CMD_OK && replies.back()[2] == 1);
    list_valid_slot3();
    preload();
    expect(od_xfer_direct_start, {}, {255, 0x70, OD_ERR_STORE_FAILED, 0});
    expect(od_cmd_app_flash_display, {3}, {255, 0x4b});
    assert(!displaySlotPending() && draw_starts == 0 && frame_allocations == 0);
    assert(card.files.at(slot3).data == file);
    idle();
}

} // namespace

#if OD_CAP_STORE_DISPLAY
namespace {
bool qualified_bound;
unsigned upload_invalidations, transfer_replacements;
Volume *swap_to;
bool swap_armed;
// The partition has evidence of its own: the ordered cases play it beside the card.
bool raw_media;

const od_store_binding_t *socket_binding()
{
    return od_store_registry_find(od_store_esp_registry(), OD_STORE_ESP_SOCKET_ID);
}

od_store_inventory_snapshot_t socket_snapshot()
{
    od_store_inventory_snapshot_t out = {};
    assert(od_store_inventory_app_snapshot(socket_binding(), &out) == 0u);
    return out;
}

void qualified_setup()
{
    setup();
    guard_enabled = true;
    card.cid = 0xa;
    put(slot3, image());
    qualified_bound = false;
    upload_invalidations = transfer_replacements = 0u;
    const auto before = socket_snapshot();
    assert(before.state == OD_STORE_STATE_READ_ONLY);
    uint64_t proof = 0u;
    bool uncertain = true;
    expect(od_cmd_app_flash_preload, {3}, {0, 0x4a, 3});
    od_xfer_reset();
    assert(od_store_adopt(socket_binding(), before.proof, true, true, &proof, &uncertain) == 0u);
    assert(socket_snapshot().state == OD_STORE_STATE_AVAILABLE);
    // The card now carries this device's mark: legacy PRELOAD needs the claimed, protected session.
    expect(od_cmd_app_flash_preload, {3}, {0, 0x4a, RESP_AUTH_REQUIRED});
    session_protected = true;
    idle();
}

void qualified_legacy_owner()
{
    qualified_setup();
    card.files.at(OD_STORE_MARK_FILE).fail_disk_read = true;
    preload();
    fail_remount = true;
    expect(od_cmd_app_flash_erase, {3}, {255, 0x49});
    assert(Transfer{false}.start() == OD_CMD_NACK && card.files.at(slot3).data == image());
    fail_remount = false;
    expect(od_cmd_app_flash_erase, {3}, {0, 0x49, 3});
    assert(!card.files.count(slot3));
    idle();

    for (bool all : {false, true}) {
        qualified_setup();
        card.files.at(OD_STORE_MARK_FILE).fail_read = true;
        session_protected = false;
        const uint8_t slot = all ? 0xffu : 3u;
        expect(od_cmd_app_flash_erase, {slot}, {0, 0x49, RESP_AUTH_REQUIRED});
        assert(card.files.at(slot3).data == image() && intents.back() == od_sd_mount_intent::Modify);
        expect(od_cmd_app_flash_preload, {3}, {0, 0x4a, RESP_AUTH_REQUIRED});
        session_protected = true;
        expect(od_cmd_app_flash_erase, {slot}, {0, 0x49, slot});
        assert(!card.files.count(slot3) && card.files.count(OD_STORE_MARK_FILE) == 1u);
        idle();
    }

    for (const Transfer transfer : {Transfer{false}, Transfer{true, true}}) {
        qualified_setup();
        card.files.at(OD_STORE_MARK_FILE).fail_read = true;
        preload();
        session_protected = false;
        assert(transfer.start() == OD_CMD_NACK && intents.back() == od_sd_mount_intent::Upload);
        assert((replies.back() == Bytes{255, transfer.start_op(), OD_ERR_STORE_FAILED, 0}));
        assert(card.files.at(slot3).data == image() && !transaction());
        session_protected = true;
        preload();
        assert(transfer.start() == OD_CMD_OK && transfer.data() == OD_CMD_OK);
        transfer.end(0x73u);
        assert(state(3u) == OD_SLOT_VALID && card.files.count(OD_STORE_MARK_FILE) == 1u);
        idle();
    }
}

uint8_t queue_display(uint8_t slot)
{
    const auto snapshot = socket_snapshot();
    assert(od_store_inventory_app_open(socket_binding(), snapshot.proof) == 0u);
    od_store_slot_t meta = {};
    assert(od_store_inventory_app_slot(slot, &meta) && meta.state == OD_SLOT_VALID);
    assert(od_store_inventory_app_close() == 0u);
    od_store_display_request_t request = {};
    const uint8_t error =
        od_store_display_admit(socket_binding(), &snapshot, slot, meta.digest, 0u, 64u, &request);
    if (error == 0u) od_store_display_queue(&request);
    return error;
}

// A qualified SD image reaches the glass through the display worker.
void qualified_display()
{
    qualified_setup();
    static unsigned headers;
    headers = 0;
    on_header_read = [] { ++headers; };
    assert(queue_display(3u) == 0u && displaySlotPending());
    on_header_read = nullptr;
    assert(headers == 2u); // fixture lookup and admission
    displayServicePendingSlot();
    od_store_display_identity_t glass = {};
    assert(draws == 1u && !displaySlotPending());
    assert(od_store_display_glass(&glass) && glass.ref.slot == 3u);
    idle();
}

// A card swapped for one with identical slot files between detect polls, after the frame was
// staged and the card handed to the panel: the worker's reread mounts the other card, sees its
// card ID and draws nothing.
void qualified_display_swap()
{
    qualified_setup();
    static Volume other;
    other = card;
    other.cid = 0xb;
    swap_to = &other;
    swap_armed = false;
    latch_unavailable = true;
    const uint64_t proof = socket_snapshot().proof;
    const unsigned changes_before = changes;
    assert(queue_display(3u) == 0u);
    on_payload_read = [] { swap_armed = true; };
    on_mount = [] {
        if (swap_armed) {
            inserted = swap_to;
            swap_armed = false;
        }
    };
    displayServicePendingSlot();
    on_payload_read = nullptr;
    on_mount = nullptr;
    od_store_display_identity_t glass = {};
    assert(changes == changes_before && inserted == &other);
    assert(draws == 0u && !od_store_display_glass(&glass) && !displaySlotPending());
    assert(socket_snapshot().proof != proof);
    idle();
}

// A removal the detect poll saw while the panel was written, even with the same card back in its
// socket, and a card pulled between polls: either one holds the refresh back.
void qualified_draw_removal()
{
    qualified_setup();
    assert(queue_display(3u) == 0u);
    on_tick_wait = [] { ++changes; };
    displayServicePendingSlot();
    on_tick_wait = nullptr;
    od_store_display_identity_t glass = {};
    assert(draws == 0u && !od_store_display_glass(&glass) && !displaySlotPending());
    idle();

    assert(queue_display(3u) == 0u);
    static Volume *held;
    held = inserted;
    on_tick_wait = [] { inserted = nullptr; };
    displayServicePendingSlot();
    on_tick_wait = nullptr;
    inserted = held;
    assert(draws == 0u && !od_store_display_glass(&glass));
    idle();
}

// A card swapped for one with identical files while the panel data is uploaded, with no detect poll
// in between: the removal latch armed before the lease's first mount holds the refresh back.
// Without a latch-capable pin the card is still drawn, on the card ID and detect samples alone.
void qualified_draw_latch()
{
    qualified_setup();
    static Volume other;
    other = card;
    other.cid = card.cid;
    swap_to = &other;
    const unsigned before = changes;
    assert(queue_display(3u) == 0u);
    on_tick_wait = [] {
        inserted = swap_to;
        latch_edge = true;
    };
    displayServicePendingSlot();
    on_tick_wait = nullptr;
    od_store_display_identity_t glass = {};
    assert(changes == before && draws == 0u && !od_store_display_glass(&glass) && !latch_armed);
    inserted = &card;
    idle();

    assert(queue_display(3u) == 0u);
    displayServicePendingSlot();
    assert(draws == 1u && od_store_display_glass(&glass) && latch_arms != 0u && !lease_open);
    idle();

    latch_unavailable = true;
    const unsigned arms = latch_arms;
    assert(queue_display(3u) == 0u);
    displayServicePendingSlot();
    assert(draws == 2u && latch_arms == arms && !lease_open);
    idle();
}

void start_qualified_upload()
{
    const auto snapshot = socket_snapshot();
    od_store_write_lease_t lease = {};
    assert(od_store_write_app_acquire(socket_binding(), snapshot.proof, &lease) == 0u);
    assert(od_store_write_app_open(4u, sizeof frame) == 0u);
    assert(od_store_write_app_write(od_span_make(frame, 1u)));
    qualified_bound = true;
}

void end_qualified_upload()
{
    qualified_bound = false;
    od_store_write_app_release(false, true);
}

// A card lost under a bound qualified upload ends that upload through its lease; the legacy
// upload is still replaced.
void qualified_upload_lost()
{
    qualified_setup();
    start_qualified_upload();
    inserted = nullptr;
    ++changes;
    now_ms += 2000u;
    checkTransferTimeouts();
    assert(upload_invalidations == 1u && transfer_replacements == 0u);
    end_qualified_upload();
    assert(!owns_bus());

    inserted = &card;
    preload();
    assert(od_store_begin(4u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    assert(od_store_write(frame, 1u));
    inserted = nullptr;
    ++changes;
    now_ms += 2000u;
    checkTransferTimeouts();
    assert(upload_invalidations == 1u && transfer_replacements == 1u);
    inserted = &card;
    idle();
}

// A card upload that cannot open because the card is full fails as I/O on the card still proven:
// the lease stays current and the card stays mounted until the lease ends.
void qualified_open_failure()
{
    qualified_setup();
    size_t used = 0u;
    for (const auto &entry : card.files) used += entry.second.data.size();
    card.writable = used + OD_ODF_HEADER_SIZE + sizeof frame - 1u;
    od_store_write_lease_t lease = {};
    assert(od_store_write_app_acquire(socket_binding(), socket_snapshot().proof, &lease) == 0u);
    assert(od_store_write_app_open(4u, sizeof frame) == OD_ERR_STORE_IO);
    assert(od_store_write_app_current() && owns_bus());
    od_store_write_app_release(true, false);
    assert(!card.files.count("/OD/004.ODF"));
    idle();

    card.writable = std::numeric_limits<size_t>::max();
    start_qualified_upload();
    end_qualified_upload();
    idle();
}

// Clearing the panel transfer leaves a bound qualified upload to its lease.
void qualified_xfer_clear()
{
    qualified_setup();
    start_qualified_upload();
    displayXferClear(true);
    assert(od_cardstore_storing() && owns_bus());
    end_qualified_upload();
    assert(!od_cardstore_storing() && !owns_bus());

    preload();
    assert(od_store_begin(4u, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    displayXferClear(true);
    assert(!od_store_storing());
    idle();
}

#if OD_STORE_ORDERED_NAV
std::vector<uint8_t> preference_record, cursor_record;
bool preference_present, cursor_present, cursor_write_fails, cursor_read_fails, cursor_erase_fails;
unsigned cursor_writes, cursor_erases;
constexpr char slot5[] = "/OD/005.ODF";
constexpr uint8_t partition_id = OD_STORE_ESP_PARTITION_ID;
constexpr uint8_t socket_id = OD_STORE_ESP_SOCKET_ID;

const od_store_binding_t *partition_binding()
{
    return od_store_registry_find(od_store_esp_registry(), partition_id);
}

od_store_inventory_snapshot_t cached(const od_store_binding_t *binding)
{
    od_store_inventory_snapshot_t out = {};
    assert(od_store_inventory_app_cached_snapshot(binding, &out) == 0u);
    return out;
}

void raw_image(uint8_t slot)
{
    const auto header = image();
    const uint32_t identity = od_odf_identity_crc(od_span_make(header.data(), OD_ODF_HEADER_SIZE));
    assert(od_imgstore_mount(nullptr, identity, sizeof frame));
    assert(od_imgstore_begin(slot, 8u, 2u, OD_COLOR_SCHEME_MONO, 1u, sizeof frame));
    assert(od_imgstore_write(frame, sizeof frame) && od_imgstore_finish(nullptr));
    od_imgstore_unmount();
}

void set_sources(uint8_t mode, std::initializer_list<uint8_t> ids)
{
    od_slideshow_preference_t preference = {mode, static_cast<uint8_t>(ids.size()), {}};
    std::copy(ids.begin(), ids.end(), preference.ids);
    assert(od_slideshow_sources_set(&preference) == 0u);
}

// The incarnation is issued only under a read hold of an adopted store.
uint64_t incarnation(const od_store_binding_t *binding)
{
    const uint64_t proof = cached(binding).proof;
    assert(od_slideshow_app_incarnation(binding, proof) == 0u);
    assert(od_store_inventory_app_open(binding, proof) == 0u);
    const uint64_t nonce = od_slideshow_app_incarnation(binding, proof);
    assert(od_slideshow_app_incarnation(binding, proof + 1u) == 0u);
    assert(od_store_inventory_app_close() == 0u);
    return nonce;
}

// Partition slots 0 and 3, then card slots 3 and 5, both stores adopted, the partition first.
void ordered_setup(bool single_flash_image = false)
{
    qualified_setup();
    put(slot5, image());
    preference_record.clear();
    cursor_record.clear();
    preference_present = cursor_present = cursor_write_fails = cursor_read_fails = cursor_erase_fails = false;
    cursor_writes = cursor_erases = 0u;
    insertions = 0u;
    raw_image(0u);
    if (!single_flash_image) raw_image(3u);
    raw_media = true;
    displayReloadStore();
    od_store_inventory_snapshot_t raw = {};
    assert(od_store_inventory_app_snapshot(partition_binding(), &raw) == 0u);
    assert(raw.state == OD_STORE_STATE_READ_ONLY && incarnation(partition_binding()) == 0u);
    uint64_t proof = 0u;
    bool uncertain = true;
    assert(od_store_adopt(partition_binding(), raw.proof, true, true, &proof, &uncertain) == 0u);
    assert(cached(partition_binding()).state == OD_STORE_STATE_AVAILABLE);
    assert(incarnation(partition_binding()) != 0u && incarnation(socket_binding()) != 0u);
    set_sources(OD_SLIDESHOW_MODE_ORDERED, {partition_id, socket_id});
    idle();
}

bool on_glass(uint8_t store, uint8_t slot)
{
    od_store_display_identity_t glass = {};
    return od_store_display_glass(&glass) && glass.ref.store_id == store && glass.ref.slot == slot;
}

bool glass_known()
{
    od_store_display_identity_t glass = {};
    return od_store_display_glass(&glass);
}

// One accepted step and its successful refresh.
void step(uint8_t effect, uint8_t store, uint8_t slot)
{
    const unsigned before = draws;
    assert(od_slideshow_step(effect) && od_store_display_pending());
    displayServicePendingSlot();
    assert(draws == before + 1u && !displaySlotPending() && on_glass(store, slot));
    idle();
}

// NEXT and PREV walk both stores in preference order and wrap; reordering the preference keeps
// the cursor. Navigation reads cached evidence only.
void ordered_mixed()
{
    ordered_setup();
    const unsigned before = mounts;
    assert(cached(socket_binding()).proof != 0u && mounts == before);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 5u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_PREV, socket_id, 5u);
    step(OD_ACTION_EFF_DISPLAY_PREV, socket_id, 3u);

    set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id, partition_id});
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 5u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);

    set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id});
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 5u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);

    // An action-only save preserves the reported image and the next position.
    const auto proof = cached(socket_binding()).proof;
    displayReloadStore();
    od_slideshow_status_t status = {};
    assert(od_slideshow_sources_app_snapshot(&status) == 0u);
    assert(status.glass.proof == proof && status.glass.ref.store_id == socket_id && status.glass.ref.slot == 3u);
    now_ms += 1000u;
    od_store_qualified_esp_poll(now_ms);
    assert(on_glass(socket_id, 3u));
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 5u);

    // A config reload that changes the socket retires the card; the next poll qualifies it again.
    od_store_qualified_esp_reload(nullptr);
    displayReloadStore();
    assert(!glass_known());
    assert(cached(socket_binding()).proof == 0u);
    now_ms += 1000u;
    od_store_qualified_esp_poll(now_ms);
    assert(cached(socket_binding()).proof != 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);

    globalConfig.displays[0].pixel_width *= 2u;
    displayReloadStore();
    assert(!glass_known());
}

// One SHUFFLE round shows each image of both stores once, and the next round never starts with
// the image on the glass.
void ordered_shuffle()
{
    ordered_setup();
    random_seed = 1u;
    std::set<std::pair<uint8_t, uint8_t>> seen;
    od_store_display_identity_t glass = {};
    for (unsigned i = 0u; i < 4u; ++i) {
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE));
        displayServicePendingSlot();
        assert(od_store_display_glass(&glass));
        seen.emplace(glass.ref.store_id, glass.ref.slot);
        idle();
    }
    const std::set<std::pair<uint8_t, uint8_t>> all = {
        {partition_id, 0u}, {partition_id, 3u}, {socket_id, 3u}, {socket_id, 5u}};
    assert(seen == all && draws == 4u);
    const auto last = glass;
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE));
    displayServicePendingSlot();
    assert(od_store_display_glass(&glass) && !od_store_display_identity_equal(&glass, &last));
    idle();
    od_slideshow_retained_t saved;
    assert(od_slideshow_save_qualified(&saved));
    const auto &winner = saved.round[glass.ref.store_id == partition_id ? 0 : 1];
    for (const auto &round : saved.round) {
        for (unsigned i = 0; i < OD_FLASH_SLOT_COUNT_MAX; ++i) {
            const bool picked = &round == &winner && i == glass.ref.slot;
            assert((round.shown[i] != 0u) == picked);
        }
    }
}

std::vector<uint32_t> shuffle_words;

void ordered_pick()
{
    // Every pair of ranks for {valid, invalid, valid}, then two survivors.
    unsigned first = 0u;
    for (uint32_t rank : {1u, 0x80000000u, UINT32_MAX}) {
        for (uint32_t retry : {1u, UINT32_MAX}) {
            ordered_setup();
            set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id});
            put("/OD/004.ODF", image());
            card.files.at("/OD/004.ODF").data[0] ^= 1u;
            shuffle_words = {rank, retry};
            const unsigned before = mounts;
            calls.clear();
            assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE));
            assert(mounts == before + 1u && !owns_bus());
            assert(std::count(calls.begin(), calls.end(), "opendir") == 1);
            // One header per pick, including any rejected header.
            assert(std::count(calls.begin(), calls.end(), "open") == (rank == 0x80000000u ? 2 : 1));
            assert(shuffle_words.size() == (rank == 0x80000000u ? 0u : 1u));
            shuffle_words.clear();
            displayServicePendingSlot();
            assert(on_glass(socket_id, 3u) || on_glass(socket_id, 5u));
            first += on_glass(socket_id, 3u);
            idle();
        }
    }
    assert(first == 3u);
}

void ordered_glass()
{
    ordered_setup();
    set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id});
    step(OD_ACTION_EFF_DISPLAY_SHUFFLE, socket_id, 3u);
    card.files.erase(slot5);
    assert(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE) && on_glass(socket_id, 3u));
    card.files.erase(slot3);
    assert(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE) && !glass_known());
    od_slideshow_retained_t saved;
    assert(od_slideshow_save_qualified(&saved) && saved.round[0].shown[3] != 0u);
    put(slot5, image());
    step(OD_ACTION_EFF_DISPLAY_SHUFFLE, socket_id, 5u);
    assert(od_slideshow_save_qualified(&saved) && saved.round[0].shown[3] == 0u);
    card.files.at(slot5).fail_read = true;
    assert(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE) && !glass_known());
}

void ordered_bad_run()
{
    unsigned relist = 0u;
    // With ten files an invalid header breaks the run one pick after the relist.
    for (unsigned bad : {4u, 4u, 8u, 10u}) {
        const bool fail_relist = bad == 4u && relist != 0u;
        ordered_setup();
        set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id, partition_id});
        const auto proof = cached(socket_binding()).proof;
        od_slideshow_retained_t prior;
        if (bad >= 8u) {
            shuffle_words = {UINT32_MAX};
            step(OD_ACTION_EFF_DISPLAY_SHUFFLE, partition_id, 3u);
            assert(od_slideshow_save_qualified(&prior) && prior.round[1].shown[3] != 0u);
        }
        for (unsigned i = 0; i < bad; ++i) {
            char name[] = "/OD/000.ODF";
            name[6] += i;
            put(name, image());
            if (bad == 10u && i == 5u) card.files.at(name).data[0] ^= 1u;
            else card.files.at(name).fail_disk_read = true;
        }
        put("/OD/010.ODF", image());
        shuffle_words.assign(11u, 1u);
        calls.clear();
        if (fail_relist) fail_call = call_count + relist;
        const unsigned before = mounts;
        const bool accepted = od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE);
        assert(mounts == before + 1u && !owns_bus() && cached(socket_binding()).proof == proof);
        assert(std::count(calls.begin(), calls.end(), "opendir") == 2);
        if (fail_relist) {
            assert(accepted && calls.back() == "opendir");
            shuffle_words.clear();
            displayServicePendingSlot();
            assert(on_glass(partition_id, 0u));
            idle();
            continue;
        }
        const auto second = std::find(calls.rbegin(), calls.rend(), "opendir");
        relist = calls.size() - (second - calls.rbegin());
        assert(std::count(calls.begin(), calls.end(), "open") == (bad == 10u ? 10 : (bad == 4u ? 5 : 8)));
        assert(accepted == (bad == 4u) && od_store_display_pending() == accepted);
        shuffle_words.clear();
        if (accepted) {
            displayServicePendingSlot();
            assert(on_glass(socket_id, 5u));
        } else {
            od_slideshow_retained_t saved;
            assert(od_slideshow_save_qualified(&saved));
            for (unsigned i = 0; i < OD_STORE_SLIDESHOW_CAPACITY; ++i) {
                assert(std::memcmp(saved.round[i].shown, prior.round[i].shown, sizeof saved.round[i].shown) == 0);
            }
        }
        idle();
    }
}

void ordered_list_failure()
{
    ordered_setup();
    set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id});
    calls.clear();
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE));
    const auto closed = std::find(calls.begin(), calls.end(), "closedir");
    assert(closed != calls.end());
    const unsigned close_call = closed - calls.begin() + 1u;
    const auto file_close = std::find(closed, calls.end(), "close");
    assert(file_close != calls.end());
    const unsigned file_close_call = file_close - calls.begin() + 1u;
    displayServicePendingSlot();
    idle();

    ordered_setup();
    set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id});
    const auto proof = cached(socket_binding()).proof;
    const unsigned before = mounts;
    fail_call = call_count + file_close_call;
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE));
    assert(mounts == before + 2u && cached(socket_binding()).proof == proof);
    displayServicePendingSlot();
    assert(on_glass(socket_id, 5u));
    idle();

    for (unsigned failure : {close_call - 1u, close_call}) {
        ordered_setup();
        set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id, partition_id});
        fail_call = call_count + failure;
        step(OD_ACTION_EFF_DISPLAY_SHUFFLE, partition_id, 0u);
    }
    // Keep a marked flash cursor on glass without a second flash picture to fall back to.
    ordered_setup(true);
    shuffle_words = {1u};
    step(OD_ACTION_EFF_DISPLAY_SHUFFLE, partition_id, 0u);
    fail_finish = true;
    assert(!od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE) && !od_store_display_pending());
    od_slideshow_retained_t saved;
    assert(od_slideshow_save_qualified(&saved));
    assert(saved.cursor.incarnation != 0u && saved.cursor.ref.store_id == partition_id && saved.cursor.ref.slot == 0u);
    assert(saved.depth == 0u && saved.round[0].shown[0] && saved.round[1].incarnation == 0u);
    idle();
}

// A removal the detect pin saw skips the card from the next step; a detected insertion brings the
// card back once the panel lets it be read. A card pulled between polls is passed over by the first
// step that reaches it, and later steps skip it. A different card has no adoption and is skipped.
void ordered_removal()
{
    ordered_setup();
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);

    inserted = nullptr;
    ++changes;
    od_store_qualified_esp_poll(now_ms);
    assert(cached(socket_binding()).proof == 0u && !glass_known());
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);

    inserted = &card;
    ++insertions;
    panel_warm = true;
    od_store_qualified_esp_poll(now_ms);
    assert(cached(socket_binding()).proof == 0u);
    panel_warm = false;
    now_ms += 999u;
    od_store_qualified_esp_poll(now_ms);
    assert(cached(socket_binding()).proof == 0u);
    now_ms += 1u;
    od_store_qualified_esp_poll(now_ms);
    const auto again = cached(socket_binding());
    assert(again.proof != 0u && (again.flags & OD_STORE_FLAG_ADOPTED) != 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);

    inserted = nullptr;
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    assert(cached(socket_binding()).proof == 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);

    static Volume other;
    other = card;
    other.cid = 0xb;
    inserted = &other;
    ++insertions;
    od_store_qualified_esp_poll(now_ms);
    const auto foreign = cached(socket_binding());
    assert(foreign.proof != 0u && (foreign.flags & OD_STORE_FLAG_ADOPTED) == 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
    inserted = &card;
    idle();
}

// One failed access drops the proof of a card that never left the socket. The poll asks such a card
// again, once a minute while it keeps failing; an empty socket is left to the detect pin.
void ordered_card_error()
{
    const auto poll = [](uint32_t ms) {
        now_ms += ms;
        od_store_qualified_esp_poll(now_ms);
        idle();
    };
    ordered_setup();
    poll(60000u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);

    card.usable = false;
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    assert(cached(socket_binding()).proof == 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
    poll(60000u);
    assert(cached(socket_binding()).state == OD_STORE_STATE_UNKNOWN);
    card.usable = true;
    unsigned before = mounts;
    poll(59999u);
    assert(mounts == before && cached(socket_binding()).proof == 0u);
    poll(1u);
    assert(mounts == before + 1u && cached(socket_binding()).proof != 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);

    inserted = nullptr;
    ++changes;
    poll(60000u);
    assert(cached(socket_binding()).state == OD_STORE_STATE_ABSENT);
    before = mounts;
    poll(60000u);
    assert(mounts == before);

    // The check of a card just put in reads everything but the mark that adopts it. The next one is
    // due while the panel is powered and waits for it.
    inserted = &card;
    ++insertions;
    card.files.at(OD_STORE_MARK_FILE).fail_read = true;
    poll(0u);
    assert(cached(socket_binding()).state == OD_STORE_STATE_READ_ONLY);
    card.files.at(OD_STORE_MARK_FILE).fail_read = false;
    panel_warm = true;
    poll(60000u);
    assert(cached(socket_binding()).state == OD_STORE_STATE_READ_ONLY);
    panel_warm = false;
    poll(1000u);
    assert(cached(socket_binding()).state == OD_STORE_STATE_AVAILABLE);
    before = mounts;
    poll(60000u);
    assert(mounts == before);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
}

void ordered_files()
{
    ordered_setup();
    const auto proof = cached(socket_binding()).proof;
    assert(od_store_inventory_app_open(socket_binding(), proof) == 0u);
    calls.clear();
    od_store_slot_t slot;
    card.files.at(slot3).directory = true;
    assert(od_store_display_app_slot(3u, &slot) && slot.state == OD_SLOT_FREE);
    put(slot3, {1u});
    assert(od_store_display_app_slot(3u, &slot) && slot.state == OD_SLOT_BAD);
    assert((calls == std::vector<std::string>{"open", "open", "close"}));
    assert(od_store_inventory_app_close() == 0u);
    idle();
}

void ordered_mounts()
{
    for (bool no_pin : {false, true}) {
        ordered_setup();
        set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id});
        latch_unavailable = no_pin;
        for (auto effect : {OD_ACTION_EFF_DISPLAY_NEXT, OD_ACTION_EFF_DISPLAY_NEXT,
                            OD_ACTION_EFF_DISPLAY_PREV, OD_ACTION_EFF_DISPLAY_SHUFFLE}) {
            const unsigned before = mounts;
            const unsigned shown = draws;
            static unsigned headers;
            headers = 0;
            on_header_read = [] { ++headers; };
            calls.clear();
            assert(od_slideshow_step(effect));
            displayServicePendingSlot();
            assert(draws == shown + 1u && !owns_bus() && !lease_open);
            assert(mounts == before + (no_pin ? 3u : 2u));
            on_header_read = nullptr;
            // Search, admission to the draw, staging and an optional late read.
            assert(headers == (no_pin ? 4u : 3u) + (effect == OD_ACTION_EFF_DISPLAY_SHUFFLE));
            assert(std::count(calls.begin(), calls.end(), "stat") == 1); // ownership mark
            idle();
        }
    }
}

void ordered_recheck()
{
    for (unsigned fault = 0; fault < 7u; ++fault) {
        ordered_setup();
        set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id});
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
        Volume other = card;
        ++other.cid;
        swap_to = &other;
        switch (fault) {
        case 0: on_payload_read = [] { latch_edge = true; }; break;
        case 1: on_payload_read = [] { inserted = swap_to; latch_edge = true; }; break;
        case 2: on_panel_write = [] { latch_edge = true; }; break;
        case 3: on_panel_write = [] { inserted = swap_to; latch_edge = true; }; break;
        case 4: on_payload_read = [] { globalConfig.displays[0].pixel_width = 7u; }; break;
        case 5: on_payload_read = [] { internal_available = psram_available = 0u; }; break;
        case 6: card.files.at(slot3).data.back() ^= 1u; break;
        }
        displayServicePendingSlot();
        assert(!draws && !owns_bus() && !lease_open && !displaySlotPending());
        assert(draw_starts == (fault == 2u || fault == 3u ? 1u : 0u));
        inserted = &card;
        idle();
    }

    // Change replay eligibility after the payload read, without a connection
    // admission that would independently cancel a queued WAKE action.
    ordered_setup();
    set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id});
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    on_tick_wait = [] { action_stats.last_trigger = OD_ACTION_TRIG_WAKE; };
    WakeActions::serviceActions(now_ms);
    on_tick_wait = nullptr;
    assert(action_stats.last_trigger == OD_ACTION_TRIG_WAKE);
    assert(draw_starts == 0u && !draws && !displaySlotPending());
    idle();
}

void ordered_draw_open()
{
    enum class Fault { Absent, Failed, Busy, Swap, Layout, Missing, Replaced, Unreadable, Edge };
    for (auto fault : {Fault::Absent, Fault::Failed, Fault::Busy, Fault::Swap, Fault::Layout,
                       Fault::Missing, Fault::Replaced, Fault::Unreadable, Fault::Edge}) {
        ordered_setup();
        set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id});
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
        const auto before = cached(socket_binding());
        const auto proof = before.proof;
        const unsigned arms = latch_arms;
        switch (fault) {
        case Fault::Absent: inserted = nullptr; break;
        case Fault::Failed: card.usable = false; break;
        case Fault::Busy: {
            panel_warm = true;
            od_store_inventory_snapshot_t snapshot = {};
            assert(od_store_display_app_open(socket_binding(), proof, &snapshot) == OD_ERR_STORE_BUSY);
            break;
        }
        case Fault::Swap: ++card.cid; break;
        case Fault::Layout: ++card.serial; break;
        case Fault::Missing: card.files.erase(OD_STORE_MARK_FILE); break;
        case Fault::Replaced: {
            auto &bytes = card.files.at(OD_STORE_MARK_FILE).data;
            od_store_mark_t mark;
            assert(od_store_mark_file(bytes.data(), bytes.size(), &mark));
            ++mark.nonce;
            od_store_mark_encode(&mark, bytes.data());
            break;
        }
        case Fault::Unreadable: card.files.at(OD_STORE_MARK_FILE).fail_disk_read = true; break;
        case Fault::Edge: on_mount = [] { assert(latch_armed); latch_edge = true; }; break;
        }
        displayServicePendingSlot();
        on_mount = nullptr;
        panel_warm = false;
        assert(!draws && !displaySlotPending() && !owns_bus() && !lease_open);
        const auto now = cached(socket_binding());
        if (fault == Fault::Busy) {
            assert(now.proof == proof && now.state == before.state && now.flags == before.flags);
            assert(latch_arms == arms);
        } else if (fault == Fault::Absent) assert(!now.proof && now.state == OD_STORE_STATE_ABSENT);
        else if (fault == Fault::Failed) assert(!now.proof && now.state == OD_STORE_STATE_UNKNOWN);
        else if (fault == Fault::Replaced) assert(now.proof != proof && now.state == OD_STORE_STATE_AVAILABLE);
        else if (fault == Fault::Edge) assert(!now.proof);
        else assert(now.proof && now.proof != proof && now.state == OD_STORE_STATE_READ_ONLY);
        idle();
    }
}

// A quick swap that no poll of the detect pin saw: the step that reaches the socket finds another
// card and goes past it, and the next poll asks that one.
void ordered_swap()
{
    ordered_setup();
    now_ms += 1000u;
    od_store_qualified_esp_poll(now_ms);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);

    Volume other = card;
    other.cid = 0xb;
    inserted = &other;
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    assert(cached(socket_binding()).proof == 0u);
    now_ms += 1000u;
    od_store_qualified_esp_poll(now_ms);
    assert(cached(socket_binding()).proof != 0u);
    inserted = &card;
    idle();
}

// A connection admitted before a WAKE refresh reads its image, while it does, or after the panel
// was written cancels the refresh. The step is done and the cursor stays where the queue put it.
void ordered_wake_cancel()
{
    enum class Phase { Before, Load, Write };
    static bool brief;
    static constexpr auto admit = [] {
        assert(linkOwnerId().who == OWNER_NONE);
        const LinkId owner = {OWNER_BLE, 2u, linkNextEpoch()};
        assert(linkClaim(owner));
        if (brief) linkRelease(owner);
    };
    for (const auto phase : {Phase::Before, Phase::Load, Phase::Write}) {
        const bool load = phase != Phase::Write;
        for (const bool short_link : {false, true}) {
            ordered_setup();
            step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
            step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
            linkRelease(linkOwnerId());
            brief = short_link;
            WakeActions wake;
            wake.start(WakeCause::NativeTimer);
            wake.postIfExpired(1000u, 1000u, false);
            WakeActions::serviceActions(1000u);
            assert(wake_slot && od_store_display_pending());
            if (phase == Phase::Before) {
                admit();
                on_payload_read = [] { std::abort(); };
            } else if (phase == Phase::Load) {
                on_payload_read = admit;
            } else {
                on_panel_write = admit;
            }
            const unsigned completions = slot_completions;
            const unsigned before = draws;
            displayServicePendingSlot();
            on_payload_read = nullptr;
            on_panel_write = nullptr;
            assert(draws == before && !wake_slot && slot_completions == completions + 1u);
            assert(!displaySlotPending() && !display_active);
            assert(load ? on_glass(partition_id, 3u) : !glass_known());
            if (!short_link) linkRelease(linkOwnerId());
            idle();
            step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 5u);
        }
    }
}

// Without memory for a whole frame the card's pictures are passed over; the partition's need none.
void ordered_low_memory()
{
    ordered_setup();
    internal_available = psram_available = 0u;
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    assert(frame_allocations == 0u);
    internal_available = sizeof frame;
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);
}

// A refresh that fails, staging or on the panel, still completes the step; the cursor moved on.
void ordered_redraw_failure()
{
    ordered_setup();
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    fail_partition_payload_read = true;
    unsigned completions = slot_completions;
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    displayServicePendingSlot();
    fail_partition_payload_read = false;
    assert(draws == 1u && slot_completions == completions + 1u && on_glass(partition_id, 0u));
    idle();
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);

    slot_panel_fault = SlotPanelFault::Refresh;
    completions = slot_completions;
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    displayServicePendingSlot();
    slot_panel_fault = SlotPanelFault::None;
    assert(draws == 2u && slot_completions == completions + 1u && !glass_known());
    idle();
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
}

// The boot that follows deep sleep: navigation in RAM and every boot-local proof are gone.
void reboot(Volume *socket)
{
    od_slideshow_reset();
    od_store_qualified_esp_reload(nullptr);
    inserted = socket;
    displayReloadStore();
    assert(cached(socket_binding()).proof == 0u);
}

// Deep sleep keeps cursor, glass and history in RTC memory; each is proven again at wake, so a
// card swapped meanwhile drops out. A refused save, or a reset that is not a deep-sleep wake,
// restores nothing. Wake takes a snapshot of each source.
void ordered_sleep()
{
    ordered_setup();
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);
    assert(od_store_qualified_esp_sleep(false) && cursor_writes == 0u);
    reboot(&card);
    od_store_qualified_esp_wake(true, false, now_ms);
    assert(cached(socket_binding()).proof != 0u && on_glass(socket_id, 3u));
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 5u);
    step(OD_ACTION_EFF_DISPLAY_PREV, socket_id, 3u);
    step(OD_ACTION_EFF_DISPLAY_PREV, partition_id, 3u);

    // The record is used once: a deep-sleep wake no save preceded (a power-off whose rail held,
    // then a button) restores nothing older.
    reboot(&card);
    od_store_qualified_esp_wake(true, false, now_ms);
    assert(!glass_known());
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);

    assert(od_store_qualified_esp_sleep(false));
    static Volume other;
    other = card;
    other.cid = 0xb;
    reboot(&other);
    od_store_qualified_esp_wake(true, false, now_ms);
    assert(cached(socket_binding()).proof != 0u && on_glass(partition_id, 3u));
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_PREV, partition_id, 3u);

    assert(od_store_qualified_esp_sleep(false));
    reboot(&card);
    od_store_qualified_esp_wake(false, false, now_ms);
    assert(cached(socket_binding()).proof != 0u && !glass_known());
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);

    // A refused save leaves no earlier record behind, even one saved for a sleep that did not
    // happen.
    assert(od_store_qualified_esp_sleep(false));
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && displaySlotPending());
    assert(od_store_qualified_esp_sleep(false));
    displayDropPendingSlot();
    reboot(&card);
    od_store_qualified_esp_wake(true, false, now_ms);
    assert(!glass_known());
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    idle();
}

// A picture whose header or pixels the card cannot read costs the slideshow only that picture: a
// card that still answers keeps its proof, its round and the place in its list, also over a sleep.
void ordered_unreadable_picture()
{
    constexpr char slot4[] = "/OD/004.ODF";
    for (const bool header : {true, false}) {
        // The step that meets unreadable pixels leaves the picture before it on the glass.
        const auto damaged = [&] {
            if (header) return;
            const unsigned before = draws;
            assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
            displayServicePendingSlot();
            assert(draws == before && on_glass(socket_id, 3u));
            idle();
        };
        ordered_setup();
        put(slot4, image());
        (header ? card.files.at(slot4).fail_disk_read : card.files.at(slot4).fail_payload_disk_read) = true;
        uint64_t proof = cached(socket_binding()).proof;
        for (unsigned round = 0u; round < 2u; ++round) {
            step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
            step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
            step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);
            damaged();
            step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 5u);
        }

        set_sources(OD_SLIDESHOW_MODE_ORDERED, {socket_id});
        step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);
        damaged();
        assert(cached(socket_binding()).proof == proof);
        assert(od_store_qualified_esp_sleep(false));
        reboot(&card);
        od_store_qualified_esp_wake(true, false, now_ms);
        step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 5u);

        random_seed = 1u;
        proof = cached(socket_binding()).proof;
        std::set<uint8_t> seen;
        for (unsigned i = 0u; i < 9u; ++i) {
            assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_SHUFFLE));
            displayServicePendingSlot();
            od_store_display_identity_t glass = {};
            assert(od_store_display_glass(&glass));
            seen.insert(glass.ref.slot);
            idle();
        }
        assert((seen == std::set<uint8_t>{3u, 5u}) && cached(socket_binding()).proof == proof);
    }
}

// Where the rail is cut, only the ordered cursor survives, in NVS, written when it changed.
void ordered_persist()
{
    ordered_setup();
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 3u);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 3u);
    assert(od_store_qualified_esp_sleep(true) && cursor_writes == 1u && cursor_present);
    assert(od_store_qualified_esp_sleep(true) && cursor_writes == 1u);
    reboot(&card);
    od_store_qualified_esp_wake(false, true, now_ms);
    assert(!glass_known());
    // The cursor read from NVS is not left behind as an RTC record for a later deep-sleep wake.
    reboot(&card);
    od_store_qualified_esp_wake(true, false, now_ms);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);
    reboot(&card);
    od_store_qualified_esp_wake(false, true, now_ms);
    step(OD_ACTION_EFF_DISPLAY_NEXT, socket_id, 5u);

    cursor_write_fails = true;
    assert(!od_store_qualified_esp_sleep(true));
    cursor_write_fails = false;

    reboot(&card);
    cursor_record.back() ^= 1u;
    od_store_qualified_esp_wake(false, true, now_ms);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);

    // A save refused while busy drops the NVS cursor too: rail-cut boards restart from the first
    // source, as deep-sleep boards do. A cursor that cannot be erased keeps the rail.
    assert(od_store_qualified_esp_sleep(true) && cursor_present);
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT) && displaySlotPending());
    cursor_erase_fails = true;
    assert(!od_store_qualified_esp_sleep(true) && cursor_present);
    cursor_erase_fails = false;
    assert(od_store_qualified_esp_sleep(true) && !cursor_present);
    displayDropPendingSlot();
    reboot(&card);
    od_store_qualified_esp_wake(false, true, now_ms);
    step(OD_ACTION_EFF_DISPLAY_NEXT, partition_id, 0u);

    // No ordered cursor: only a cursor a cold boot could restore is erased, and only its failed
    // erase keeps the rail. An unreadable or absent key costs nothing.
    assert(od_store_qualified_esp_sleep(true) && cursor_present);
    set_sources(OD_SLIDESHOW_MODE_LEGACY, {});
    cursor_erases = 0u;
    cursor_record.push_back(0u);
    cursor_erase_fails = true;
    assert(od_store_qualified_esp_sleep(true) && cursor_present && cursor_erases == 0u);
    cursor_record.pop_back();
    cursor_read_fails = true;
    assert(od_store_qualified_esp_sleep(true) && cursor_present && cursor_erases == 0u);
    cursor_read_fails = false;
    assert(!od_store_qualified_esp_sleep(true) && cursor_present && cursor_erases == 1u);
    cursor_erase_fails = false;
    assert(od_store_qualified_esp_sleep(true) && !cursor_present && cursor_erases == 2u);
    assert(od_store_qualified_esp_sleep(true) && cursor_erases == 2u);
    idle();
}

// Without a saved preference the same build plays the legacy store as before: legacy draws, the
// legacy cursor and unchanged replies. The partition beside it stays out of the show.
void ordered_legacy()
{
    qualified_setup();
    put(slot5, image());
    raw_media = true;
    raw_image(0u);
    displayReloadStore();
    const auto display = [](uint8_t slot) {
        assert(displaySlotPending() && !od_store_display_pending());
        const unsigned before = draws;
        displayServicePendingSlot();
        assert(draws == before + 1u && od_slideshow_cursor() == slot && od_slideshow_panel_slot() == slot);
        idle();
    };
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    display(3u);
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    display(5u);
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    display(3u);
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_PREV));
    display(5u);
    expect(od_cmd_app_flash_display, {3}, {0, 0x4b, 3});
    display(3u);
    assert(!preference_present && !cursor_present && cursor_writes == 0u);

    // A legacy config without an SD record selects the existing RAW image without probing SD.
    const auto before = flash;
    globalConfig.flash_config_count = 0u;
    displayReloadStore();
    const unsigned inactive_mounts = mounts;
    assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
    display(0u);
    assert(flash == before && mounts == inactive_mounts);
}
#endif
} // namespace

extern "C" bool __real_od_store_write_active(void);
extern "C" bool __wrap_od_store_write_active(void)
{
    return qualified_bound || __real_od_store_write_active();
}
extern "C" void __real_od_store_write_invalidate(uint8_t store_id, uint64_t proof);
extern "C" void __wrap_od_store_write_invalidate(uint8_t store_id, uint64_t proof)
{
    if (qualified_bound) ++upload_invalidations;
    __real_od_store_write_invalidate(store_id, proof);
}
extern "C" void __real_od_xfer_replace_active(void);
extern "C" void __wrap_od_xfer_replace_active(void)
{
    ++transfer_replacements;
    __real_od_xfer_replace_active();
}

bool od_hal_secret_erase(enum od_hal_secret_id) { return true; }

#endif

#if OD_STORE_LEGACY_OWNER
// The internal partition has no proof here unless a case gives it one.
bool od_flash_nor_esp_probe(od_flash_nor_esp_media *out, bool)
{
    *out = {};
#if OD_CAP_STORE_DISPLAY
    if (!raw_media) return false;
#else
    if (fail_raw_probe) return false;
    out->has_flash_uid = raw_uid != 0u;
    out->flash_uid = raw_uid;
#endif
    out->start = partition.address;
    out->length = partition.size;
    out->capacity = 16u * 1024u * 1024u;
    out->jedec_id = 0x204018u;
    const uint8_t mac[] = {0x24, 0x6f, 0x28, 0x01, 0x02, 0x03};
    std::memcpy(out->board_mac, mac, sizeof mac);
    out->board_mac_len = 6u;
    return true;
}

#if OD_STORE_ORDERED_NAV
namespace {
int read_blob(bool present, const std::vector<uint8_t> &stored, void *buf, uint32_t len)
{
    if (!present) return OD_HAL_NVS_ENOENT;
    if (stored.size() != len) return OD_HAL_NVS_E2BIG;
    std::memcpy(buf, stored.data(), len);
    return OD_HAL_NVS_OK;
}
} // namespace

int od_hal_nvs_slideshow_read(void *record, uint32_t len)
{
    return read_blob(preference_present, preference_record, record, len);
}
int od_hal_nvs_slideshow_write(const void *record, uint32_t len)
{
    const auto *bytes = static_cast<const uint8_t *>(record);
    preference_record.assign(bytes, bytes + len);
    preference_present = true;
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_slideshow_erase(void)
{
    preference_present = false;
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_store_cursor_read(void *record, uint32_t len)
{
    if (cursor_read_fails) return OD_HAL_NVS_EIO;
    return read_blob(cursor_present, cursor_record, record, len);
}
int od_hal_nvs_store_cursor_write(const void *record, uint32_t len)
{
    if (cursor_write_fails) return OD_HAL_NVS_EIO;
    const auto *bytes = static_cast<const uint8_t *>(record);
    cursor_record.assign(bytes, bytes + len);
    cursor_present = true;
    ++cursor_writes;
    return OD_HAL_NVS_OK;
}
int od_hal_nvs_store_cursor_erase(void)
{
    ++cursor_erases;
    if (cursor_erase_fails) return OD_HAL_NVS_EIO;
    cursor_present = false;
    return OD_HAL_NVS_OK;
}
bool od_action_busy() { return wake_slot; }
// Key rotation is not exercised here.
enum od_hal_crypto_status od_hal_crypto_cmac(const uint8_t[16], const uint8_t *, uint32_t, uint8_t[16])
{
    std::abort();
}
uint32_t od_sec2_period(void) { return 0x10001u; }
#endif

// The device identity a mark names.
void od_sec2_app_uid(uint8_t uid[8]) { std::memset(uid, 0, 8); }
enum od_sec2_state od_sec2_state(void) { return OD_SEC2_CLAIMED; }
bool od_sec2_owner_pending(void) { return false; }
#endif
#if OD_CAP_STORE_DISPLAY
bool od_sec2_session_live(const od_reply_t *) { return true; }
bool od_sec2_session_snapshot(const od_reply_t *, uint8_t sid[16], uint32_t *now, uint32_t *remaining_ms)
{
    std::memset(sid, 1, 16);
    *now = now_ms;
    *remaining_ms = 60000u;
    return true;
}
bool od_sec2_session_peek(const od_reply_t *, uint8_t sid[16])
{
    std::memset(sid, 1, 16);
    return true;
}
void od_sec2_app_claim_mode(struct od_sec2_claim_mode *out) { *out = {}; }
#endif

void *operator new(size_t size, const std::nothrow_t &) noexcept
{
    if (no_file_memory) return nullptr;
    try {
        return ::operator new(size);
    } catch (const std::bad_alloc &) {
        return nullptr;
    }
}

#if OD_CAP_BLE_CLAIM
static bool lan_revoked;
void wifiLanRevoke() { lan_revoked = true; }

static unsigned revoked;
static void claim_revoke()
{
    const uint8_t data[] = {0, CMD_REBOOT};
    for (uint8_t transport : {OWNER_BLE, OWNER_LAN}) {
        const LinkId owner = {transport, 2u, linkNextEpoch()};
        assert(linkClaim(owner));
        const bool lan = transport == OWNER_LAN;
        const od_reply_t rp = {lan ? OD_ORIGIN_LAN_TLS : OD_ORIGIN_BLE, linkIdWord(owner)};
        for (unsigned i = 1; i < OD_RXQ_SLOTS; ++i)
            assert(od_rxq_push(data, sizeof data, rp.tag));
        for (unsigned i = 1; i < OD_TXQ_SLOTS; ++i) {
            od_tx_reservation_t r;
            assert(od_txq_reserve(1, &r) == OD_TXQ_OK);
            assert(od_txq_commit(&r, &rp, data, sizeof data) == OD_TXQ_OK);
            od_txq_release(&r);
        }
        assert(od_txq_depth() == OD_TXQ_SLOTS - 1 && od_rxq_depth() == OD_RXQ_SLOTS - 1);
        const uint32_t before = now_ms;
        od_claim_app_revoke();
        assert(revoked == (lan ? 2u : 1u));
        assert(now_ms == before && lan_revoked == lan);
        assert(!od_rxq_pending() && !od_txq_depth() && !od_txq_reserved());
        assert(linkIsOwnerWord(rp.tag) == !lan);
        if (!lan) linkRelease(owner);
    }
}
#endif

int main(int argc, char **argv)
{
    assert(argc == 2);
    const std::string test = argv[1];
    if (test == "list") list();
#if OD_CAP_BLE_CLAIM
    else if (test == "claim_revoke") claim_revoke();
#endif
#if OD_STORE_LEGACY_OWNER && !OD_CAP_STORE_ADOPT
    else if (test == "raw" || test == "sd") production_owner(test == "sd");
#endif
    else if (test == "upload") upload();
    else if (test == "upload_magic") upload_magic();
    else if (test == "erase_magic") erase_magic();
    else if (test == "display") display();
    else if (test == "wake_admission") wake_admission();
    else if (test == "nor_read_failure") nor_read_failure();
    else if (test == "nor_slot_revalidate") nor_slot_revalidate();
    else if (test == "nor_slot_pieces") nor_slot_pieces();
    else if (test == "nor_slot_panel_failure") nor_slot_panel_failure(false);
    else if (test == "nor_slot_native_panel_failure") nor_slot_panel_failure(true);
    else if (test == "nor_upload_warm") nor_upload_warm();
    else if (test == "drive_end_runtime") drive_end_runtime();
    else if (test == "cache") cache();
    else if (test == "cache_payload_error") cache_payload_error();
    else if (test == "cache_listed_slot") cache_listed_slot();
    else if (test == "cache_many_read_errors") cache_many_read_errors();
    else if (test == "remount") remount();
    else if (test == "sleep_identity") sleep_identity();
#if OD_STORE_REGISTRY && OD_STORE_REGISTRY_SD
    else if (test == "conflict_reload") conflict_reload();
    else if (test == "legacy_erase_scope") legacy_erase_scope();
#if OD_ESP32_STORE_COEXISTENCE
    else if (test == "coexistence") coexistence_lifetimes();
#endif
#endif
    else if (test == "sleep_identity_dropped") sleep_identity_dropped();
    else if (test == "reset") reset_store();
    else if (test == "shutdown_failure") shutdown_failure();
    else if (test == "interrupted") panel_interrupts_upload();
    else if (test == "read_only") erase_read_only();
    else if (test == "deferred_boot") deferred_boot();
    else if (test == "display_heap") display_heap();
    else if (test == "slideshow_heap") slideshow_heap();
#if OD_CAP_STORE_DISPLAY
    else if (test == "qualified_legacy_owner") qualified_legacy_owner();
    else if (test == "qualified_display") qualified_display();
    else if (test == "qualified_display_swap") qualified_display_swap();
    else if (test == "qualified_draw_removal") qualified_draw_removal();
    else if (test == "qualified_draw_latch") qualified_draw_latch();
    else if (test == "qualified_upload_lost") qualified_upload_lost();
    else if (test == "qualified_open_failure") qualified_open_failure();
    else if (test == "qualified_xfer_clear") qualified_xfer_clear();
#if OD_STORE_ORDERED_NAV
    else if (test == "ordered_mixed") ordered_mixed();
    else if (test == "ordered_shuffle") ordered_shuffle();
    else if (test == "ordered_pick") ordered_pick();
    else if (test == "ordered_glass") ordered_glass();
    else if (test == "ordered_bad_run") ordered_bad_run();
    else if (test == "ordered_list_failure") ordered_list_failure();
    else if (test == "ordered_removal") ordered_removal();
    else if (test == "ordered_card_error") ordered_card_error();
    else if (test == "ordered_swap") ordered_swap();
    else if (test == "ordered_files") ordered_files();
    else if (test == "ordered_mounts") ordered_mounts();
    else if (test == "ordered_recheck") ordered_recheck();
    else if (test == "ordered_draw_open") ordered_draw_open();
    else if (test == "ordered_wake_cancel") ordered_wake_cancel();
    else if (test == "ordered_low_memory") ordered_low_memory();
    else if (test == "ordered_redraw_failure") ordered_redraw_failure();
    else if (test == "ordered_sleep") ordered_sleep();
    else if (test == "ordered_persist") ordered_persist();
    else if (test == "ordered_legacy") ordered_legacy();
    else if (test == "ordered_unreadable_picture") ordered_unreadable_picture();
#endif
#endif
#if OD_SD_TRANSACTION_GUARD
    else if (test == "guard_transfer_loss") guard_transfer_loss();
    else if (test == "guard_erase_loss") guard_erase_loss();
    else if (test == "guard_abort") guard_abort();
    else if (test == "guard_magic_loss") guard_magic_loss();
#endif
    else assert(false);
}

bool od_display_needs_migration() { return false; }
bool od_display_active() { return display_active; }
void od_display_abort() { display_active = false; ++panel_aborts; }
bool opendisplay_display_spi_raw_is_open() { return raw_spi_open; }
bool epdSessionIsWarm() { return pwrmgmState == PWR_WARM; }
void epdSessionForceOff()
{
    display_active = false;
    pwrmgmState = PWR_OFF;
    pwrmgmOffDeadlineMs = 0u;
}
const struct od_controller_desc *od_controller_esp()
{
    return &controller;
}
bool od_watchdog_app_safe_mode() { return false; }
void od_watchdog_app_service() { ++watchdog_feeds; }
void od_watchdog_app_phase(uint8_t) {}
bool od_epd_esp_faulted() { return fault_after_panel_draw && draws != 0u; }

od_display_rc_t od_display_begin_full(const od_color_geometry_t *geometry)
{
    idle();
    assert(!display_active && geometry->total_bytes == panel_frame.size());
    ++draw_starts;
    display_active = true;
    return OD_DISPLAY_OK;
}
bool od_display_write(uint32_t offset, const uint8_t *data, size_t len)
{
    assert(display_active && offset + len <= panel_frame.size());
    assert(std::memcmp(data, panel_frame.data() + offset, len) == 0);
    if (on_panel_write != nullptr) on_panel_write();
    return slot_panel_fault != SlotPanelFault::Stage;
}
uint8_t od_display_drive_write_error()
{
    assert(slot_panel_fault == SlotPanelFault::Stage);
    return 0u;
}
int od_epd_cfg_last_rc() { return OD_EPD_RC_OK; }
bool od_display_refresh(uint8_t mode)
{
    assert(display_active && mode == 0);
    display_active = false;
    ++refresh_attempts;
    if (slot_panel_fault == SlotPanelFault::Refresh) return false;
    ++draws;
    return true;
}

void touchSuspendForUpload() { upload_touch_suspended = true; }
void touchResumeAfterUpload() { upload_touch_suspended = false; }
void touchSuspendForEpdRefresh() {}
void touchResumeAfterEpdRefresh() {}
void requestAdvertisingRestart() {}
void od_action_slot_done(uint32_t) { wake_slot = false; ++slot_completions; }
const od_action_stats_t *od_action_stats() { return &action_stats; }
void od_action_trigger(uint8_t trigger, uint16_t)
{
    assert(trigger == OD_ACTION_TRIG_WAKE);
    wake_request = true;
}
uint32_t od_action_service(uint32_t)
{
    if (wake_request) {
        wake_request = false;
        action_stats.last_trigger = OD_ACTION_TRIG_WAKE;
        wake_slot = od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT);
    } else if (displaySlotPending()) {
        displayServicePendingSlot();
    }
    return OD_ACTION_IDLE;
}
bool od_action_cancel_wake()
{
    const bool requested = wake_request;
    wake_request = false;
    if (!wake_slot) return requested;
    wake_slot = false;
    displayDropPendingSlot();
    return true;
}
bool od_action_app_display_busy() { return displaySlotPending(); }
bool powerLatchConfigured() { return false; }
bool slideshowSaveCursor() { std::abort(); }
bool native_init_failed() { assert(controller.cls == OD_CTRL_CLASS_PARALLEL); return false; }
void native_prepare_hardware() { assert(controller.cls == OD_CTRL_CLASS_PARALLEL); ++draw_starts; }
void native_direct_write_reset() { assert(controller.cls == OD_CTRL_CLASS_PARALLEL); }
bool native_direct_write_chunk(const uint8_t *data, uint32_t len)
{
    assert(controller.cls == OD_CTRL_CLASS_PARALLEL && len == parallel_frame.size());
    std::memcpy(parallel_frame.data(), data, len);
    assert(on_panel_write != nullptr);
    on_panel_write();
    return slot_panel_fault != SlotPanelFault::Stage;
}
bool native_partial_write_chunk(const uint8_t *, uint32_t) { std::abort(); }
bool native_partial_refresh(int) { std::abort(); }
bool native_drive_begin(uint8_t, uint8_t waveform, const od_drive_rect_t *, const od_drive_rect_list_t *)
{
    assert(drive_result != DriveResult::None);
    assert(waveform == (drive_result == DriveResult::RestoreFault ? OD_DRIVE_NATIVE_LOAD_STATE : 2u));
    return true;
}
bool native_drive_refresh(uint8_t, uint8_t waveform)
{
    assert(drive_result != DriveResult::None);
    assert(waveform == (drive_result == DriveResult::RestoreFault ? OD_DRIVE_NATIVE_LOAD_STATE : 2u));
    assert((replies == std::vector<Bytes>{{0x00, 0x72}}));
    return drive_result != DriveResult::RestoreFault;
}
bool native_wait_refresh(int seconds)
{
    assert(seconds == 60 && controller.cls == OD_CTRL_CLASS_PARALLEL && epdRefreshInProgress);
    if (drive_result == DriveResult::None) {
        if (slot_panel_fault == SlotPanelFault::Refresh) return false;
        ++draws;
        return true;
    }
    assert(drive_result == DriveResult::Success || drive_result == DriveResult::Timeout);
    return drive_result == DriveResult::Success;
}
void native_direct_refresh(int mode)
{
    assert(mode == 0 && drive_result == DriveResult::None && controller.cls == OD_CTRL_CLASS_PARALLEL);
    ++refresh_attempts;
}
bool displayRailAcquire() { assert(controller.cls == OD_CTRL_CLASS_PARALLEL); return true; }
void displayRailRelease(bool) {}
void displayRailReleaseHold() { std::abort(); }

void displayRequestBootAfterConfigWrite() {}
void notifyConfigChangedOverBle() {}
void deepSleepClearRtcCycle() {}
bool od_sd_esp_owns_idle_pin(uint8_t) { return false; }
void sleepHoldReload(const SystemConfig &, uint8_t) {}
void initWiFi(bool) {}
bool lanTlsSessionEstablished() { return false; }
bool saveConfig(uint8_t *, uint32_t) { ++cfg_saves; return true; }
bool loadGlobalConfig(bool)
{
    globalConfig.displays[0].row_order ^= 1;
    return true;
}
void od_controller_esp_describe(const struct DisplayConfig *, struct od_controller_desc *out)
{
    *out = *od_controller_esp();
}

bool od_hal_radio_tag_is_live(od_origin_t, uint32_t) { return true; }
od_radio_result_t od_hal_radio_send(od_origin_t, uint32_t, const uint8_t *data, uint16_t len)
{
    if (radio_retry) return OD_RADIO_RETRY;
    if (data[0] == 0 && data[1] == 0x73) idle();
    replies.emplace_back(data, data + len);
    return OD_RADIO_SENT;
}
void od_txq_app_dropped(const od_reply_t *, uint16_t, od_radio_result_t) { std::abort(); }
uint32_t od_hal_uptime_ms() { return now_ms; }
void od_hal_delay_ms(uint32_t ms) { now_ms += ms; }

od_txq_status_t od_reply(od_tx_reservation_t *r, const od_reply_t *rp, const uint8_t *data,
                         uint16_t len)
{
    if (reject_reply) return OD_TXQ_INVARIANT;
    return od_txq_commit(r, rp, data, len);
}
od_txq_status_t od_reply_refusal(od_tx_reservation_t *r, const od_reply_t *rp,
                                 const uint8_t *data, uint16_t len)
{
    return od_reply(r, rp, data, len);
}
od_txq_status_t od_reply_plain(od_tx_reservation_t *r, const od_reply_t *rp,
                               const uint8_t *data, uint16_t len)
{
    return od_reply(r, rp, data, len);
}
#if OD_CAP_STORE_WRITE
od_txq_status_t od_reply_or_drop(od_tx_reservation_t *r, const od_reply_t *rp,
                                 const uint8_t *data, uint16_t len)
{
    return od_reply(r, rp, data, len);
}
#endif

BleTransport ble;
bool BleTransport::instanceLive(uint16_t, uint16_t) const { return false; }
bool BleTransport::disconnect(uint16_t, uint16_t) { std::abort(); }
void wifiLanDropOwnedSocket()
{
#if OD_CAP_BLE_CLAIM
    if (lan_revoked) { now_ms += 60000; return; }
#endif
    std::abort();
}
void opendisplay_display_spi_raw_close() {}
void touchForceResume() {}
void od_core_revoke_producers()
{
#if OD_CAP_BLE_CLAIM
    ++revoked;
#endif
    od_xfer_reset();
    od_txq_reset();
}

void od_core_reset()
{
    od_xfer_reset();
    od_txq_reset();
}

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    std::memset(buf, 0, len);
#if OD_STORE_ORDERED_NAV
    if (len == sizeof(uint32_t) && !shuffle_words.empty()) {
        std::memcpy(buf, &shuffle_words.front(), len);
        shuffle_words.erase(shuffle_words.begin());
        return OD_HAL_CRYPTO_OK;
    }
#endif
    // An ownership mark nonce must not be zero, whatever the seed.
    static uint8_t nonce_draws;
    if (random_seed == 0u && len == 8u) buf[0] = ++nonce_draws == 0u ? ++nonce_draws : nonce_draws;
    // A nonzero seed steps a sequence: a zero draw is rejected for some candidate counts.
    for (uint16_t i = 0u; random_seed != 0u && i < len; ++i) {
        random_seed = random_seed * 1103515245u + 12345u;
        buf[i] = static_cast<uint8_t>(random_seed >> 16);
    }
    return OD_HAL_CRYPTO_OK;
}

const esp_partition_t *esp_partition_find_first(esp_partition_type_t,
                                                esp_partition_subtype_t, const char *)
{
    return no_partition ? nullptr : &partition;
}
esp_err_t esp_partition_read(const esp_partition_t *, size_t offset, void *dst, size_t size)
{
#if OD_STORE_LEGACY_OWNER && !OD_CAP_STORE_ADOPT
    if (fail_mark_read && offset == OD_STORE_MARK_PAGE_SIZE) return ESP_FAIL;
#endif
    if (fail_partition_header_read && size != sizeof frame) return ESP_FAIL;
    if (fail_partition_payload_read && size == sizeof frame) {
        std::memcpy(dst, flash.data() + offset, size - 1u);
        return ESP_FAIL;
    }
    std::memcpy(dst, flash.data() + offset, size);
    return ESP_OK;
}
esp_err_t esp_partition_write(const esp_partition_t *, size_t offset, const void *src, size_t size)
{
    const auto *bytes = static_cast<const uint8_t *>(src);
    for (size_t i = 0u; i < size; ++i) {
        flash[offset + i] &= bytes[i];
    }
    return ESP_OK;
}
esp_err_t esp_partition_erase_range(const esp_partition_t *, size_t offset, size_t size)
{
    if (fail_partition_erase) return ESP_FAIL;
    std::memset(flash.data() + offset, 0xff, size);
    return ESP_OK;
}
size_t heap_caps_get_largest_free_block(uint32_t caps)
{
    assert((caps & MALLOC_CAP_8BIT) != 0);
    return (caps & MALLOC_CAP_SPIRAM) != 0 ? psram_available : internal_available;
}
void *heap_caps_malloc(size_t size, uint32_t caps)
{
    ++frame_allocations;
    return no_memory || size > heap_caps_get_largest_free_block(caps) ? nullptr : std::malloc(size);
}
void heap_caps_free(void *ptr)
{
    std::free(ptr);
}

bool od_display_partial_available() { return false; }
bool native_partial_supported() { return false; }
bool native_partial_prepare(uint16_t, uint16_t, uint16_t, uint16_t) { std::abort(); }
od_display_rc_t od_display_begin_partial(uint16_t, uint16_t, uint16_t, uint16_t, uint32_t)
{
    std::abort();
}
void od_log_flush() {}
void _od_log(int, const char *, ...) {}

void od_log_hex_line(char *, size_t, const char *, const uint8_t *, uint16_t) {}
od_frame_outcome_t od_dispatch_frame(const od_reply_t *, od_span_t) { std::abort(); }
bool od_claim_mode_active() { return false; }
bool od_claim_mode_before_sleep() { std::abort(); }
bool od_claim_mode_defer_boot_screen() { return false; }
bool od_sec2_dfu_needs_unlock() { return false; }
od_txq_status_t od_config_read_start(const od_reply_t *, od_tx_reservation_t *,
                                     const uint8_t *, uint32_t)
{
    std::abort();
}
void resetChunkedWriteState() {}
void od_sensor_bq27220_init(const od_config *) { std::abort(); }
bool od_sensor_bq27220_is_configured(const od_config *) { std::abort(); }
void od_sensor_bq27220_poll(const od_config *, uint32_t) { std::abort(); }
float od_sensor_bq27220_voltage_volts() { std::abort(); }
void od_sensor_sht40_init(const od_config *) { std::abort(); }
void od_sensor_sht40_poll(const od_config *, uint32_t) { std::abort(); }

bool displayBootConfigDriven()
{
    od_sd_esp_yield();
    ++boot_draws;
    return true;
}
bool writeBootScreenWithQr() { std::abort(); }
void native_epaper_begin() { std::abort(); }
void native_full_update() { std::abort(); }
void native_mark_hw_deinitialized() { std::abort(); }
void pwrmgm(bool) { std::abort(); }
