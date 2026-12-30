# Upgrading to 3.0

Per-target steps from each 2.x firmware line to `Firmware_Unified` 3.0, and between 3.x
releases. File names are those of [RELEASE_ARTEFACTS.md](RELEASE_ARTEFACTS.md). Every step
says what evidence backs it:

- **VERIFIED (date, board)**: run on hardware, recorded in
  [HARDWARE_VERIFICATION_CHECKLIST.md](HARDWARE_VERIFICATION_CHECKLIST.md).
- **UNTESTED**: written from the layout and the code, never run. Expect surprises, and record
  the outcome in the checklist when you run it.

No 3.0.0-stamped image has run on any board yet. The verified rows used builds of the same
code under development versions (`9.9.x`, `f012ca3`).

## Before any 2.x → 3.0 move

1. **Back up the config.** On ESP32 and nRF52840 the move erases it. On BG22 it survives but
   is rewritten. With `py-opendisplay` 3.x support:

   ```
   opendisplay backup-config od-<mac>.json
   ```

   The backup holds the encryption key if one is set. Store it like a password.
2. **Use a 3.0-aware client afterwards.** Older clients cannot create drive packets. A full
   config write from one removes them, and the panel then goes dark. The website's 3.x
   toolbox, `py-opendisplay` with the migration support, and an HA integration built on it
   are 3.0-aware.
3. **Old updaters will not offer 3.0.** It is published under different names in a different
   repository on purpose, so they cannot move a device by accident.

## Installing without a browser

Every install the website toolbox does can be done from a terminal with the release assets
(`manifest.json` lists them per board, [RELEASE_ARTEFACTS.md](RELEASE_ARTEFACTS.md) § 3 names
the board tags). The steps per target are in the sections below; the commands in short:

