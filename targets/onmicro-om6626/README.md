# onmicro-om6626 — OnMicro OM6626 e-paper tags

The OM6626B (Cortex-M4, BLE 5 stack in ROM, 1 MB internal flash, 79.6 KB of SRAM for the
application) as used in the Kodak SlideTag (PCB T015D004-V3.0, 1.54" 240x240 Spectra 6 panel).
No kernel: one superloop around the ROM stack's event scheduler.

**Status: provisional bring-up target.** It builds, its plain-C modules have host tests, and it
runs on one SlideTag, flashed over the ROM's UART bootloader. What it does today:

- advertises as `OD` + the last three bytes of the factory address, with the OpenDisplay MSD
  and the 0x2446 service;
- runs the shared command, config and SEC2 stack, with the power-cycle factory reset. A tag cannot
  be claimed with this build; one claimed earlier keeps its key;
- stores config and secrets in flash, safely across power loss;
- drives the panel from the config's drive packets (shared `od_display`) over a bit-banged
  3-wire bus, for full uploads (raw or zlib) and PIPE; in a bring-up build, CMD_SPI_RAW;
- reports the config's buttons, the supply voltage and the chip temperature in the MSD;
- plays CMD_BUZZER melodies on the config's buzzer, as hardware PWM from TIMER0, so only a pin
  with a TIMER0 output can carry one: GPIO7, 16-19, 24 or 25;
- blinks CMD_LED_ACTIVATE patterns on the config's LEDs, asleep between the steps;
- keeps full frames in fixed slots of the SPI flash the config's flash record names (the
  FLASH_* slot commands, as on BG22; 31 slots of 32 KB on the SlideTag's 1 MiB part), and plays
  them from the 0xB2 action table: the local slideshow on a button press, an awake-minutes timer
  or boot. Buzzer action steps do nothing yet. A stored slot is drawn from the superloop,
  so commands wait until its refresh ends.

Battery: the ADC's internal VBAT channel, so it reads the supply directly. The ADC reads 0 until
it has its factory calibration, which the SDK never loads: the target reads it from the CPFT
sector itself (`src/od_om66_cpft.h`).

Radio: the same sector holds the chip's PMU and radio trims (LDOs, reference voltage, VCO bias,
PLL tuning tables). The vendor's `drv_cpft_init()` loads them and the stock SlideTag firmware
runs it, but it recurses on a failed licence check, so the target unpacks them itself before
`drv_rf_init()`. Without them the radio runs on the SDK's generic defaults: on the SlideTag
links dropped on supervision timeouts and OTA rarely got past the handshake. A tag whose sector
cannot be read (bad header, CRC or length) takes the ADC calibration and trims of one known
SlideTag instead and tunes its KDCO itself (`src/od_om66_hal.c`), so it stays reachable for updates.

Temperature: the ADC's temperature channel with the vendor's conversion, no offset. Before the
factory trims were loaded it read about 21 °C low, which came from the untrimmed reference
voltage.

Power: between advertising events the loop hands the wait to the SDK's power manager
(`src/od_om66_sleep.c`), which light-sleeps the chip: about 25 uA idle on the SlideTag, against
about 0.5 mA with `-DOD_OM66_LIGHT_SLEEP=OFF`, which only gates the CPU clock. The SDK's 60 s
calibration repair runs from the power manager; its reference temperature is re-taken after
`drv_rf_init()` (`src/od_om66_ble.c`), or the first repair detunes the RF PLL.
The same sleep covers the waits of a panel refresh (BUSY polls and settle delays,
`od_om66_sleep_wait_ms`): about 3.2 mA through a refresh against 5.8 mA with a timed loop, the
refresh takes as long. With a central connected and nothing queued the chip sleeps between
connection events: about 0.12 mA against 2.8 mA (`-DOD_OM66_CONN_IDLE=1` only gates the CPU
clock, `=0` keeps the loop spinning). Measured and rejected on this board: swapping advertising
data on the running set (a start with no parameters; connects then fail), powering the
instruction cache down in sleep (idle current rises, and starting an update resets the chip),
and a shorter controller pre-wake time than the stack's 39 (26 hangs at start-up).

