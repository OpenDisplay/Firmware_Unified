# Seeed XIAO nRF54LM20A on NCS

The Seeed `xiao_nrf54lm20a` board definition is vendored under
`Firmware_NRF54/boards/seeed/xiao_nrf54lm20a/` (from
[platform-seeedboards](https://github.com/Seeed-Studio/platform-seeedboards)).
CMake sets `BOARD_ROOT` so west finds it without an external Board Roots path.

## Build / flash

```bash
./build-nrf54.sh lm20
./flash-nrf54lm20.sh update      # or: factory
```

`flash-nrf54lm20.sh` uses **OpenOCD**, which puts RRAMC into write mode and
programs via `load_image`. That is the only working path for this board:

- **pyocd cannot program it.** It times out partway through the write
  (`flash program page timeout`) with the erase already done, leaving the
  primary slot blank and the part hardfaulting inside MCUboot. `flash.sh`
  refuses the LM20A for this reason. pyocd remains fine for *reading* — RTT
  and memory dumps — just not for flashing.
- **Plain `west flash`** on the Seeed CMSIS-DAP probe can leave the last bytes
  unwritten, which faults inside `net_buf` during `bt_enable` so the device
  never advertises.

`update` writes the signed primary slot only and keeps NVS config; `factory`
mass-erases and clears it.

RTT console (reset + dump):

```bash
BUILD_DIR=build-lm20 DURATION=20 ./rtt.sh
```

`rtt.sh` takes the control block address from `_SEGGER_RTT` in the build's ELF.
Do not substitute `pyocd rtt`: it searches the target's declared RAM region, and
pyocd's `nrf54lm20a` map claims 512 KB while cpuapp SRAM ends at `0x2007fe40`,
so the search dies with `Memory transfer fault (FAULT ACK) @
0x2007fc00-0x2007ffff`. Bound it if you must: `-a 0x20000000 -s 0x20000`.

Silence on RTT usually means MCUboot never chainloaded. A truncated primary slot
does that — validation fails, `main.c` hits `FIH_PANIC`, and the core spins in
the bootloader with the app's RAM (and its RTT block) never initialised.

Board-specific `zephyr/boards/xiao_nrf54lm20a_nrf54lm20a_cpuapp.conf` is
auto-picked (disables `CONFIG_BT_CTLR_ASSERT_OPTIMIZE_FOR_SIZE`).

Default `./build.sh` remains **XIAO nRF54L15** (`xiao_nrf54l15/nrf54l15/cpuapp`).

## Power / nPM1300 notes

`power_en` is **P1.12** (`regulator-fixed` in DTS), not the **SHPHLD** pad.
SHPHLD is a separate board pad for nPM1300 ship/hibernate mode. Early init
drives P1.12 high via GPIO (Seeed samples use `regulator_enable(power_en)`;
enabling Zephyr `CONFIG_REGULATOR` breaks USB-HS on this board, so we keep the
GPIO path).

Hardware nPM1300 I2C is **P1.17 SCL / P1.18 SDA**. The board DT `pmic_i2c`
node is **disabled** in the LM20 overlay so those GPIOs stay free for
OpenDisplay bit-bang I2C from config.

## nPM1300 in OpenDisplay

App code talks to the PMIC over the configured `data_bus` (bit-bang I2C), same
pattern as BQ27220/SHT40:

- Requires sensor type **6** (`npm1300`) + I2C `data_bus` (SCL=`pin_1`, SDA=`pin_2`)
- Toolbox preset `nrf54lm20-xiao`: bus pins `0xb1`/`0xb2`, addr `0x6b`, MSD byte 10
- VBAT via ADC TASK registers; SOC estimated from voltage; charging from CHG_STAT
- Charges from USB with 100 mA to 4.10 V when the config names a Li-ion cell (`capacity_estimator`
  1 or 5, `power_mode` battery or solar) of 100 mAh or more; 0 = unknown does not charge
- Measures every 30 s first: stops below 10 °C or above 45 °C chip temperature while it charges
  (otherwise 12 to 38 °C) and when a measurement fails
- A charge timeout (0x20), and a trickle timeout (0x40) of a cell above 3.1 V, is cleared after an
  hour, five times in a row; every other charger fault stays until USB is plugged in again or the
  device restarts
- Deep-sleep command → SHIP hibernate register write over the same bus
- `bus_id` / `i2c_addr_7bit` are used (default addr 0x6B)

A collapsed **3.3 V rail when seated in an ePaper breakout** is a hardware short
(extra LM20 pads vs classic socket) — PMIC software cannot fix that.

## Onboard RGB LED

Sense RGB is **config-driven** via LED TLV `0x21` (software PWM in
`opendisplay_led.c`). Preset `nrf54lm20-xiao` pins (DTS active-high):

| Channel | SoC | Config |
|---------|-----|--------|
| R | P1.22 | `0xB6` |
| G | P1.24 | `0xB8` |
| B | P1.23 | `0xB7` |

`led_flags=0x7` (active-low / inverted). Early init does **not** park RGB —
`opendisplay_led_init()` claims the pins after config load and drives them off.
Mic CLK/DIN are still parked in early init.

## Pin note / ePaper breakout

XIAO D-pin → SoC mapping differs from L15. Pins above 15 need the extended
config byte (`0x80 | (port << 5) | pin`).

Seeed ePaper breakout (BUSY on **D5**, same as L15 `nrf54l15-xiao` preset):

| Signal | XIAO | LM20 SoC | Config |
|--------|------|----------|--------|
| RST | D0 | P1.0 | `0x10` |
| CS | D1 | P1.31 | `0xBF` |
| DC | D3 | P1.29 | `0xBD` |
| BUSY | D5 | P1.7 | `0x17` |
| CLK | D8 | P1.4 | `0x14` |
| DATA | D10 | P1.6 | `0x16` |

Use toolbox preset `nrf54lm20-xiao` — do not reuse L15 pin bytes.

### The carrier board changes BUSY, and nothing else

**ePaper Driver Board V2 (p-6374) puts BUSY on D2 — `P1.30` → `0xBE`.** The ePaper Breakout
Board (p-5804) puts it on D5. Every other signal is identical on the two carriers, and the
toolbox ships only the breakout preset (`busy = 0x17`).

So a V2 board running the stock preset **renders perfectly and never sees BUSY**: SPI, reset and
DC are all correct, while `wait_for_refresh()` burns its full timeout on every refresh and logs
`refresh: BUSY NEVER ASSERTED in <n> ms`, then
`boot display: still running after 30000 ms - advertising anyway`. Nothing in the symptom points
at the pin map. Check the carrier before suspecting the panel, the rail, or the GPIO.

Pins are runtime config, so the correction is a config write (`busy = 0xBE`), not a rebuild.
`docs/FOLLOWUPS.md` § 26 tracks the missing toolbox preset.

Two things that are *not* the cause of a dead BUSY here, already checked:

- `i2c22` is `xiao_i2c` and its `TWIM_SCL` psel is P1.07 — the D5 BUSY line — but
  `zephyr/boards/xiao_nrf54lm20a_nrf54lm20a_cpuapp.overlay` disables the node, and it is the
  only pinctrl node claiming that pin.
- Polarity is right for `ic=0x0027`: both 800x480 entries in `bb_ep.inl` are `BBEP_CHIP_SSD16xx`,
  so `bbepIsBusy()` treats busy as active-HIGH.

## Advertising / low power

Steady advertising is fixed at **1000 ms** (SoftDevice was sticking to the old
160 ms floor when given a 160–1000 ms window). Button/touch still boosts to
20–30 ms for 3 s. That matches legacy `Firmware_NRF` for idle current; discovery
after interaction stays fast.

`transmission_modes` does not select advertising interval. Preset value **25**
(`9|16`) advertises streaming + direct_write + **pipe_write** so clients can use
PIPE_WRITE (`0x0080`–`0x0082`).

Deep-sleep CMD on LM20 enters **nPM1300 hibernate** (wake via SHPHLD / VBUS).
That is not the same as `Firmware_NRF` SoftDevice System OFF — do not compare
hibernate current 1:1 with System OFF.

Unused LM20 blocks are disabled in the board overlay (`usbhs`, `pwm20`,
`i2c30`, `pdm20`, …). Early init parks mic GPIOs only; RGB comes from
the LED config packet.

### NFC (SoC NFCT)

`&nfct` is enabled. Antenna pads are fixed **N1/N2 = P1.01/P1.02** (solder an
external coil). Runtime enable is via config packet **0x2A** (`nfc_config`) with
`flags` bit0 set and `nfc_ic_type` = `2` (`soc_nfct`) or `0` (`auto` on LM20).
`bus_instance` / `power_pin` / `field_detect_pin` are ignored; field presence is
reported via NFCT events into `adv_button_byte_index` in the MSD. NDEF is
read/written over BLE `CMD_NFC_ENDPOINT` (same as Silabs toolbox UI). Payload
lives in RAM until rewritten (not stored on an external tag IC).

### Current testing

```bash
# Quieter build for advertising-current (LOG off, no heartbeat / MSD dump prints)
PROFILE=quiet BOARD=xiao_nrf54lm20a/nrf54lm20a/cpuapp BUILD_DIR=build-lm20 ./build.sh
BUILD_DIR=build-lm20 ./flash-nrf54lm20.sh factory
```

1. Write config from `nrf54lm20-xiao` (defaults to power preset `battery-2000`;
   board `powerDefaults` set `sleep_timeout_ms=40000`, `tx_power=0`).
2. Disconnect the debugger for steady-state µA readings (RTT/probe adds load).
3. Measure advertising idle separately from hibernate.

Runtime TX power needs `CONFIG_BT_CTLR_TX_PWR_DYNAMIC_CONTROL` (enabled in
`prj.conf`). Without it, HCI VS Write_Tx_Power_Level fails with `-5`.
