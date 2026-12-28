# panels/ -- the panel drive database

Firmware 3.0 drives every SPI e-paper panel from config packets (0xAE display_mode, 0xAF
display_lut, 0xB0 display_calibration, 0xB1 display_panel; `shared/protocol/opendisplay_structs.h`
§ "0xAE-0xB1 PANEL DRIVE DATA"). No target links bb_epaper. This directory is where the drive
data for every panel lives, how it is generated, and the artefact hosts consume.

```
panels/
  README.md                 this file (database schema + drive_presets.json contract)
  NOTES_special.md          IT8951 / FastEPD parallel panels: can they be config-driven?
  panels.yaml               hand-authored, ON-GLASS-VERIFIED entries (6 BWRY panels). Frozen.
  glass_reports.yaml        on-glass sightings of GENERATED entries -> per-mode verified: glass
  panel_ids.json            legacy panel_ic_type id -> bb_epaper enum, scheme, preset ids
  derived_2x.json           the 2.x panel flows as od_epd steps + LUT slots per target class, with
                            the equivalence verdict recorded when they were derived (source data)
  nrf52811/                 THE SOURCE of the nRF52811 presets (Firmware_NRF): presets.yaml +
                            provenance.json; see nrf52811/README.md
  palettes/                 0xB0 sources. A panels.yaml mode names one with `palette:`
                            (a multi-pass mode without one takes the ODBEEBA6 photo palette).
                            palette16_dither_<id>_<unit>.json: i1Pro, dither-optimised colour16
                            set of one unit; `raw_codes: true` skips palette_code_swap
                            i1pro_fleet_<date>.json: per-unit i1Pro reads of the native colours;
                            `palette: {fleet: <file>, unit: <device>}` gives a single-pass mode
                            that unit's lab_rel_white colours, matched by name, coded via code_map
                            gray16_<ic>_<unit>.json: i1Pro reads of a native 16-gray panel. Not a
                            0xB0 source (its 4-bit codes do not fit 0xB0's 2/3-bit fields): the
                            host's measured palette for (panel_ic_type, scheme) is built from it
                            spectra6_<ic>_<panel or unit>.json: i1Pro reads of the six Spectra 6
                            inks, not a 0xB0 source either: the hosts' measured palettes are built
                            from them. 0x0042 has two, the 7.09in and the 13.3in share the id
                            Lab is CIELAB D50, media-relative (paper white = L* 100).
                            `absolute_white_d50` (fleet: the unit's white `lab`) is that paper
                            white's absolute Lab; the generators append it to the 0xB0 (structs
                            2.13 ABS_WHITE). `spectra:` names the raw i1Pro reads in spectra/
    spectra/                i1Pro reflectance spectra (380-730 nm, 10 nm) behind those palettes,
                            for recomputing colours under other light. Never sent to a device
  waves/                    535-byte 0xAF tables: the two BWRY16 waveforms, and the refresh-mode
                            tables gen_refresh_modes.py names. bwry75_cnt_k10w10.bin is not used:
                            the 7.5in non-flashing partial (about 5 s per update, greyer white),
                            kept because a BG22 config holds only one partial table
                            bwry266_BW2_kick3_w10_hk4.bin: BW2_kick3_w10 with code 2 = W 4 | K 4
                            from frame 0 (net 0 under both DC models), the 2.66in held-K top-up
  tools/                    generators (stdlib Python + a host C compiler)
    pdlib.py                encoders, replay driver, panels.yaml encoder
    gen_all.py              derived_2x.json + panels.yaml -> generated/*  (--check: staleness)
    gen_nrf52811.py         nrf52811/presets.yaml -> generated/drive_presets_nrf52811.json
    build_panel_ids.py      rebuilds panel_ids.json from the sibling repos (git show only)
  generated/
    drive_presets.json      THE HOST ARTEFACT (schema below); attached to every firmware release
    drive_presets_nrf52811.json  the nRF52811 presets (Firmware_NRF), from nrf52811/presets.yaml
    coverage.md             per-id status table
  legacy/                   lab scripts imported verbatim (see Provenance)
```

