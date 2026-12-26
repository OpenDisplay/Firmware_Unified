# realtek-bee — Realtek RTL8752H e-paper tags

The RTL8752H ("Bee3Plus") tags: a Cortex-M0+ BLE SoC with 512 KB of internal XIP flash, FreeRTOS
in ROM behind Realtek's OSIF layer, and a closed system image (ROM patch, BLE upper stack) below
the application. The first board is the Solum ELM35R3C4C, a 3.5" 224×480 BWRY tag.

**Status: provisional target.** It builds, its plain-C updater has host tests, and it runs on one
ELM35R3C4C. What it does today:

- advertises as `OD` plus the last three address bytes, with the OpenDisplay MSD, and serves the
  0x2446 service;
- runs the shared command, config and SEC2 stack, R13 BLE claiming included;
- keeps config and secrets in internal flash, safely across power loss;
- drives the panel from the config's drive packets (shared `od_display`) over a bit-banged SPI
  bus, for full uploads (0x0070, raw or zlib) and PIPE (window 2);
- runs LED patterns (0x0073) on the board's RGB LED;
- reports the battery voltage (the internal VBAT channel) and the die temperature in the MSD;
- sleeps between advertising events (DLPS);
- updates itself over BLE (below).

## Build

```bash
REALTEK_SDK_DIR=/path/to/sdk ARM_GNU_DIR=/path/to/arm-gnu-toolchain targets/realtek-bee/build.sh
```

Output: `targets/realtek-bee/build/opendisplay_rtk.bin`, the application bank's raw image, linked
at `0x836000`.

Neither the toolchain nor the SDK is vendored:

| What | Where it comes from |
|---|---|
| `ARM_GNU_DIR` | Arm GNU Toolchain 14.2.rel1 (`arm-none-eabi`). The directory holds `bin/arm-none-eabi-gcc`. Without it the compiler is taken from `PATH`. |
| `REALTEK_SDK_DIR` | the RTL8752H SDK 1.2.0 as carried in `github.com/atc1441/ATC_RTL_BLE_OEPL`, directory `ATC_RTL_BLE_OEPL_8752HJL/sdk` (commit `6b3b782c`). The directory holds `lib/librtl8752h_sdk.a`. |

The build copies three files of the SDK's sample application, next to `sdk/` in that repository:
`config/mem_config.h`, `config/otp_config.h` and the linker script `gcc/app.ld`, which it corrects
in the build directory. The headers the SDK includes by name that describe this board and
application (`board.h`, `flash_map.h`, `app_flags.h`) are in `config/`.

Build options, all bring-up aids:

| Option | Default | What |
|---|---|---|
| `OD_CAP_BLE_CLAIM_V2` | ON | R13 BLE claiming; `build.sh` resets it in reused build directories |
| `OD_RTK_UART_DOWNLOAD` | ON | the line `ODDL\n` on the debug UART restarts into the ROM's UART download mode (anyone with the UART can then flash the tag) |
| `OD_RTK_BLE_TRACE` | ON | one UART line per frame in and out |
| `OD_RTK_DLPS` | ON | sleep between radio events while idle |

## Flashing over UART

