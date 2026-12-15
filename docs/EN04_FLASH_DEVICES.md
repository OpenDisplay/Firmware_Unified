# Seeed EN04: flash devices

The Seeed XIAO ePaper Display Board EN04 (SKU 100003489, board preset `en04`, Zephyr board
`xiao_ble/nrf52840`) carries three flash parts and one empty flash footprint. This page lists each
one, how it is wired, what its datasheet says and what this firmware does with it.

Sources: the EN04 schematic and PCB (KiCad, V1.2), the XIAO nRF52840 Plus schematic, the nRF52840
Product Specification v1.5, Puya's P25Q16H datasheet (2020-07-20), and Zephyr's
`xiao_nrf52840_plus` board files. The links are at the end of this page. The pin numbers below come
from the PCB pad nets, checked against the module schematic. Anything not taken from a datasheet
or the PCB is marked *unverified*.

## Summary

| # | Location | Part | Capacity | Fitted | Bus | Power rail | Used by this firmware |
|---|---|---|---|---|---|---|---|
| 1 | nRF52840 die | Nordic NVMC | 1 MB (256 × 4 KB pages) | yes | internal | VDD | code, MCUboot slots, settings, bootloaders |
| 2 | XIAO nRF52840 Plus module | Puya **P25Q16H-UXH-IR** | 2 MB (16 Mbit) | yes | QSPI pins, driven as plain SPI | module 3V3, always on | image store (0x0047–0x004B) |
| 3 | EN04 carrier, U5 | Zbit **ZB25VQ32DSJG** | 4 MB (32 Mbit) | yes | SPI1, CS P1.01 | `VCC_3V3`, switched by `PWR_EN` | image store 2 on MCUboot |
| 4 | EN04 carrier, U6 | Genitop **GT30L32S4W** font ROM | – | **no** (DNP) | SPI1, CS P0.19 | `VCC_3V3`, switched by `PWR_EN` | no |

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
`nrf52840_mcuboot_partitions.overlay`. It is hardware-verified on EN04 OD114608.

| Range | Size | Contents |
|---|---|---|
| `0x00000–0x01000` | 4 KB | Nordic MBR (read-only) |
| `0x01000–0x0D000` | 48 KB | MCUboot. The Adafruit bootloader jumps here once the SoftDevice magic at `0x3004` is erased |
| `0x0D000–0x7B000` | 440 KB | slot 0 (`mcuboot_primary`): `mcuboot_pad` plus the signed application |
| `0x7B000–0xE9000` | 440 KB | slot 1 (`mcuboot_secondary`): BLE OTA target and rollback copy |
| `0xE9000–0xF0000` | 28 KB | settings: config and bonds. Its first page is below the bootloader's 40 KB `DFU_APP_DATA_RESERVED` span (`0xEA000–0xF4000`); see `docs/UPGRADING.md` |
| `0xF0000–0xF4000` | 16 KB | `od_records`: slideshow preference (the first 8 KB unused), used by the default MCUboot build (`CONFIG_OD_NORDIC_STORE_QUALIFIED`). Inside the preserved span, outside settings |
| `0xF4000–0x100000` | 48 KB | Adafruit bootloader (read-only). The EN04 has no UF2 drive, so this is the only USB recovery path. Never erase it |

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
  EN04 OD114608: 150.8 → 141.0 µA while advertising.
- `od_board_epd_pin_reserved()` refuses P0.20–P0.25 as panel pins.
- The image store (`targets/nordic-zephyr/src/od_cmd_flash.c`, `shared/core/od_imgstore.c`) drives
  the part as plain single-bit SPI: MOSI P0.20, MISO P0.24, SCK P0.21, CS P0.25. It sends ABh
  before each use and B9h after it. The capacity comes from the JEDEC capacity code. Geometry:
  - The first 4 KB sector is the superblock.
  - Each slot is a 256 B header plus one frame, rounded up to whole 4 KB sectors.
  - There are at most 32 slots (`OD_IMGSTORE_MAX_SLOTS`).
  - For the 2.9" BWRY panel (16128 B frame) a slot takes 16 KB, so the 2 MB part holds 127 slots
    and the cap of 32 applies. This is computed, not measured.
- Verified on EN04 with build 9.9.24: two frames preloaded, kept across a reboot, displayed from
  their slots.

## 3. ZB25VQ32 on the EN04 carrier (U5)

### Wiring (EN04 PCB V1.2)

