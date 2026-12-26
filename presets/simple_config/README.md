# presets/simple_config/ -- the simple-config presets

The complete device presets a user picks in the setup tool (the website's simple config, and any
other host): a **board** (MCU, pins, power, LEDs, buttons, buses, sensors, flags), a **display**
(the panel and its 0x20 fields, with its drive data referenced from `panels/`) and a **power**
option. This directory is their only source. Hosts read the generated file; they keep no copy of
their own.

```
presets/simple_config/
  README.md             this file: source format, composition rules, the output contract
  boards/<id>.yaml      one board per file
  displays/<id>.yaml    one display per file
  power.yaml            the power options
  index_registry.json   id -> index for every id ever published (append-only)
  glass_reports.yaml    on-glass sightings of drive data drive_presets.json does not publish
presets/tools/
  odcfg.py              packet layouts parsed from shared/protocol/opendisplay_structs.h; encoder
  gen_simple_config.py  this directory + panels/ -> presets/generated/simple_config_presets.json
presets/generated/
  simple_config_presets.json   THE HOST ARTEFACT (below); attached to every firmware release
tests/presets/
  test_simple_config.py        the checks (host gate step "presets")
  harness/preset_check.c       od_config_parse + od_epd_cfg_load over composed configs
```

Regenerate with `python3 presets/tools/gen_simple_config.py` after any change here or in
`panels/generated/` (`--check` reports a stale output). Needs PyYAML.

## Adding a device or display

New devices and presets are added here, in a pull request to this repository.

1. Add `boards/<id>.yaml` and/or `displays/<id>.yaml` (or an entry in `power.yaml`). The id is
   lowercase kebab-case and permanent: it is the key in share links.
2. Give it the next free `index` of its section and add `"<id>": <index>` to
   `index_registry.json`. The index is written into the device's manufacturer data
   (`simple_config_*_index`), so it is never reused or changed, and a retired id keeps its
   registry line.
3. A display names its panel with `drive:`. If the panel has no drive data in `panels/` yet,
   add it there first (`panels/README.md`).
4. Run the generator and `python3 tests/presets/test_simple_config.py`; commit the source and
   the regenerated output together.
5. If it was checked on glass, record that where the drive data lives: `panels/glass_reports.yaml`
   for `drive_presets.json` entries, `glass_reports.yaml` here for the rest, and the row in
   `docs/HARDWARE_VERIFICATION_CHECKLIST.md`.

## Source format

Field names are the struct field names of `shared/protocol/opendisplay_structs.h`; values are
integers (YAML `0x1f` is an int). A field not given is 0, or 0xFF where the header marks it
`@default 0xFF`. A name the header does not have is an error. `reserved` may be given as a list
of bytes, written from its first byte, where firmware reads bytes the structs still reserve.
Set FlashConfig's MISO, WP and HOLD pins with `miso_pin`, `wp_pin` and `hold_pin`.
An SD pin may also appear in `sleep_hold_pins` only when it is the card's power pin held
inactive, or its CS held low with switched power and high with always-on power.

**Board** (`boards/<id>.yaml`):

| key | meaning |
|---|---|
| `index`, `name` | permanent index (registry), display name |
| `target` | `esp32`, `nrf52840`, `nrf54`, `bg22`, `telink`, `om6626`, `realtek` or `nrf52811`: picks the drive class and the config cap |
| `connector_pins` | connector ids. Offers require a shared connector and drive data. BG22 excludes split frames and alternate row order. |
| `supports_encryption` | `false` where the firmware refuses secrets (default: true, false on nrf52811) |
| `defaults` | optional `display` / `power` preset ids the setup tool preselects |
| `panel_candidates` | optional alternate controller drive and probe, keyed by display preset id |
| `install` | opaque to the firmware: what the setup tool needs to install firmware. `type` is the install path; `board` is the board tag of the Firmware_Unified release assets (`docs/RELEASE_ARTEFACTS.md` § 3, `manifest.json` `boards[].board`); `githubRepo` is the repository that publishes them |
| `system_config`, `manufacturer_data` | 0x01, 0x02 fields |
| `display` | the board's part of 0x20: `reset_pin` .. `clk_pin`, `cs_pin_2`, `aux_pin_*`, `transmission_modes`, `rotation` (the enclosure's) |
| `power_defaults` | PowerOption fields that replace the power preset's on battery and solar (the overlay list below) |
| `led`, `binary_inputs`, `data_bus`, `sensor_data`, `touch_controller`, `buzzer`, `nfc_config`, `flash_config` | lists of 0x21, 0x25, 0x24, 0x23, 0x28, 0x29, 0x2A, 0x2B field sets |

**Display** (`displays/<id>.yaml`): `index`, `name`, `connector_pins`; `panel_ic_type_2x`, the id a
2.x firmware is given (absent: the display needs 3.x); `drive`, the drive data reference; and
`display`, its 0x20 fields (`pixel_width`, `pixel_height`, `active_*_mm`, `partial_update_support`,
`color_scheme`, `full_update_mC`, and where needed `rotation`, `transmission_modes` and the
frame layout fields).

