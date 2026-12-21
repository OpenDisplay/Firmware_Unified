# onmicro-om6626 — OnMicro OM6626 e-paper tags

The OM6626B (Cortex-M4, BLE 5 stack in ROM, 1 MB internal flash, 79.6 KB of SRAM for the
application) as used in the Kodak SlideTag (PCB T015D004-V3.0, 1.54" 240x240 Spectra 6 panel).
No kernel: one superloop around the ROM stack's event scheduler.

**Status: provisional bring-up target.** It builds, its plain-C modules have host tests, and it
runs on one SlideTag, flashed over the ROM's UART bootloader. What it does today:

- advertises as `OD` + the last three bytes of the factory address, with the OpenDisplay MSD
  and the 0x2446 service;
- runs the shared command, config and SEC2 stack, with claim mode (the power-cycle gestures, the
  setup screens with the claim code; the button hold is wired but untried);
- stores config and secrets in flash, safely across power loss;
- drives the panel from the config's drive packets (shared `od_display`) over a bit-banged
  3-wire bus, for full uploads (raw or zlib) and PIPE; in a bring-up build, CMD_SPI_RAW;
- reports the config's buttons, the supply voltage and the chip temperature in the MSD;
- plays CMD_BUZZER melodies on the config's buzzer, as hardware PWM from TIMER0, so only a pin
  with a TIMER0 output can carry one: GPIO7, 16-19, 24 or 25.

Battery: the ADC's internal VBAT channel, so it reads the supply directly. The ADC reads 0 until
it has its factory calibration, which the SDK never loads: the target reads it from the CPFT
sector itself (`src/od_om66_cpft.h`).

Radio: the same sector holds the chip's PMU and radio trims (LDOs, reference voltage, VCO bias,
PLL tuning tables). The vendor's `drv_cpft_init()` loads them and the stock SlideTag firmware
runs it, but it recurses on a failed licence check, so the target unpacks them itself before
`drv_rf_init()`. Without them the radio runs on the SDK's generic defaults: on the SlideTag
links dropped on supervision timeouts and OTA rarely got past the handshake.

Temperature: the ADC's temperature channel with the vendor's conversion reads about 21 °C low on
the one SlideTag measured (1.8 °C in a 23 °C room; it does follow a change). The firmware adds
`OD_OM66_TEMP_OFFSET_C` (+21 °C). That is a fit on one tag at one temperature: whether other
chips share the offset is not known.

Power: **TODO, the tag does not sleep yet.** It runs the loop continuously, so a battery lasts
days to weeks rather than months. The SDK's power manager (`pm_power_manage`) is the way in; it
needs a veto while the panel, a transfer or claim mode is active, a wake pin for the button, and
the log UART and cycle counter restored after a deep sleep.

### Pins (SlideTag)

A config pin byte is the GPIO number, 0..25; 0xFF is "not present". GPIO0/1 (SWD), GPIO4 (BOOT)
and GPIO5/6 (the ISP UART) are refused as config pins.

| Function | GPIO |
|---|---|
| Panel CS / DC / SCK / SDA (bidirectional) | 10 / 9 / 19 / 18 |
| Panel RESET / BUSY (high = ready) | 17 / 16 |
| Button (to ground: inverted, pull-up) | 11 |
| Buzzer (TIMER0 IO4) | 7 |
| Log UART TX, 115200 8N1 (pad `PIO7_TX`) | 5 |
| ISP UART RX (pad `PIO6_RX`), BOOT | 6, 4 |

The panel's lines are left unpulled at boot; every other pin is pulled up.

## Build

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
| 0x00000 | 16 KB | OPT, MBR and its copy, CPFT calibration | never |
| 0x04000 | 324 KB | app slot | `om_isp.py` only |
| 0xEE000 | 12 KB | the ROM stack's NVDS | the ROM stack |
| 0xF1000 | 2 x 8 KB | config banks | firmware |
| 0xF5000 | 2 x 4 KB | secrets banks | firmware |
| 0xF9000 | 28 KB | the stock firmware's per-device data (board config, NVDS, CONF with the factory MAC) | never |

The firmware writes only the config and secrets banks (`od_om66_flash_writable()`); a flash
write runs from SRAM with interrupts masked and gives up after 1 s. 0xF9000 and up are left alone
so that the stock firmware's per-device data survives, but `om_isp.py` cannot put the stock
firmware back: its app (0x6C804 bytes) is larger than the slot the tool writes. There is no
restore path yet.

## Tests

- `tests/host/om66_store_test.c`: power cut at every flash operation of the store.
- `tests/host/om66_pins_test.c`: the pins a config may not use.
- `tests/host/om66_mac_test.c`: the factory address from the CONF records.
- `tests/host/om66_crypto_test.c`: CCM, CMAC and ECDH over a reference backend.
- `tests/host/om66_cpft_test.c`: the ADC calibration and the PMU/radio trims from the CPFT sector.
- `crypto_hal_contract_om66`: the HAL buffer contract.
- `tools/om_isp.py selftest`, `tools/om_image.py selftest`: framing, guards and image checks.

The SDK-facing files are covered only by the target build and the bench.

## Not done

- Sleep (above).
- Install from the stock firmware over its OTA, and a self-updater: today a tag is flashed over
  the UART bootloader.
- Other OM6626 boards; the SlideTag's accelerometer (I2C on GPIO21/22).
- Entering claim mode with the button hold is wired but not yet exercised on a tag.

## Provisional numbers

- READ_IDENT `fw_target` is `0x07`. It belongs in `../opendisplay-protocol` once accepted.
- Panel id `0xF003` (`panels/panels.yaml`, provisional).
- `OD_PROFILE_OM6626` lives in this directory's `CMakeLists.txt` until it moves to
  `shared/profiles.cmake`.
