# CLAUDE.md

Firmware_Unified: one repository for all OpenDisplay firmware targets. `shared/` holds the wire
protocol, config parsing, transfer, compression and session encryption once; `targets/` holds the
chip drivers and build systems.

`AGENTS.md` is a symlink to this file.

## Pull requests

A reviewer reads every line of the diff. Keep it to lines that need reading.

- **One change per PR.** A fix, a feature, a new device, or a refactor: not two of them. If you
  find a second problem on the way, report it or open a second PR.
- **Only lines the change needs.** No reformatting, renaming, comment rewording or reordering of
  code you did not have to touch. No drive-by fixes.
- **Documentation only when it would otherwise be wrong or missing for a user.** Update a doc in
  the same PR when the change makes an existing statement false, or adds something a user or host
  developer cannot find from the code (a new command, config field, build step, board, preset).
  Otherwise write none. A bug fix, a refactor or a test usually needs no doc change.
- **Never commit working notes.** No plans, session logs, findings, review reports, status
  summaries, next-step lists or dated `*_2026-xx-xx.md` files. They go in the PR description or
  stay out of the repository. Do not add new files under `docs/` unless the user asks for one.
- **Do not record progress in this file.** It holds rules, not status. Change it only when the
  user asks.
- **`CHANGELOG.md`:** do not edit it. release-please writes it from the commit subjects on
  `main`.
- **Generated files** (`presets/generated/*`, generated JSON under `panels/`, the committed
  `targets/efr32bg22-slc/autogen/`) change only when their source changed, and are regenerated
  with the tool, never hand-edited. A PR that regenerates must not carry unrelated regenerated
  output; if the generator produces a diff you did not cause, stop and say so.
- **Tests:** add or change the tests that cover the change. Do not touch unrelated tests.
- **Hardware evidence** goes in the PR description: board, firmware commit, what was seen. Glass
  reports for presets go in `presets/simple_config/glass_reports.yaml`. Add a row to
  `docs/HARDWARE_VERIFICATION_CHECKLIST.md` only for a release gate.
- **Commits and PR titles: Conventional Commits.** release-please reads the commit subjects on
  `main` to pick the next version and to write `CHANGELOG.md`. A squash merge uses the PR title
  as the subject, so the title follows the same form.
  - Form: `type(scope): what changed`, lower-case type, no full stop. Examples:
    `fix(esp32): boot hang on the Waveshare ESP32 driver board`,
    `feat(nordic): import a config written at install time`, `ci: add release-please`.
  - `fix:` is a fix with no observable wire change (patch). `feat:` is a new backward-compatible
    capability: an opcode handler, a config packet, a panel or a board (minor). `feat!:` or
    `fix!:`, or a `BREAKING CHANGE:` footer, is a breaking wire or stored-config change (major)
    and needs the maintainer's word first.
  - `docs:`, `test:`, `ci:`, `build:`, `chore:`, `refactor:`, `perf:`, `revert:` are valid too.
    Apart from `perf:` and `revert:` they do not appear in the changelog and release nothing.
  - Scope is the target or area: `esp32`, `nordic`, `bg22`, `telink`, `shared`, `protocol`,
    `presets`, `panels`, `drive`, `release`. Leave it out when the change is repo-wide.
  - A `feat:` or `fix:` subject becomes the changelog line: say what a user notices, not what
    the code does. A subject without a known type (`esp32: ...`, `Add ...`) is invisible to the
    release.
  - A body only when the reason is not obvious. No story of how you got there.
- **The release PR** (`chore: release X.Y.Z`, opened by release-please) is generated. Do not
  push to it or edit `version.txt` or `.release-please-manifest.json`; the maintainer merges it
  to cut a release.
- **PR description:** what changed, why, how it was tested, what was not tested. A few lines.
  Say plainly when a build or test was not run.
- **Wire and config format changes** (`shared/protocol/`, packet layouts, preset JSON schema) are
  the maintainer's decision. Propose them; do not land them inside another change.
- CI (`.github/workflows/ci.yml`) checks script syntax and builds all firmware targets on every PR.
  Run the relevant tests locally before opening a PR. Use `tools/check.sh` for the full host gate,
  including sanitizers, fuzzing and the wire corpus. A skip is not a pass.

## Comments

Say what the code does and why it is the way it is. Do not narrate history: no "this used to", no
recounting the bug that prompted the change, no references to plans or review documents. Git holds
that. Keep the non-obvious constraint (a wire contract, a RAM ceiling, an ordering that looks
arbitrary and is not); delete the story.

## Reading budget

Code first. Headers, build files and tests are ground truth; `docs/` explains why and is never a
prerequisite. Dated files in `docs/` are archive. Old plans were removed from the tree; `git log
-- plans/` has them.

## Sibling repositories are read-only

`../opendisplay-protocol` (the canonical wire contract) and `../py-opendisplay` (the host) are
references, as are the retired `../Firmware`, `../Firmware_NRF54`, `../Firmware_Silabs` and
`../Firmware_NRF`. Read them freely. Do not branch, edit, commit or push in a sibling while working
here; report a needed change there as follow-up.

## The one rule