The simple-config display presets (`../presets/simple_config/`) reference these entries by
key; they never copy drive bytes. After regenerating anything here, run
`presets/tools/gen_simple_config.py` too.

## Provenance

`panels.yaml`, `palettes/*.json` and `legacy/*` were imported from
`newdriver/Firmware_Silabs` branch `feat/od-epd-driver` at `76691a3` (2026-11-06,
"cal: the ODBEEBA6 photo palette is the reference for every BWRY 16-colour panel"), directory
`panels/`. The two waveforms in `waves/` are `COLOR16_WAVE_COLOUR_DEFAULT` /
`COLOR16_WAVE_EDIT_DEFAULT` from `en05_ep397yr_uart/include/color16_waves.h`, read through
`lut_lab.waves.default_waves()`; they are byte-identical to the 0xAF bodies shipped in the
website presets (`opendisplay.org` branch `feat/od-epd-driver`). The PNG evidence files of the
source directory were not imported.

`nrf52811/presets.yaml` was exported from `Firmware_NRF` branch `v3/nrf52811` at `87e6808`
(2026-11-27): its `presets/drive_presets_nrf52811.json` and `tools/gen_presets.py`, which derived
the presets from the 2.x M3 / EPD-nRF5 C drivers. `gen_nrf52811.py` regenerates that file
identical apart from its `generator` field. Since then this directory is the source and
Firmware_NRF only reads it; see `nrf52811/README.md`.

`legacy/` scripts are kept for the lab workflow they belong to (they need py-opendisplay's
`panel_drive`, `lut_lab` and a BLE device). Their absolute paths were replaced by environment
variables: `OD_WORKSPACE` (default: the directory holding this repo), `OD_LAB_HOST`,
`OD_SILABS_SCRIPTS`. `tools/` supersedes `legacy/gen_simple_config_drive.py` for the
presets; `legacy/migrate_drive_config.py` is superseded by the host migrate functions that read
`generated/drive_presets.json`.

## How the data is made

`python3 panels/tools/gen_all.py` (needs a C compiler):

1. **derived entries** come from `derived_2x.json`. Each was derived once from the bus stream
   Firmware 2.x sent (bb_epaper `4edfa7f` run on the host against a recording backend, with the
   call sequence and overlays of `Firmware` `src/display_service.cpp`): every flow turned
   mechanically into od_epd steps per target class, register payloads moved into a 0xAF slot
   streamed with `LUT_SLICE` until the sequence fits the class's packing target / step cap,
   partial modes given WINDOW/FILL where the class has them. The file keeps the steps, not
   packet bytes, so a change to the 0xAE/0xAF/0xB1 encoding regenerates every entry. bb_epaper
   and that capture are no longer in this repo; the per-class `equivalence` verdicts are the
   ones recorded at derivation and are not re-checked.
2. **panels.yaml entries** are encoded from the YAML, exactly as the website ships them
   (asserted byte-for-byte by the tests).
