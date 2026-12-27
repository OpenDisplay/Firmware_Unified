# Vendored third-party code

Origin, revision, licence, and pruning for every tree under `third_party/`.

README.md § License requires this: *"Vendored third-party code keeps its own licence and its
own notice; do not relicense it on the way in. Record the origin and licence of each vendored
tree."* MIGRATION.md § "Risks to watch" adds the rule that decided the pruning below: *"Decide
what a blob's pruned form is before its first commit, not after it has been bumped twice."*

`third_party/` is deliberately **outside `shared/`** and is not scanned by the boundary check.
FastEPD selects its IO by `#ifdef` and includes vendor headers, so it can never satisfy the
`shared/` rule. Do not "fix" this by moving it into `shared/`.

---

## bb_epaper — removed

Not vendored any more. No firmware target compiled it since 3.0: every target drives its panel
from the config's drive packets (`shared/core/od_epd.c`), and the tools/check.sh ratchets
"nordic: no panel library" / "esp32: no panel library" keep it out. The drive data derived from
its 2.x streams (bitbank2/bb_epaper `4edfa7f`, the revision Firmware 2.x pinned) is kept as od_epd
steps in `panels/derived_2x.json`.

---

## FastEPD

| | |
|---|---|
| Author | Larry Bank |
| Upstream | https://github.com/bitbank2/FastEPD |
| Revision | `770e168d695e693688053560d9a8d296a0dbc967` ("changed to taskYIELD") |
| Licence | **Apache-2.0** |
| Vendored | 2026-07-25, at the ESP32 phase-B import |
| Scope | **PSRAM-mandatory** parallel e-paper: the ESP32-S3 LCD peripheral on the S3 boards, and the classic-ESP32 path on `esp32-wrover-e-n4r8` |

**Pruned on the way in — 13 MB → 380 KB.** Kept `src/`, `LICENSE`, `README.md`,
`library.properties`. Dropped `examples/` (8.2 MB), `Fonts/` (1.6 MB), `Linux/`, `fontconvert/`,
`imageconvert/`.

Apache-2.0 code vendored inside a GPL-3.0 work is fine; the combined work is GPL-3.0 and this
tree keeps its own licence and notice. Do not relicense it.

### FastEPD has no ESP-IDF IO backend — OD-PATCH applied

FastEPD picks its IO backend with `#ifdef ARDUINO` / `#elif defined(__LINUX__)`. There is no
third arm, and under ESP-IDF **neither macro is defined**. That is not a compile error: every
`it8951*` transport function in `FastEPD.inl` simply collapsed to an *empty body between two
`gpio_set_level()` calls*.

The consequences were invisible to the build and to the boot log:

- `it8951WriteCmdCode` / `it8951WriteData` / `it8951WriteNData` transmitted nothing
- `it8951ReadData` / `it8951ReadNData` returned 0, so the controller probe read all zeros
- the GPIO reset/busy/power handshake still ran, so the panel *looked* alive

`bbepInitIT8951` therefore "succeeded" against a panel that had never received a byte. Only an
IT8951-over-SPI panel is affected; the parallel ED103 path drives the S3 LCD peripheral and
never went through this code.

**The patch.** All 15 guarded SPI blocks become
`#if defined(ARDUINO) || defined(OD_FASTEPD_IDF_SPI)`, and
`targets/esp32-idf/main/CMakeLists.txt` sets `OD_FASTEPD_IDF_SPI=1` on `FastEPD.cpp` alone.
The Arduino branch is reused verbatim because `targets/esp32-idf/vendor/fastepd/SPI.h` provides exactly
that API over IDF's `spi_master`. Patched sites are marked `OD-PATCH` and all point at the
explanatory note on `it8951WriteData()`.

> **This section previously claimed "every affected guard" when only six were patched**, and
> `targets/esp32-idf/README.md` § "Known defects" was right to call the claim wrong. The six
> covered the command/data/read path — `it8951WriteCmdCode`, `it8951WriteData`,
> `it8951WriteNData`, `it8951ReadData`, `it8951ReadNData`, and `SPI.begin` in
> `bbepInitIT8951`. The **nine** in `it8951WriteFramebuffer{1,2,4}Bit` — three each: open
> transaction, `SPI.writeBytes(d, iPitch)`, close transaction — were missed, which is exactly
> the set that carries pixels. The result was a panel that accepted every command, performed a
> real refresh, reported success, and displayed whatever was already in its RAM.
>
> Completed 2026-08-04; the count above is now the measured total, not a summary word.
> Verified in preprocessed output rather than by reading the source: all three writers emit
> live `SPI.writeBytes` calls where they previously preprocessed to an empty row loop.

**Why not just define `ARDUINO`.** Tried, and rejected: it also selects FastEPD's Arduino
font/`Print`/`PROGMEM` surface (`pgm_read_*`, `memcpy_P`, `ledcAttach`, `TwoWire::setTimeout`)
— an entire Arduino core rather than an IO backend.