### Pins (SlideTag)

A config pin byte is the GPIO number, 0..25; 0xFF is "not present". GPIO0/1 (SWD), GPIO4 (BOOT)
and GPIO5/6 (the ISP UART) are refused as config pins, except that the flash record may name
GPIO0..3. Its MISO is GPIO0, which the protocol otherwise reads as "not wired"; only SD records
check that.

| Function | GPIO |
|---|---|
| Panel CS / DC / SCK / SDA (bidirectional) | 10 / 9 / 19 / 18 |
| Panel RESET / BUSY (high = ready) | 17 / 16 |
| Button (to ground: inverted, pull-up) | 11 |
| Buzzer (TIMER0 IO4) | 7 |
| LED red / green / blue (active low) | 12 / 25 / 24 |
| SPI flash MISO / MOSI / CS / SCK (JEDEC 5E 60 14, 1 MiB) | 0 / 1 / 2 / 3 |
| Log UART TX, 115200 8N1 (pad `PIO7_TX`) | 5 |
| ISP UART RX (pad `PIO6_RX`), BOOT | 6, 4 |

The panel's lines are left unpulled at boot; every other pin is pulled up.

## Build

SlideTag FE59 updates are enabled by default outside raw SPI bring-up. Community builds
accept unsigned firmware. On unclaimed tags anyone nearby can install code. Claimed tags
require sealed ENTER_DFU on the same live SEC2 link. No button is required. There is no
automatic rollback. This port needs hardware validation.

Use `-DOD_OM66_OTA_REVISION=1` (default) and increase it for each release. Package the
community image with `python3 tools/om_ota.py pack build/opendisplay_om6626.bin update.zip`.
For a signed-only receiver configure a separate build with
`-DOD_OM66_OTA_PUBLIC_KEY=/absolute/path/publisher.bin` (65-byte uncompressed P-256 point).
Package with `python3 tools/om_ota.py sign private.pem build/opendisplay_om6626.bin update.zip`.
Keep the private key offline. Disable OTA with `-DOD_OM66_OTA=OFF`.

```bash
OM6626_SDK_DIR=/path/to/freeink/sdk ARM_GCC_DIR=/path/to/arm-gcc targets/onmicro-om6626/build.sh
```

Output: `targets/onmicro-om6626/build/opendisplay_om6626.bin`, checked by `tools/om_image.py`
(stack pointer, reset vector, XIP flag, size against the app slot). `build.sh -DOD_OM66_BRINGUP=ON` adds
CMD_SPI_RAW, which drives pins without authentication on an unclaimed tag; never ship it. CMake
keeps the option in its cache, so build it in its own `BUILD_DIR`.

