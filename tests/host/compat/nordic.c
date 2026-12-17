#include "records.h"
#include "../nordic_store_fakes.inc"
#include "od_config_store.h"
#include "opendisplay_config_parser.h"
#include "od_cmd_flash.h"
#include "od_flash_record.h"
#include <stdlib.h>

int fake_irq_depth;
bool initConfigStorage(void) { return true; }
bool loadConfig(uint8_t *data, uint32_t *len)
{
    return od_config_store_load(data, len) == OD_CONFIG_STORE_OK;
}

#if HISTORICAL
void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, (uint8_t[]){0xd0, 0x0d, 1, 2, 3, 4, 5, 6}, 8); }
#else
#include "od_flash_reload.h"
#include "od_store_write.h"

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

static void populate_carrier(void)
{
    od_store_inventory_snapshot_t s;
    od_store_write_lease_t lease;
    uint64_t fresh;
    bool uncertain;
    static uint8_t frame[48000];
    memset(frame, 0x72, sizeof frame);
    assert(snap(2, &s) == 0 && s.state == OD_STORE_STATE_BLANK);
    assert(od_store_initialize(NULL, binding(2), s.proof, true, true, false, true, true,
                               &fresh, &uncertain) == 0);
    assert(snap(2, &s) == 0 && od_store_write_app_acquire(binding(2), s.proof, &lease) == 0);
    assert(od_store_write_app_open(0, sizeof frame) == 0);
    assert(od_store_write_app_write(od_span_make(frame, sizeof frame)) && od_store_write_app_commit());
    od_store_write_app_release(true, false);
}
#endif

static void reload(unsigned board, bool expanded)
{
#if HISTORICAL
    /* The legacy BLE reload calls these adapters inline. */
    assert(loadGlobalConfig(&cfg));
    assert(!od_nor_record_select(cfg.flash_configs, cfg.flash_config_count, NULL));
    od_rail_park_carrier_pins();
    od_flash_store_mount();
#else
    mode[CS] = mode[SCK] = mode[MISO] = mode[MOSI] = MODE_OUT;
    od_flash_reload_config(&cfg);
    assert(od_store_registry_legacy(od_store_inventory_app_registry())->id == 1);
#endif
    assert(cfg.loaded && cfg.manufacturer_data.board_type == board);
    assert(cfg.flash_config_count == expanded && !flash_powerdowns && carrier_parked());
    assert(od_store_status()->mounted && od_store_status()->slot_count == 42);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    unsigned board = atoi(argv[1]);
    const bool seed = !strcmp(argv[2], "seed");
    const bool changed = !strcmp(argv[2], "changed");
    if (seed) {
        save_config(board, false);
        memset(mod_mem, 0xff, sizeof mod_mem);
        memset(u5_mem, 0xff, sizeof u5_mem);
    } else {
        read_bytes("raw", mod_mem, sizeof mod_mem);
        read_bytes("carrier", u5_mem, sizeof u5_mem);
    }
    owner(seed || (HISTORICAL && changed), changed);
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
        save_config(board, true);
        reload(board, true);
        assert(!mod_mutations && !u5_commands);
        inspect(1, 0x51, true);
        populate_carrier();
        preference(true, true);
        assert(mod_mutations == 2 && u5_spi_programs && u5_spi_erases);
        assert(!u5_mutations && !mod_foreign_opens && !v_unadmitted && !v_drop_driven);
        reset_counts();
        u5_spi_programs = u5_spi_erases = 0;
    }
    inspect(1, 0x51, false);
    inspect(2, 0x72, false);
    if (upgrade) {
        host_rewrite(false);
        reload(board, false);
        inspect(1, 0x51, false);
        inspect(2, 0x72, false);
        save_config(board, true);
        reload(board, true);
    }
    assert(!mod_mutations && !u5_spi_programs && !u5_spi_erases);
    if (!upgrade && !changed) {
        const size_t before = erase_log_n;
        erase_visible();
        assert(erase_log_n == before + 42 && mod_mutations == 84);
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
    save_bytes("raw", mod_mem, sizeof mod_mem);
    save_bytes("carrier", u5_mem, sizeof u5_mem);
    return 0;
}