3. **replay** -- `tests/panels/harness/od_epd_replay.c` links the REAL `shared/core/od_epd.c`
   (built once with the default limits and once with BG22's), parses the framed packets with
   the `opendisplay_structs.h` offsets (static-asserted) and drives every mode and the sleep
   sequence; a view that does not run is `blocked`.
4. **emit** -- `generated/drive_presets.json` and `generated/coverage.md`. `gen_all.py --check`
   exits 1 if a committed output is stale.

`tests/panels/test_panels.py` (host gate step "panel data") replays the committed packets and
runs the `--check`.

## Accepted differences from 2.x (`differences`)

The derived entries' `equivalent` verdict compared the od_epd bus stream with the 2.x one, with
these differences accepted:

- **D1 reset timing.** bb_epaper pulsed RST low 20 ms / high 20 ms; od_epd calls the target's
  `reset(10)`. Pulse shape is a bus-backend property.
- **D2 CS framing.** bb_epaper kept CS asserted across command and data; od_epd issues `cmd()`
  then `data()` and the target bus decides the CS framing.
- **D3 coalesced resets.** A reset immediately followed by another reset is one reset.
- **D4 pre-reset traffic.** 2.x's cold path sent the full init and then reset the controller;
  everything before that reset is not reproduced.
- **D5 BUSY poll cadence.** Only the BUSY position is compared, not the poll interval.
- **D6 both-CS transfers.** On the dual-controller Spectra panels 2.x sent some commands to both
  controllers at once; od_epd has no both-CS select, so the same transfer goes to cs0 then cs1.
- **D9 DRF slave first.** The one exception to D6's order: a both-CS DRF (0x12) goes to cs1, then
  cs0. The slave's refresh runs off the main chip's. On the GDEB0709E01 a slave DRF sent after the
  main one still draws but then holds BUSY low indefinitely, and a DRF to the main chip alone
  draws only its half; slave-then-main draws both halves and releases BUSY after the stock
  ~30 s (EE02, 2026-11-25, docs/HARDWARE_VERIFICATION_CHECKLIST.md).
- **D8 partial window on a whole-panel update.** A WINDOW/FILL partial mode always sends the
  window commands and the two white fills; 2.x skipped both when the rectangle was the whole
  panel.
- **D13 partial waveform.** 2.x drew a partial of EP75 GEN2 (0x003B) with a table of its own that
  drives every pixel, also those that keep their colour, and left the common voltage at its reset
  value. The data keep the same 30-frame push for pixels that change, let the others rest and set
  -2.0 V (`82 26`), as GxEPD2_750_T7 does. The waveform built into newer lots (`E5 6E`) is not used:
  a panel without it flashes for over 4 s.
- **D10 first line.** 2.x started a full picture of EP397 (0x0045) with the row counter on the
  window's last line: every line was drawn one too high and the first one at the bottom edge.
  The data starts on the first line.
- **D11 temperature sensor.** 2.x did not write register 0x18 for `full` and `partial` of EP42B
  (0x0002), `partial` of EP213B, EP293 and EP154_200x200 (0x0004, 0x0005, 0x001A) and `full` of
  EP579 (0x0033). Its reset value picks the waveform with an outside temperature sensor, which
  these displays do not have. The data select the built-in one (`18 80`).
- **D7 Spectra nibbles.** 2.x `split_panel.cpp` clamped pixel nibbles 4 and 7-15 to 0 before
  writing; od_epd streams host bytes untouched, so the host must send only valid Spectra codes.
- **D12 booster.** 2.x switched EP75 GEN2 (0x003B) on for `full` without a booster setting. The
  data send Waveshare's (`06 17 17 28 17`) before the first power-on; the controller keeps it
  until the next reset.

Panels in `pdlib.POST_SLEEP_BLEED` (EP42B) end the sleep sequence with the DELAY 2.x ran after
sleep before it cut the rail.

## Target classes

| class | targets | packing target (`seq_max`) | steps | WINDOW/FILL | config cap |
|---|---|---|---|---|---|
| `default` | ESP32, Nordic (od_epd.h defaults) | 512 B | 128 | yes | 4096 B |
| `bg22` | EFR32BG22 (`shared/profiles.cmake`) | 512 B | 128 | yes | 3120 B |

od_epd streams a mode sequence from the stored record through a 128-byte window, so no target
has a sequence-length cap; the only interpreter bound is `OD_EPD_MAX_SEQ_STEPS` (128 steps, the
same everywhere). `seq_max` is the generator's packing target: above it, register payloads move
into a LUT slot. Every panel is still derived for each class separately (`targets.<class>`)
because the classes differ in config cap. A mode that does not fit a class is dropped; when even the full mode does not fit, the panel is listed in
`bg22_unavailable` (empty since schema_minor 2: the doubled bb_epaper init runs on BG22 too).
`alternatives[]` stays in the schema but is no longer emitted.

## `generated/drive_presets.json` -- schema v1 (STABLE CONTRACT)

Consumers: the website's auto-migration (2.x config -> 3.0 config on connect) and
py-opendisplay's migrate function/CLI. Additive changes bump `schema_minor`; anything that
removes or changes the meaning of a field bumps `schema_version`.

```jsonc
{
  "schema": "opendisplay.drive_presets",
  "schema_version": 1,
  "schema_minor": 7,                  // 1: target classes; 2: one step cap, no BG22 length cap; 3: native_controllers; 4: glass reports; 5: gray modes, removed; 6: native modes (0xAE tails carry AREA/FAST, rect_align); 7: experimental refresh modes merged
  "sources": {
    "bb_epaper": "4edfa7f",            // 2.x revision the derived entries (derived_2x.json) came from
    "panel_ids": {"Firmware": "…", "opendisplay.org_2": "…", "Firmware_Silabs": "…"},
    "panels_yaml_sha256": "…"
  },
  "caps": {                             // config byte ceilings (whole config blob) + od_epd limits
    "bg22": 3120, "esp32": 4096, "nordic": 4096,
    "typical_base_config_bytes": 417,   // legacy-only config used for the fits check
    "seq_max": 512, "max_steps": 128, "sleep_max": 20, "lut_max": 535
  },
  "names": {"EP29YR_168x384": "0x001E"},// name -> key (aliases excluded)
  "panels": {
    "0x001E": {                         // key: legacy panel_ic_type, "0x%04X"; every id not in `removed`
      "panel_ic_type": 30,              // the SAME number, as an int. Keep writing it into 0x20.
      "name": "EP29YR_168x384",         // stable panel name (bb_epaper enum, or the panels.yaml name)
      "aliases": [],                    // other keys that mean this panel (0x003A <- 0x03EC)
      "alias_of": "0x003A",             // only on an alias; its drive data is the target's copy
      "legacy": {                       // what a 2.x / old client must see in 0x20
        "panel_ic_type": 30,
        "color_scheme": 3,              // old clients pick colour codes by panel_ic_type+scheme
        "pixel_width": 168, "pixel_height": 384,   // website preset geometry (null if no preset)
        "presets": ["…"]                // website preset ids using this panel_ic_type
      },
      "width": 168, "height": 384,      // bb_epaper native size
      "color_scheme": 3,                // native ColorScheme of mode 0
      "controller": "UC81xx",           // "UC81xx" | "SSD16xx"
      "bbep_flags": ["4COLOR"],         // bb_epaper flag names, informational
      "status": "glass",                // "glass" | "equivalent" | "differs" | "blocked" | "not_attempted"
      "verified": "glass",              // "glass" | "equivalent" | "untested"; glass also when mode 0 has a report
      "glass_reports": [                // minor 4: on-glass sightings of exactly these bytes (glass_reports.yaml)
        {"modes": ["full"], "framed_sha256": "…", "board": "Seeed EN05 (XIAO nRF52840 Plus)",
         "firmware": "3.0.2", "date": "2026-11-18", "reporter": "…", "source": "…", "note": "…"}
      ],
      "blocked_on": [],                 // primitive ids (see "Primitives"); non-empty iff status=blocked
      "blocked_detail": {"fast": ["SEQ_MAX"]},     // per flow (full/fast/partial/sleep), why it was dropped
      "requires_escapes": [],           // "SET_PIN", "CS_SELECT": the target io must implement them
      "modes": [                        // shipped modes, in mode_index order; mode 0 is the default
        {"index": 0, "name": "full", "refresh": "full", "passes": 1, "color_scheme": 3, "planes": 2,
         "verified": "glass"}           // minor 4: per mode, same values as the entry's verified
      ],                                // planes = image markers per pass (partial: old + new)
      "modes_blocked": [                // 2.x flows NOT shipped, with why and what would make them fit
        {"name": "fast", "blocked_on": ["SEQ_MAX"], "seq_bytes": 140, "steps": 39,
         "fits_with": {"seq_max": 144, "steps": 39}}
      ],
      "packets": [                      // ready to append AFTER every legacy packet, in this order
        {"id": 177, "number": 0, "body_hex": "…"},   // 0xB1, then 0xAE…, 0xAF…, 0xB0…
        {"id": 174, "number": 0, "body_hex": "…"}
      ],
      "framed_hex": "…",                // concatenation of [number][id][len:2 LE][body] for all packets
      "drive_bytes": 0,                 // len(framed_hex)/2
      "fits": {"bg22": true, "esp32": true, "nordic": true},  // typical_base + drive_bytes <= cap
      "equivalence": {                  // replay verdicts; per mode index and for sleep
        "modes": {"0": {"rc": 0, "equal": true}},
        "sleep": {"rc": 0, "equal": true},             // null when sleep is blocked
        "all_equal": true               // on mismatch an entry adds first_diff/ref/got tokens
      },
      "differences": ["D1", "D2", "D3", "D4", "D5"],  // accepted differences that apply
      "notes": [],                      // doubts and caveats, plain text
      // ---- schema_minor 1 (additive) ----
      "fits_target": {"default": true, "bg22": true},  // top-level packets run unchanged on that class
      "targets": {                      // per class: same fields as the top level, plus
        "default": {"limits": {"seq_max": 512, "max_steps": 128, "window": true},
                    "status": "equivalent", "modes": [], "packets": [], "fits_config": true, "…": "…"},
        "bg22":    {"limits": {"seq_max": 512, "max_steps": 128, "window": true}, "…": "…"}
      },
      // minor 7, in targets.<class> of an entry with a refresh_modes.json set:
      //   "experimental": {"source": "panels/generated/refresh_modes.json", "set": "ep29yr_bwry",
      //     "merged": true, "why": "…" (when not merged), "modes": ["partial_bw"],
      //     "left_out": {"full_quick": "…"}, "base_framed_sha256": "…", "base_drive_bytes": 1543}
      //   merged modes add experimental, experimental_note, temp_window_c, temp_policy,
      //   budget_cost, hold_mask, held_k_code; a report entry may carry "on_stock_bytes": true
      "alternatives": [                 // not emitted since minor 2 (readers treat absent as [])
        {"variant": "single_init", "target_class": "bg22", "status": "alternative",
         "verified": "untested", "equivalent": false, "modes": [], "packets": [], "…": "…"}
      ]
    }
  },
  // minor 5: a 4-gray bb_epaper enum is a mode of its BW panel (gen_all.py GRAY_INTO): the BW
  // entry gains one gray4 mode, the enum's full flow (color_scheme 5, after the stock modes, with
  // "source": {"enum", "flow", "planes_swapped"}), and the 4-gray key has no entry. Planes are
  // swapped where bb_epaper uses u8Colors_4gray_v2, so the host's u8Colors_4gray codes fit all.
  // A class drops gray modes, last first, that would push the config over its cap.
  "removed": {                          // keys with no drive data: the device is moved to `use` by hand
    "0x0015": {"name": "EP75_800x480_4GRAY", "use": "0x0014", "modes": ["gray4"]},
    "0x000C": {"name": "EP29R_128x296", "use": null, "modes": []},  // BW/BWR no simple-config display uses
    "0x0003": {"name": "EP213_122x250", "use": "0x0004", "modes": []} // website preset named the wrong id
  },
  "native_controllers": {              // minor 3: IT8951 / FastEPD parallel ids (ESP32 only)
    "0x0BBD": {                         // key: legacy panel_ic_type 3000-3005, "0x%04X"
      "panel_ic_type": 3005, "name": "M5PAPER_960x540", "board": "M5Stack M5Paper (ED047TC1)",
      "controller_class": "IT8951",     // "IT8951" | "PARALLEL"
      "packets": [{"id": 179, "number": 0, "body_hex": "…"}],   // one 0xB3, the board's default pins,
                                        // then (minor 6) its native 0xAE modes: seq_len 0, lut_slot[0]
                                        // the controller's waveform, 0xFE load-state; lut_slot[1] a
                                        // waveform drawn first, 0xFF none (od_drive_app.h)
      "framed_hex": "…",                // append to the config; never 0xAF/0xB0/0xB1 for these ids
      "display_pins": {"clk": 14, "data": 12, "cs": 15, "busy": 27, "reset": 23}  // 0x20 pins the board needs ({} = none)
    }
  }
}
```

Field rules a consumer may rely on:

- `packets[].id` is the packet-type id as an int (174 0xAE, 175 0xAF, 176 0xB0, 177 0xB1). `body_hex` is the BODY only (no
  4-byte `SinglePacketHeaderEx`). `number` is what this generator puts in the header's first
  byte (instance for 0xB1, mode_index for 0xAE, lut_slot for 0xAF, 0xB0 for 0xB0 -- the website
  bytes for the glass entries); readers ignore it, so a consumer may renumber.
- All packets are for display instance 0. For instance N, rewrite `body[0]` of every 0xB1, 0xAE,
  0xAF and 0xB0 body to N. 0xAF slot ids are global on the device (looked up by slot alone), so a
  second display must also renumber its slots (0xAF `body[1]` and the 0xAE `lut_slot[]` bytes at
  body offsets 19..26) to avoid colliding with the first display's.
- A derived BW panel (color_scheme 0) with a partial mode ends its 0xB1 with the v1 tail
  (docs/REFRESH_MODES.md): `drive_preset_key` = the panel id, `budget_limit` 50, `lut_family` 0,
  `busy_timeout_s` 0; its partial 0xAE carries the v1 tail with `budget_cost` 1. A host counts
  partials against the limit and forces a full refresh past it; the device does not count.
- A migrating client removes any existing 0xAE/0xAF/0xB0/0xB1 packets for that instance (and the
  burned ids 0x2E-0x31) before appending these.
- `status`: `glass` = the panels.yaml data seen working on a real panel (hand-written, NOT the
  bb_epaper stream; `equivalence` is null); `equivalent` = every shipped mode and the sleep
  sequence replayed through od_epd to the same bus stream as the 2.x flow when it was derived
  (recorded, never seen on glass); `differs` = shipped but a replay mismatches;
  `blocked` = the full flow or sleep cannot be expressed -- `packets: []`, write nothing, the
  device then reports the panel undrivable rather than driving it wrongly; `not_attempted` = no
  2.x bb_epaper enum to derive from.
- `verified` is `glass`, `equivalent` (same meaning as the status) or `untested`. Since minor 4
  every mode has its own `verified`, and an `equivalent` entry's modes become `glass` one by one
  as `glass_reports.yaml` records them seen on a real panel; the entry's `verified` becomes
  `glass` once mode 0 has been. `status` does not change: it says where the bytes came from. A
  report covers one target class and exactly the bytes it hashed (`framed_sha256` over
  `targets.<class>.framed_hex`); regenerated bytes lose it, and `coverage.md` lists such reports
  as not applied. A host may drop its "untested" warning for a mode whose `verified` is `glass`.
- A panel with `requires_escapes` is equivalent on the host but only drives on a target whose io
  implements those escapes (`od_epd_cfg` currently leaves `set_pin`/`cs_select` NULL, so od_epd
  refuses them with `RC_UNSUP` at mode select). They are not blockers: the data is complete.
- Mode names are at most 11 ASCII characters. `refresh` is `full`, `fast` or `partial` (glass
  multi-pass modes report `full` with `passes` > 1). For a CMD_DRIVE_WRITE_START (0x0085) a host
  picks `mode` = `index`. A partial mode's frame is the rectangle's old plane + new plane
  (`planes: 2`, IMAGE_SLICE 0/2 and 1/2). With `window: true` it takes any rectangle (WINDOW +
  FILL); with `window: false` (a panel whose window could not be derived) od_display accepts
  only the whole panel.
- The top-level drive fields (`status`, `verified`, `modes`, `packets`, `framed_hex`, …) are the
  `default` class, identical to `targets.default`. A host writing to a BG22 must use
  `targets.bg22` (or check `fits_target.bg22`): the default packets may carry sequences BG22
  refuses. Each shipped mode reports `seq_bytes`, `steps`, `window` and `fits` per class.
- `fits` assumes `caps.typical_base_config_bytes`; a consumer with the real config should check
  `len(config) + drive_bytes <= cap` itself.

### Changes in minor 1

Added `target_classes`, `bg22_unavailable` (id -> blocked_on, the caps the full mode needs,
whether an alternative exists), per-entry `targets`, `fits_target`, `alternatives`, per-mode
`seq_bytes` / `steps` / `window` / `fits`, the difference id `D8`, and the blocker ids
`MAX_STEPS` / `REPLAY_REFUSED`. `caps.seq_max` / `caps.max_steps` now give the `default` class
(512 / 96). Nothing was removed or renamed.

### Changes in minor 7

The experimental refresh modes of `refresh_modes.json` are merged into their stock entries, per
class where they fit and replay (`docs/REFRESH_MODES.md` § "Published in drive_presets.json"):
those classes' packets, `framed_hex`, `drive_bytes` and `modes` change, mode indices can have
gaps (`mode_count` = highest index + 1), and a merged 0xB1 carries the set's `lut_family` and
`busy_timeout_s`. `target_classes.<class>.inflate` says whether a class inflates deflated
sequences and slots. Every `targets.<class>` with a set gains `experimental`. A glass report on
the stock bytes still applies to the stock modes (`on_stock_bytes`).

### Changes in minor 4

Added `modes[].verified` (every mode, every class view), `glass_reports` (entry and every
`targets.<class>`), both from `panels/glass_reports.yaml`. An `equivalent` entry can now carry
`verified: glass`. Packets and every other field are byte-identical to minor 3.

### Changes in minor 2

The firmware streams sequences from storage, so neither class has a sequence-length cap and both
use one step cap of 128. `max_steps` is 128 in `caps`, `target_classes` and every
`targets.<class>.limits`; `seq_max` is 512 for both classes and is now only the generator's
packing target. `targets.bg22` carries the full doubled-init sequences: the 18 panels that were
blocked on BG22 by `SEQ_MAX`/`MAX_STEPS` are `equivalent` there, `bg22_unavailable` is empty and
no `alternatives` are emitted. The `default` class drive data is byte-identical to minor 1.
A client must stop refusing sequences longer than 128 B (or 64 steps) for BG22.

## Primitives (`blocked_on` / "Needed from others" ids)

| id | missing in od_epd / od_epd_cfg |
|---|---|
| `SEQ_MAX` | a mode sequence longer than the class's packing target even after moving payloads into a slot; `modes_blocked[].fits_with` gives the target that would fit (no current panel hits it) |
| `MAX_STEPS` | more steps than `OD_EPD_MAX_SEQ_STEPS` (128) |
| `LUT_AFTER_IMAGE` | (no longer emitted: od_epd keeps the slot across the image pause) |
| `REPLAY_REFUSED` | a glass entry the class's interpreter refuses |
| `LUT_MAX` | the moved payloads exceed one 535-byte slot |
| `LUT_SLOTS` | more than 8 distinct slots for one panel |
| `SLEEP_MAX` | sleep sequence longer than `OD_EPD_SLEEP_SEQ_MAX` (20 B); no current panel hits it |
| `CS_BOTH` | a transfer that must reach both controllers simultaneously (none in the 2.x flows: D6 covers them) |
| `CS_EVERY_BYTE` | CS toggled around every byte (bb_epaper flag); no legacy id uses it |
| `DATA_WITHOUT_CMD` | a data burst not preceded by a command on the same CS |
| `IT8951` / `PARALLEL` | not SPI command-stream panels (see NOTES_special.md); their legacy ids 3000-3005 get a 0xB3 packet in `native_controllers` instead of drive data |
| `NO_FULL_FLOW` / `NO_BBEP_ENUM` | nothing to derive from |

Escapes a target must implement (`requires_escapes`, not blockers): `SET_PIN` with
`OD_SEQ_PINREF_RESET` (a mid-sequence hardware reset, emitted as pin 0 / 20 ms / pin 1 / 20 ms)
and `CS_SELECT` (dual-controller panels).

The panel generator does not derive `PIXEL_XFORM` steps, controller probes, or WINDOW geometry
bytes with a fixed offset (EP213ZZ addresses RAM X as x/8 + 1, so its partial mode stays
whole-panel). Author alternate drive sets in `panels/candidates/` and their probes in the board's
`panel_candidates`.