The ROM's UART bootloader takes the image: the debug UART is P3_0 (TX) and P3_1 (RX) at 115200
baud. Hold the DL pad low through a reset, or, on a running tag built with
`OD_RTK_UART_DOWNLOAD`, send `ODDL\n` twice about 200 ms apart (the first byte only wakes the chip
from DLPS) and reset. Then write the image with atc1441's `rtl8762_loader.py flash-write --addr
0x836000`.

A tag still on its stock firmware needs the matching system image first, once: write
`data_0x801000.bin` from atc1441's `ATC_RTL_BLE_OEPL_8752HJL/gcc` to `0x801000`, then the
application. The stock system image boots the stock application and never starts `0x836000`.

## Pins

A config pin byte is the SDK's pin number: `port * 8 + bit` for P0_0..P4_3 (P0_0 = 0, P3_3 = 27,
P4_0 = 32), and 37/38 for P5_1/P5_2 as the SDK numbers them; 0xFF is "not present". Refused: the
SWD pads P1_0/P1_1, the debug UART P3_0/P3_1, and numbers the chip does not bond out
(`src/od_rtk_pins.h`).

ELM35R3C4C: RST P0_0 (0), DC P0_1 (1), CS P0_2 (2), CLK P0_4 (4), MOSI P0_6 (6), BUSY P3_3 (27,
low = busy), panel rail P0_5 (5, high = on), on panel id 0xF004 (provisional). The panel's BS pad
P3_2 is held low by the target (`config/board.h`), not by the config. RGB LED P2_5/P2_6/P2_7,
active low. Board preset `rtk-elm35`, display preset `rtk-ep35yr-224x480`.

On this board the rail switch does not cut the panel controller's supply. After the sleep
sequence the target therefore holds RST and CS high (RST low would keep the controller in
hardware reset, about 45 µA) and the data lines low; the next refresh's reset pulse wakes it.

## Power

The chip enters DLPS between radio events whenever nothing is connected, queued, uploading or
refreshing, no LED pattern runs and the debug UART window is closed: 30 s after boot, and after
an RX edge wakes the chip 1 s, growing to 10 s once a byte of the download line arrives. A line
that keeps waking the chip without one (an unpowered adapter holding it low) disarms the RX wake
for 10 minutes. Advertising runs at 1 s, and at 30 ms for 5 s after boot, a disconnect or an
`od_adv_app_boost()` caller. The unused external SPI NOR is put into deep power-down at boot and
the NFC tag chip is left unpowered. Measured on an ELM35R3C4C at 3.0 V: about 1 µA floor between
events and about 50 µA mean while idle.

## Flash layout (`config/flash_map.h`, `src/od_rtk_layout.h`)

| Range | Use |
|---|---|
| `0x801000–0x836000` | system image (OEM header, ROM patch, BLE stack): written once at the first install, never by the firmware |
| `0x836000–0x857000` | application bank (132 KB) |
| `0x858000–0x85C000` | the BLE stack's FTL (bonds): never written |
| `0x85C000–0x87A000` | update staging (120 KB, the top of the tool's OTA Tmp) |
| `0x87A000–0x87E000` | config, two 8 KB banks |
| `0x87E000–0x880000` | SEC2 secrets and the random generator's seed, two 4 KB banks |

`src/od_rtk_flash.c` refuses any erase or program outside the staging area and the record store.
Only the install routine writes the application bank. Each store keeps two banks, written payload
first and header last, so a power cut leaves either the old record or the new one.

## Firmware update over BLE (`src/od_rtk_ota.h`)

**SEC2-gated** like the other targets' DFU transports: every op but STATUS answers `locked` until
an authenticated `CMD_ENTER_DFU` (0x0051) on the same link, so only a claimed tag takes an update.
BEGIN and INSTALL also need the session that sent ENTER_DFU to be live. It runs on its own GATT
service, `6f64f100-1e1e-4c4b-8b5a-7454534c5200`, characteristic `…f101` (write, notify).

| Op | Request | Reply |
|---|---|---|
| `0x01` BEGIN | `u32 len`, `sha256[32]` | `81 00 len`, once staging is erased |
| `0x02` DATA | `u32 off`, bytes (sequential) | none; an error latches |
| `0x03` FINISH | — | `83 00 len`, once header and SHA-256 check out |
| `0x04` INSTALL | — | `84 00 len`; resets after 1.5 s, the next boot installs |
| `0x05` STATUS | — | `85 state u32 next u32 len err boot FF` |
| `0x06` ABORT | — | `86 00` |

Before INSTALL is accepted the staged image must match its length (at most 122880 bytes), the
SHA-256 sent with BEGIN, and the running image's vendor header: IC type, image id, the ROM
symbol-table UUID, executed in place, not encrypted, base `0x836000`, entry point inside the
image. Images are not signed. INSTALL leaves an install request in RAM that survives the reset;
the next boot, before the OS and the BLE stack start, checks the staged image again and that the
flash's block protection is off, then copies it over the application bank from RAM (erase,
program and read back per sector, up to three tries) and resets. Until then the running image is
never touched: a failed, aborted or disconnected upload, or a request that no longer checks out,
leaves it as it was.

**Residual risk:** a power cut during the copy itself (about two seconds) leaves no bootable
application. The ROM's UART bootloader is unaffected; reflash over UART as above.

`tools/rtk_ota.py --sec2 install ADDRESS opendisplay_rtk.bin` runs the whole sequence through
py-opendisplay (3.x) with the SEC2 key from its key store; `status`, `stage` and `check` are the
other commands.

## Tests

- `tests/host/rtk_ota_test.c`: the updater over a simulated flash: staging only, every check
  that must refuse an image, the SEC2 gate.

The store is telink's (`tests/host/tlsr_store_test.c` covers its format and publication order);
the SDK-facing files are covered only by the target build.

## Provisional numbers

- READ_IDENT `fw_target` `0x08` and panel id `0xF004` (`docs/PROTOCOL_CHANGES_3.0.md` rows 16
  and 17), until `../opendisplay-protocol` allocates them.
- `OD_PROFILE_REALTEK` lives in this directory's `CMakeLists.txt` until it moves to
  `shared/profiles.cmake`.
