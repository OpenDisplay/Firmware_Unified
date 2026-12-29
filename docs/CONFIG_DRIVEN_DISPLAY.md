# Config-driven display path

Every panel command on this path comes from the config's drive packets or the optional controller
probe. The drive packets are 0xAE display_mode, 0xAF display_lut and 0xB1 display_panel
(0xB0 calibration is host-only). Firmware holds no panel
table and no framebuffer. This file is the contract between that firmware path, the panel
database that generates the packets (`panels/` in the panel-data stream), and hosts.

Status: host-tested (`tests/host/display_test.c`, `epd_seq_test.c`, `xfer_split_test.c`) and
building on Nordic (nRF52840 MCUboot, nRF54L15, nRF54LM20A), BG22 and all 13 ESP32 boards.
**Not verified on hardware on any target.**

## Layers

| layer | file | owns |
|---|---|---|
| od_display | `shared/core/od_display.c` | session per operation: resolve panel + mode, temp policy, rail up/down, stream, refresh tail, sleep. Uploads (0x70/0x76/PIPE), 0x0085 drive transfers, the boot screen, the image store |
| od_epd_cfg | `shared/core/od_epd_cfg.c` | binds od_epd to the stored config (od_cfg_index reads bodies on demand); marker-budget stream writer; mode by name; temp policy |
| od_epd | `shared/core/od_epd.c` | the sequence interpreter: validate before any I/O, walk, pause at image markers |
| target | `od_drive_app.h`, `od_display_app.h`, `od_xfer_app.h` seams | rail and settle times, SPI bus, pins, die sensor, watchdog phase, flash diverts |

Nordic (`targets/nordic-zephyr/src/opendisplay_display.c`) and ESP32
(`targets/esp32-idf/src/od_display_esp.cpp`, `display_service.cpp`) take all three shared
layers. BG22 keeps its own adapter over od_epd for flash. ESP32 additionally keeps FastEPD for
the panels a built-in controller driver drives (IT8951, parallel); see "Built-in controller
drivers" below.

## Controller probing on ESP32

For an SPI display with a 0xB4 probe and usable 0xB5 alternate drive packets, ESP32 probes on
the first use of the drive data and selects the alternate set on a match. A config without a
probe uses its ordinary drive packets. Hosts read the ordinary drive packets for metadata
and preserve the candidate records when round-tripping the config. See the
[0xB4–0xB5 packet rules](../shared/protocol/opendisplay_structs.h) when writing or replacing a set.
The first raw SPI OPEN can run the probe even with the panel-init flag clear.

## Mode conventions (decided 2026-11-11)

**Identity.** A mode is identified by its 0xAE `mode_index` (body byte 1), never by packet order:
CMD_DRIVE_WRITE_START's mode byte, the 0xB0 palette and every name lookup resolve through it.
Packets may be written in any order and indices may have gaps (a gap is `BAD_MODE`).

**Duplicates.** The first packet wins, everywhere: the first 0xB1 per display, the first 0xAE per
`(instance, mode_index)`, the first 0xAF per `(instance, lut_slot)`, the first 0xB2. A later
duplicate is ignored, never merged; a short or broken first copy is not rescued by a later one.

**Names.** Matched on the 12-byte 0xAE name, case-insensitively, NUL-padded. Two names are
reserved: `fast` and `partial`. Every other name (e.g. `colour16`) is free and reached only
through CMD_DRIVE_WRITE_START.

- **mode 0 is always the panel's default full refresh**, and the fallback for every client that
  knows nothing about modes. A 2.x client derives the pixel format from DisplayConfig 0x20
  (`panel_ic_type` + `color_scheme`) and uploads with 0x70/0x71/0x72 (with or without
  compression) or PIPE; firmware renders that through mode 0. Ordinary uploads and the boot
  screen use it.
- **"fast"**: when the 0x0072 refresh byte is FAST (1) on a full upload, mode 0's head and image
  run, then the *tail* of "fast" (the steps after its last image marker).
- **"partial"** drives 0x0076 / PIPE partial updates. A partial START needs a usable mode by
  that name in the drive set selected for the display. The 0x20 flag alone is insufficient.

