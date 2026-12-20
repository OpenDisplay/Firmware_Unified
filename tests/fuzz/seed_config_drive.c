/* Writes the committed seed corpus for fuzz_config_drive: every representative panel config
 * (tests/vectors/drive_panels.inc) as [ctl][temp][payload], under a few ctl/temp choices, plus a
 * 2.x config without drive packets, an action table and a Sticky controller probe. Built with the fuzz
 * targets, not registered as a test; run by hand when the panel set changes:
 *   build/fuzz/od_fuzz_seed_config_drive tests/fuzz/corpus/config_drive
 */
#include "od_check.h"
#include "drive_fixture.h"
#include "../vectors/ssd2677_full.inc"

static void emit(const char *dir, const char *name, uint8_t ctl, uint8_t temp, const fx_cfg_t *c)
{
    char path[512];
    FILE *f;

    snprintf(path, sizeof path, "%s/seed_%s_%02x_%02x", dir, name, ctl, temp);
    f = fopen(path, "wb");
    if (f == NULL) {
        perror(path);
        exit(1);
    }
    fputc(ctl, f);
    fputc(temp, f);
    fwrite(c->b, 1u, c->n, f);
    fclose(f);
}

int main(int argc, char **argv)
{
    static const uint8_t ctls[] = { 0x00u, 0x31u, 0xC5u };
    const uint8_t table[22] = { 10u, 5u, 0, 0, 1u, 1u, 1u, 1u, 16u, 0u,
                                12u, 6u, 0x14u, 0x1Eu, 1u, 1u, 3u, 0u, 0u, 1u, 0u, 0u };
    fx_cfg_t c;

    if (argc != 2) {
        fprintf(stderr, "usage: %s <corpus-dir>\n", argv[0]);
        return 2;
    }
    for (unsigned p = 0; p < FX_PANEL_COUNT; p++) {
        struct DisplayConfig d = fx_display(0u, 16u, 6u, FX_PANELS[p].scheme);
        fx_cfg_begin(&c, 1u);
        fx_cfg_legacy_head(&c, &d);
        fx_cfg_panel(&c, &FX_PANELS[p], 0u);
        fx_cfg_finish(&c);
        if (c.n > 4096u) {
            continue;
        }
        for (unsigned k = 0; k < sizeof ctls; k++) {
            emit(argv[1], FX_PANELS[p].name, ctls[k], k == 1u ? 0x7Fu : 25u, &c);
        }
    }
    {
        struct DisplayConfig d = fx_display(0u, 16u, 6u, 0u);
        fx_cfg_begin(&c, 1u);
        fx_cfg_legacy_head(&c, &d);
        fx_cfg_finish(&c);
        emit(argv[1], "legacy_2x", 0x80u, 20u, &c);
        fx_cfg_begin(&c, 1u);
        fx_cfg_legacy_head(&c, &d);
        fx_cfg_ext(&c, OD_PKT_ACTION_TABLE, table, sizeof table);
        fx_cfg_finish(&c);
        emit(argv[1], "actions", 0x00u, 25u, &c);
    }
    {
        const struct DisplayConfig d = fx_display(0u, 16u, 4u, OD_COLOR_SCHEME_MONO);
        const uint8_t panel[] = { 0, 1, 1, 100, 0, 0, 0, 0, 1, 2, 3, 0, 0 };
        uint8_t mode[37 + sizeof SSD2677_FULL_SEQ] = { 0 };

        memcpy(&mode[2], "full", 4u);
        mode[14] = OD_COLOR_SCHEME_MONO;
        mode[15] = 1u;
        memset(&mode[19], 0xFF, 8u);
        mode[35] = sizeof SSD2677_FULL_SEQ;
        memcpy(&mode[37], SSD2677_FULL_SEQ, sizeof SSD2677_FULL_SEQ);
        fx_cfg_begin(&c, 1u);
        fx_cfg_legacy_head(&c, &d);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, panel, sizeof panel);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, mode, sizeof mode);
        fx_cfg_finish(&c);
        emit(argv[1], "SSD2677", 0x41u, 11u, &c);

        const uint8_t probe[] = {
            0, 24, 1, 0, OD_SEQ_ESC_SET_PIN, OD_SEQ_PINREF_RESET, 0,
            0, OD_SEQ_ESC_DELAY, 20, 0, 0, OD_SEQ_ESC_SET_PIN, OD_SEQ_PINREF_RESET, 1,
            0, OD_SEQ_ESC_DELAY, 50, 0, 1, 0x70,
            0, OD_SEQ_ESC_READ_SCRATCH, OD_SEQ_PINREF_DATA, 1, 0, 0, 7, 0xFF,
        };
        const uint8_t default_mode[37 + 2] = {
            [14] = OD_COLOR_SCHEME_MONO, [15] = 1, [19] = 0xFF, [35] = 2,
            [38] = OD_SEQ_ESC_IMAGE,
        };
        uint8_t alt_panel[sizeof(struct DisplayAltHead) + sizeof(panel)] = { 0, OD_PKT_DISPLAY_PANEL };
        uint8_t alt_mode[sizeof(struct DisplayAltHead) + sizeof(mode)] = { 0, OD_PKT_DISPLAY_MODE };

        memcpy(alt_panel + sizeof(struct DisplayAltHead), panel, sizeof(panel));
        memcpy(alt_mode + sizeof(struct DisplayAltHead), mode, sizeof(mode));
        fx_cfg_begin(&c, OD_CONFIG_VERSION);
        fx_cfg_legacy_head(&c, &d);
        fx_cfg_ext(&c, OD_PKT_DISPLAY_PANEL, panel, sizeof(panel));
        fx_cfg_ext(&c, OD_PKT_DISPLAY_MODE, default_mode, sizeof(default_mode));
        fx_cfg_ext(&c, OD_PKT_DISPLAY_CANDIDATE, probe, sizeof(probe));
        fx_cfg_ext(&c, OD_PKT_DISPLAY_ALT, alt_panel, sizeof(alt_panel));
        fx_cfg_ext(&c, OD_PKT_DISPLAY_ALT, alt_mode, sizeof(alt_mode));
        fx_cfg_finish(&c);
        emit(argv[1], "Sticky", 0x60u, 7u, &c);
    }
    return 0;
}