`drive:` is a key looked up in, per drive class:

| where | classes |
|---|---|
| `panels/generated/drive_presets.json` panels (aliases followed) | `default`, `bg22` |
| `panels/generated/drive_presets.json` native_controllers (IT8951, parallel) | `default`, ESP32 only |
| `panels/generated/drive_presets_nrf52811.json` | `nrf52811` |
| `panels/panels.yaml` entries with `status: provisional` | `telink`, `om6626`, `realtek` |
| `{profile: <file>}`: a full config in `panels/profiles/` | `bg22` |

**Power** (`power.yaml`): `<id>: {index, name, power_option: {PowerOption fields}}`.

### Alternate panel controllers

Add one entry per affected display to the board YAML. The display preset supplies the default
drive set as usual.

```yaml
panel_candidates:
  example-display:
    drive: example-alternate
    probe:
      - "@set_pin 10 0"
      - "@delay 20"
      - "@set_pin 10 1"
      - "@delay 50"
      - "70"
      - "@read_scratch 14 1"
    expect: "12"
    mask: "ff"
```

Use plain hexadecimal command/data steps, `@delay` in decimal milliseconds,
`@set_pin <hex pin ref> <0|1|2>` (2 is high impedance), and
`@read_scratch <hex pin ref> <decimal byte count>`. Pin references are from `DriveSeqPinRef`
in the wire header (for example, `10` is RESET and `14` is DATA). The generator appends END.
Use quoted hex strings of equal length for `expect` and `mask` (1–16 bytes). The mask must select
at least one bit, and each selected byte must have been written by a read. Choose mask bits and
a read whose response distinguishes the alternate controller.

`drive` names a YAML file in `panels/candidates/` without the `.yaml` suffix. Use the
`panels.yaml` drive fields `busy`, `init_sequences`, `modes`, optional `sleep_sequence` and
`lut`. Named `lut_per_pass` entries refer to files in `panels/waves/` without `.bin`. The
alternate must supply mode 0 and may omit other modes. A mode's optional `index` selects its
default counterpart (otherwise its zero-based list position). Each must have the default's
stored `color_scheme` and `passes`, including `0xFF` for inherit where the default uses it.
The generator copies the default's GRAY4-map flag, code map and mode tails. Both sets use the
same display layout and default palettes. Built-in controllers (0xB3) cannot have candidates.

Sequences in `panels/candidates/` drive files can use `@pixel_xform 0 3 0 0` for four decimal
two-bit map values and `@temp_patch 21 -10:82 20:83 84` for a command, ascending signed Celsius
thresholds with hexadecimal data bytes, and a final hexadecimal byte for unknown temperature.
PIXEL_XFORM takes one or two subsequent IMAGE steps on the whole panel and cannot be combined
with IMAGE_SLICE or chip-select 1. TEMP_PATCH takes 1–16 threshold/value pairs.

## Composition (what a host writes)

For board B, display D, power P on a 3.x firmware, in this packet order:

1. 0x01 = B.system_config (a host sets the Wi-Fi bit in `communication_modes` when the user
   turns Wi-Fi on).
2. 0x02 = B.manufacturer_data + `simple_config_driver_index` / `_display_index` /
   `_power_index` = the three indexes, `simple_config_configured_at` = now.
3. 0x04 = P.power_option; if `power_mode` is not 2 (USB), every field of `compose.power_overlay`
   that B.power_defaults sets replaces P's.
4. 0x20 = `aux_pin_1..6` 0xFF, then the drive data's `frame_layout`, then D.display, then
   B.display (B wins: pins and rotation); `transmission_modes` = B's, else D's, else 9;
   `instance_number` 0, `display_technology` 1, `panel_ic_type` = `drive.<class>.panel_ic_type`.
5. B's repeatable packets, in ascending id order: 0x21, 0x23, 0x24, 0x25, 0x28, 0x29, 0x2A,
   0x2B; then 0x2C data_extended (the setup tool fills names; the checks use empty strings).
6. The user's own 0x26 (Wi-Fi), 0x27 (key), 0x2D (Find My), where B supports them.
7. `drive.<class>.packets`, in order.
8. `B.panel_candidates[D.id]` from the generated board, if present, in order. Append these
   packets after all 0xAE–0xB3 packets. This list carries one 0xB4 probe followed by the 0xB5
   wrappers. Firmware with candidate support can bind the alternate on a match.

On a 2.x firmware a host writes `panel_ic_type_2x` and no drive packets. A display without
`drive.<class>` for the board's class is not offered on 3.x for that board (`no_drive` says
why, where known).

## `presets/generated/simple_config_presets.json` -- schema v2

Published with every firmware release as `simple_config_presets.json` (next to
`drive_presets.json`, listed in `manifest.json` `presets[]` with type `simple-config-presets`
and its sha256; `docs/RELEASE_ARTEFACTS.md`). Additive changes bump `schema_minor`; a removed or
changed field bumps `schema_version`.