**Fallback to mode 0.** A named mode that is absent, or whose temperature window excludes the
current reading under `REJECT` or `SUBSTITUTE` (`ADVISORY` runs anyway), is not used:

- FAST without a usable "fast" runs mode 0's own tail (a plain full refresh);
- without a usable "partial" the panel reports no partial support, so a partial START is
  refused `OD_ERR_PARTIAL_UNSUPPORTED` / `OD_ERR_PIPE_START_PARTIAL_UNSUPPORTED` and the client
  sends a full upload (mode 0) -- the reaction every 2.x client already has;
- CMD_DRIVE_WRITE_START under `SUBSTITUTE` substitutes **mode 0**, and only when mode 0's own
  window covers the reading; otherwise `OD_ERR_DRIVE_TEMP_RANGE`. (Was "the lowest mode whose
  window covers it", which could land on a windowless mode such as "fast" at 50 C.) The ACK's
  mode byte reports the substitution; a NACK echoes the requested mode, with one exception below.

**A substitution a compressed START cannot take.** A compressed START carries
`uncompressed_size` and its first zlib bytes, both made for the requested mode. When mode 0's
stream is a different size (fewer passes, as with a 3-pass Spectra `colour24`, or another
scheme) and the declared size is the requested mode's, the device answers
`[FF 85 06 00]`: `OD_ERR_DRIVE_TEMP_RANGE` with the mode byte naming **mode 0**, the mode it
would have run, before any panel I/O. That mode byte differs from the request only in this
case, so a host reads it as "substituted, nothing driven" rather than "no mode covers the
reading" (which still echoes the request). The ACK the uncompressed START gets is not used
here: an ACK opens a transfer, and the stream this START has already begun belongs to the
other mode. A declared size that is mode 0's is accepted as mode 0, as before; one that is
neither stays `BAD_SIZE`. Uncompressed STARTs, which declare no size, are unchanged: they
are ACKed with mode 0, which is how py-opendisplay 8.13.1 retries after the old `0x04`.
`shared/core/od_drive_subst.h`; tests `tests/host/drive_cmd_test.c`
(`test_start_substitute_compressed`, native GRAY16 case), `silabs_fault_test.c`.

**The mode-0 invariant.** For every display: an 0xAE with `mode_index` 0 exists, has a sequence,
is single-pass, and its `color_scheme` is 0xFF or equal to 0x20's `color_scheme` -- so its frame
is exactly the 2.x frame for that scheme (`od_color_direct_geometry(0x20.color_scheme)`, the
geometry every upload path computes). The panel database guarantees it for every preset
(`tests/panels/test_panels.py`, `Mode0Invariant`).

*Enforcement: flag, not reject.* A stored config that breaks it is treated exactly like a config
without drive packets: `od_cfg_has_drive_data()` is false, so READ_IDENT sets NEEDS_MIGRATION,
every upload START NACKs `0x08`, and the boot screen is skipped. CMD_DRIVE_WRITE_START still
loads it and may name any of its other modes. Rejecting it at CONFIG_WRITE was not chosen: the
write path would have to parse drive packets on every target (BG22 has ~5 KB of flash left),
a rejected write leaves the previous config in place with no reason a 2.x-style host can
display, and the flag already gives a 3.x host the precise remedy (rewrite from the panel
database) while keeping the device reachable.

## Image markers and plane order

The frame bytes for a pass are split across the sequence's image markers in order. Each marker
takes a budget:

- `IMAGE` takes one controller plane on a CONTROLLER_PLANES frame (BWR, BWY, GRAY4: plane 0 then
  plane 1, as on the wire), and the whole frame otherwise (MONO, BWRY, 4 bpp).
- `IMAGE_SLICE part/of` takes frame/of, as the protocol says, on every layout; on SPLIT_HALVES
  `x/2` takes that half's exact size.

So a two-plane frame reads identically as `IMAGE, IMAGE` or `IMAGE_SLICE 0/2, 1/2`. A sequence
with fewer markers than the layout needs fails at the plane boundary instead of overrunning.
Multi-pass: a frame boundary is a pass boundary; the pass's tail (refresh) runs inside the write
that completes it, then the next pass's head.

**Partial wire format**: OLD plane, then NEW plane, `plane_bytes` each (1 bpp, byte-aligned
rectangle). The "partial" mode's two markers take them in that order. A rectangle smaller than
the panel needs a sequence carrying `WINDOW` (it is refused UNSUP otherwise, before any I/O,
because the controller would be written from the origin). Sequences should `FILL` both RAM
planes first, as bb_epaper did. In the panel database (schema minor 1, `panels/generated/`) the
default class (ESP32, Nordic) gives 28 panels' partial modes WINDOW (+ FILL), so they accept any
byte-aligned rectangle; BG22's class has no WINDOW/FILL, so there partial modes accept only a
whole-panel rectangle. EP213ZZ (0x0049) keeps a whole-panel partial on every target (its RAM X
offset is not expressible as WINDOW geometry).

## 3.0 escapes (WINDOW, FILL)

| esc | args | meaning |
|---|---|---|
| 0x0C WINDOW | `[n][(kind,val)*n]` | one step of n bytes (cmd first); kind 0 literal, kind 1 geometry: bits 2..0 select x0, x1, y0, y1, W-1, H-1, w, h; bit 3 /8; bit 4 mirror; bit 5 high byte |
| 0x0D FILL | `[cmd][value][flags]` | cmd + a plane of `value`; flags bits 1..0 bpp (1/2/4), bit 7 window instead of panel |

The window is the partial rectangle during a partial update and the whole panel otherwise.
Both compile out on BG22 (`OD_EPD_WITH_WINDOW=0`), where a sequence using them is refused
SEQ_UNSUPPORTED. Both are in `DriveSeqEscape` (`shared/protocol/opendisplay_structs.h`), final
since 2026-11-11.

## Limits

| | default (Nordic, ESP32, host) | BG22 |
|---|---|---|
| mode sequence length | no cap (the record) | no cap (the record) |
| `OD_EPD_MAX_SEQ_STEPS` | 128 | 128 |
| `OD_EPD_SEQ_WINDOW` (sequence bytes resident in RAM) | 128 B | 128 B |
| `OD_EPD_SLEEP_SEQ_MAX` | 20 B | 20 B |
| `OD_EPD_LUT_BYTES` | 535 B | 535 B |

The rail bleed is panel data, not firmware: a panel whose boost caps and VCOM must bleed before
the board rail drops ends its 0xB1 sleep sequence with a DELAY (the 4.2in SSD16xx, 0x0002 and
0x0044: 200 ms after its discharge commands). Every other panel's rail drops straight after its
sleep sequence.

A mode sequence is not copied into RAM: od_epd reads it from the stored record through
`io->seq_read` into a 128-byte window as it walks, for validation and execution alike (the sleep
sequence is read from the descriptor's copy). The only bound is the step cap, 128 on every
target. It exists to stop a runaway or hostile sequence, not to save memory; the largest panel
in the database has 79 steps. 128 B is the window because it holds every escape with its
arguments whole (the largest, SUBST or WINDOW with 32 pairs, is 67 B) and every step of 70 of the
77 database panels. The other seven (0x001B, 0x0020, 0x002F, 0x0043, 0x004B, 0x004C with a
154-byte 0x32 waveform-register step, 0x0044 with 229 B) send that one step as the command plus
two data runs, which is how a LUT slot and the frame already reach the bus (one `data()` call
per run, D/C held high). The bytes are the same as 2.x (the panel replay compares them); the
split itself has not been checked on glass for those seven panels. A host cannot query these
limits; it should refuse more than 128 steps before writing.

A pass reads the stored record from begin to the end of its tail, pausing at the image marker
while the frame arrives. For that whole span the display binding holds config writes:
`od_config_store_save()` returns `OD_CONFIG_STORE_BUSY` and the CONFIG_WRITE is NACKed as a
failed save, so the host retries after the refresh. `od_config_store_clear()` is never held (it
is the security erase ahead of an unauthenticated rewrite), so od_epd also compares the store's
generation counter before every read: a moved config, or a storage read that fails or comes back
short, fails the pass (`OD_EPD_RC_STALE`, `OD_EPD_RC_IO`) and, if the panel has already seen I/O,
runs the sleep sequence before returning; the caller's own sleep afterwards is absorbed so the
panel sees it once. A failure before the first panel I/O touches nothing, as any refusal.

## Escape support per target

| escape | Nordic | ESP32 | BG22 | notes |
|---|---|---|---|---|
| SET_PIN | yes | yes | yes | Nordic and ESP32 use GPIO for level 0/1 (output) and level 2 (input). On ESP32, `SET_PIN DATA 2` succeeds and leaves DATA under SPI control. `READ_SCRATCH` releases DATA during the read. On ESP32, levels 0 and 1 on DATA or on a GPIO without output capability, any `SET_PIN` on CLK, and references to unwired pins cause validation to refuse the whole sequence. |
| CS_SELECT | yes | yes | yes | offered only when `cs_pin_2` is wired and distinct |
| READ_SCRATCH | **no** | yes | yes | ESP32 reads on the display's data pin only, with no pull. The Nordic bus is write-only |
| WRITE_SCRATCH, LUT, LUT_SLICE, IMAGE_SLICE, SUBST, DELAY, BUSY | yes | yes | yes | LUT steps work after the image marker too |
| WINDOW, FILL | yes | yes | no | final |
| PIXEL_XFORM, TEMP_PATCH | no | yes | no | PIXEL_XFORM expands one whole-panel IMAGE from 1 bpp to 2 bpp through the sequence map (two markers are refused). TEMP_PATCH uses the board temperature at the start of the pass and `value_unknown` when there is no reading |

An escape the target does not implement causes it to refuse the whole sequence before sending
any of its steps (wire: OD_ERR_DRIVE_SEQ_UNSUPPORTED under 0x0085).

On ESP32, a read of any other pin is refused at validation. The command and read use separate CS
windows. The read holds CS low across all reply bytes with D/C high, samples MSB first on
rising clock edges, and logs the bytes.

## A config without drive packets ("needs migration")

A 2.x config after an OTA has a display (0x20) but no 0xAE/0xB1. Firmware then draws nothing:

- **Upload starts NACK `0x08` (OD_ERR_NEEDS_MIGRATION, protocol § 4h)**:
  `[FF][70][08][00]` (0x70 START; its other refusals stay the 2-byte `[FF][70]`), `[FF][76][08][00]`,
  `[FF][80][08][00]` (PIPE START). 0x08 is free in both the OD_ERR_PARTIAL_* and the
  OD_ERR_PIPE_START_* namespaces. 0x0085 keeps OD_ERR_DRIVE_NO_CONFIG (0x02).
- The **boot screen is skipped**, and not latched: the first config write that brings drive
  packets shows it (Nordic, from the loop once the link is idle).
- The image store refuses to display a slot.
- Hosts learn the state from READ_IDENT's NEEDS_MIGRATION flag (below). The MSD has no free status bit (bit 3 is
  ENCRYPTION_ENABLED, bits 4-7 the loop counter), so it does not carry this.

### Config writes are stored exactly as sent

Firmware does not merge or carry anything across a config write. A 2.x client that rewrites the
config without drive packets leaves a device with none: it draws nothing, uploads NACK at START
(above) and READ_IDENT reports NEEDS_MIGRATION, which is how a 3.x client detects the device and
repairs it by writing a complete config. A config write never reads the stored record, so a
damaged record (bad CRC, magic or length) never blocks its own replacement.

## READ_IDENT (0x0046)

Shared handler `shared/core/od_cmd_ident.c` on every target that sets `OD_CAP_READ_IDENT`
(BG22, Nordic, ESP32). Plaintext, pre-gate. Exact layout (decided 2026-11-11):

| offset | size | field |
|---|---|---|
| 0 | 1 | `0x00` ACK |
| 1 | 1 | `0x46` |
| 2 | 1 | `proto_minor`, implemented protocol minor (`OD_IMPLEMENTED_PROTOCOL_MINOR`) |
| 3 | 1 | `fw_target`, one per MCU family: `0x01` ESP32, `0x02` nRF54, `0x03` EFR32BG22, `0x04` nRF52811 (legacy, reserved), `0x05` nRF52840 |
| 4 | 1 | `count` (0..4) |
| 5 | 7 x count | per display: `panel_ic_type` LE16, `pixel_width` LE16, `pixel_height` LE16, `color_scheme` |
| 5+7n | 1 | `flags` (below) |
| 6+7n | 2 | `max_config` LE16: largest config a CONFIG_WRITE accepts = min(stored-config cap, MAX_CONFIG_CHUNKS x CONFIG_CHUNK_SIZE). 4000 on ESP32/Nordic, 3120 on BG22 |
| 8+7n | 2 | `max_seq_steps` LE16: most steps one drive sequence may have (128 everywhere) |
| 10+7n | 1 | `escapes`: bit0 WINDOW (0x0C), bit1 FILL (0x0D) compiled in; 0 on BG22, 0x03 elsewhere; bits 2-7 reserved 0 |
| 11+7n | 1 | `board_len` (0..32; 0 = not a release board) |
| 12+7n | `board_len` | release board, ASCII `[a-z0-9_-]`, exactly the release manifest's `boards[].board` (`s3-n32r8-extuart`, `xiao_nrf52840`, `bg22`); a `-debug` ESP32 board reports its release board. Set by the build (`OD_IDENT_BOARD`). Firmware before this field ends after `escapes`: unknown |

`flags`:

| bit | name | meaning |
|---|---|---|
| 0 | CONFIG_DRIVEN | this firmware drives panels from drive packets (`OD_IDENT_CONFIG_DRIVEN`, default 1) |
| 1 | NEEDS_MIGRATION | a configured display cannot be drawn: no 0xB1 + mode 0 for its instance, or mode 0 breaks the mode-0 rule (§ Mode conventions). Write a config from the panel database |
| 2 | BUILTIN_DRIVER | a display is driven by a native controller driver selected by config packet 0xB3 (ESP32: IT8951, FastEPD parallel); such a display never sets NEEDS_MIGRATION |
| 3-7 | reserved, 0 | |

Compatibility: a 2.x reader stops after `count * 7` record bytes and never sees the tail; a 2.x
firmware ends there, so "no tail" means "2.x / unknown". The tail may grow: read it by length.
The 2.x nRF52840 builds answered `fw_target` 0x01; 3.0 nRF52840 answers 0x05 (0x01 is ESP32 only).

## code_map

0xB1 carries `code_map[4]` (logical colour to panel 2-bit code). Firmware stores it and exposes
it (`od_epd_cfg_code_map()`) but **does not apply it**: frame bytes reach the panel as the host
sent them, so hosts send panel codes. Whether firmware should remap instead is an open decision.
Codes in 0xB0 are panel codes already and must never be remapped.

For GRAY4 (scheme 5) `code_map[level]` (level 0 black .. 3 white) is the panel code only when
`panel_flags` bit 2 `OD_PANEL_FLAG_GRAY4_MAP` is set; otherwise the map is BWRY's and the fallback
applies: (3,2,1,0) for panel_ic 0x0028 and 0x0048, (3,1,2,0) for every other panel. The boot
screen draws GRAY4 through that rule (`od_cfg_gray4_code_map()`). In panels.yaml a GRAY4 panel
declares its map as `colour: {gray4_map: [..]}`, which sets the flag.

## Primitives the language still lacks

From the panel database's `blocked_on` ids, against this firmware:

| id | status |
|---|---|
| SEQ_MAX | gone: sequences stream from the record on every target, 128-step cap |
| LUT_AFTER_IMAGE | done: LUT context survives the image pause |
| SET_PIN_RESET | done on Nordic and BG22 (SET_PIN with OD_SEQ_PINREF_RESET) |
| WINDOW | escape 0x0C (+ FILL 0x0D); the generator does not emit it yet |
| CS_BOTH | not added, deliberately: the panel database expands every both-CS transfer into a cs0 copy then a cs1 copy (its D6), so no flow needs it. Making CS_SELECT take 2 would be a value BG22 accepts at validation and then fails at runtime |
| PIXEL_XFORM | ESP32 expands one 1 bpp plane to 2 bpp on the device with PIXEL_XFORM. `4BPP_DATA` and the Spectra nibble clamp still need host-side conversion. |
| READBACK | ESP32 detects alternate controllers using READ_SCRATCH in a 0xB4 probe and binds the matching 0xB5 drive set |
| IT8951, PARALLEL | out of scope for the sequence language; ESP32 selects a built-in driver by 0xB3 (below) |
| sleep > 20 B | not seen in the database; the longest is 19 B (0x0002 discharge + bleed DELAY) |

## ESP32 target

`targets/esp32-idf/src/od_display_esp.cpp` implements the od_drive_app / od_display_app /
od_ident_app seams, CMD_SPI_RAW and the boot policy; `display_service.cpp` the od_xfer_app glue;
`od_epd_esp.cpp` the panel bus (SPI2, mode 0, 8 MHz writes and 1 MHz 3-wire reads on the data
pin, with D/C, CS, CS2, RST and BUSY as GPIO). No panel library is linked for SPI panels
(`tools/check.sh`: "esp32: no panel library").

Build switches (`targets/esp32-idf/main/CMakeLists.txt`), all default 0 elsewhere:

| macro | effect |
|---|---|
| `OD_CAP_READ_IDENT=1`, `OD_IDENT_TARGET=OD_IDENT_TARGET_FIRMWARE` | 0x0046 answered |
| `OD_IDENT_NATIVE_PANELS=1` | `od_ident_app_native_panel()`: built-in-driver panels are not NEEDS_MIGRATION |
| `OD_DISPLAY_SHARED_BOOT_SINK=0` | od_display exports its boot sink as `od_display_boot_sink_*`; `boot_screen.cpp` picks od_display or FastEPD per frame |
| `OD_XFER_SPLIT_HALVES=1` | `od_xfer_panel_info_t.split_halves_ok`: SPLIT_HALVES uploads (dual-controller Spectra 6, 0x002B / 0x0042) start instead of being refused. Nordic sets it too, but still refuses a panel with a second chip select |
| `OD_CFG_INDEX_CONTROLLER=1` | od_cfg_index records 0xB3 |

Behaviour that is target logic rather than drive data:

| behaviour | where | why not data |
|---|---|---|
| Rail, AXP2101 bring-up, rail settle (`pwr_settle_10ms`, default 800 ms); keep-alive window (`screen_timeout_seconds`, max 30 s, 0 on AXP2101) | `pwrmgm()`, `rail_on/rail_release` | board power, not panel |
| Boot presence probe: reset, BUSY must reach idle within 2 s, else no boot screen and a raw rail cut | `boot_panel_responds()` | skipped for split panels, no BUSY/RST, or a 0xB1 that says BUSY is not usable |
| Shared SPI SD sockets described by `FlashConfig` are powered down or deselected before panel traffic | `od_sd_esp_prepare_panel()` | shared bus and socket power |
| Boot screen deferred after a config write that brings drive packets | `displayServiceDeferredBoot()` from `loop()` | as Nordic |
| Watchdog fed at every od_display phase change | `od_display_app_phase()` | multi-pass refreshes run inside one write |

Panel behaviour bb_epaper carried that the panel data does not yet encode (no target code
re-creates it, by design):

- 0x0027 (4.26in SSD1677): the register partial LUT and 0x22=0xDC trigger. The preset has only a
  "full" mode, so partial uploads are not offered on it.
- EP397 / EP426 partial RAM windows (Y-decrement, X-mirror): need WINDOW from the generator.

## Built-in controller drivers (0xB3 display_controller)

`OD_PKT_DISPLAY_CONTROLLER` in `shared/protocol/opendisplay_structs.h` (final since 2026-11-11;
the protocol repo still has to adopt it, docs/PROTOCOL_CHANGES_3.0.md).

Two panel classes cannot be driven by a command walk (analysis: the panel-data stream's
`panels/NOTES_special.md`). IT8951 speaks a 16-bit word protocol with a handshake per word and
needs values read back at runtime; a parallel panel has no controller, and the MCU clocks every
frame of the waveform. So the config does not describe their bytes. It **selects a built-in
driver and parameterises it**, which is what a board-id switch did before:

`[n][0xB3][len:2 LE]` + body (length-prefixed range, so older firmware steps over it):

| byte | field | |
|---|---|---|
| 0 | instance_number | the 0x20 display it describes |
| 1 | version | 0 |
| 2 | controller_class | 0 command-driven (drive packets), 1 IT8951 (SPI), 2 parallel (MCU-timed) |
| 3 | flags | bit 0 MIRRORED (rows reversed), bit 1 GRAY16 (4 bpp frame whatever the scheme), bit 2 TEMP_SENSOR (refresh temperature from the configured sensor) |
| 4-5 | vcom_mv LE | IT8951; 0 keeps the controller's stored VCOM |
| 6 | default_temp_c | int8, used without a sensor reading; 0x7F = the driver's default |
| 7 | parallel_panel | class 2: 1 Inkplate 5 V2, 2 Inkplate 10, 3 M5Stack PaperS3 (the board's bus/PMIC wiring, which FastEPD owns); any other value: the 0xB3 is ignored, like an unknown class |
| 8 | miso_pin | IT8951 read line, 0xFF none |
| 9 | en_pin | IT8951 board supply enable, 0xFF none |
| 10 | ite_en_pin | IT8951 controller enable, 0xFF none |
| 11 | reserved | 0; a longer body is accepted, the tail reserved |

SCLK, MOSI, CS, BUSY (HRDY) and RST stay in 0x20. If a board without a power latch names supply pins
in 0x01 (`pwr_pin_2` or `pwr_pin_3` can be an output and is not 0), the driver leaves `en_pin` and
`ite_en_pin` alone. The firmware drives the pins of the board high and keeps them so until deep
sleep, because they may supply more than the panel: on the Seeed EE03, pin 43 also supplies the
temperature sensor. ESP32 reads 0xB3 through
`targets/esp32-idf/src/od_controller_esp.cpp`; a FastEPD build drives class 1 and 2, every other
build treats them as undrivable (NEEDS_MIGRATION).

**0xB3 is the only selector** (decided 2026-11-11). `panel_ic_type` never picks a driver: a
config without 0xB3 is command-driven, so on an IT8951 or parallel board without drive packets
it behaves like any config without drive packets -- nothing is drawn and READ_IDENT reports
NEEDS_MIGRATION. The panel database carries the packet for every legacy id of these boards
(`panels/panels.yaml` `native_controllers`, emitted to `panels/generated/drive_presets.json`
`native_controllers`: 3000/3001 ED103TC2 on the reTerminal E1003, 3002/3003 Inkplate 5 V2 / 10,
3004 PaperS3, 3005 M5Paper) with that board's default pins; a client migrating such a config
appends it. The M5Paper entry also lists the 0x20 SPI pins the board needs, since the firmware
has no per-id pin defaults. The first 0xB3 for an instance wins, as for every per-instance
packet.

Not data, and not proposed as data: the IT8951 word protocol and its DEV_INFO / LISAR readback,
the IT8951 waveform-mode choice per refresh (INIT/GC16/DU/A2 stay in `display_it8951.cpp`), and
the parallel waveform engine. Like every packet, 0xB3 is stored only if the config write
contains it, so a config written by a client that does not know 0xB3 leaves such a board
undrawn until it is migrated.

## FastEPD parallel: why it stays on FastEPD

PaperS3, Inkplate 5 V2 / 10 (S3 boards) and the M5Paper's IT8951 (wrover build) stay on FastEPD,
selected by 0xB3. A parallel panel's "drive data" is a waveform matrix plus
a frame engine: the MCU strobes CKV/SPV and latches the source drivers for every row of every
frame, with microsecond timing and DMA over the LCD/i80 peripheral. A forward-only command walk
cannot express that, and the matrices alone (the one part that could be 0xAF-sized data) do
nothing without the engine. Moving them would add a second copy of FastEPD's tables to the
config for no behavioural gain, so the driver stays linked and the config only selects and
parameterises it.