`shared/` compiles for **every** target: C standard library and `shared/hal` only. **No vendor or
framework header**: `esp_*`, `driver/*`, `soc/*`, `hal/*`, `freertos/*`, `nrf_*`, `nrfx`, `sl_*`,
`em_*`, `zephyr/*`, `Arduino.h`, `bluefruit.h`, `NimBLE*`, `TFT_eSPI`. A file needing one belongs
in `targets/<target>/`. Enforced by the `shared boundary:` checks in `tools/check.sh`.

## Architectural decisions

The numbers are cited from code and docs; do not renumber.

1. **`shared/` is plain C.** Every interface across the boundary is a link-time `extern` C
   function the target implements. No C++ classes, no Arduino `String`.
   - `_Static_assert` every wire size.
   - Non-owning views are `od_span_t` (`shared/core/od_span.h`), not ptr+len arguments.
     `od_span_split()` is the checked cut.
   - Single exit plus `goto cleanup` in anything holding a resource across a fallible step.
2. **One function-pointer seam: the panel bus.** A target hands `od_epd_cfg_bus_t`
   (`shared/core/od_epd_cfg.h`) to the config binding, which adapts it onto `od_epd_io_t`
   (`shared/core/od_epd.h`). Optional hooks declare a target's escapes by being non-NULL. Keep it
   the only one.
3. **Three toolchains stay three** (ESP-IDF, west/Zephyr, SLC), all CMake.
4. **Grouped by silicon vendor.** nRF52840 is a board on `nordic-zephyr`.
5. **No PlatformIO, no Arduino.**
6. **BG22 stays on Simplicity SDK.** 32 KB RAM, no kernel (superloop + `sl_power_manager`).
7. **No Kconfig in `shared/`'s config surface.** Plain preprocessor constants; Kconfig is only how
   two targets set them.
8. **No `targets/nrf52-sdk/`.** Legacy nRF52 stays in `Firmware_NRF`. A directory under `targets/`
   means a target this repository builds.
9. **No lowest-common-denominator features.** Differences go behind config and `#if`; a target
   must not pay for a feature it lacks.
10. **Import working drivers as-is**; only shared logic is refactored.
11. **`shared/sources.cmake` lists which target takes which shared tier.** It is never globbed.
12. **`OD_CONFIG_MAX_SIZE` is 4096, except BG22, which is 3120** (set in `shared/profiles.cmake`).
    `od_config_asm_start()` must bound the declared total against it, and a target **refuses,
    never truncates**, an oversize config. `struct od_config_asm` changes size with the macro, so
    `tests/host/` builds a separate `od_shared_silabs`.
13. **`third_party/` is exempt from the one rule.** One vendored copy for all targets; do not move
    it into `shared/`.
14. **Headers beat design docs.** Where they disagree, fix the doc.
15. **`OD_COLOR_SCHEME_GRAY8` (value 9) is reserved, not implemented.** Every display path rejects
    it. Do not add packing, substitutes or fallbacks for it without a protocol decision.
16. **Frame layout quirks are the last resort for a panel** (`docs/FRAME_LAYOUT_PROPOSAL.md`).
    Before a preset sets `frame_split`, `frame_scan`, `part_width`, `part_stride`, `plane_invert`,
    `pixel_pack` or `row_order`, try the controller's data-entry mode, window registers,
    scan/mirror bits and per-controller CS, and record what was tried in the PR description.

## Layout

- `shared/{protocol,core,compress,hal}`: wire contract, dispatch + config + transfer + auth,
  inflate engines, interfaces targets implement.
- `targets/{esp32-idf,nordic-zephyr,efr32bg22-slc,telink-tlsr}`: chip drivers, build system, HAL
  implementation.
- `third_party/`: vendored libraries.
- `panels/`: panel drive data (`panels/README.md`).
- `presets/simple_config/`: board, display and power presets, generated into
  `presets/generated/simple_config_presets.json`. **New devices and presets are added there, in
  this repository, not in the website**; `presets/simple_config/README.md` has the steps.
- `tests/`, `tools/`, `docs/`.

## Protocol header: do not hand-edit

`shared/protocol/opendisplay_protocol.h` and `opendisplay_structs.h` are byte-for-byte copies of
`../opendisplay-protocol`. The canonical file is edited there, never here.

## Toolchains

Installed, but none on `PATH`. `docs/TOOLCHAINS.md` has the version pins.

| Toolchain | Activate with |
|---|---|
| ESP-IDF | `targets/esp32-idf/build.sh` sources it from `$IDF_PATH` |
| nRF Connect SDK / west | `targets/nordic-zephyr/build.sh` sources `ncs-env.sh` itself |
| Simplicity SDK | `slt`; `slc` also needs the bundled Java on `PATH` |

`targets/esp32-idf/tools/run_host_tests.sh` runs host tests without ESP-IDF. `./build-release.sh`
drives every target's build. **Do not claim a build passes without running it.**

## Memory

EFR32BG22 32 KB, nRF52840 256 KB, ESP32-S3 512 KB + PSRAM. `shared/` must avoid buffers sized for
the biggest target, unbounded heap, and assuming a heap exists. Sizes go behind compile-time
constants the target sets (`docs/MEMORY_CONSTRAINTS.md`).