```jsonc
{
  "schema": "opendisplay.simple_config_presets",
  "schema_version": 2,
  "schema_minor": 1,
  "generator": "presets/tools/gen_simple_config.py",
  "sources": {"drive_presets_json_sha256": "…", "drive_presets_nrf52811_json_sha256": "…",
              "panels_yaml_sha256": "…", "structs_h_sha256": "…"},
  "targets": {                       // board.target -> drive class, config cap, firmware
    "bg22": {"class": "bg22", "config_cap": 3120, "firmware": "Firmware_Unified efr32bg22-slc"}
  },
  "compose": {"packet_order": "…", "power_overlay": ["battery_sense_pin", "…"],
              "default_transmission_modes": 9},
  "boards": [{                       // ascending index
    "id": "m3-pro-silabs", "index": 16, "name": "…", "target": "bg22",
    "drive_class": "bg22", "config_cap": 3120, "connector_pins": [24],
    "supports_encryption": true, "defaults": {"display": "…", "power": "…"},
    "install": {"type": "silabs_bg22", "…": "…"},
    "fields": {                      // the source fields, canonical names, ints
      "system_config": {}, "manufacturer_data": {}, "display": {}, "power_defaults": {},
      "led": [{}], "binary_inputs": [{}], "data_bus": [{}], "nfc_config": [{}], "flash_config": [{}]
    },
    "packets": [{"id": 1, "body_hex": "…"}],   // every board packet encoded (not 0x04/0x20/0x2C,
                                               // which depend on the choice)
    "displays_3x": ["ep29yr-168x384"],         // display ids that have drive data for this board
    "largest_config": {"display": "…", "bytes": 2444, "with_options": 2640}
  }],
  "displays": [{
    "id": "ep29yr-168x384", "index": 33, "name": "…", "connector_pins": [24],
    "panel_ic_type_2x": 30,          // null: 3.x only
    "drive_ref": "0x001E",           // or {"profile": "<file>"}
    "fields": {"display": {}},
    "drive": {                       // per drive class that has data
      "bg22": {
        "source": "panels/generated/drive_presets.json", "key": "0x001E",
        "panel_ic_type": 30, "name": "EP29YR_168x384",
        "status": "glass",           // glass | equivalent | differs | native | provisional | profile
        "verified": "glass",         // glass | equivalent | untested (glass: mode 0 seen on glass)
        "modes": [{"index": 0, "name": "full", "refresh": "full", "passes": 1, "verified": "glass"}],
        "frame_layout": {},          // 0x20 frame layout fields the drive data needs
        "requires_escapes": [],
        "only_targets": ["esp32"],   // present when the data runs on some targets of the class only
        "glass_reports": [],         // native / provisional / profile: from glass_reports.yaml
        "packets": [{"id": 177, "number": 0, "body_hex": "…"}],
        "framed_hex": "…", "drive_bytes": 1543
      }
    },
    "no_drive": {"default": "…"}     // class -> why there is none, where known
  }],
  "power": [{"id": "usb", "index": 1, "name": "USB Power",
             "fields": {"power_option": {}}, "body_hex": "…"}],
  "combinations": 840                // compatible board x display pairs
}
```

Rules a consumer may rely on:

- `index` and `id` never change for a published preset; a retired preset leaves the file but
  keeps its registry line, so its index is never reused.
- `fields` and `body_hex` agree: `body_hex` is the fixed-size body (no packet header) the
  composition writes for that packet, encoded from `fields` with this release's
  `opendisplay_structs.h`. A host may use either.
- `drive.<class>.packets` are the drive packets for display instance 0, ready to append; the
  instance and slot rules of `panels/README.md` apply.
- Boards with candidates have a `panel_candidates` mapping from display id to
  `[{id, number, body_hex}, ...]`. The generator rejects a composition that exceeds the target's
  packet index or its config cap with the user's options included. The display's `verified`
  field describes its default drive set.
- A host offers a display on 3.x for a board only if `drive[board.drive_class]` exists and, if
  it has `only_targets`, it lists `board.target`. `verified` is how far it is proven; a host
  warns below `glass`.
- Every board x display x power choice composed as above was parsed by the firmware's own
  config parser and drive binding for that target's build, and fits `config_cap` with the user's
  options; the release that carries the file ran those checks.

## Checks (`tests/presets/test_simple_config.py`)

- the output is current; the registry matches every id and index, and grows only;
- every compatible board x display x power config is composed and fed to
  `harness/preset_check.c`, built with each class's definitions (`shared/profiles.cmake`,
  `targets/telink-tlsr/CMakeLists.txt`, `targets/onmicro-om6626/CMakeLists.txt`,
  `targets/realtek-bee/CMakeLists.txt`, Firmware_NRF's
  cap for nrf52811): the blob parses whole,
  nothing is dropped at an instance cap, there is one display, its drive data binds and every
  mode selects, and blob + the user's Wi-Fi/key/Find My packets fit the cap;
- every panel marked on glass (`panels/glass_reports.yaml`, the glass entries of both drive
  preset files, `glass_reports.yaml` here) is used by at least one display preset;
- the R23-01 board + display + power compose to the profile that was tested on glass.