| U5 pin | Function | Net | nRF52840 (XIAO Plus pad) |
|---|---|---|---|
| 1 | CS# | `SPI1_CS1`, 10 kΩ pull-up (R31) to `VCC_3V3` | P1.01 (D13, pad 17) |
| 2 | DO / IO1 | `SPI1_MISO` | P1.05 (pad 22) |
| 3 | WP# / IO2 | tied to `VCC_3V3` | – |
| 4 | GND | GND | – |
| 5 | DI / IO0 | `SPI1_MOSI` | P1.07 (pad 23) |
| 6 | CLK | `SPI1_CLK` | P1.03 (pad 21) |
| 7 | HOLD# / IO3 | tied to `VCC_3V3` | – |
| 8 | VCC | `VCC_3V3` | – |

Because WP# and HOLD# are tied high, only single and dual I/O are available, never quad.

**Power.** `VCC_3V3` is the output of a TPS22916 load switch (U16). The switch takes `+3.3V` from
a TLV75801 LDO and is enabled by `PWR_EN`, which is XIAO D6 = P1.11 (the preset's `pwr_pin`, 0x2b).
The same rail feeds the panel supply (`EDP_3V3`) through L3. So U5 has power only while the panel
rail is on, and draws nothing when `PWR_EN` is low.

### Specification

| Parameter | Value | Source |
|---|---|---|
| Density | 32 Mbit = 4 MB | schematic: "32Mbit-3V" |
| Package | SOIC-8 (`DSJG`) | schematic |
| Temperature | −40 to +85 °C | schematic |
| Supply | 2.3–3.6 V | LCSC listing for ZB25VQ32B |
| Interface | SPI, dual and quad I/O, QPI | Zbit preliminary datasheet title |
| JEDEC ID, clock, page/sector size, timings, currents | *unverified*: the Zbit datasheet could not be fetched | – |

The ZB25VQ family normally uses 256 B pages, 4 KB sectors and 32/64 KB blocks, and Zbit's
manufacturer ID is 0x5E. Treat both as *unverified* until they are checked against the datasheet,
or read from the part with 9Fh.

### Use in this firmware

The `en04` and `opendisplay-73-color-kit` presets declare U5 in `flash_config` (0x2B).
They leave `OD_FLASH_FLAG_ENABLED` clear so the generic NOR power-down path cannot drive U5
while the panel rail is off. The default nRF52840 MCUboot build recognizes both boards by
their Seeed board type (1 or 11), including older configs without this record. Legacy flash
commands still address only the XIAO module (store 1).

Use STORE INFO to inspect U5 (store 2). Discovery leaves both parts unchanged. For qualified
writes, the authenticated owner must adopt an existing compatible store or explicitly initialize
a blank store. Initialization replaces the layout. Factory reset erases both fixed stores.

## 4. GT30L32S4W font ROM on the EN04 carrier (U6, not fitted)

U6 is marked DNP on the V1.2 PCB, and so is its CS pull-up (R39). The footprint is wired to the
same SPI1 bus as U5. Its CS is `SPI1_CS0` = P0.19 (D12, pad 16), WP# is unconnected, and HOLD# and
VCC go to `VCC_3V3`. The schematic lists the part as a Genitop SOP-8 (208 mil) font-library chip,
−40 to +85 °C, and notes that it is shared with the EE03 board.

## Related pins

| Signal | nRF52840 | Note |
|---|---|---|
| NFC1 / NFC2 | P0.09 / P0.10 | through 0 Ω (R9, R10) to header J4, 2-pin 2.54 mm, with 300 pF tuning caps (C64, C65). An antenna plugs in here |
| `PWR_EN` | P1.11 | switches `VCC_3V3`: panel rail, U5, U6 |

## Sources

- EN04 wiki: <https://wiki.seeedstudio.com/epaper_EN04/>
- EN04 SCH and PCB V1.2:
  <https://files.seeedstudio.com/wiki/Epaper/EN04/202004502_XIAO_ePaper_Display_Board_EN04_V1_SCH_and_PCB.zip>
- XIAO nRF52840 Plus SCH and PCB:
  <https://files.seeedstudio.com/wiki/XIAO-BLE/Seeed_Studio_XIAO_nRF52840_Plus_SCH_PCB_v1.1.zip>
- P25Q16H datasheet:
  <https://files.seeedstudio.com/wiki/github_weiruanexample/Flash_P25Q16H-UXH-IR_Datasheet.pdf>
- nRF52840 PS v1.5: <https://files.seeedstudio.com/wiki/XIAO-BLE/nRF52840_PS_v1.5.pdf>
- Zephyr `xiao_nrf52840_plus` board:
  <https://github.com/zephyrproject-rtos/zephyr/tree/main/boards/seeed/xiao_nrf52840_plus>
- ZB25VQ32 listing: <https://www.lcsc.com/product-detail/C495743.html>
