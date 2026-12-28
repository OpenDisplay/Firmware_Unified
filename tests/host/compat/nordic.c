#include "records.h"
static bool adopting;
static unsigned programs[2];
static void program(unsigned carrier, uint32_t address, size_t len)
{
    if (adopting) assert(address == 256 && len == 64);
    ++programs[carrier];
}
#define OD_COMPAT_PROGRAM program
#include "../nordic_store_fakes.inc"
const struct od_config *od_ident_app_config(void) { return &cfg; }
#include "opendisplay_config_parser.h"
#include "od_cmd_flash.h"
#include "od_flash_record.h"
#include "od_adv_control.h"
#include "od_log.h"
#include "opendisplay_nfc.h"
#include <stdlib.h>

int fake_irq_depth;
const struct SecurityConfig *od_sec2_app_security(void) { return od_get_parsed_security(); }
bool opendisplay_display_config_busy(void) { return false; }
#if HISTORICAL
_Static_assert(!OD_CAP_SLIDESHOW && !OD_STORE_SLIDESHOW, "legacy nRF52840 has no slideshow");
#endif

#if HISTORICAL
void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, (uint8_t[]){0xd0, 0x0d, 1, 2, 3, 4, 5, 6}, 8); }
#else
#include "od_flash_reload.h"
#include "od_action_nordic.h"
void od_action_nordic_reload(bool boot) { assert(!boot); }

static bool drew;
bool opendisplay_display_draw_staged(uint32_t len)
{
    static uint8_t data[48000];
    assert(len == sizeof data && od_store_nordic_staged_read(0, data, len));
    assert(od_store_nordic_staged_verified());
    for (unsigned i = 0; i < len; ++i) assert(data[i] == 0x72);
    drew = true;
    return true;
}
#endif

/* The BLE translation unit owns the config returned by opendisplay_get_global_config(). */
#define s_od_global_config cfg
static struct od_adv_control s_adv;
static bool s_boot_screen_deferred;
static uint8_t s_reboot_flag;
static volatile uint8_t s_adv_txp_pending;
static void request_adv_restart(void) { assert(false); }
static void od_smp_sync(void) {}
void opendisplay_nfc_apply_config(const struct od_config *config) { assert(config == &cfg); }
void opendisplay_ble_update_msd(bool refresh) { assert(refresh); }
void opendisplay_sensor_npm1300_release(void) {}
bool od_claim_mode_active(void) { return false; }
void opendisplay_display_request_boot(void) {}
#include "reload.inc"
#undef s_od_global_config

static void drive_pins(unsigned board)
{
    /* The historical board driver only knows generic EN04. */
    if (!HISTORICAL || board == 1)
        mode[CS] = mode[SCK] = mode[MISO] = mode[MOSI] = MODE_OUT;
}

static void selected(unsigned board, bool expanded)
{
    assert(cfg.loaded && cfg.manufacturer_data.board_type == board);
    assert(cfg.flash_config_count == expanded && !flash_powerdowns && carrier_parked());
    assert(od_store_status()->mounted && od_store_status()->slot_count == 42);
#if !HISTORICAL
    assert(od_store_registry_legacy(od_store_inventory_app_registry())->id == 1);
#endif
}

static void reload(unsigned board, bool expanded)
{
    drive_pins(board);
    opendisplay_ble_reload_config_from_nvm();
    selected(board, expanded);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    unsigned board = atoi(argv[1]);
    const bool seed = !strcmp(argv[2], "seed");
    const bool changed = !strcmp(argv[2], "changed");
    if (!strcmp(argv[2], "fixture")) {
        /* The pinned single-store writer on a 4 MiB NOR supplies the U5 bytes.
         * Historical production itself never mounts U5. */
        assert(HISTORICAL && sizeof mod_mem == CARRIER_SIZE);
        memset(mod_mem, 0xff, sizeof mod_mem);
        mod_id[2] = 0x16;
        drive_pins(board);
        save_config(board, false);
        od_flash_store_wake();
        assert(od_store_status()->slot_count == 85);
        image_slot(0, 0x72, 48000, true);
        od_flash_store_sleep();
        save_bytes("carrier", mod_mem, sizeof mod_mem);
        return 0;
    }
    read_bytes("carrier", u5_mem, sizeof u5_mem);
    owner(seed || (HISTORICAL && changed), changed);
    if (seed) {
        memset(mod_mem, 0xff, sizeof mod_mem);
        drive_pins(board);
        save_config(board, false);
        selected(board, false);
    } else {
        read_bytes("raw", mod_mem, 0x200000);
    }
    reload(board, !seed && strcmp(argv[2], "upgrade"));
    assert(!u5_commands && !rail_rises);
    od_flash_store_wake();
    const bool adopted = !seed && strcmp(argv[2], "upgrade");
    assert(od_store_adopt_app_legacy_mark(false) ==
           (adopted ? OD_LEGACY_MARK_ADOPTED : OD_LEGACY_MARK_UNADOPTED));
    image_slot(0, 0x51, 48000, seed);
    od_flash_store_sleep();
    if (!seed) reload(board, strcmp(argv[2], "upgrade"));
    assert(!u5_commands && !rail_rises && (seed || !mod_mutations));
#if !HISTORICAL
    bool upgrade = !strcmp(argv[2], "upgrade");
    preference(false, !upgrade && !changed);
    if (upgrade) {
        drive_pins(board);
        save_config(board, true);
        selected(board, true);
        assert(!mod_mutations && !u5_commands);
        adopting = true;
        inspect(1, 0x51, true);
        inspect(2, 0x72, true);
        adopting = false;
        preference(true, true);
        assert(mod_mutations == 2 && u5_spi_programs == 1 && !u5_spi_erases);
        assert(programs[0] == 1 && programs[1] == 1 && !erase_log_n);
        assert(!u5_mutations && !mod_foreign_opens && !v_unadmitted && !v_drop_driven);
        reset_counts();
        u5_spi_programs = u5_spi_erases = 0;
    }
    inspect(1, 0x51, false);
    inspect(2, 0x72, false);
    if (upgrade) {
        selected(board, true);
        drive_pins(board);
        host_rewrite(false);
        selected(board, false);
        inspect(1, 0x51, false);
        inspect(2, 0x72, false);
        drive_pins(board);
        save_config(board, true);
        selected(board, true);
    }
    assert(!mod_mutations && !u5_spi_programs && !u5_spi_erases);
    if (!upgrade && !changed) {
        const size_t before = erase_log_n;
        erase_visible();
        assert(erase_log_n == before + 42 && mod_mutations == 84 && !programs[0]);
        for (unsigned i = 0; i < 42; ++i) {
            assert(erase_log[before + i].part == 'M' && erase_log[before + i].addr == 4096 + 49152 * i);
        }
        od_flash_store_wake();
        od_store_slot_t slot;
        assert(od_store_slot(0, &slot) && slot.state == OD_SLOT_FREE);
        od_flash_store_sleep();
        od_slideshow_reset();
        assert(od_slideshow_step(OD_ACTION_EFF_DISPLAY_NEXT));
        assert(od_store_display_service() && drew);
    }
    assert(!u5_spi_programs && !u5_spi_erases && !v_cs_overlap && !v_u5_unpowered);
#endif
    assert(!mod_foreign_opens && !v_unadmitted && !v_drop_driven && !u5_mutations);
    assert(!rail_on && carrier_parked());
    save_bytes("raw", mod_mem, 0x200000);
    save_bytes("carrier", u5_mem, sizeof u5_mem);
    return 0;
}
