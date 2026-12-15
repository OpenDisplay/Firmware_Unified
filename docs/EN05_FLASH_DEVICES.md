# Seeed EN05: flash devices

The Seeed XIAO ePaper Display Board EN05 (board preset `en05`, Zephyr board `xiao_ble/nrf52840`)
has two flash devices, both on the XIAO nRF52840 Plus module. The EN05 carrier board has no flash
chip. This page lists each device, how it is wired, what its datasheet says and what this firmware
does with it. For the EN04, which does carry extra flash, see `EN04_FLASH_DEVICES.md`.

Sources: the EN05 schematic and PCB (KiCad, V1.11, 2026-04-20), the XIAO nRF52840 Plus schematic,
the nRF52840 Product Specification v1.5, Puya's P25Q16H datasheet (2020-07-20), and Zephyr's
`xiao_nrf52840_plus` board files. The links are at the end of this page. The pin numbers below
come from the PCB pad nets, checked against the module schematic.

## Summary

| # | Location | Part | Capacity | Fitted | Bus | Power rail | Used by this firmware |
|---|---|---|---|---|---|---|---|
| 1 | nRF52840 die | Nordic NVMC | 1 MB (256 × 4 KB pages) | yes | internal | VDD | code, MCUboot slots, settings, bootloaders |
| 2 | XIAO nRF52840 Plus module | Puya **P25Q16H-UXH-IR** | 2 MB (16 Mbit) | yes | QSPI pins, driven as plain SPI | module 3V3, always on | image store (0x0047–0x004B) |
| – | EN05 carrier | none | – | – | – | – | – |

## 1. nRF52840 internal flash

### Specification (nRF52840 PS v1.5, NVMC)

| Parameter | Value |
|---|---|
| Size | 1 MB, 256 pages of 4 KB |
| Write unit | one 32-bit word, at most 2 writes per word before an erase (nWRITE) |
| Word write time (tWRITE) | 41 µs max |
| Page erase time (tERASEPAGE) | 85 ms max |
| Full erase (tERASEALL) | 169 ms max |
| Endurance | 10,000 erase cycles per page |
| CPU impact | the CPU halts if it fetches from flash while the NVMC writes or erases |

### Layouts

The default build (dual-slot MCUboot, SoftDevice erased) uses
`targets/nordic-zephyr/zephyr/pm_static_nrf52840_mcuboot.yml` and
`nrf52840_mcuboot_partitions.overlay`. It is hardware-verified on EN04 OD114608, which uses the
same module. It has not yet been run on an EN05.

| Range | Size | Contents |
|---|---|---|
| `0x00000–0x01000` | 4 KB | Nordic MBR (read-only) |
| `0x01000–0x0D000` | 48 KB | MCUboot. The Adafruit bootloader jumps here once the SoftDevice magic at `0x3004` is erased |
| `0x0D000–0x7B000` | 440 KB | slot 0 (`mcuboot_primary`): `mcuboot_pad` plus the signed application |
| `0x7B000–0xE9000` | 440 KB | slot 1 (`mcuboot_secondary`): BLE OTA target and rollback copy |
| `0xE9000–0xF0000` | 28 KB | settings: config and bonds. Its first page is below the bootloader's 40 KB `DFU_APP_DATA_RESERVED` span (`0xEA000–0xF4000`); see `docs/UPGRADING.md` |
| `0xF0000–0xF4000` | 16 KB | `od_records`: slideshow preference (the first 8 KB unused), used only by the qualified-store test build (`CONFIG_OD_NORDIC_STORE_QUALIFIED`). Inside the preserved span, outside settings |
| `0xF4000–0x100000` | 48 KB | Adafruit bootloader (read-only). The EN05 has no UF2 drive, so this is the only USB recovery path. Never erase it |

The Adafruit-only build (`OD_NRF52840_MCUBOOT=0`) uses Zephyr's `nrf52840_partition_uf2_sdv7.dtsi`:

