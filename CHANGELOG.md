# Changelog

All notable changes to the OpenDisplay firmware built from this repository. Versions follow
[semantic versioning](README.md#versioning-and-releases). One version line covers every target.

`release.yml` uses the `## [X.Y.Z]` section here as the release notes. The section is not
required for now: a version without one is released with notes that say so.

## [Unreleased]

### Added

- **The paper white's absolute colour in the drive presets' 0xB0 palettes** (structs 2.13
  `OD_DRIVE_CAL_FLAG_ABS_WHITE`, 6 bytes after the entries) for realistic previews. The 0xB0 Lab
  is documented as CIELAB D50, media-relative. Hosts that do not know the bit ignore the bytes.
  The i1Pro spectra behind the shipped palettes are kept in `panels/palettes/spectra/`.
- **Experimental refresh modes in the published drive presets** (`drive_presets.json` schema
  minor 7). The BWRY panels gain `partial_bw` (1.54, 2.13, 2.66, 2.9, 2.9 128x296, 3.5, 3.97, 4.2
  and 7.5in) and the 2.9in `full_quick`, the 7.3in Spectra 6 gains `full_quick`, `faster_cool`,
  `faster_warm`, `partialcool` and `colour24` (ESP32 and Nordic), and the 7.5in BW `gray4`.
  Each is flagged EXPERIMENTAL and runs only inside its 15-30 C window; mode 0 stays the stock
  full. `docs/REFRESH_MODES.md` § "Published in drive_presets.json" lists what is left out where.
- Simple-config board presets for the Seeed ePaper Driver Board for XIAO (nRF52840, nRF54L15,
  ESP32-C3/C6/S3). It has BUSY on D2; the existing XIAO presets are for the Breakout Board
  (BUSY on D5), which timed out after every refresh on a Driver Board (#141).
- Work-in-progress simple-config board presets for the paperlesspaper OpenPaper 7 and
  OpenPaper L (ESP32-C6, Spectra 6), from the vendor's schematics; not yet run on hardware (#132).
- ESP32 board `s3-n8`: ESP32-S3 with 8 MB flash and no PSRAM (Heltec Wireless Paper class).
  BLE only, like the other boards without PSRAM.

### Changed

- Protocol headers are byte copies of opendisplay-protocol main again: protocol 2.8, structs
  2.12. The SEC2 values are canonical there now, unchanged; `shared/core/od_sec2_wire.h` only
  includes the two headers, and the RECT / mode-tail fallbacks in `od_drive_rect.h` and
  `od_drive_app.h` are gone. READ_IDENT reports `proto_minor` 8 (was 5). No other wire change.
- CMD_DRIVE_WRITE_START (0x0085): a compressed START for a `SUBSTITUTE` mode outside its window,
  sized for the requested mode's passes, is refused `OD_ERR_DRIVE_TEMP_RANGE` (0x06) with the
  mode byte naming mode 0, the mode the device would have run. It was refused `BAD_SIZE`
  (0x04) naming the requested mode, so a host could not tell it was substituted. Nothing is
  driven either way; uncompressed STARTs are unchanged (ACK naming mode 0).

### Removed

- bb_epaper is gone from the repo. No target has compiled it since 3.0. The panel data tools
  built it on the host to derive the drive presets of 22 panels from their 2.x streams; those
  derived od_epd steps are now source data (`panels/derived_2x.json`), so the capture harness,
  `panels/generated/bbep_streams.json` and the CI bb_epaper clone are gone too. The drive
  packets are unchanged. Their "equivalent to 2.x" verdicts are the recorded ones, no longer
  re-checked.

## [3.3.0]

Simple-config presets published with the firmware, pins held through deep sleep, a deep-sleep
cycle, compressed drive sequences and IT8951 native drive modes.

### Breaking changes

- **nRF54 Channel Sounding moves to `device_flags` bit 7** (`OD_DEVICE_FLAG_CHANNEL_SOUNDING`,
  `0x80`, protocol structs 2.7). Bit 5 is `NM420_INIT` only. A config that set bit 5 to enable
  channel sounding (the `Firmware_NRF54` 1.1.x value) leaves it off until the config is written
  again with bit 7.

### Added

- **Simple-config presets** (board, display, power) live in `presets/simple_config/` and are
  attached to every release as `simple_config_presets.json` (`opendisplay.simple_config_presets`
  1.0, listed in `manifest.json`). 36 boards, 48 displays, 14 power options; every compatible
  board x display x power config is parsed by the firmware's own config parser in CI. Board
  `install` entries name the release board (`install.board`) and point at this repository.
  New: SOLUM Newton Lite R23-01 (board, BWY display, power), 3 x CR2450 power option, the EE03's
  onboard SHT40.
- **Pins held through deep sleep** (structs 2.11): SystemConfig `sleep_hold_pins[8]` and
  `sleep_hold_high`. ESP32 drives and latches each listed pin before deep sleep and releases it
  at boot. The reTerminal E1003 preset holds its SD card, microphone and IT8951 rail enables
  LOW. Nordic and BG22 do not read the field yet.
- **Deep-sleep cycle**: the extended `CMD_DEEP_SLEEP` form (protocol 2.7) sleeps once for a
  first interval, then wakes on a cycle; with PERSIST the cycle is written to the stored config.
  ESP32; BG22 refuses the extended form.
- **Compressed drive sequences** (structs 2.8): a `display_mode` whose `seq_len` bit 15 is set
  carries a deflated sequence. ESP32 and Nordic inflate it; BG22 reads such a mode as absent.
- **IT8951 native drive modes** on the E1003 without a framebuffer, native `0x0076` partials,
  and drive-mode rectangles (`CMD_DRIVE_WRITE_START` RECT) on every target that can draw a
  window.
- E1003 measured grey levels as `0xB0` palettes in its drive preset.
- `docs/UPGRADING.md` § "Installing without a browser": esptool, adafruit-nrfutil, SWD and
  Commander commands per target.

### Changed

- **ESP32 battery voltage is read through the chip's ADC calibration** when
  `voltage_scaling_factor` is 1000 or more. The factor is then the divider ratio x1000
  (2:1 = 2000), one value per board. A smaller factor is the old raw-count factor and is
  read exactly as before, with one warning in the log. All ESP32 board presets with a sense
  pin now ship 2000. A config written from these presets reads about 25x too high on firmware
  older than this release.
- ESP32 asks for a 7.5-15 ms connection interval on connect, as Nordic and the OTA path do;
  image transfers from a Linux central no longer run at 45 ms.
- The XIAO nRF54LM20A overlay disables the board peripherals the firmware does not use.
- Protocol headers: opendisplay-protocol structs 2.8, plus the 2.11 SystemConfig fields.
- `0x004E` GDEY0579F52 is a glass entry, byte-identical with the website preset.
- Docs list `esp32-wrover-e-n4r8` and `s3-n4r2` as shipping boards. Both have release images
  from 3.1.0 on.

### Not verified on hardware

- Sleep-hold pins (no current measured on the E1003), the deep-sleep cycle, and the presets'
  new entries.

## [3.2.0]

Frame layout for panels that take their frame split across two controllers or in a reordered
row order, and the first preset that needs it.

### Breaking changes

- **Colour scheme 8 (BWGBRY_SPLIT) is refused.** It is now BWGBRY with `frame_split` HALVES, the
  same bytes. A device that stored scheme 8 (the EE02 dual Spectra 6 presets `0x002B` and
  `0x0042`) keeps its config and stays reachable, but refuses uploads and shows no boot screen
  until a 3.2-aware tool writes the config again with scheme 4 and `frame_split` 1. Rewrite the
  config before or right after updating those units.

### Added

- **Frame layout** (protocol structs 2.5). DisplayConfig `0x20` gains `frame_split`,
  `frame_scan`, `part_width`, `part_stride`, `plane_invert`, `pixel_pack` and `row_order`
  (offsets 33-41, from `reserved`). All zero is the plain linear frame every existing config
  already has. Undefined values and non-zero reserved bytes are refused at config load. The
  device forwards uploaded bytes unchanged; it reads the fields to size the frame and to draw
  its own boot screen in the same order. A host older than 3.2 ignores the fields and misdraws
  a panel that uses them.
- **GDEY0579F52 5.79in BWRY** (panel id 78, preset `0x004E`): `frame_split` HALVES +
  `row_order` FOLD, mode `full`, drawn on glass on EE04.
- **CrowPanel 5.79in** (`0x0033`): split layout from bb_epaper, not tried on glass.

### Changed

- Protocol headers vendored byte for byte from opendisplay-protocol: structs 2.6 (panel ids 78
  and 3005, sensors AHT20 / PCF8563, `NM420_INIT`, config packet 0xB3, escapes WINDOW / FILL,
  ActionInfoResponse `tables`) and protocol 2.5. No wire change beyond those already shipped.

## [3.0.0]

The first release of `Firmware_Unified`. It replaces three firmware lines with one source tree:

- `OpenDisplay/Firmware` 2.x (ESP32 and nRF52840, Arduino);
- `Firmware_NRF54` 1.1.x;
- `Firmware_Silabs` 2.x (EFR32BG22).

It is published **only** from `OpenDisplay/Firmware_Unified`, under asset names that no 2.x
updater matches. The reason: a 2.x device that an old updater moved to 3.0 would come up with
no way to drive its panel, so old updaters must not see 3.0 at all. See
[docs/RELEASE_ARTEFACTS.md](docs/RELEASE_ARTEFACTS.md) §1.

> Items marked *(pending merge: `v3/<stream>`)* are on a branch that has to land before the
> tag. [docs/RELEASE_CHECKLIST_3.0.md](docs/RELEASE_CHECKLIST_3.0.md) lists the branches and the
> order to merge them in. If a branch does not land, delete its lines here.

### Breaking changes

- **Panel driving is config-driven.**
  - The device drives its panel from drive packets `0xAE`-`0xB1` stored in its config:
    init/refresh sequences, LUTs, palette and code map. It no longer relies on a built-in
    panel table.
    - BG22 has no built-in table at all. A config without drive packets leaves the panel
      blank: no boot screen, and image uploads are refused. BLE, config and OTA still work.
    - ESP32 and Nordic still keep bb_epaper (and FastEPD on ESP32) beside the config-driven
      path for the panels they already know.
  - Config packets `0x2E`-`0x31` are retired. Firmware walks past them and never acts on them.
- **Config format Rev 2.** Packet types `0x80` and above form an indexed tail, and a config is
  now larger:
  - BG22 accepts up to 3120 B (2.x: 2048 B). A 3.0 config may therefore not be readable after a
    downgrade to 2.x.
  - Clients older than 3.0 cannot write drive packets. A full config write from such a client
    removes them, and the panel then goes dark until a 3.0-aware tool writes them again. The
    firmware accepts that write without complaint.
- **ESP32 keeps its config and key in NVS, not LittleFS.** 2.x `/config.bin` is not imported.
  Moving from 2.x is a fresh install: the config and the encryption key are both lost. On C3,
  C6 and the classic ESP32 the partition table also changes (`huge_app` → `min_spiffs_4MB`, so
  two app slots).
- **nRF52840 changes bootloader layout.** MCUboot dual-slot now sits behind the Adafruit
  bootloader, and the s140 SoftDevice is erased. Moving from 2.x needs **one USB serial-DFU
  visit per device**, in two packages. After that:
  - updates are BLE SMP (or USB);
  - the Adafruit BLE DFU (OTAFIX) path no longer exists.
- **Opcode `0x0052` is POWER_OFF.** `py-opendisplay` 7.15.0 sends it from `deep_sleep()`. On
  ESP32 latch boards that cuts the power rail.
- **Version numbers.** Every target reports 3.0.0 in `0x0043` (major, minor, SHA, patch).
  - BG22's `SL_APPLICATION_VERSION` becomes `(major<<16)|(minor<<8)|patch` = 196608. 2.x used
    `(major<<8)|minor`. *(pending merge: `v3/bg22`)*
  - "major ≥ 2 means Unified" no longer holds: `Firmware` is at 2.27 and `Firmware_Silabs` at
    2.3.

### Added

- **Config-driven EPD engine** (`od_epd`), shared across targets, with these opcodes:
  - `0x0085` drive write;
  - `0x0084` SPI_RAW;
  - `0x0046` READ_IDENT.
- **16-colour drive** on BWRY panels where measured: EN04 2.9in, ODBEEBA6 2.9in, 3.5in, 1.54in.
- **BLE OTA:**
  - ESP32: mcumgr SMP, with rollback (a new bootloader is needed, and arrives with the USB
    install).
  - nRF52840: MCUboot SMP, with rollback.
  - nRF54: MCUboot SMP, the same partition map as `Firmware_NRF54` 1.1.1.
  - BG22: `.gbl` through AppLoader, as before.
- **Image store** on external SPI NOR (BG22, nRF52840/XIAO).
- **Action system** (button, NFC and temperature triggers) on BG22, and on ESP32 without the
  display-slot effect. BG22 also advertises Find My: network A, and network G (FMDN) at 2.3.0
  parity -- the static SECP160R1 frame from `advertisement_key`, hashed-flags byte 0x00. A
  SECP256R1 config (`fmdn_curve` 1) advertises nothing; there are no on-device rotating EIDs.
  Treat both as experimental; see Known limitations.
- **Release contract:** `manifest.json` (schema `opendisplay-release/1`) and `SHA256SUMS`
  describe every asset, its board, its flash offset and the flows that use it. The ESP32 web
  flasher gets two manifests:
  - an install manifest that erases the config;
  - an update manifest that keeps it, because it never writes 0x9000-0xDFFF.

  *(update parts and the `s3-n4r2` / `esp32-wrover-e-n4r8` boards pending merge:
  `v3/esp32-resync`)*

### Changed

- One version line for all targets, and one CI pipeline that builds all three toolchains.
  Release builds are drafts until a maintainer publishes them.
- ESP32 is built with ESP-IDF 5.5.4 rather than Arduino. Nordic uses nRF Connect SDK 3.3.1.
  BG22 uses Simplicity SDK 2025.12.2.

### Removed

- The nRF52840 Adafruit-only image (UF2 drag-and-drop with no OTA). It remains a build option
  (`OD_NRF52840_MCUBOOT=0`) but is not released.
- `-debug` board variants are no longer release assets. They are still built in CI.

### Upgrade path

Full steps per target, with what has and has not been run on hardware:
[docs/UPGRADING.md](docs/UPGRADING.md).

| From | To 3.0.0 | Config kept? |
|---|---|---|
| ESP32 `Firmware` 2.x | USB install (`-merged.bin`, install manifest), then configure again and provision the key again | **No** |
| ESP32 3.x | USB update manifest, or BLE SMP with `-app.bin` | Yes |
| nRF52840 `Firmware` 2.x | **One-time** USB serial DFU: `usb-1-sd-erase.zip`, then `usb-2-install.zip` | Treat as no |
| nRF52840 3.x | BLE SMP with `-ota.bin` | Yes |
| nRF54 `Firmware_NRF54` 1.1.x | BLE SMP with `-ota.bin` / `-dfu.zip` (UNTESTED from 1.1.1) | Not verified |
| BG22 `Firmware_Silabs` 2.x | BLE `.gbl`, then a **mandatory** config migration that writes the drive packets | Yes, but blank until migrated |

### Known limitations

- **Nordic images are signed with MCUboot's published debug key**, unless the release was
  built with project keys (`manifest.json` → `signing.mcuboot`). Anyone can sign an image
  such a device will accept. The key is one swappable input (`OD_MCUBOOT_KEY_DIR`, or the CI
  secrets `OD_MCUBOOT_KEY_P256` / `OD_MCUBOOT_KEY_ED25519`). Changing it later means one USB
  visit per device, because MCUboot accepts only images signed with the key it was built with.
- **ESP32 and BG22 OTA images are unsigned.** Only image checksums are checked.
- **OTA is gated only by the app-layer session.**
  - With encryption off, the SMP service (ESP32, Nordic) and AppLoader entry (BG22) are open to
    any peer in range.
  - With encryption on, one authenticated `ENTER_DFU` opens SMP to any peer until reboot.
- **Bidirectional CCM nonce reuse.** Both directions of a session use the same key and the
  same nonce sequence. That can leak the overlapping plaintext of host and device frames
  (confidentiality, not forgery). Fixing it needs a protocol revision, so firmware alone
  cannot.
- **First key provisioning crosses the air in plaintext.**
- **ESP32 and nRF52840 confirm a new OTA image right after BLE starts**, so rollback catches only early
  crashes.
- **BG22 temperature trigger has no deadband** and can retrigger repeatedly ("chatter").
  BUTTON_LONG is never emitted.
- **EN04 boot refresh takes about 34 s**, past the 30 s limit, so BLE comes up late.
- **Encrypted SMP OTA, and 0x0085/SPI_RAW through the shared path on an ESP32 SPI board, are
  not yet run on hardware.** [docs/HARDWARE_VERIFICATION_CHECKLIST.md](docs/HARDWARE_VERIFICATION_CHECKLIST.md)
  is the per-board record.
- **No downgrade support.** Old flashers can write 2.x over a 3.0 unit. Whether 2.x then reads
  what it finds is not verified.
- **`esp32-s3-N4R2` and `esp32-wrover-e-N4R8`** exist only once `v3/esp32-resync` merges.
  Without it they stay on `Firmware` 2.27.x.