| What | Where it comes from |
|---|---|
| `OM6626_SDK_DIR` | The `sdk/` directory of `github.com/zxcirr/freeink` at commit `8c6818d` (OnMicro's SDK, BSD-3-Clause). Not vendored; never edited. |
| `ARM_GCC_DIR` | xPack arm-none-eabi-gcc 12.3.1-1.2. The directory holds `bin/arm-none-eabi-gcc`. |

The SDK's linker script collects only `.ram_code`, but the ROM BLE library places code that
must run from SRAM in `.ram_code.PM`, `.ram_code.BLE` and others. `CMakeLists.txt` writes a
corrected copy into the build directory.

## Flash and backup (`tools/om_isp.py`)

The ROM's UART bootloader, spoken by an open client recovered from OnMicro's OmBleIspStudio.
Wiring: a 3.3 V USB-UART adapter on `PIO6_RX` / `PIO7_TX` / GND, its 3V3 on `VCC33`, and BOOT
tied to GND. Power the tag from the adapter (coin cell out), unplug the adapter for at least
15 s, plug it in: the ROM is now waiting. For a normal boot take BOOT off GND.

```bash
python3 targets/onmicro-om6626/tools/om_isp.py backup slidetag-full.bin   # all 1 MB, first
python3 targets/onmicro-om6626/tools/om_isp.py flash-app targets/onmicro-om6626/build/opendisplay_om6626.bin
python3 targets/onmicro-om6626/tools/om_isp.py verify targets/onmicro-om6626/build/opendisplay_om6626.bin
```

`--port` picks the adapter (default `/dev/cu.usbserial-0001`). The tool sends only read, write,
partition, chip-info and the watchdog pause, and refuses a write outside the app slot. The ROM
also knows an erase-all, which wipes the tag's factory data; the tool never sends it.

## Flash layout (`src/od_om66_layout.h`)

| Offset | Size | Contents | Written by |
|---|---|---|---|
| 0x00000 | 16 KB | OPT, MBR and its copy, CPFT calibration | an update rewrites the MBR and its copy (0x1000, 0x2000) |
| 0x04000 | 324 KB | app slot | `om_isp.py`, the ROM when it installs an update |
| 0x7A000 | 324 KB | staged update | firmware |
| 0xEE000 | 12 KB | the ROM stack's NVDS | the ROM stack |
| 0xF1000 | 2 x 8 KB | config banks | firmware |
| 0xF5000 | 2 x 4 KB | secrets banks | firmware |
| 0xF9000 | 28 KB | the stock firmware's per-device data (board config, NVDS, CONF with the factory MAC) | never |

Outside an update the firmware writes only the config and secrets banks
(`od_om66_flash_writable()`); a flash write runs from SRAM, is suspended for interrupts and gives
up after 3 s. 0xF9000 and up are left alone
so that the stock firmware's per-device data survives, but `om_isp.py` cannot put the stock
firmware back: its app (0x6C804 bytes) is larger than the slot the tool writes. There is no
restore path yet.

## Tests

- `tests/host/om66_store_test.c`: power cut at every flash operation of the store.
- `tests/host/om66_boot_screen_test.c`: a drawn picture replaces a boot screen that is still due.
- `tests/host/om66_pins_test.c`: the pins a config may not use.
- `tests/host/om66_led_test.c`: the LED patterns, and that they end with the LEDs off.
- `tests/host/om66_wake_pins_test.c`: the buttons' wake pins after a config change.
- `tests/host/om66_mac_test.c`: the factory address from the CONF records.
- `tests/host/om66_sleep_test.c`: when the idle loop may sleep.
- `tests/host/om66_crypto_test.c`: CCM, CMAC and ECDH over a reference backend.
- `tests/host/om66_end_ack_test.c`: an upload's END is acknowledged before the refresh.
- `tests/host/om66_cpft_test.c`: the ADC calibration and the PMU/radio trims from the CPFT sector.
- `tests/host/om66_ble_test.c`: replies while a command holds the loop for a refresh, the link's
  timeouts, and the advertising after it closed.
- `tests/host/om66_ota_tables_test.c`: an update after an interrupted one.
- `crypto_hal_contract_om66`: the HAL buffer contract.
- `tools/om_isp.py selftest`, `tools/om_image.py selftest`: framing, guards and image checks.

The other SDK-facing files are covered only by the target build and the bench.

## Not done

- Initial install from stock over BLE. For now use UART for the first installation.
- Other OM6626 boards; the SlideTag's accelerometer (I2C on GPIO21/22).
- Claiming.

## Provisional numbers

- READ_IDENT `fw_target` is `0x07`. It belongs in `../opendisplay-protocol` once accepted.
- Panel id `0xF003` (`panels/panels.yaml`, provisional).
- `OD_PROFILE_OM6626` lives in this directory's `CMakeLists.txt` until it moves to
  `shared/profiles.cmake`.