| Target | Fresh install over USB | Tool |
|---|---|---|
| ESP32 | `python -m esptool --chip <chip> erase_flash`, then `python -m esptool --chip <chip> write_flash 0x0 opendisplay-<board>-merged.bin` | [esptool](https://github.com/espressif/esptool) (`pip install esptool`) |
| nRF52840 | `adafruit-nrfutil dfu serial --package opendisplay-xiao_nrf52840-usb-1-sd-erase.zip -p <port> -b 115200 --singlebank`, then the same with `-usb-2-install.zip` | `pip install adafruit-nrfutil` |
| nRF54L15 / LM20A | `opendisplay-<board>-merged.hex` over SWD, e.g. `nrfutil device program --firmware opendisplay-<board>-merged.hex` | nrfutil, or any SWD probe |
| BG22 | `commander flash opendisplay-bg22-bootloader.s37`, then `commander flash opendisplay-bg22-app.s37` (virgin part) | Simplicity Commander + SWD |

`<chip>` is `esp32s3`, `esp32c3`, `esp32c6` or `esp32`, the `chip` column of RELEASE_ARTEFACTS.md § 3. On ESP32 the erase also
removes the config and the key; configure the device again afterwards. To update an ESP32 that
already runs 3.x and keep its config, write the four update parts at their offsets instead
(§ 4.1 of RELEASE_ARTEFACTS.md) or use BLE OTA.

## From 3.4.x: claim, login and preset changes

- **Claiming needs an updated host.** The old claim commands, 0x0055 claim mode and 0x0059,
  are withdrawn, and the display answers them with an error. Claiming now uses 0x005A
  (protocol 4.0, SECTION 15). The website has done so since version 1.31.0. `py-opendisplay`
  up to 8.16 claims only on 0x0055, so it cannot claim a display that runs this firmware. A
  display that is already claimed keeps its owner key.
- **Login takes whole values.** Each SEC_AUTH HELLO and FINISH must arrive in one write, on
  a link with an MTU of at least 89. The display refuses a host that splits them. Update
  that host, or use a link with a larger MTU. Do not reset or reclaim the display to get
  around this. Check that you can log in with the saved key before you update a display.
- **A display shows its key once you have claimed it.** The start screen has the key as text and
  in its QR code, so anyone who can see the display, or a photo of it, has it. To hide it,
  switch `show_key_on_screen` off in the display's settings. A display that is already claimed
  stays as it is.
- **Anyone can change the image store of an unclaimed display.** Anyone in Bluetooth range
  of an unclaimed display, or on its network, can replace or erase its stored images.
  Claim the display to stop that.
- **Low power mode on battery:** EE02 to EE05, the reTerminal E1001 to E1004, the Sticky and a
  few other ESP32-S3 displays now sleep between their Bluetooth adverts when they run on
  battery with Wi-Fi off, and can still be reached. The reTerminal E1003 and Sticky need the
  settings of the new preset for that. With older ones they cannot tell whether there is USB
  power, so they stay awake and drain the battery as before. Set such a display up again in
  the toolbox after the update. That replaces all of its settings.
- **reTerminal E1001:** the preset now installs `s3-n32r8-extuart`. It needs 32 MiB of flash,
  and its partition layout adds an `odstore` partition. An E1001 that already runs
  `s3-n16r8` keeps that build and its layout in BLE updates. A USB update installs the new
  build and layout: the settings and the key stay, the images in internal flash are lost.
  Images on an SD card stay.
- **reTerminal E1002:** the preset now installs `s3-n32r8-extuart`, with the same partition layout
  and the same update rules as the E1001. `s3-n16r8` has its USB console on GPIO19 and GPIO20,
  the pins of the temperature sensor, so an E1002 that runs it reports no temperature. It keeps
  getting that build in BLE updates until you install the new one over USB.
- **reTerminal E1003, E1004 and Sticky:** the presets now install `s3-n32r8-extuart` too, with
  the same partition layout and the same update rules as the E1001.
- **All other displays with 16 or 32 MiB of flash** (`s3-n16r8`, `s3-n16r8-extuart`, `c3-n16`,
  `s3-n32r8`, `s3-n32r8-extuart`): the builds keep their names, but a USB update or a fresh install
  now writes a new layout. It has an `odstore` partition and more room for images. A USB update
  loses the images in internal flash; the settings, the key and the images on an SD card stay.
  BLE updates keep the old layout and all images.
- **EE03:** the preset now reports Seeed `board_type` 18, because 8 is the reTerminal E1003.
  An EE03 configured earlier keeps reporting 8 until its config is written again. The
  firmware does not act on the value.

## Image trust: how a bad update undoes itself

Every 3.0 target applies one rule (`shared/core/od_health.h`): **an image is trusted only after a
link has carried GATT traffic; a link that cannot serve is a failure.**

| Target | A new image is confirmed when | It undoes itself when | Evidence |
|---|---|---|---|
| nRF52840 / nRF54 (MCUboot test swap) | the first GATT write it serves, an SMP confirm, or 24 h uptime with no dead link once it has advertised (an image that never got on the air never confirms; a `bt_enable` failure resets) | three ≥ 8 s links with no ATT while unconfirmed: reset, MCUboot reverts | VERIFIED 2026-11-12 on the EN04 (OD114608) |
| ESP32 (OTA rollback) | the same; on a battery config, also at the end of a 15 min deep-sleep hold if no dead link was seen | the same: marked invalid and rebooted, the bootloader boots the previous slot; also at the end of the sleep hold if a dead link was seen | UNTESTED (host-tested, builds) |
| BG22 (no rollback slot) | the first GATT write it serves (stored as a marker for that image) | while not yet confirmed: the stack reports a heap failure on a link with no ATT, or three ≥ 8 s dead links: the device enters the AppLoader (advertises as `OTA`) and takes a `.gbl`. A confirmed image never does | UNTESTED (host-tested, builds) |

**An unclaimed display takes a BLE OTA from anyone in range, at any time.** Claim it to stop that:
a claimed one takes an update only from its owner (SECURITY_V3.md § 6.1). Home Assistant and
`py-opendisplay` unlock it with its key. After you release a display, restart it before you
update it. `py-opendisplay` 8.16.0, also in Home Assistant, still refuses an unclaimed display
on 3.5.0 or later. After an update from an older version to 3.5.0 it reports an error although
the update worked: read the firmware version before you try again.

So **after an OTA, connect once and send any command** (reading the identity is enough): that
confirms the image. On ESP32 and nRF, a reset before that (power cut, battery swap) boots the
previous image again.

**Two rules for anyone sending an OTA** (the release checklist has the reasoning):

1. Never OTA an image to a device unless that image's no-touch recovery path is proven on that
   target. Until the table above says VERIFIED, keep the wired way back at hand: USB serial on
   ESP32, a debugger on BG22.
2. On BG22, never OTA an image that has not passed the RAM gate (`tools/bg22_ram_budget.py`,
   [BG22_RAM_BUDGET.md](BG22_RAM_BUDGET.md)). A failing image can come up advertising with a GATT
   server that never answers, and then only a debugger recovers it.

Versions must increase from release to release (no target enforces it today).

## Stored images on BG22 and nRF52840: lost when moving from 3.4.x

Images saved in the external flash store by 3.4.x or older do not survive the update to the
slideshow firmware on BG22 and nRF52840. The store layout changed (superblock version 2, and a
check of the full frame identity), and this firmware does not read the old one.

- **BG22, and nRF52840 on the Adafruit-only layout:** the store is reformatted on the first
  boot after the update. Every saved image is erased.
- **nRF52840 with MCUboot (the release layout):** the old store stays on the flash but is
  reported as incompatible and not mounted. It holds no usable images until an owner
  initializes it, which erases it.
- **BG22:** the store now holds at most 8 slots (32 before).

Keep the source images and upload them again after the update. ESP32 RAW and SD stores are
not affected.

## ESP32 (all boards)

### From `Firmware` 2.x (Arduino): fresh install

Config and key are lost. 3.0 reads NVS, and the 2.x LittleFS `/config.bin` is not imported, by
decision. On C3, C6 and classic ESP32 the partition table changes as well.

1. Flash `opendisplay-<board>-merged.bin` at 0x0 over USB, by either route:
   - the website toolbox, which uses `opendisplay-<board>-install-manifest.json` and erases
     first;
   - or `esptool.py --chip <chip> write_flash 0x0 opendisplay-<board>-merged.bin`, after an
     `erase_flash`.

   UNTESTED with a 3.0.0 release asset. The same merged image from local builds booted on
   `s3-n16r8-extuart` (VERIFIED 2026-11, E1003).
2. Configure the device again with drive packets. Either restore and migrate the backup:

   ```
   opendisplay migrate --from-backup od-<mac>.json
   ```

   or pick a preset in the 3.x toolbox. UNTESTED end to end.
3. Provision the encryption key again, if one was used.

This install also brings the rollback-enabled bootloader that BLE OTA needs. Rollback is
VERIFIED 2026-11 on `s3-n16r8-extuart`, plaintext only.

`esp32-s3-N4R2` and `esp32-wrover-e-N4R8` have images from 3.1.0 on; 3.0.0 has none for them.

### From 3.x

- **BLE:** mcumgr SMP upload of `opendisplay-<board>-app.bin`.
  - VERIFIED with encryption off on `s3-n16r8-extuart`.
  - UNTESTED: with encryption on (unlock via `ENTER_DFU`), on C3/C6/classic chips, and from
    non-BlueZ hosts.
- **USB, keeping config:** `opendisplay-<board>-manifest.json` writes the bootloader,
  partition table, ota-data and app at their own offsets and never 0x9000-0xDFFF. UNTESTED
  on hardware. The offsets are checked at build time.

## nRF52840 (Seeed XIAO nRF52840, EN04)

3.0 runs dual-slot MCUboot behind the Adafruit bootloader, with the s140 SoftDevice erased.
Every 2.x unit needs **one USB visit**, after which updates go over BLE.

### From `Firmware` 2.x: one-time USB serial DFU

Needs `adafruit-nrfutil` (0.5.3.post16 was used) and a USB cable.

1. Put the device in serial DFU, by either route:
   - double-tap reset; the XIAO then enumerates as `2886:0064`;
   - or send `CMD_ENTER_DFU` from a client that holds the key.
2. Erase the SoftDevice:

   ```
   adafruit-nrfutil dfu serial --package opendisplay-xiao_nrf52840-usb-1-sd-erase.zip \
       -p /dev/ttyACM0 -b 115200 --singlebank
   ```

   The package's app erases 0x1000-0x27000 and resets after about 12 s. The device comes back
   in serial DFU by itself, because the bootloader finds 0x1000 erased.
3. Install MCUboot and the app:

   ```
   adafruit-nrfutil dfu serial --package opendisplay-xiao_nrf52840-usb-2-install.zip \
       -p /dev/ttyACM0 -b 115200 --singlebank
   ```

4. Configure the device again, with `opendisplay migrate --from-backup od-<mac>.json` or the
   toolbox. Assume the 2.x config is gone: its LittleFS area overlaps the new settings
   partition. UNTESTED.

Evidence for steps 2-3: VERIFIED 2026-11-06 on EN04 OD114608, with the same procedure and a
package of the same size (49,241 B) as the released step-1 zip. Step 3 used that day's
`merged.hex`; the released `usb-2-install.zip` is the same packaging of the release's
`merged.hex`. The chain then booted and advertised: Adafruit → MCUboot → app.

UNTESTED:

- the stock XIAO bootloader (only the EN04 has been done);
- a unit that still has a 2.x app with a different bootloader version;
- running step 2 on a unit that has already had it.

### From 3.x

- **BLE:** SMP upload of `opendisplay-xiao_nrf52840-ota.bin` (mcumgr / nRF Connect Device
  Manager, or `-dfu.zip`). VERIFIED 2026-11-06 on OD114608, both the update and the rollback
  of a bad image. On 3.5.0 or later, Home Assistant and `py-opendisplay` 8.16.0 only update a
  claimed device. mcumgr and nRF Connect Device Manager update an unclaimed one as it is.
- **USB:** step 3 alone (`usb-2-install.zip`). UNTESTED. Whether the config survives is
  **unknown**: the bootloader preserves 40 kB below itself (0xEA000-0xF4000), but settings
  start at 0xE9000. Plan for it to be lost.

### Back to 2.x: UNTESTED

Flash `s140_nrf52_7.3.0_softdevice.hex` over serial DFU, then the 2.x `NRF52840.zip`. The
erase is reversible in principle. This was never run.

## nRF54L15 / nRF54LM20A

### From `Firmware_NRF54` 1.1.x

SMP upload of `opendisplay-<board>-ota.bin`, or `-dfu.zip`. **UNTESTED.** The partition
map, the sysbuild and the MCUboot configs are byte-identical to `Firmware_NRF54` main, and
both use MCUboot's default key, so MCUboot should accept the image. Whether 1.1.x settings
keys are read by 3.0 is not verified. Plan for configuring the device again.

If the 3.0 release was signed with a **project key** (`manifest.json` → `signing.mcuboot`
says `project-key`), a 1.1.x unit will refuse the image. It then needs an SWD flash of
`opendisplay-<board>-merged.hex` once.

### From 3.x

SMP, as above. UNTESTED on this branch. On 3.5.0 or later, Home Assistant and
`py-opendisplay` 8.16.0 only update a claimed device. mcumgr and nRF Connect Device Manager
update an unclaimed one as it is.

## EFR32BG22

### From `Firmware_Silabs` 2.x: OTA plus mandatory migration

The config survives the OTA, but it has no drive packets, so after the OTA **the panel stays
blank** until they are written. BLE keeps working, so the fix is remote.

1. Plan the migration while the device still runs 2.x: `prepare_v3_upgrade` in
   `py-opendisplay`, or `opendisplay migrate --dry-run`. It picks the drive preset for the
   panel, or asks you to choose one when the panel id is ambiguous. Panels marked `blocked`
   have no preset and should not be upgraded.
2. OTA `opendisplay-bg22-ota.gbl` through AppLoader (HA or `ble_ota.py`).
3. Reconnect and write the planned config: `finish_v3_upgrade`, or `opendisplay migrate`.

UNTESTED end to end from a real 2.3.0 image. What is VERIFIED is narrower:

- the `.gbl` OTA keeps the NVM3 config (twice on ODBEEBA6, from a Unified build);
- the migrated drive packets render (ODBEEBA6, OD58FFC4).

### From 3.x

`.gbl` OTA. VERIFIED twice on ODBEEBA6, with the config kept. On 3.5.0 or
later, Home Assistant and `py-opendisplay` 8.16.0 only update a claimed device. An unclaimed one
takes ENTER_DFU and then the `.gbl` from any tool.

### Virgin part

Flash `opendisplay-bg22-bootloader.s37`, then `opendisplay-bg22-app.s37`, over SWD. Only
possible when the release carries the bootloader (`v3/bg22` merged).

### Back to 2.x: UNTESTED

A 2.3.0 `.gbl` works as an OTA, but a 3.0 config larger than 2048 B may be unreadable to
2.x.

## Signing and what it means for the next upgrade

`manifest.json` → `signing` says how this release was signed:

- `mcuboot: debug-key` means anyone can produce an image that 3.0 Nordic units accept.
- `esp32: unsigned` and `bg22: unsigned` mean the same, permanently, for those targets.

A later change to a project MCUboot key needs a USB (nRF52840) or SWD (nRF54) visit per
device, because MCUboot checks only against the key it was built with. 3.0 ships with the debug key and
with MCUboot downgrade prevention off, by decision (RELEASE_CHECKLIST_3.0.md C2, C8). Under a
public key, downgrade prevention would let one hostile upload of a high version number block every
later genuine update. The two are revisited together.