| Range | Size | Contents |
|---|---|---|
| `0x00000–0x27000` | 156 KB | MBR + S140 SoftDevice v7 |
| `0x27000–0xEC000` | 788 KB | application |
| `0xEC000–0xF4000` | 32 KB | storage |
| `0xF4000–0x100000` | 48 KB | Adafruit (UF2) bootloader |

## 2. P25Q16H on the XIAO module

### Wiring (module schematic; Zephyr `xiao_nrf52840_plus` pinctrl)

| Flash pin | Signal | nRF52840 |
|---|---|---|
| CS# | QSPI_CSN | P0.25 |
| SCLK | QSPI_SCK | P0.21 |
| SI / IO0 | QSPI_IO0 | P0.20 |
| SO / IO1 | QSPI_IO1 | P0.24 |
| WP# / IO2 | QSPI_IO2 | P0.22 |
| HOLD# / IO3 | QSPI_IO3 | P0.23 |

The part is on the module's 3V3 rail, which is always on: no GPIO removes its power.

### Specification (Puya P25Q16H datasheet)

| Parameter | Value |
|---|---|
| Density | 16 Mbit = 2 MB |
| Package fitted | USON-8 (`-UXH-IR`) |
| Supply | 2.3–3.6 V for read, erase and program |
| Temperature | −40 to +85 °C (industrial) |
| Interface | SPI modes 0 and 3; single, dual and quad I/O (quad needs the QE bit); no QPI mode in the datasheet |
| Clock | 104 MHz for FAST_READ, RDSFDP, PP, SE, BE, CE, DP; 55 MHz for READ (03h) |
| Page program | 256 B pages, 2 ms typ / 3 ms max |
| Page erase | 256 B, 8 ms typ / 20 ms max |
| Sector erase | 4 KB, 8 ms typ / 20 ms max |
| Block erase | 32 KB and 64 KB, 8 ms typ / 20 ms max each |
| Chip erase | 8 ms typ / 20 ms max |
| Deep power-down current | 0.6 µA typ, 3.0 µA max |
| Standby current | 18 µA typ |
| Read current | 1.0 mA at 1 MHz, 2.0 mA at 33 MHz, 2.5 mA at 50 MHz, 3.5 mA at 85 MHz (typ) |
| Program / erase current | 2.5 mA program, 2.0 mA sector or block erase, 4.0 mA chip erase (typ) |
| tDP (CS# high to deep power-down) | 3 µs |
| tRES1 / tRES2 (release from deep power-down) | 8 µs |
| Endurance | 100,000 program/erase cycles |
| Retention | 20 years |
| OTP | 3 × 512 B security registers with OTP lock |
| Unique ID | 128-bit |
| JEDEC ID (9Fh) | `85 60 15`: manufacturer Puya, type 0x60, capacity code 0x15 (2^21 bytes) |
| Key commands | 06h WREN, 02h PP, 20h SE, 52h BE32, D8h BE64, 60h/C7h CE, 9Fh RDID, B9h DP, ABh RDP/RES |

Zephyr describes the part as `nordic,qspi-nor` at 104 MHz with quad-enable `S2B1v1`, `has-dpd`,
`t-enter-dpd = 3000` ns and `t-exit-dpd = 8000` ns.

### Use in this firmware

- `od_board_early_init()` (`targets/nordic-zephyr/src/platform/nrf52840/od_board_nrf52840.c`)
  sends B9h at boot, because the always-on part would otherwise sit in 18 µA standby. Measured on
  an EN04 (same module): 150.8 → 141.0 µA while advertising. Not yet measured on an EN05.
- `od_board_epd_pin_reserved()` refuses P0.20–P0.25 as panel pins.
- The image store (`targets/nordic-zephyr/src/od_cmd_flash.c`, `shared/core/od_imgstore.c`) drives
  the part as plain single-bit SPI: MOSI P0.20, MISO P0.24, SCK P0.21, CS P0.25. It sends ABh
  before each use and B9h after it. The capacity comes from the JEDEC capacity code. Geometry:
  - The first 4 KB sector is the superblock.
  - Each slot is a 256 B header plus one frame, rounded up to whole 4 KB sectors.
  - There are at most 32 slots (`OD_IMGSTORE_MAX_SLOTS`).
  - For the 2.9" BWRY panel (16128 B frame) a slot takes 16 KB, so the 2 MB part holds 127 slots
    and the cap of 32 applies. This is computed, not measured.
- Verified on an EN04 with build 9.9.24, which uses the same module and code. Not yet run on an
  EN05.

## 3. EN05 carrier: no flash

The V1.11 PCB has no memory device. Its active parts are the XIAO module (U3), three TPS22916
load switches (U4, U5, U9), MOSFETs Q3–Q5, the 24-pin FPC connector (J1), the battery connector
(J3) and the slide switch (SW6). It has no charger of its own: battery charging is done by the
module.

The module's second SPI pins go only to an unpopulated 7-pin, 2.54 mm extension header (J4, DNP).
An external SPI flash or sensor would attach there:

| J4 pin | Net | nRF52840 (XIAO Plus pad) |
|---|---|---|
| 1 | `TX1/NFC2` | P0.10 (D15, pad 19) |
| 2 | `SPI1_MOSI` | P1.07 (D19, pad 23) |
| 3 | `SPI1_MISO` | P1.05 (D18, pad 22) |
| 4 | `SPI1_SCK` | P1.03 (D17, pad 21) |
| 5 | `VCC_3V3` (switched by `PWR_EN`) | – |
| 6 | GND | – |
| 7 | `VBUS` | – |

The second unpopulated header (J2) carries D4/SDA (P0.04), D5/SCL (P0.05), `PWR_EN` (P1.11),
`EDP_RES` (P0.15), `ADC_EN` (P0.19), D13 (P1.01) and `RX1/NFC1` (P0.09). D13 is free on the EN05,
so it could serve as a chip select for a flash on J4. No preset does this.

`VCC_3V3` is the output of load switch U4, which takes `+3.3V` from the module and is enabled by
`PWR_EN` (P1.11). Anything powered from J4 pin 5 loses power whenever `PWR_EN` is low.

## Related pins

| Signal | nRF52840 | Note |
|---|---|---|
| NFC1 / NFC2 | P0.09 / P0.10 | through 0 Ω (R9, R10) to test pads TP2 / TP1, where an antenna is soldered. They also appear on J2 pin 7 and J4 pin 1 |
| `PWR_EN` | P1.11 | U4: switches `VCC_3V3` for the panel and J4 |
| `ADC_EN` | P0.19 | U9: connects `VBAT` to the battery divider (the preset's `battery_sense_enable_pin` = 19) |
| SWDIO / SWDCLK | module pads 24 / 25 | test points TP20 / TP21. A debug probe here can read and write the internal flash without the bootloader |

## Sources

- EN05 wiki: <https://wiki.seeedstudio.com/epaper_en05/>
- EN05 SCH and PCB V1.11:
  <https://files.seeedstudio.com/wiki/Epaper/EN05/XIAO_ePaper_Display_Board_EN05_V1.11_SCH&PCB_260420.zip>
- XIAO nRF52840 Plus SCH and PCB:
  <https://files.seeedstudio.com/wiki/XIAO-BLE/Seeed_Studio_XIAO_nRF52840_Plus_SCH_PCB_v1.1.zip>
- P25Q16H datasheet:
  <https://files.seeedstudio.com/wiki/github_weiruanexample/Flash_P25Q16H-UXH-IR_Datasheet.pdf>
- nRF52840 PS v1.5: <https://files.seeedstudio.com/wiki/XIAO-BLE/nRF52840_PS_v1.5.pdf>
- Zephyr `xiao_nrf52840_plus` board:
  <https://github.com/zephyrproject-rtos/zephyr/tree/main/boards/seeed/xiao_nrf52840_plus>
