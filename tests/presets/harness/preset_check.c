/* preset_check -- a composed simple-config blob through the firmware's own config path.
 *
 * Reads records from stdin: [u32 LE length][blob]. For each one: the blob is stored as the
 * config record (drive_fixture's NVS), parsed with od_config_parse(), and display 0 is bound
 * with od_epd_cfg_load() and every mode selected. One line per record on stdout:
 *
 *   <n> parse=<rc> loaded=<0|1> stored=<k> full=<k> notbuilt=<k> unknown=<id> len=<B> cap=<B>
 *       displays=<k> drive=<0|1> load=<0|1> modes=<k> selected=<k>
 *   With OD_CAP_PANEL_CANDIDATES, these fields follow on the same line.
 *       indexed=<k> wrapped=<k> alt_load=<0|1> alt_modes=<k> alt_full=<0|1> alt_idle=<level|-1>
 *
 * Built once per target profile (the -D set of shared/profiles.cmake or the target's own build
 * file), so the cap, the instance caps, the packets a build carries and the od_epd limits are the
 * ones that target runs. The Python side decides what each field must be.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drive_fixture.h"

#include "od_cfg_index.h"
#include "od_config.h"
#include "od_config_asm.h"
#include "od_epd_cfg.h"
#include "od_flash_record.h"
#include "od_slideshow.h"

void _od_log(int level, const char *fmt, ...) { (void)level; (void)fmt; }
void od_config_log_dump(const struct od_config *cfg) { (void)cfg; }

#if OD_EPD_WITH_ASYNC
bool od_epd_async_release_cs(void) { return true; }
#endif

#if OD_CAP_SLIDESHOW
void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest)
{
    (void)from_slot;
    (void)slot;
    (void)digest;
}
#endif

static uint8_t g_blob[65536];

static bool read_exact(void *p, size_t n) { return fread(p, 1, n, stdin) == n; }

#if OD_CAP_PANEL_CANDIDATES
static bool g_probed;
static uint8_t g_probe_reply;
bool od_drive_app_panel_up(const struct DisplayConfig *d) { (void)d; return true; }
void od_drive_app_panel_down(void) {}

static bool probe_pin_write(uint8_t pin, uint8_t level)
{
    (void)pin;
    (void)level;
    return true;
}

static bool probe_read(uint8_t pin, uint8_t *out, uint8_t n)
{
    (void)pin;
    memset(out, g_probe_reply, n);
    g_probed = true;
    return true;
}
#endif

int main(int argc, char **argv)
{
#if OD_CAP_PANEL_CANDIDATES
    g_probe_reply = argc > 1 ? (uint8_t)strtoul(argv[1], NULL, 0) : 0x07;
#else
    (void)argc;
    (void)argv;
#endif
    static struct od_config cfg;
    unsigned n = 0;
    uint8_t lenb[4];

    while (read_exact(lenb, 4)) {
        uint32_t len = (uint32_t)lenb[0] | ((uint32_t)lenb[1] << 8) | ((uint32_t)lenb[2] << 16) |
                       ((uint32_t)lenb[3] << 24);
        if (len > sizeof g_blob || !read_exact(g_blob, len)) {
            fprintf(stderr, "record %u: bad length %u\n", n, (unsigned)len);
            return 2;
        }
        struct od_config_report rep;
        memset(&rep, 0, sizeof rep);
        od_span_t blob = { g_blob, len };
        enum od_config_tlv_result rc = od_config_parse(&cfg, blob, &rep);

        int drive = 0, load = 0, modes = 0, selected = 0;
        if (len <= OD_CONFIG_MAX_SIZE) {
            fx_store_payload(g_blob, len);
            if (rc == OD_CFG_TLV_OK && cfg.display_count > 0) {
                drive = od_epd_cfg_has_drive_data(&cfg.displays[0]) ? 1 : 0;
                if (drive) {
                    fx_bus_clear();
                    load = od_epd_cfg_load(&cfg.displays[0], &FX_BUS) ? 1 : 0;
                    if (load) {
                        modes = od_epd_cfg_mode_count();
                        for (int m = 0; m < modes; m++) {
                            od_epd_cfg_mode_t sel;
                            if (od_epd_cfg_select((uint8_t)m, &sel)) {
                                selected++;
                            }
                        }
                    }
                }
            }
        }
#if OD_CAP_PANEL_CANDIDATES
        int indexed = 0, wrapped = 0;
        int alt_load = 0, alt_modes = 0, alt_full = 0, alt_idle = -1;
        if (len <= OD_CONFIG_MAX_SIZE && rc == OD_CFG_TLV_OK) {
            indexed = od_cfg_index_build();
            for (int i = 0; i < od_cfg_alt_slot_limit(0); ++i) {
                wrapped += od_cfg_alt_entry(0, i) != NULL;
            }
            od_epd_cfg_forget_probe();
            static od_epd_cfg_bus_t probe_bus;
            probe_bus = FX_BUS;
            probe_bus.pin_write = probe_pin_write;
            probe_bus.read_bytes = probe_read;
            g_probed = false;
            if (wrapped > 0 && cfg.display_count > 0 &&
                od_epd_cfg_load_for_drive(&cfg.displays[0], &probe_bus) && g_probed) {
                alt_load = 1;
                alt_modes = od_epd_cfg_mode_count();
                alt_full = od_epd_cfg_select(0, NULL) ? 1 : 0;
                alt_idle = od_epd_cfg_busy_idle_level();
            }
        }
#endif
        printf("%u parse=%d loaded=%d stored=%u full=%u notbuilt=%u unknown=%u len=%u cap=%u "
               "displays=%u drive=%d load=%d modes=%d selected=%d",
               n, (int)rc, cfg.loaded ? 1 : 0, rep.stored, rep.dropped_full,
               rep.dropped_not_built, rep.unknown_id, (unsigned)len, (unsigned)OD_CONFIG_MAX_SIZE,
               cfg.display_count, drive, load, modes, selected);
        printf(" flash=%u nor=%d", cfg.flash_config_count,
               od_nor_record_select(cfg.flash_configs, cfg.flash_config_count, NULL) != NULL);
#if OD_CAP_PANEL_CANDIDATES
        printf(" indexed=%d wrapped=%d alt_load=%d alt_modes=%d alt_full=%d alt_idle=%d",
               indexed, wrapped, alt_load, alt_modes, alt_full, alt_idle);
#endif
        putchar('\n');
        n++;
    }
    return 0;
}