**Retiring it.** The upstream-shaped fix is an `esp_idf_io.inl` in FastEPD selected by
`ESP_PLATFORM`. When that exists, delete both the patch and the CMake define. Until then, note
that a vendored library's Arduino dependency does not end with the application port. `compat/`
was deleted on 2026-08-16; what FastEPD needs lives in `targets/esp32-idf/vendor/fastepd/`.

### `bbepBackupPlane()` copies half the buffer — OD-PATCH applied

Upstream copies `native_width/2` bytes per line to `pPrevious`, which is the second half of a buffer
of that size, and writes past its end in 1-bpp and 2-bpp mode. Here it copies `native_width/4`. Drop
the patch when upstream has the same size.

---

## Group5

`FastEPD` ships `Group5.cpp`, `bb_ep_gfx.inl` and the G5 codec `.inl`s that bb_epaper also
ships. With bb_epaper gone there is one copy, FastEPD's, and no `--allow-multiple-definition`
link flag. `FastEPD.inl` installs its own `bbepSetPixel2Clr` / `bbepSetPixelFast2Clr` as its
1-bpp pixel setters; that mode is not used by this firmware's upload paths.

---

## espressif/mdns — vendored under `targets/esp32-idf/components/mdns/`

**Not under `third_party/`, and that is deliberate.** It is an ESP-IDF *component*: it must sit
in a directory the IDF build system scans (`targets/esp32-idf/components/`) with its own
`CMakeLists.txt` and `Kconfig`, and it is ESP32-only by construction. It is recorded here
because this file is where vendored code is accounted for, not because of where it lives.

| | |
|---|---|
| Author | Espressif Systems |
| Upstream | https://github.com/espressif/esp-protocols — `components/mdns` |
| Registry | https://components.espressif.com/components/espressif/mdns |
| Version | **1.11.3** |
| Upstream commit | `1a6e7191044b2faed61ece3dc6b06112e838fa8d` (from the component's own `idf_component.yml`) |
| Archive | `espressif__mdns-v1.11.3.zip`, sha256 `4c2759bf02adbb1b97c81f39ef9c482dd60a4a5f155fd82586146e308535b2c0` |
| Licence | **Apache-2.0** (see `LICENSE` in the tree) |
| Vendored | 2026-08-04, at phase C step 9b-iv |
| Requires | ESP-IDF `>= 5.0`; this repo pins v5.5.4 |

**Why vendored rather than fetched.** ESP-IDF dropped `mdns` from its core components in v5.0,
so it exists only in the Espressif component registry. Taking it via `main/idf_component.yml`
would make the component manager — and therefore network access to the registry — a requirement
of every clean build and every CI run, and this build has no managed components at all today.
Vendoring keeps builds offline and byte-reproducible, at the cost of a copy to bump by hand.
Decided 2026-08-04.

**Pruned on the way in — 1.3 MB → 640 KB.** Kept the sources, `include/`, `private_include/`,
`CMakeLists.txt`, `Kconfig`, `idf_component.yml` (the build reads it for `COMPONENT_VERSION`,
which becomes `ESP_MDNS_VERSION_NUMBER`), `LICENSE`, `README.md`, `CHANGELOG.md`. Dropped
`examples/`, `tests/` (host tests, unit tests, test apps — ~600 KB), the upstream refactoring
notes (`refactor_2025.md`, `refactoring_details.md`, `mdns_diagram.md`), `.cz.yaml`, and
`mem_prefix_script.py`. None is reachable from a firmware build.

**No local patches.** The tree is byte-for-byte upstream 1.11.3 minus the pruning above. Keep it
that way: configuration belongs in `sdkconfig.defaults`, not in edits here.

**This device ADVERTISES ONLY — it never resolves.** There is no upstream build flag for that
(the querier and browser compile in regardless), so it is expressed in configuration: see
`sdkconfig.defaults` for the responder-only settings and what each one is worth.

---

## qrcode

| | |
|---|---|
| Upstream | https://github.com/ricmoo/QRCode (Richard Moore), itself derived from Project Nayuki's QR Code generator library |
| Licence | **MIT**. Text and copyright lines in `third_party/qrcode/LICENSE` (Copyright (c) 2017 Richard Moore; Copyright (c) 2017 Project Nayuki). Written from upstream's licence as recalled, not copied from a checkout: confirm both lines against upstream's `LICENSE.txt` and `qrcode.c` header at the same time as the revision |
| Revision | The ricmoo/QRCode commit it was trimmed from is not recorded anywhere in the source repos. The trimmed form came into this tree byte-identical to `../Firmware_Silabs` `qr/` (`0de8d80`, 2026-04-19) and `../Firmware_NRF54` `src/qr/` (`8af2290`, 2026-07-08); `../Firmware`'s `src/qr/` (`fd0d73a`, 2026-03-24) is an earlier, different trim of the same code. So the exact upstream commit is unknown (maintainer question, checked offline only); diff against ricmoo/QRCode master when someone has network access, and record the closest commit here |
| Form | A trimmed encoder: byte mode, ECC level M, versions 1-10 only (`qrcode.c` lookup tables) |
| Arrived | `1f30d36` ("feat: unify boot screen rendering", 2026-08-18) |
| Used by | the shared boot screen's QR code (`shared/core/od_boot_screen.c`), on every target |

## boot_logo

| | |
|---|---|
| Content | `od_logo.svg` (the OpenDisplay logo), `convert_logo.py` (SVG to packed 1-bit C header), `logo_bitmap.h` (its generated output) |
| Origin | OpenDisplay's own artwork and tooling, not third-party code |
| Arrived | `1f30d36`, 2026-08-18 |

It sits under `third_party/` only because the boot screen's other input, the QR encoder, does.
`logo_bitmap.h` is generated and must not be hand-edited. Regenerate it with
`convert_logo.py` (needs Pillow plus cairosvg or ImageMagick).

## uzlib / tinf (inflate)

`shared/core/od_zlib_inflate.c` is "based on uzlib/tinf" (its header). uzlib (Paul Sokolovsky)
and tinf (Joergen Ibsen) are under the **zlib licence**. That licence asks that altered source
be plainly marked as altered and that the notice not be removed. The file says it is based on
uzlib/tinf but carries **no copyright notice or licence text** (open item, listed in the
release checklist). No other uzlib copy is in the tree.

## Linked from toolchains, not vendored here

Release images contain code that is not in this repository but is linked from the pinned
SDKs. It keeps its own licence:

| Component | In which images | Licence |
|---|---|---|
| MCUboot (via nRF Connect SDK v3.3.1) | every Nordic `-merged.hex` and the nRF52840 `usb-2-install.zip` | Apache-2.0 |
| Zephyr RTOS, nRF Connect SDK (SoftDevice Controller, nrfx, Oberon PSA crypto) | every Nordic image | Apache-2.0 and the LicenseRef-Nordic-5-Clause terms of their sources |
| ESP-IDF (bootloader, NimBLE, mbedTLS, FreeRTOS) | every ESP32 image | Apache-2.0 (FreeRTOS: MIT) |
| Simplicity SDK (Bluetooth stack, Gecko bootloader, emlib, SEGGER RTT when enabled) | every BG22 image and `opendisplay-bg22-bootloader.s37` | Silicon Labs MSLA / Zlib / SEGGER RTT BSD-style, per file |
| Adafruit nRF52 Bootloader | not shipped. It is the bootloader already on the device; the nRF52840 USB packages are written through it | MIT |

A release ships `LICENSE` and `tools/release/NOTICE.md`, the short notice for what the images
contain; keep the two in step when a vendored tree is added or dropped. Notices for the SDK components are in the SDK sources
at the pinned versions (docs/TOOLCHAINS.md).

## BearSSL

Thomas Pornin, [BearSSL 0.6](https://www.bearssl.org/bearssl-0.6.tar.gz),
[MIT licence](bearssl/LICENSE.txt). Archive SHA-256
`6705bba1714961b41a728dfc5debbe348d2966c117649392f8c8139efc83ff14`.

The isolated claim tests use the P-256 m31, SHA-256, HMAC, HKDF and required
codec sources. Trailing whitespace was stripped.
The matching `src/config.h`, `src/inner.h`
and complete `inc/` are required because the internal header includes the public umbrella
header. No TLS implementation or alternative curve backend is included.

Local stack patch. `inc/bearssl_kdf.h` and `src/kdf/hkdf.c` keep both HMAC
contexts and temporary digests in the caller's HKDF context. Rebuild all
users together because the context size differs from upstream.
`src/mac/hmac.c` feeds padded keys in chunks of at most 64 bytes.

Local erasure patch. `src/inner.h` and `src/codec/ccopy.c` provide a volatile
byte wipe for local objects. `mac/hmac.c`, `kdf/hkdf.c`, `hash/sha2small.c`
and `ec/ec_p256_m31.c` clear their stack buffers, local contexts and point
temporaries after use. The caller still clears its own contexts and outputs.
This does not guarantee erasure of registers or compiler-generated spills.

---

## p256-m

Telink SEC2 key agreement uses [p256-m](https://github.com/mpg/p256-m) at
`01dc850f1dacecfcf2ee462600f2a414857b35ac` under **Apache-2.0** from the upstream
Apache-2.0 OR GPL-2.0-or-later dual licence. Kept only the unmodified `p256-m.c`,
`p256-m.h` and `apache-2.0.txt`.
