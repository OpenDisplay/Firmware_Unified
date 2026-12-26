# Follow-ups

Defects and open items found while building the scaffold that are **not fixed by the commit
that found them** — because they live in another repo, need a decision, or belong to a later
migration step. Opened 2026-07-25.

This file exists so these do not decay into folklore. It is not a duplicate of the open
decisions in [DESIGN_REVIEW_2026-07-25.md](DESIGN_REVIEW_2026-07-25.md) § "Open decisions", nor
of the risks in [MIGRATION.md](MIGRATION.md) § "Risks to watch" — where an item is tracked
there, this file points at it rather than restating it.

**Evidence discipline.** Each item says how it was established. `verified` means it was
reproduced directly against the source or by running it, with the command or file:line given.
`reported` means it came from a survey and has not been independently reproduced. Do not
promote a `reported` item to a fix without checking it first.

---

## 1. `py-opendisplay` — host-side defects found by the wire corpus

Found on day one of the corpus existing, which is the argument for the corpus. All are in a
repo this project does not own (`CODEOWNERS: * @g4bri3lDev`), so the route is an upstream issue
with a named vector, a byte string, and two decodes attached — as
[TEST_OWNERSHIP.md](TEST_OWNERSHIP.md) § Ownership anticipates. **None has been filed yet.**

### 1.1 `0x0052` means POWER_OFF, and the host calls it DEEP_SLEEP — *high severity*

**verified** — `py-opendisplay/src/opendisplay/protocol/commands.py:40`
(`DEEP_SLEEP = 0x0052`) and `:173` (`build_deep_sleep_command()` emits `0x0052`), against
`shared/protocol/opendisplay_protocol.h:410` (`0x0052 CMD_POWER_OFF`) and `:444`
(`0x0053 CMD_DEEP_SLEEP`).

Protocol **2.1 split these opcodes**. The library never adopted the split and has no
`POWER_OFF` command at all. A host asking a device to sleep with a timed wake therefore sends
power-off.

Why this is the most serious item here: on hardware with the D-FF power latch, `0x0052` is an
absolute rail cut. The canonical header states the device then wakes **only on a physical
button press** — "No timer, no wake interval — power-off is absolute." So the failure mode is a
deployed display that goes dark and needs someone to walk to it. The affected version,
`py-opendisplay==7.14.0`, is exactly what `Home_Assistant_Integration`'s `manifest.json` pins.

The fix upstream is small — add `POWER_OFF = 0x0052`, move `DEEP_SLEEP` to `0x0053`, keep the
old builder emitting `0x0052` under its correct name. The cost that cannot be fixed is any
device already put to "sleep" this way.

Note the library's own docstring at `commands.py:164` describes the latch behaviour
("replies 0x0052, then powers off after ~100 ms") — so the behaviour was observed and
documented, and only the *name* is wrong. That is why it survived review.

### 1.2 `validate_ack_response` cannot distinguish a NACK from an ACK

**verified** — reproduced by execution against PyPI `py-opendisplay==7.14.0`:

```
ACK                  0070     -> ACCEPTED as ACK
auth-required 1.1    0070fe   -> ACCEPTED as ACK
decrypt-fail 1.2     0070ff   -> ACCEPTED as ACK
```

`responses.py:111-133` validates the 2-byte echo and ignores the trailing status byte.
DIVERGENCE §1.1 auth-required `[00][echo][0xFE]` and §1.2 decrypt-failure `[00][echo][0xFF]`
are both read as success. A host using this validator treats "you are not authenticated" and
"decryption failed" as an acknowledgement.

This is also the first concrete case of the corpus doing what it exists for: firmware is
unanimous and correct here, and the host disagrees.

### 1.3 `parse_tlv_config` logs "skipping" and then stops

**verified** — `config_parser.py:129-131`:

```python
if packet_size is None:
    _LOGGER.warning("Unknown packet type 0x%02x at offset %d, skipping", packet_type, offset - 2)
    break
```

The message says *skipping*; the code abandons the walk and silently discards every later
packet. This is the DIVERGENCE §2.2 shape — the one that loses the `0x27` security packet —
**on the host side**, and it matters more than it first looks: §2.2 was framed as a firmware
divergence where NRF54 is right and Firmware/Silabs are wrong. The host has the same bug. So
"add a new config packet type" is unsafe on *both* sides of the wire, not just the firmware
side, and the NRF54 size-table parser only fixes one of them.

In fairness to the implementation: TLV entries here are fixed-size-by-type with no length
field, so a parser that meets an unknown type genuinely cannot know how far to advance. `break`
may be the only correct action available — but then the log message asserts the opposite of the
behaviour, and the real fix is a length field, which is a frozen-header change.

### 1.4 Serializer and parser disagree on which packets are required

**verified** — `config_parser.py:208-219` requires system, manufacturer, power **and at least
one display packet**; `config_serializer.py` requires only the first three. The canonical header
marks `0x20 display` `@repeatable max=4`, not `@required`.

So a config `py-opendisplay` serializes can fail to parse back in `py-opendisplay`. The
corpus's `minimal-required-singletons` vector (the three required singletons, per the header)
is rejected by the host parser.

### 1.5 `parse_firmware_version` never reads the patch byte

**verified** — corpus run output: the `firmware-version-response-with-patch` vector decodes to
`1.5 1a2b3c4d`, with no patch component.

This bears on a decision already recorded: [README.md](../README.md) § "Versioning and
releases" adopts semver partly *because* the `0x43` response carries a trailing patch byte, so
semver maps onto the frozen wire with no protocol change. That remains true of the wire, but
the shipped host discards the third component. Until this is fixed, a host can only distinguish
firmware builds by major.minor plus the commit SHA.

---

## 2. `opendisplay-protocol` — canonical header defects

The headers are **frozen** (see the project memory and CLAUDE.md), so nothing here is actioned
yet. DIVERGENCE_MATRIX.md § 8 already carries the accumulated spec-correction list and the
sync-tool copy-map gap; these two are additions to it.

### 2.1 `0x52` NACK width — the header contradicts itself

**verified** — `opendisplay_protocol.h`, same opcode block:

| Line | Says |
|---|---|
| `:420` (`@response`) | `[0xFF][0x52][0x00][0x00]` — four bytes |
| `:432` (`@targets`) | `NACK [0xFF][0x52][0x00]` — three bytes |

The only shipped implementation (Silabs) sends **four**. The corpus follows the shipped shape,
on the §1.1 precedent that a spec disagreeing with unanimous shipped behaviour is the thing
that gets corrected. Fix the `@targets` line when the freeze lifts.

**Still open after C11 (2026-08-16), and note what did NOT change.** Nordic's `0x52` now answers
`{FF,52,OD_ERR_POWER_OFF_UNSUPPORTED,00}` where it used to fall silent — a second implementation,
also four bytes, chosen to match Silabs rather than to take a position on the contradiction. The
header still disagrees with itself and the vendored copies here are frozen; this is a protocol
defect and firmware agreeing with firmware does not close it.

### 2.2 `0x0040` never says what an UNPROVISIONED device answers

**verified 2026-08-16** — `opendisplay_protocol.h:293-301` describes two cases and the field has a
third:

| The header says | Covers |
|---|---|
| `@response` — "Empty config yields a single `[0x00][0x40][0x00 0x00][0x00 0x00]`" | a config that IS stored, of length zero |
| `@errors` — `[0xFF][0x40][0x00][0x00]` "on storage-init failure" | storage that will not initialise |

Neither covers **nothing stored** — an unprovisioned device, or one whose config failed
validation — which is the case that actually occurs. `Firmware` answers the 4-byte error frame for
it, and `py-opendisplay` tests for exactly that (`device.py:1111`), raising "Device has no stored
configuration". Its comment names the failure the test prevents: without it the `{00,00}` of an
error frame reads as a zero-length config *instead of* "no config".

So the shipped answer is unambiguous even though the prose is not, and the §1.1 precedent applies —
a spec that does not describe unanimous shipped behaviour is the thing that gets corrected. Add an
`@response` clause for "no stored configuration" when the freeze lifts. Until then the header must
not be read as authorising the zero-length ACK for an absent config: `nordic-zephyr` did read it
that way, and an unprovisioned board reported itself as provisioned-with-nothing.

### 2.3 The auth-required shape is documented backwards

**verified** — `opendisplay_protocol.h:190` and `:222` both state `[0xFE][cmd_echo]`. All three
implementations ship `[0x00][echo][0xFE]`, with `0xFE` as *data* in a 3-byte frame. Already
recorded as DIVERGENCE §1.1's resolution ("correct the spec, do not change firmware"); repeated
here only because §2.1 above is the same class of defect and the two should be fixed in one
pass.

---

## 3. This repo

### 3.1 `MAX_CONFIG_SIZE` 4096 is the absolute ceiling — `MAX_CONFIG_CHUNKS` must become 21

**DECIDED 2026-07-25: 4096 is the absolute config ceiling — storable *and* transferable.**
Option 2 of the three previously listed here. The two numbers must agree, so the chunk bound
moves to meet the size bound rather than the size bound being quietly reinterpreted as storage-
only.

> **DO NOT LAND THIS WITHOUT § 3.8's BOUND.** `od_config_asm_start()` bounds a declared total
> against `MAX_CONFIG_CHUNKS * CONFIG_CHUNK_SIZE` and never against the buffer. At 20 chunks that
> ceiling is 4000, below the 4096 buffer, so it is the tighter bound and the module is safe. Raising
> the count to 21 makes it **4200 — larger than the buffer** — so a declared total of 4097..4200
> would be accepted and overflow, at the DEFAULT cap, on every target. The fix below and the clause
> in § 3.8 must land together, in that order or the same commit.

**The required change:** `MAX_CONFIG_CHUNKS` `20` → **`21`**. That is exact, not padded —
the header specifies `expectedChunks = ceil(total / 200)` (`opendisplay_protocol.h:320`), and
`ceil(4096 / 200) = 21`. The count includes the START frame's 200-byte payload, which is why 20
yields 4000 and not 4200.

This is a **canonical-header change and the headers are frozen**, so it is queued, not done.
It is a *relaxation* (a device accepts one more chunk), so under the header's own policy it is
a MINOR bump: old hosts sending ≤ 20 chunks are unaffected.

**verified — the bound is enforced on every target**, so this is a real barrier and not a
documentation artifact:

| Target | Enforcement |
|---|---|
| `Firmware` | `communication.cpp:557` — `receivedChunks >= MAX_CONFIG_CHUNKS` → NACK |
| `Firmware_NRF54` | `opendisplay_pipe.c:1018`; and `opendisplay_config_storage.h:13` documents the cap in prose as `MAX_CONFIG_CHUNKS(20)*CONFIG_CHUNK_SIZE(200)` |
| `Firmware_Silabs` | `opendisplay_pipe.c:889` |

**The consequence that does not go away with the header fix.** Deployed devices enforce 20 and
will keep doing so until they are reflashed — which for ESP32-C6 and nRF52840 means a bench
visit, and for ESP32-S3 means an OTA path that is not built. So the 4001–4096 band is
undeliverable to the existing fleet regardless of what the canonical header says, and stays that
way for as long as those units are in service.

That reintroduces, in a narrow band, exactly the discoverability problem the fleet-wide 4096
decision was taken to remove. It is much smaller than the original 2048-vs-4096 split, but it is
the same shape, and it should be handled the way ARCHITECTURE § "Capabilities are discovered by
interrogation" already prescribes: attempt-and-degrade on the NACK, never a timeout.

**Interim rule until the header change lands:** a host must not build a config above **4000**
bytes. Failing at chunk 21 wastes a full transfer and leaves the operator with a mid-stream
NACK rather than a refusal up front. This is cheap to honour — real configs are far below the
ceiling, and the whole 4096 figure is headroom rather than a live constraint.

**Still to do:** add the `MAX_CONFIG_CHUNKS = 21` change to the queue of canonical-header edits
that land when the freeze lifts (DIVERGENCE_MATRIX §8), sequenced with the other pending ones.

### 3.8 `od_config_asm` never bounds the declared total against its own buffer — *latent; becomes high severity the moment any target lowers the cap*

**Not exploitable today, and safe only by coincidence.** `od_config_asm_start()` rejects a declared
total above `OD_CONFIG_ASM_MAX_TRANSFERABLE` — `MAX_CONFIG_CHUNKS * CONFIG_CHUNK_SIZE` = 20 x 200 =
**4000** — and against nothing else (`shared/core/od_config_asm.c:63`). The buffer it fills is
`uint8_t buffer[OD_CONFIG_MAX_SIZE]`, currently **4096** (`od_config_asm.h:67,85`). The two numbers
are never compared. Because 4096 > 4000, the transferable ceiling happens to be the tighter bound
and the chunk copy at `:110` cannot overrun.

**The module therefore depends on an invariant nothing states or asserts:**

```
OD_CONFIG_MAX_SIZE >= OD_CONFIG_ASM_MAX_TRANSFERABLE
```

Lower `OD_CONFIG_MAX_SIZE` below 4000 and a declared total between the new cap and 4000 is accepted
at the start frame, then written past the end of the buffer at `:110` — driven by a two-byte
little-endian length field in the first `CONFIG_WRITE` frame, i.e. remote and pre-authentication on
any target whose gate admits `0x0040`.

**This is not hypothetical.** `plans/PLAN_SILABS_C13_2026-08-16.md` § 2.5 proposes exactly that for
the EFR32BG22 (cap 2048, 32 KB of RAM), and justified it by stating that `od_config_asm` already
refuses oversize declarations — the plan has been corrected, and C13.0a now lands the bound before
the cap moves. Filed here as well because the hole is in **shared** code and outlives that plan: the
next person to touch `OD_CONFIG_MAX_SIZE` for any reason meets it.

**The fix, and it is cheap:**

```c
/* od_config_asm.c -- the buffer bound the transferable ceiling only implied. */
if (total <= CONFIG_CHUNK_SIZE || total > OD_CONFIG_ASM_MAX_TRANSFERABLE ||
    total > OD_CONFIG_MAX_SIZE) {
    return OD_CONFIG_ASM_REJECTED;
}
```

At 4096 the added clause is unreachable, so ESP32 and Nordic images should come out
**byte-identical** — which is how the change is shown to be inert until a cap actually moves. A host
test at cap+1 must be shown failing on the pre-fix tree; note § 3.1 above separately raises
`MAX_CONFIG_CHUNKS` to 21, which lifts the transferable ceiling to 4200 and **inverts the
relationship**, making the missing bound live at the default 4096 cap. Whichever lands first, the
other must not be merged without this clause.

Found 2026-08-17 reviewing the C13 plan.

### 3.2 Corpus schema gaps — **ALL DECIDED, C12.0, 2026-08-16**

Found by authoring the first 23 vectors, and taken before the corpus grew: the decisions are in
`plans/PLAN_OD_DISPATCH_C12_2026-08-16.md` § 2.3 and implemented by `tests/host/vectors_tool.py`.
`forbids` is adopted; `expect.parsed` is blessed and validated but its EXECUTION is deferred, with
the reason recorded, because `od_dispatch_frame()` exposes replies rather than a parsed
`struct od_config`; ordered `expect.replies` are adopted with `expect.reply` kept as the
zero-or-one shorthand. A fourth gap surfaced during the work and is decided with them: `origin` was
implicit even though shared dispatch applies a 244-byte ceiling to BLE, 4094 to LAN, and exempts
LAN-TLS from the session gate.

The original text is kept below because each gap explains a field that now exists.

- **`requires` is positive-only.** The "a disabled subsystem still answers" vectors need the
  opposite — *this flag must be OFF*. Worked around with `state.cap_*` booleans. A `forbids`
  key (or a negation syntax) is the honest fix.
- **No post-parse assertion.** §2.2's whole contract is "the `0x27` still loads", which is
  invisible in a reply frame. An optional `expect.parsed` object (dotted path → value) was
  added as an extension. **Bless it or reject it** — without it the corpus's most valuable
  vector asserts nothing.
- **One frame per vector.** Cannot express ack-then-notification (`0x72` → `0x73`/`0x74`, where
  §3.3 says Silabs diverges), multi-frame sequences, or the chunk-ceiling case in 3.1 above
  (which needs 21 frames).

### 3.3 The corpus is authored, not captured — **THE CLAIM WAS FALSE; CORRECTED C12.0**

**This section was wrong, and the correction matters more than the original point.** Five vectors
do not read their bytes off source at all -- they copy real captures from
`py-opendisplay/tests/fixtures/real_protocol_data/`, and say so in their own notes
(`02_read_firmware_response.bin`, `03_upload_start_uncompressed_command.bin`,
`04_data_chunk_command.bin`, `05_upload_end_command.bin`). The files exist. What does not exist,
in either repository, is the target, firmware SHA, panel, host version or date behind them.

So the corpus holds three kinds of evidence, not one, and C12.0 makes the distinction
machine-readable rather than leaving it in prose: `authored`, `captured` (provenance-complete per
`TEST_OWNERSHIP.md` § "Capture plan"), and `captured-unattributed` for exactly those legacy
fixtures -- which names the source file, carries a limitation string, may not be used by a new
vector, and never counts as a provenance-complete regression baseline.

The original concern still stands for everything else, and its deadline has now passed for two
targets. The text follows.

Every OTHER `expect.reply` in `tests/vectors/` is read off source and specification. **Nothing has
been observed on hardware.** [TEST_OWNERSHIP.md](TEST_OWNERSHIP.md) § "Capture is
time-sensitive" is the item with a real deadline: once `shared/core` starts replacing a
target's logic, there is no longer an untouched reference to capture from, and the corpus
becomes a description of what the unified firmware does rather than a regression baseline for
what the fleet did. Bench time is the scarce input, not engineering effort.

### 3.5 ~~FastEPD writes no pixels to an IT8951 panel~~ — resolved

IT8951 panels no longer use FastEPD (`targets/esp32-idf/src/display_it8951.cpp`), confirmed on an E1003 2026-11-08. The text below is the original report.


All three `it8951WriteFramebuffer{1,2,4}Bit` functions in `third_party/FastEPD/src/FastEPD.inl`
have `#ifdef ARDUINO` guards that fall through to **nothing** under ESP-IDF — 9 sites: `:2199`,
`:2225`, `:2235`, `:2263`, `:2286`, `:2296`, `:2323`, `:2348`, `:2359`. The data preamble is
never sent and the row loop builds each line into `d[]` and discards it. Commands,
`LD_IMG_END` and `it8951DisplayArea*()` all still run, so the panel refreshes whatever was
already in its controller RAM and every call reports success.

`third_party/NOTICE.md` § "FastEPD has no ESP-IDF IO backend" claims **"Every affected guard
becomes `#if defined(ARDUINO) || defined(OD_FASTEPD_IDF_SPI)`"** — six were, these nine were
not, and that claim is what let them persist. The census was taken against what
`bbepInitIT8951`'s probe exercises; the framebuffer path needs a real panel attached.

Fix is the same one-line substitution already applied six times. Correct the NOTICE.md claim in
the same change. Lower-severity siblings, also unpatched and also silent: `bbepInitLights:1906`
(front-light never initialised), `Inkplate10IOInit:1581` (`Wire.setClock(400000)` skipped),
`bbepConvertPrevBuffer:3260` (unread).

### 3.6 `bbepWaitBusy` blocks the loop task for the length of a refresh

`bb_ep.inl:3995` polls BUSY with a bare `delay(20)`, so `serviceBleTx()` cannot run while a
refresh is in flight and queued BLE responses sit in the TX ring. This was the mechanism behind
acks arriving 16 s late while the panel was faulty (device log 2026-08-03: `ETX 0x0080` queued
in 2 ms, notified 17 s later) and it **survives the panel fix** — a legitimate multi-second
refresh has the same effect.

It is the shape `shared/` is designed to forbid: SHARED_API_DESIGN § `od_hal_time` says
`od_hal_delay_ms` "must never be used to wait out a panel refresh — that is the pump's job".
`bbepLightSleep()` is the injection point. Note it is wrong on every target for a different
reason — on the Silabs superloop there is no scheduler at all, so a blocking wait stops
everything.

### 3.9 FastEPD boot rendering and refresh can fail silently

**Status:** open; explicitly deferred by owner decision, 2026-08-18. Do not add this to the
boot-screen consolidation. **Evidence:** `verified` against the implemented FastEPD boot path.

The shared boot renderer now has a fallible frame/plane/row contract, but the FastEPD adapter
cannot currently honor it:

- `targets/esp32-idf/src/boot_screen.cpp` calls `fastepd_boot_write_row()` and always returns
  success from `od_boot_app_write_row()`;
- `targets/esp32-idf/src/display_fastepd.cpp:fastepd_boot_write_row()` returns `void` and silently
  drops a row when the framebuffer or source is null or the supplied pitch is short;
- `fastepd_full_refresh_impl()` discards the `int` returned by `FASTEPD::fullUpdate()`;
- `fastepd_wait_refresh()` returns only `!s_init_failed`, which reports the earlier initialization
  result rather than the refresh that just ran; and
- FastEPD's IT8951 ready/LUT wait helpers time out by breaking their loops and return `void`, so a
  controller timeout is not surfaced even through `fullUpdate()`.

The boot caller compounds the first two: `display_service.cpp` ignores the `bool` returned by
`writeBootScreenWithQr()` on the FastEPD branch, then unconditionally runs `fastepd_full_update()`.
A structurally incomplete framebuffer can therefore be refreshed and reported as successful.

**Recommended later boundary:** make framebuffer construction verifiable without trying to
detect whether `memcpy()` itself failed. Frame begin validates that the framebuffer exists and
the configured/native dimensions agree. Each plane tracks the exact expected pitch and strictly
sequential `y`; plane/frame end reject short, excess, duplicated or faulted output.
`fastepd_boot_write_row()` returns `bool`, and the boot seam propagates it. Separately,
`fastepd_full_update()` returns the vendor `fullUpdate()` status instead of discarding it. If real
IT8951 timeout detection is required, the ready/LUT waits must also return status or an equivalent
target-owned timed readiness check must be added.

On any render or refresh failure, skip the physical refresh where it has not started, call
`epdSessionForceOff()` (not only `pwrmgm(false)`), restore the watchdog phase to idle, and continue
running the device. Do not retry or transmit a white fallback in this path: renderer contract
failures are deterministic, and FastEPD's RAM framebuffer means a pre-refresh failure can leave
the existing image on glass unchanged.

### 3.7 ~~`esp_generic.inl` is dead code carrying four patches~~ — resolved 2026-08-03

Reverted to pristine upstream: byte-identical to `~/bb_epaper/esp_idf/esp_generic.inl`, 295
lines, zero `OD-PATCH` sites. Still present in the tree and still not compiled — reverted rather
than deleted, because a re-vendor would restore it and deleting makes the vendored copy diverge
from upstream *by omission*, which a `diff` cannot confirm the way "pristine and unused" can.

`third_party/NOTICE.md` now says so, and records what the four patches were, since that history
is the argument for owning the backend. bb_epaper is down to 3 `OD-PATCH` sites, both remaining
files genuinely compiled: `bb_ep.inl` (the `epd42yr2_init_full` duplicate-symbol fix, and the
BUSY-wait timeout warning from 3.6) and `bb_epaper.h` (`delay(int)` → `delay(long)`).

### 3.10 ~~Compressed legacy direct write and PIPE disagree on the streaming-decompression capability~~ — resolved 2026-08-20

The capability is advisory. Shared PIPE admits compression without consulting the target config,
matching shared legacy direct write. The host may use the bit to choose compression, but firmware
does not treat its absence as a refusal condition. Transfer Phase 3 pins that decision in the
shared production-machine tests; the Nordic hardware row remains open until compressed PIPE is run
on a config without the bit.

### 3.11 Nordic POWER_OFF comment disagrees with the handler-NACK activity policy

**Status:** open. **Evidence:** `verified` by reading the command and frame-policy paths,
2026-08-20; no hardware run needed to establish the mismatch.

`targets/nordic-zephyr/src/od_cmd_device.c` says the recognized-but-unsupported `0x0052`
POWER_OFF NACK must not stamp activity and that `od_frame_policy()` gives
`OD_FRAME_HANDLER_NACK` no stamp. The implementation says the opposite:
`od_cmd_app_power_off()` returns `OD_CMD_NACK`, dispatch maps that result to
`OD_FRAME_HANDLER_NACK`, and the policy stamps activity and resets the authentication-abuse run.

The runtime path is internally consistent; the comment and its stated intent are not. Decide
whether recognized unsupported commands should retain the current handler-NACK policy. If so,
correct the comment. If not, make the broader frame-policy change with tests for every handler
NACK consumer. Transfer Phase 3 preserves the current policy and does not resolve this item.

### 3.4 Already tracked elsewhere — pointers only

- **ESP32 does not parse `0x2A`**, and skip-to-CRC then discards the rest of the blob —
  DIVERGENCE §2.1 and ARCHITECTURE § "The 'old parsers skip unknown packets' escape hatch".
  Item 1.3 above is the host-side twin of this.
- **Security-hotfix deferral revisit trigger is met** — BG22 is shipped *and* field-updatable,
  so two of the three deferred defects sit on reachable hardware. MIGRATION § "Risks to watch".
- **The three-toolchain CI build matrix has no design** — DESIGN_REVIEW F8. Now the largest
  gap in CI, since the host compile has landed. Note that all three toolchains being installed
  locally (TOOLCHAINS § "All three toolchains are installed on this dev box") makes this less
  urgent, not less necessary: one machine with one set of versions is not a matrix.
- **`\bString\b` grep scoping** — done. **Host compile** — done, this phase.

---

## 4. `Firmware_Unified` / ESP32 — an authentication refusal with no stated reason

**Status:** open. **Evidence:** `verified` — reproduced from a device capture
(`s3-n16r8-extuart-debug`, reTerminal E1001, firmware `0.1.0-45-gc5119eb-dirty`, 2026-08-05)
and traced to source. Found while investigating an unrelated BLE connect defect.

### Symptom

Roughly twenty consecutive BLE sessions over ~60 s, each lasting about 3 seconds:

```
=== BLE CLIENT CONNECTED (ESP32) h=1 e=36 [owner] ===
BLE notify subscription h=1: enabled
[BLE][Q:0] URX 0x0050 (3 B): 00 50 00        <- AUTHENTICATE, step 1
[BLE][Q:0] UTX 0x0050 (3 B): 00 50 03        <- AUTH_STATUS_NOT_CONFIG
BLE notify subscription h=1: disabled
=== BLE CLIENT DISCONNECTED (ESP32) h=1 reason=0x213 ===
```

repeating through epochs `e36`–`e54`. Every gated command was refused in the same window —
`0x0040` READ CONFIG answered `00 40 FE` (`RESP_AUTH_REQUIRED`), `0x000F` REBOOT answered
`00 0F FE`. The device was, from the client's point of view, permanently unusable.

It stopped the instant an **unauthenticated** `0x0041`/`0x0042` WRITE CONFIG landed, and has
worked since, including across a subsequent power-on reset.

### What is actually happening

**The firmware is behaving correctly.** `AUTH_STATUS_NOT_CONFIG` (`0x03`) is returned by
`handleAuthenticate()` (`targets/esp32-idf/src/encryption.cpp:604`) when `isEncryptionEnabled()`
is false, and that predicate (`encryption.cpp:231`) is:

```c
return (securityConfig.encryption_enabled == 1) &&
       (encryption_key is not all-zero);
```

`config_parser.cpp:684` independently forces `encryption_enabled = 0` when the stored key is all
zeros. So the device had **no usable encryption key**, said so, and refused to authenticate. That
is the specified behaviour, not a defect.

**The defect is that it never says why.** Compare the two refusals in the same capture:

| Path | Log output |
|---|---|
| gated command without a session | `ERROR: [BLE] Command requires authentication (encryption enabled)` |
| `0x0050` with no key configured | *(nothing)* |

`handleAuthenticate()` sends the three-byte refusal and returns, with no `od_log_*` call on that
branch. The only clue is a **debug-level** line emitted once at boot
(`Security config: Encryption disabled (key is all zeros)`), which is absent from any capture
that does not include the boot, and absent entirely on a non-debug build. A field engineer sees a
client reconnecting every three seconds against a device that logs a healthy connect, a healthy
subscribe, and nothing else.

### Contributing factors, each separable

1. **Silent refusal** — `encryption.cpp:604`. The one-line fix, and the only part that is
   unambiguously this repo's to make.
2. **The condition is permanent but the client retries forever** — ~20 attempts in 60 s with no
   backoff. `AUTH_STATUS_NOT_CONFIG` cannot become true without a config write, so a client that
   understands the code should stop and surface it. This belongs to the client, not here.
3. **The state is reachable at all.** A device with `encryption_enabled` set and no key is
   inert to every authenticated command. How this unit got there is not established — the
   capture begins mid-session and does not include the boot that parsed that config.
4. **Recovery depends on an unauthenticated write.** `0x0041`/`0x0042` is accepted with no
   session, which is what rescued this device — and is simultaneously the asymmetry already
   noted in `targets/esp32-idf/README.md`: config can be *written* by anyone in radio range but
   not *read*. Whether that is deliberate provisioning policy or an oversight is an open
   question for the wire contract, and it should be answered before either half is changed:
   closing the write without providing another recovery path would make this state
   unrecoverable over BLE.

### Recommendation

Fix (1) here — log the refusal with its reason, at a level that survives a non-debug build.
Raise (2) with the client. Answer (4) in `DIVERGENCE_MATRIX.md` / the protocol before touching
it. (3) needs a reproduction before it is chaseable.

**Not fixed by the commit that found it**, because the useful part is the wire-contract question
in (4), and because the symptom was encountered while chasing an unrelated BLE connect defect.


---

## 5. `opendisplay-protocol` — one CCM nonce is used in BOTH directions under one key

**Status:** open, **needs a protocol revision — no firmware change can fix it.**
**Evidence:** `verified` — read from all four firmware repos and from the promoted
`shared/core/od_session.c`, which reproduces it deliberately. **Severity:** high, and unusually
easy to overlook because every implementation agrees, so nothing looks wrong anywhere.

Filed 2026-08-15 with the `od_session` promotion (plan C7). It is recorded here rather than left
in an API comment because a note beside the code that causes it reads as an explanation; the next
reader has to see it as a defect with an owner.

### The defect

A session has ONE `session_id` and TWO counters — `tx_counter` for device→host and `rx_last` for
host→device — and **both start at 0**. The CCM nonce is `session_id ‖ BE64(counter)`, taken from
the same 16-byte envelope nonce in both directions. So the device's first sealed response and the
host's first sealed command are encrypted under the **same key with the same nonce**.

That is the one thing CCM must never do. Nonce reuse in a counter-mode AEAD leaks the XOR of the
two plaintexts directly, and — worse for an authenticated mode — it exposes the authentication
subkey structure, which can permit forgery rather than merely disclosure. This is not a
theoretical sharp edge; it is the classic catastrophic failure of CTR-based AEAD.

### Why it has not bitten yet

The two directions are decrypted by different code holding different expectations, and
`py-opendisplay` never attempts to decrypt a device→host frame with the host→device counter
space. The exposure is real but currently unexercised: it needs an attacker who captures both
directions of one session, which BLE sniffing makes entirely practical.

### Why `od_session` did not fix it

Fixing it changes the wire. Any of the three fixes below makes new firmware and old hosts
mutually undecipherable, so it belongs to a protocol revision with a version negotiation, not to
a refactor whose whole contract was "byte-identical on the wire". `shared/core/od_session.h`
states the flaw at `od_session_seal()` and is explicit that TX-side non-reuse is all it
guarantees.

### Options, cheapest first

1. **A nonce-domain bit.** Reserve one bit of the counter (or one byte of the 16-byte envelope
   nonce) as a direction flag: 0 for host→device, 1 for device→host. One-line change on both
   sides, costs one bit of counter space, and no extra key material or handshake round.
2. **Directional key separation.** Derive `k_h2d` and `k_d2h` from the session key with two
   distinct CMAC labels. Cleanest cryptographically, and it also stops a captured frame being
   replayed back at the sender. Costs one extra HAL key slot per session — the slot API added in
   C1 already supports this, `OD_HAL_CRYPTO_KEY_SLOTS` just needs to be 2.
3. **Split the counter space** — device seals from `1 << 63`, host from 0. Zero protocol
   ceremony, but it halves the usable counter space and is the easiest of the three to get
   silently wrong in a third implementation.

**Recommendation: (2)**, with (1) as the fallback if a key slot is unaffordable on EFR32BG22.
Whichever is chosen, it must be settled in `opendisplay-protocol` first — four firmware repos and
`py-opendisplay` all encode this nonce, and a unilateral change in any one of them is a silent
interop break rather than a fixable bug.

### Carry-forward for `efr32bg22-slc`

The Silabs target still open-codes the whole session and is unaffected by the `od_session`
promotion, so when it swaps it inherits every row of `DIVERGENCE_MATRIX` § 6.5–6.9 at once. Two
of those are behaviour changes on that target specifically, not merely code motion:

- **§ 6.2, timeout basis.** Silabs expires on *idle*, so a continuously active session there
  never expires at all. Adopting `od_session`'s absolute basis will start expiring sessions that
  currently live forever — visible to any host that holds a long-running connection.
- **§ 6.3, hand-rolled CCM.** It still carries the RFC 3610 implementation over PSA ECB, with a
  `psa_import_key`/`psa_destroy_key` **per 16-byte block**. Its PSA has CCM too, so the same
  `CONFIG_PSA_WANT_ALG_CCM`-equivalent fix applies — but measure the flash delta against a
  32 KB part before assuming it lands.

Also still live on Silabs and closed everywhere else: the constant-time auth-proof compare
downgraded to `memcmp` (`targets/efr32bg22-slc/opendisplay_pipe.c:646`), first recorded in
`AUDIT_NORDIC_ZEPHYR_2026-08-14.md:259` as an NRF54 defect and fixed there, never fixed here.

---

## 6. `py-opendisplay` — `deep_sleep()` sends the POWER_OFF opcode

**Status:** open, **host-side, pre-dates the Firmware_Unified work.** **Evidence:** `verified` —
read from both the canonical header and the host enum. **Severity:** high on latch hardware, where
the observable result is a device that does not come back.

Found 2026-08-15 by an independent review of an unrelated firmware refactor.

### The defect

`py-opendisplay/src/opendisplay/protocol/commands.py:41` declares:

```python
DEEP_SLEEP = 0x0052  # Enter deep sleep now (ESP32 timer-wake / Silabs EM4; nRF unsupported)
```

The canonical header disagrees, and the firmware implements the header:

| opcode | canonical meaning | firmware handler |
|---|---|---|
| `0x0052` | `CMD_POWER_OFF` | `handlePowerOffCommand()` — releases the D-FF latch, cutting the rail |
| `0x0053` | `CMD_DEEP_SLEEP` | `handleDeepSleepCommand()` — timer-wake sleep |

So a host calling `deep_sleep()` sends **POWER_OFF**. `0x0053` appears nowhere in the host, which
means the real deep-sleep command is currently **unreachable from py-opendisplay at all**.

### Consequences, by hardware

- **D-FF latch boards** (`DEVICE_FLAG_PWR_LATCH_DFF`): the rail is cut. A caller that asked to
  sleep for ten minutes and wake gets a device that stays off until someone presses a button. This
  is the bad one — it looks like a crash or a dead battery.
- **Non-latch boards**: the device answers `OD_ERR_POWER_OFF_UNSUPPORTED` and stays awake, so
  `deep_sleep()` silently does nothing — on a device that supports `0x0053` perfectly well.

### Fix

Host-side, and it is two changes rather than one, because the name is also wrong:

1. `DEEP_SLEEP = 0x0053`, matching the header.
2. Add `POWER_OFF = 0x0052` and a corresponding call, since the capability exists and currently
   has no host API.

Both are host-only; no firmware or protocol change is required, and the firmware is already
correct against the canonical header. Worth checking `Home_Assistant_Integration` for a caller of
`deep_sleep()` before releasing, since the failure mode on latch hardware is a device that appears
to have died.

---

## 6. `Firmware_NRF54` — every PIPE-partial START is refused by the device's own flag check

**Status:** open upstream; **fixed in this repo** 2026-08-19. **Evidence:** `verified` by reading
both trees, and by a host test that fails without the fix
(`tests/host/pipe_write_test.c`, "a partial START reaches the partial machine with the transport
selector stripped").

`opendisplay_pipe_write.cpp` passes the PIPE START **flags word** to
`opendisplay_display_pipe_partial_arm()`, which validates it against the **0x76 partial** flag set
— `PARTIAL_ALLOWED_FLAGS`, bit0 (compression) only. A partial START necessarily carries
`PIPE_FLAG_PARTIAL` (bit1), so the check always trips and the device answers
`[FF][80][OD_ERR_PIPE_START_UNKNOWN_FLAG][00]`. PIPE-partial has therefore never worked on either
Nordic tree; it is not a migration regression.

- upstream: `Firmware_NRF54/src/opendisplay_display.cpp:1077` against
  `src/opendisplay_pipe_write.cpp:260`
- here (fixed): `targets/nordic-zephyr/src/opendisplay_pipe_write.cpp` now passes
  `flags & ~PIPE_FLAG_PARTIAL`

**The error code makes the failure worse than a refusal.** `OD_ERR_PIPE_START_UNKNOWN_FLAG` is
`0x02`, which `py-opendisplay` names `PIPE_START_NACK_COMPRESSION` — "compression unsupported,
retry uncompressed" (`protocol/responses.py:366`). So the host answers a partial-flag rejection by
re-sending the same partial transfer **uncompressed**, gets `0x02` again, caches
`_pipe_partial_supported = False` for the connection, and drops to the legacy `0x76` flow. One
wrong mask thus costs both the partial path and, for that retry, compression.

ESP32 validates the same fields inline in `display_service.cpp` and is unaffected; BG22 has no
PIPE.

---

## 7. `Firmware_Unified` / BG22 — uptime wraps in the hardware-tick domain

**Status:** FIXED in code — every listed BG22 call site now reads `od_hal_uptime_ms()`
(`opendisplay_display.cpp`'s `od_xfer_app_now_ms` included), and `tools/check.sh`
`time_hal_structure` refuses the 32-bit form in `targets/efr32bg22-slc`. The dead bb_epaper
adapter that also had it (`panel/od_bbep_efr32_io.inl`) is deleted. Hardware known-interval check open.
**Evidence:** `verified` against all current BG22 call sites and Simplicity SDK 2025.12.2's
sleeptimer implementation. **Severity:** latent correctness failure on long-running devices.

### The defect

Ten shipped BG22 call sites compute uptime as:

```c
sl_sleeptimer_tick_to_ms(sl_sleeptimer_get_tick_count())
```

`sl_sleeptimer_get_tick_count()` is a 32-bit hardware-tick count. Converting that value to
milliseconds makes the public time value wrap when the tick counter wraps, rather than modulo
`2^32` milliseconds. The exact interval depends on the configured timer frequency; at 32.768 kHz
it is about 36 hours. More generally, the defect exists whenever the configured tick rollover does
not map to an integral `2^32`-millisecond wrap; ordinary kHz-range low-frequency clocks above
1 kHz have that property.

Unsigned `now_ms - then_ms` timeout arithmetic is safe only when both values wrap in their declared
`uint32_t` millisecond domain. Across the earlier tick-domain wrap it produces one huge elapsed
interval, which can spuriously expire a session, trip a transfer deadline or age connection/NFC
state.

Affected consumers:

- `targets/efr32bg22-slc/od_session_app.c` — session liveness and activity time;
- `targets/efr32bg22-slc/opendisplay_pipe.c` — the two-second END barrier deadline;
- `targets/efr32bg22-slc/opendisplay_display.cpp` — transfer `started_ms`;
- `targets/efr32bg22-slc/opendisplay_ble.c` — six connection-age, NFC and timeout uses; and
- `targets/efr32bg22-slc/panel/od_bbep_efr32_io.inl` — the `bb_epaper` `millis()` adapter
  (since deleted with the rest of `panel/`).

### Fix

Create one target uptime function that reads `sl_sleeptimer_get_tick_count64()`, converts with
`sl_sleeptimer_tick64_to_ms()`, requires `SL_STATUS_OK`, then narrows the millisecond result to
`uint32_t`. Route all ten call sites through it. The narrowing must occur after conversion so the
observable clock wraps modulo `2^32` milliseconds.

Keep this as an independently reviewable defect fix. The shared logging plan creates the correct
`od_hal_uptime_ms()` implementation but deliberately does not sweep these existing target callers.
Required proof: a fake-sleeptimer adapter test across the underlying 32-bit tick rollover, a known-
interval hardware check on BG22, and the complete BG22 target gate.

## 8. `Firmware_Unified` / nordic-zephyr — board identity is derived from SoC

### The defect

There is no board axis. `zephyr/CMakeLists.txt` derives `OD_BOARD_NRF54L15` from
`CONFIG_SOC_NRF54L15` and `OD_BOARD_NRF54LM20A` from `CONFIG_SOC_NRF54LM20A`, and the platform
sources follow: `src/platform/nrf54/od_board_nrf54l15.c` guards itself with
`BUILD_ASSERT(IS_ENABLED(CONFIG_SOC_NRF54L15))`, returns the literal `"XIAO nRF54L15"` from
`od_board_name()`, and drives `P2.03` / `P2.05` / `P2.10` from `od_board_early_init()` — the XIAO's
antenna-switch power, antenna-switch select and boost-select pins.

Those are board facts wearing a SoC label. A second nRF54L15 board that is not the XIAO inherits
all three GPIO writes and the wrong board name, with nothing in the build to object.

### Why it is latent rather than theoretical

The comment above the CMake block records the same failure already happening once: an nRF52840
build compiled as L15 and drove P2.03/P2.05/P2.10, which do not exist on that part. It was silent
because `od_pin_decode()` rejects a port whose GPIO node is not `okay` and `od_gpio_write()` then
returns without faulting, so every write was a no-op.

On a second real nRF54L15 board those pins **do** exist. The same bug stops being a no-op and
starts driving three arbitrary pads during early init, before anything else is up.

### Fix

Introduce `CONFIG_OD_BOARD_*`, set by the board fragment rather than defaulted from `SOC_*`, and
gate the XIAO-specific `od_board_*.c` on the board rather than the SoC. `od_board_name()` becomes a
board property. The SoC-keyed `OD_PLATFORM_NRF52840` / `OD_PLATFORM_NRF54` split stays as it is —
it genuinely is a SoC contract (pin encoding, bootloader) — so this adds an axis rather than
replacing one.

### Blocks

The Nordic panel SPIM promotion (`plans/PLAN_NORDIC_SPIM_8MHZ_2026-08-19.md`) selects its SPIM
instance at compile time. With no board axis, that selection is keyed on SoC too, and two nRF54L15
boards whose panels sit on different ports cannot both be right. The plan's § 4.6 records the
runtime pin-reachability half; this is the compile-time half, and it is the one that must land
first. `docs/PRESET_PIN_MATRIX.md` § "Adding a Nordic board" has the per-SoC instance rules a second
board would need.

Required proof: two boards on the same SoC building and selecting different panel instances, with
an unstated board failing the build rather than inheriting a default.

## 9. `Firmware_NRF54` — the NFC inline-write length bound wraps in 16 bits

**Sibling repository; read-only from `Firmware_Unified`. Filed, not fixed from here.**

### The defect

`src/opendisplay_pipe.c`'s `handle_nfc_endpoint()` bounds the single-shot write (`0x0083`
sub-command `0x01`) with a 16-bit sum of the declared length and its 4-byte header. Both operands
are 16-bit, so the sum wraps and admits a declared length the body cannot possibly hold. The NDEF
record builder below it then copies the unwrapped value.

The reproducing frame is six bytes:

```
00 83 01 00 FF FD          /* cmd 0x0083, sub 0x01, rec_type 0x00, declared length 0xFFFD */
```

`rec_type` `0x00` is `OD_NFC_REC_TEXT`, a **valid** type, so the record-type gate does not stop it.
`(uint16_t)(4 + 0xFFFD)` is `1`, which passes the bound against a 4-byte body. The TEXT arm's own
guard passes too, because its `payload_len` (`1 + 2 + data_len`) wraps to `0`. The `memcpy` that
follows uses `data_len` unwrapped: a ~65 KB read from a body held in a 256-byte receive slot, into
a 512-byte static staging buffer.

Reachable without authentication whenever security is disabled, since the session gate runs only
when it is enabled.

### Fix

Widen the comparison to 32 bits (`(uint32_t)declared + 4u > (uint32_t)body_len`) and bound
`data_len` against the staging buffer inside the record builder, so it is memory-safe independently
of its callers. `Firmware_Silabs` already carries both, which is why it is unaffected.

`Firmware_Unified` fixed its imported copy in `targets/nordic-zephyr/src/od_cmd_nfc.c` and
`opendisplay_nfc.c`, with the regression pinned in `tests/host/nordic_nfc_test.c` — that suite
drives the production handler over a fake tag sink and asserts a refused frame reaches no sink at
all. It fails against the pre-fix bound.

## 10. `Firmware_Unified` / nRF52840 — there is no GPIO-owning image, and no way to become one at runtime

### The constraint

P0.09/P0.10 are the NFC antenna pair. Which function owns them is the UICR `NFCPINS` latch, read
at reset: `CONFIG_NFCT_PINS_AS_GPIOS` is what reprograms it, and the change takes effect only after
a UICR erase and a reboot. **No runtime state can hand those pads to GPIO**, so a config-driven
rule — "NFC starts if configured, otherwise the pins are free" — is not implementable on this SoC.

A config-gated version was written during Phase 4 and reverted. It was wrong twice: beyond the
latch, LEDs, buttons, the buzzer and sensors claim their configured pins during their own init,
before config load reaches `opendisplay_nfc_apply_config()`, so an NFC-enabled config could hand
those pads to a peripheral and then start NFCT over it.

`od_pin_decode()` therefore reserves the pair statically whenever NFCT is built
(`targets/nordic-zephyr/src/platform/nrf52840/od_pin_codec_nrf52840.c`), covered by
`tests/host/nordic_nfc_pins_test.c`.

### What is missing

Every shipping nRF52840 image enables NFCT unconditionally —
`targets/nordic-zephyr/zephyr/boards/xiao_ble_nrf52840.conf:70` sets `CONFIG_NFC_T2T_NRFXLIB=y` and
`.overlay:235` marks `&nfct` okay. **So the alternative does not exist**: there is no build in which
P0.09/P0.10 are available to a config, and any documentation implying a user can choose is wrong.

### What building one would take

A named board variant that (1) leaves `&nfct` disabled, (2) sets `CONFIG_NFCT_PINS_AS_GPIOS=y`, and
(3) documents the UICR erase plus reboot needed to move a device that has already run an NFC image.
Step (3) is the part that needs care: a device flashed with the GPIO image still has NFC-latched
pads until the UICR write lands and it restarts, so the two pins silently do nothing across that
window — the same no-op failure this reservation exists to prevent.

Unbuilt deliberately. No NFC hardware exists in this fleet to test either image against, and an
untested second board variant carrying UICR semantics is a liability rather than an option.

---

## 11. `../CLAUDE.md` — the zlib window claim names an env that does not exist

**External to this repository.** The workspace root is not a git checkout, so this cannot be
fixed by a commit here; it is recorded so the finding survives.

`../CLAUDE.md` line 101 states: *"Only `esp32-s3-E1004` sets `=15` (32 KB); it is commented out in
every other PlatformIO env."* Measured 2026-08-22:

- `../Firmware/platformio.ini` contains **eight** occurrences of
  `OPENDISPLAY_ZLIB_WINDOW_BITS=15` — at `:80`, `:203`, `:233`, `:284`, `:368`, `:389`, `:410`
  and `:506` — and **every one is commented out**.
- There is no `esp32-s3-E1004` env. `platformio.ini:343` says so directly: *"The Seeed reTerminal
  E1004 has no env of its own: it is the same hardware as …"*.
- No board fragment in `targets/esp32-idf/boards/` sets it either, and
  `shared/core/od_zlib_inflate.h:19-20` defaults to 9.

So the 9-bit window is not "the default with one exception" — it is **absolute across the fleet**,
which is stronger than the doc claims and matters when sizing shared buffers or reasoning about
what a device will accept. `shared/core/od_zlib_header.h` is where the bound is enforced.

The same stale claim had been copied into this repo at `targets/esp32-idf/src/od_inflate_tinfl.cpp`
and was deleted with the D9 fix.

---

## 12. `Firmware_Unified` / nordic-zephyr — a short button press can be missed while idle

`targets/nordic-zephyr/src/opendisplay_button.c` detects presses by comparing the pin level to the
last observed state on each `opendisplay_button_process()` call. A press whose rising and falling
edge both fall between two calls leaves the level where it started and is never reported.

The window is set by the caller, not the button code
(`targets/nordic-zephyr/src/main.c`):

| Link state | `opendisplay_ble_process()` interval |
|---|---|
| Connected | 10 ms |
| Advertising, no `sleep_timeout_ms` | 500 ms |
| Advertising, `sleep_timeout_ms` configured | 1 s (`idle_delay_ms` chunk) |

So the exposure is roughly a second on an idle-advertising device — exactly when a user is most
likely to press a button to wake it.

**A both-edges GPIO interrupt used to be attached, and it did not help.** Its handler set a single
`volatile bool` that nothing ever read; `opendisplay_button_process()` only cleared it. Reading it
would not have closed the window either: one anonymous flag cannot say which pin moved and carries
no count, so the poll still finds an unchanged level. The flag, the handler and the now-unused
`od_gpio_configure_interrupt()` were deleted on 2026-08-22 rather than left looking like a solution
(dedup plan D10, "delete" chosen by project direction).

**Closing it needs the transition recorded in ISR context** — per-button edge state, or a press
counter incremented in the handler — so the information survives until the main loop looks. That is
a wire-visible change to what reaches the MSD dynamic block and needs its own hardware gate on a
board with buttons fitted. `od_gpio_configure_interrupt()` is in git history if it is wanted back
(`git show f4f0aa1:targets/nordic-zephyr/src/od_gpio.c`).

**Planned:** `plans/PLAN_NORDIC_BUTTONS_2026-08-22.md` ports the ESP32 ISR that already does this.


---

## 13. `Firmware_Unified` — the sensor drivers diverged because Arduino left, not because the chips differ

Recorded 2026-08-23 while designing the sensor seam
(`plans/PLAN_SENSOR_SEAM_2026-08-23.md` § 1a). Not a defect; a fact that should not have to be
rediscovered.

`../Firmware` builds **both** ESP32 and nRF52840 from one tree (`-DTARGET_NRF` at
`platformio.ini:77`, `-DTARGET_ESP32` at `:201`). Its sensor drivers contain **no chip
conditionals** — `sensor_sht40.cpp` has zero, `sensor_bq27220.cpp` has two `#ifndef` macro
fallbacks. One measurement function serves both parts, over Arduino `Wire` and `delay()`.

The chip split in that repository is in **bus setup only**: `Wire.begin(sda, scl, hz)` on ESP32
with a note that `pinMode()` must not precede it, versus `pinMode()` for pull-ups then a bare
`Wire.begin()` on nRF52840 (`display_service.cpp:880`, `:968-990`).

So the two SHT40 and two BQ27220 implementations in this repository are **not** evidence that the
drivers need to differ. They diverged because Arduino removal left each port to invent its own
bus, and each did. Anyone arguing that a difference between them is load-bearing should check it
against the sibling first.

Corollary worth keeping: **a shared I2C HAL is proven for these chips, not speculative.** `Wire`
is one. It is not adopted here because reproducing it also requires a portable `delay()`, and
Arduino removal is completed and ratcheted (`docs/ARCHIVE_esp32_arduino_shim.md`) — but if the
driver count grows, that is the convergence target, and the transaction seams become its callers.


---

## 14. `opendisplay-protocol` — `TouchController.bus_id`'s "0xFF means bus 0" contradicts the sentinel

Found 2026-08-23 while designing the sensor/I2C seam. **The canonical header is frozen, so this is
reported, not fixed.**

`opendisplay_structs.h:945` documents `TouchController.bus_id` as *"data_bus instance for I2C;
0xFF means bus 0."* That is the only field in the contract giving `0xFF` a concrete value. Every
neighbour uses it as the absent/not-configured sentinel, which `:295-298` calls "the pervasive
'pin not present' sentinel":

- `TouchController.i2c_addr_7bit` — "0 or 0xFF = auto-detect"
- `TouchController.int_pin` — "0xFF = poll only"
- `TouchController.rst_pin` — "0xFF = skip hardware reset"
- `SensorData.msd_data_start_byte` — "0xFF = do not publish"
- `SensorData.bus_id` — **no 0xFF note at all**

**Project ruling, 2026-08-23, reaffirmed: `0xFF` means unconfigured.** The header line is
therefore out of step with the contract as the project now defines it. It is a deliberate *change*
rather than a documentation fix, and **2026-08-24 the project ruled that firmware does not wait
for the host to catch up**: a `bus_id` of `0xFF` makes the config invalid, so § 15 is a host defect
to fix on its own schedule, not a precondition for the firmware refusal.

**Four firmware sites substitute bus 0 for it**, and should be corrected to refuse:

| Site | |
|---|---|
| `targets/esp32-idf/src/display_service.cpp:726` | `initOrRestoreWireForBus()` |
| `targets/esp32-idf/src/sensor_sht40.cpp:52` | `sht40_bus_id()` |
| `targets/esp32-idf/src/sensor_bq27220.cpp:43` | `bq27220_bus_id()` |
| `targets/nordic-zephyr/src/opendisplay_sensor_common.h:22` | `od_sensor_bus_for()` |

`targets/nordic-zephyr/src/opendisplay_touch.c:299` refuses it and is the one correct site.

**Severity is lower than the pattern suggests**, and the reason matters: all four validate the
substituted bus afterwards, so the misbehaviour needs a valid `data_buses[0]` *and* a device with
no bus assigned. That device is then probed on an unrelated bus, where an address collision
produces plausible-but-wrong readings instead of a clean failure.

This is the same defect class as dedup D8 — `pwr_pin == 0xFF` driving pad `0x00` on BG22 — which
was fixed on 2026-08-22 by refusing rather than substituting. See
`docs/DIVERGENCE_MATRIX.md` § 11.2 for that precedent.

**Canonical fix when the freeze lifts:** change `:945` to match every other field — "0xFF = not
configured". No wire bytes change; only the documented meaning of a value firmware should already
be refusing.

**A second, unrelated gap in the same area, for the same visit:** `SensorData.bus_id` and
`TouchController.bus_id` are documented as naming a `DataBus` *instance*, and `:802` confirms the
key is `instance_number` — but neither field says what happens when no record carries that
instance. BG22's NFC scan simply fails (`opendisplay_ble.c:1101-1108`); the indexing consumers
cannot express the question. Worth one clause each. See `DIVERGENCE_MATRIX` § 14.


---

## 15. `py-opendisplay` — the touch `bus_id` default must change to 0

**Required by the 2026-08-23 project ruling that `0xFF` means unconfigured** (see § 14 and
`DIVERGENCE_MATRIX` § 13). Sibling repository, so it is filed here rather than fixed.

**This does NOT gate the firmware change (project ruling, 2026-08-24).** A `bus_id` of `0xFF`
makes the config invalid, and a substituted bus 0 is invalid regardless of what the host emits, so
firmware refuses it whenever the correction lands. What follows is a host bug worth fixing on its
own merits — it makes `py-opendisplay` emit configs the device will reject.

`py-opendisplay/src/opendisplay/models/config_json.py:643` supplies the default for a touch block
that omits the field:

```python
bus_id=_parse_int(fields.get("bus_id", "0xff")),
```

and `models/config.py:886` documents the field as `# uint8 (0xFF = default bus 0)`.

Under the ruling, firmware refuses `0xFF` and does not probe the controller. **So any touch
configuration that omits `bus_id` stops working the moment firmware adopts the ruling** — the host
emits the sentinel, the device declines it, and touch is silently absent.

Two changes, both host-side:

1. `config_json.py:643` — default to `"0"`, matching what the sensor block already does at `:569`.
2. `config.py:886` — drop the "0xFF = default bus 0" comment; `0xFF` means unconfigured.

**Ordering no longer gates firmware** (2026-08-24). Until this lands, a `py-opendisplay` config
that omits touch `bus_id` produces a device with touch unconfigured — a rejected invalid config,
which is the intended behaviour rather than a regression. Configurations that name `bus_id`
explicitly are unaffected either way.

Still worth checking at the same time whether any stored or deployed configuration blob carries
`0xFF` in that field; those need rewriting, and only the host can tell.



---

## 16. `Firmware_Unified` / nordic-zephyr — the idle loop cannot be woken, so timed work slips up to a second

Found 2026-08-23 during review of the LED runner promotion. **Predates that change and is
unchanged by it.**

`targets/nordic-zephyr/src/main.c:16-32`:

```c
od_watchdog_app_service();
opendisplay_ble_process();
k_msleep(step);            /* step is up to 1000 ms */
```

A `k_timer` expiry does not interrupt a thread sitting in `k_msleep()`. Every timed subsystem on
this target signals by setting a flag that the *next* pass reads, so nothing can shorten the
current sleep. While disconnected the loop sleeps 500 ms, or `sleep_timeout_ms` in 1 s chunks.

Observed consequence: an LED pattern asking for a 1 ms step gets serviced up to a second later, so
a fast pattern runs roughly at one step per second. This is the "Nordic 1-step/second stall" the
2026-08-17 dedup survey reported. Connected operation is fine — that path polls at 10 ms.

**The fix is one mechanism serving several consumers**, which is why it should not be bolted onto
whichever promotion notices it:

```c
/* wake on either the deadline or an event */
(void)k_sem_take(&s_wake, K_MSEC(step));
elapsed = k_uptime_get_32() - start;    /* accounting must use real elapsed time, not `step` */
```

Consumers waiting on it: the LED runner (`plans/PLAN_LED_RUNNER_2026-08-23.md` § 4), the button
port (`plans/PLAN_NORDIC_BUTTONS_2026-08-22.md` B4), **touch** (added 2026-08-27), and any future
timed work.

Touch is the one with the sharpest deadline, and the one whose own design the loop defeats.
`od_touch_gt911_service()` returns the delay it wants and `opendisplay_touch_process()` reads the
IRQ mask before the deadline precisely so an edge can pull service forward — but the ISR only sets
a bit (`targets/nordic-zephyr/src/od_touch_app.c:24-27`) and cannot shorten the sleep the loop is
already in. So the returned delay is a floor, not a ceiling: connected, the ~10 ms poll bounds it;
disconnected, an edge waits up to the 500 ms idle step, or up to 1 s while a `sleep_timeout_ms` is
being consumed in one-second chunks. No board in this fleet has a touch controller, so this is
latent — but it is the reason a shared driver's cadence contract cannot be evaluated on this
target until the wake mechanism exists.

**Why it is not fixed in passing:** this loop governs advertising restarts, MSD refresh cadence and
the watchdog feed site. Waking early changes how often all three run, and the naive version --
subtracting `step` after a short sleep -- silently shortens the total idle period and with it the
MSD refresh interval. It needs its own change and its own hardware gate.

---

## 17. `Firmware` / `Firmware_Unified` ESP32 — an over-count GT911 status wedges touch until a lifecycle event

Found 2026-08-24 while settling the sensor-seam plan's Q7. **Sibling repository, so the `Firmware`
half is reported, not fixed.**

GT911's status register `0x814E` holds bit 7 (buffer ready) and a contact count in the low nibble.
The controller keeps that byte until the host writes 0 to acknowledge it. The poll loop reads it,
and when the count exceeds `GT911_MAX_CONTACTS` (5) it treats the sample as nonsense and skips:

```c
uint8_t n = st & 0x0Fu;
if (n > GT911_MAX_CONTACTS) {
    if (!from_irq && !line_low) { rt->last_poll_ms = now; }
    continue;                      /* <-- status NOT cleared */
}
```
— `Firmware/src/touch_input.cpp:671`, and identically in
`Firmware_Unified/targets/esp32-idf/src/touch_input.cpp`.

**Nothing clears it on that path, so the next poll reads the same byte and takes the same branch.**
Buffer-ready stays set and the count stays out of range, so touch reports nothing further. The
branch has no self-recovery: it does not increment the I2C failure streak and does not trigger
reinitialisation, and an IRQ only sets a pending mask that leads back to the same reread.

**It is not literally permanent, and the exact scope matters.** Three lifecycle paths clear the
status and recover it — light resume (`touch_input.cpp:407`), full reinit (`:383`), and the
post-EPD retained-runtime path (`:540`), which a later display refresh reaches through
`touchResumeAfterEpdRefresh()`. So the accurate statement is **persistent until an init, a resume,
or the next EPD refresh**, not "for ever". On a device that refreshes rarely that is still a long
dead window, and a single glitched read — the low nibble can be 6..15 — is enough to enter it.

`nordic-zephyr/src/opendisplay_touch.c:533` clears the status in that branch and does not wedge.
That is the behaviour the shared driver takes.

This is one of the rare cases where the Nordic port is right and the authority is not, so it is
recorded rather than resolved by the usual "`Firmware` wins" default (CLAUDE.md § Migration
constraints).

**The vendor documentation makes the consequence worse than a dead window.** GOODIX's *GT911
Programming Guide* Rev.10 § 5 p.28 states that if the host does not clear `0x814E` within one
refresh period the part "will output an INT pulse again **instead of update coordinates** even if
it detects new coordinate", and that if the host still does not read, it "will keep outputting INT
pulse". So the wedged state is not quiet: the controller holds a stale sample *and* asserts its
interrupt line every 5..20 ms indefinitely, waking the host each time to re-read the same
unusable byte. On an interrupt-driven board that is a power cost on top of the lost input.

Two related facts from the same document, for whoever picks this up: the 1..5 contact bound is the
*configuration* register `0x804C`, not a property of `0x814E` — Rev.10's own map enumerates six
point blocks through `0x817F`, and HotKnot proximity detection adds a phantom contact with track id
32 aliased onto point 1's address. So `n > 5` is a sound defensive rule for this fleet but is not
the specification saying the sample is invalid, which is a further reason to clear and continue
rather than to skip.

---

## 18. `Firmware_Unified` / both targets — a dead BQ27220 keeps advertising its last state of charge

Found 2026-08-24 while promoting the driver (sensor-seam step 7).
**PROJECT RULING 2026-08-24: leave it.** Recorded so the behaviour reads as a decision rather than
an oversight, and so nobody "fixes" it later on the grounds that SHT40 does the opposite.

On a failed voltage read the BQ27220 poll invalidates its cached voltage and returns — **before the
MSD write**:

```c
if (!bq27220_read_block(s, BQ27220_CMD_VOLTAGE, raw, 2)) {
    s_gauge_ok = false; s_batt_v = -1.0f; s_soc = 0xFF;
    return;                       /* <-- the MSD byte is never touched */
}
```

So a gauge that stops answering — disconnected, failed, or on a bus that has gone quiet — leaves
its last good SOC byte in the advertisement indefinitely. A host sees a battery frozen at whatever
it last read, not an absent one. `od_sensor_bq27220_voltage_volts()` correctly returns -1, so the
inconsistency is only in the advertised byte.

**The two DEVICE DRIVERS disagree, not the two targets.** SHT40's poll writes an explicit invalid
marker (`FF FF FF`) when it cannot read and BQ27220's does not — consistently, in `../Firmware` and
in both ports. There is no evident reason for the difference beyond the drivers having been written
separately.

The fix would be one line — write `0xFF` to `msd_data_start_byte` on the failure path, matching
SHT40 — and it is **not being made**. It changes what a deployed host sees for a failing gauge, and
the ruling is that the existing behaviour stands.

`tests/host/sensor_bq27220_test.c` pins it: a failed read leaves the previous byte and a
subsequent poll does not overwrite it. Anyone changing this has to change that assertion, which is
the point — it cannot drift silently in either direction.

---

## 19. `Firmware` / `Firmware_Unified` — the charge-state polarity is inverted against the contract

Found 2026-08-24 during sensor-seam step 7's review.

**FIXED IN THIS REPO 2026-08-24 by project ruling** (`DIVERGENCE_MATRIX` § 21). This section stays
open because `../Firmware` is a sibling and keeps the defect — that half is reported, not fixed —
and because the config audit below is outstanding release work that the code change does not
discharge.

The canonical header is explicit (`opendisplay_structs.h:482`):

> `OD_CHARGER_FLAG_STATE_ACTIVE_LOW` — *"charge-state (BQ25616 STAT) is active-low: **charging when
> LOW**"*

Every implementation reads it the other way round:

```c
return activeLow ? (level == HIGH) : (level == LOW);
```
— `Firmware/src/sensor_bq27220.cpp:120`, and identically in both `Firmware_Unified` ports before
this promotion. **Removed from both ports on 2026-08-24** — see § 19.1; `../Firmware` keeps it.

**Both branches are backwards.** With the flag set, the contract says charging is LOW and the code
reports charging on HIGH. With the flag clear — active-high, so charging is HIGH — the code reports
charging on LOW. There is no reading of the header under which this is right.

**What it costs:** bit 7 of the BQ27220 MSD byte is the charging indicator, so a host sees
"charging" exactly when the battery is not, and vice versa, on any board that wires STAT. Boards
with no state pin are unaffected — the seam returns "unknown" and the driver packs not-charging.

**Why it has survived:** a board whose flag is *also* set backwards in its config reads correctly,
because two inversions cancel. Any deployed config that was tuned by observation rather than from
the datasheet is therefore compensating for this, and **fixing the code alone would break those
boards**. That is the real reason this is a decision rather than a patch: it needs an audit of
which deployed configs set `OD_CHARGER_FLAG_STATE_ACTIVE_LOW`, and probably a coordinated change
with the host.

Correcting it is one operator per target seam. Doing so without the config audit is not advised.

### 19.1 What the fix did, and what it did not

The polarity moved into the shared driver rather than being flipped in place. `od_sensor_app`'s
charger seam now carries **levels**, not meanings — `od_sensor_app_bq_enable_drive(bool
level_high)` and `od_sensor_app_bq_state_level(bool *level_high)` — and
`shared/core/od_sensor_bq27220.c` is the only code that reads `OD_CHARGER_FLAG_*`. A duplicated
decision is how one copy drifted from its neighbour in the first place, and while it stayed in the
adapters no host test could reach it: `sensor_bq27220_test.c` faked the whole question.

All four flag × level combinations are now pinned there against the header's own words. Four rows,
not one, because a plain inversion passes any test that checks a single flag value — which is why
this survived a suite of 56 checks. Re-introducing the original operator fails 4 assertions;
ignoring the flag fails 4; inverting the *enable* polarity fails 3.

**An unreadable state pin reports UNKNOWN, and getting there needed more than testing the read.**
The first cut of this change tested the returned level for a negative error code, which **cannot
fire on either target**: Nordic's `od_gpio_read()` deliberately converts every failure to `0`
(callers test it as a boolean, so an errno would read as HIGH), and ESP32's returns `0` for a pin
it rejects. So a failed read is indistinguishable from LOW at this seam — and once the polarity is
correct, **LOW is charging on an active-low board**. The dead check would have left an unusable
charge-state pin advertising the charger as connected, which is worse than the bug being fixed.

Both adapters now ASK before reading — `od_pin_decode()` on Nordic, and a newly exported
`od_hal_gpio_pin_valid()` on ESP32 — and return UNKNOWN when the pin cannot produce a level. A
runtime `gpio_pin_get()` failure on a *decodable* pin remains undetectable at this seam and still
presents as LOW; closing that needs a HAL read that can report failure, which is a contract change
for every caller of those readers and is not made here.

**STILL OUTSTANDING, and the code change does not close it:** the config audit. A board whose
`charger_flags` was set by observation rather than from the BQ25616 datasheet was compensating for
the inverted code, and **that board now reads backwards**. Enumerate provisioned configs, and flip
bit 1 on any that were tuned against the old firmware. `py-opendisplay` needs no change — it
carries `charger_flags` through its parser, serializer and model but never interprets bit 1, so the
host reports whatever the MSD says.

---

## 20. `Firmware_Unified` / nordic-zephyr — the advertising-boost request is published as a data race

Found 2026-08-24 in review of the `od_adv_app_boost()` seam. **Pre-existing: the seam renamed the
function, it did not change the body or add a caller context.** Recorded because the new shared
header states an ISR-safety contract, and this implementation does not meet the strict form of it.

`od_adv_app_boost()` writes two ordinary objects from ISR and callback context
(`opendisplay_ble.c:962`):

```c
s_adv_boost_start_ms = k_uptime_get_32();
s_adv_boost_on = true;
```

The loop thread reads both in `adv_boost_active()` and **also writes** `s_adv_boost_on = false`
when it applies a non-boost interval (`:752`). Neither side is atomic and neither carries an
ordering constraint, so this is a C data race and formally undefined behaviour.

**The practical failure is a lost renewal, not a torn word.** An aligned 32-bit load will not tear
on these cores, but the two fields are not published together: the loop can observe `on == true`
alongside a stale timestamp, decide the window has expired, and clear the flag over a request that
arrived microseconds earlier. The symptom is one missed boost — a button or touch event that does
not get its fast-advertising window — which is exactly the failure the boost exists to prevent, and
is indistinguishable from the event simply not having been noticed.

**`volatile` does not fix it.** It removes the compiler's licence to cache but supplies no
atomicity across the pair and no ordering. What is needed is a single coherent publication — a
generation counter or a deadline written as one atomic word — with the loop clearing only a value
it has proven no newer request replaced.

Low severity: one dropped boost degrades latency, not correctness of any wire content, and the
window is three seconds wide so a repeat event recovers it. Fix when the boost gains a second
implementation, since a correct pattern should be established before it is copied.

---

## 21. `Firmware` / `Firmware_Unified` — a GT911 whose point block never answers retries for ever

Found 2026-08-25 in review of the shared touch promotion. **Sibling defect, inherited deliberately
rather than fixed**, so the promotion is behaviour-preserving; recorded so it reads as a decision.

The poll reads the status register, then reads the 8-byte point block only when the status says a
contact is present. A successful status read resets the failure streak:

```c
rt->fail_streak = 0u;                       /* status read succeeded */
...
if (!gt911_read(..., GT911_REG_POINT1, p, sizeof p, high_first)) {
    rt->fail_streak++;                      /* point read failed: streak is now 1 */
```

So a part whose status register answers and whose point block does not increments the streak to
one, and has it reset to zero by the next pass's successful status read. **The five-failure
disable threshold is unreachable on that path**, and the controller retries indefinitely at the
100 ms backoff. Only a failing *status* read can ever disable a controller.

A second, narrower case: `gt911_clear_status()` discards its write result, so a part that reads
but cannot be written keeps its buffer-ready bit set and — per the GT911 Programming Guide Rev.10
§ 5 p.28 — keeps pulsing INT, again without contributing to the disable state.

**Why it is not fixed here.** Both are the authority's behaviour (`Firmware/src/touch_input.cpp`),
and the promotion's contract is to preserve it. Making the point-read path count toward the
threshold would disable controllers that the field currently tolerates — a partial read failure is
recoverable and common on a marginal bus, where a status failure is not. Changing it is a product
decision about whether a half-working touch panel should go quiet, and it needs a board to
evaluate, which this fleet does not have.

Neither case is reachable in the host suite: the fault injection fails the status read first, so it
exercises the path that *does* disable. A test for this would have to fail one register and not the
other, which is worth adding whenever the behaviour is revisited.

---

## 22. `Firmware_Unified` / nordic-zephyr — interrupt-driven touch allocates a GPIOTE channel, and nobody has measured what it costs

Raised 2026-08-25 in review of the touch promotion. **Not a defect — an unpriced capability.**

`Firmware_NRF54` and the port it fed used **polling only**: "INT-driven wakeups are not used here:
like the button/led modules this is a cooperatively polled module driven from the main loop"
(`Firmware_NRF54/src/opendisplay_touch.c:21`). The INT pin was driven during reset, because that
selects the I2C address, and never carried a handler.

The shared driver attaches one. `od_touch_app_gpio_attach_int()` requests `OD_GPIO_EDGE_FALLING`,
Zephyr maps that to `GPIO_INT_EDGE_FALLING`, and `gpio_nrfx_pin_interrupt_configure()` allocates a
dedicated **GPIOTE IN channel** for any edge trigger on a pin not covered by `sense-edge-mask`.
There is no `sense-edge-mask` on any board in this repo.

**Why that matters on this product.** A GPIOTE channel in event mode holds its power domain up.
Nordic's own figures put System ON IDLE at roughly 20 µA with one allocated against ~3 µA without,
on nRF54L — and nRF52840 errata 89 describes 400-450 µA static current when GPIOTE event mode is
combined with EasyDMA TWIM/SPIM, which is exactly this firmware's configuration: SPIM to the panel
and TWIM to the GT911. On a battery e-paper tag that is not a rounding error.

**Mitigating, and the reason this is a follow-up rather than a blocker:** it is config-gated. Only
a board that declares a touch controller attaches anything, and no board in this fleet has one, so
nothing ships paying for it today.

**What to do when a touch board exists.** Measure first — the checklist carries the row. If the
cost is real, the standard remedy is `sense-edge-mask` in the board devicetree plus a level
trigger, which uses the shared SENSE mechanism instead of a dedicated channel. That is a per-board
change, not a driver change, which is why the driver is not the place to fix it.

**Channel budget, separately.** `OD_GPIO_IRQ_SLOTS` is 8 and the seam's stated consumers are four
buttons and up to four touch controllers — exactly 8, no headroom. On nRF54L15 the P0 GPIOTE
instance has only **4** channels, so four touch controllers on P0 exhaust the hardware before the
slot table does. Attach failure degrades to polling with a warning rather than failing, so this is
a capacity note rather than a fault, but a board wanting more than a couple of interrupt sources
per port should check it.

---

## 23. `Firmware_Unified` / both targets — a config reload never reconciles the touch runtime

Found 2026-08-27, in independent review of the GT911 promotion. **Predates it**: both donors have
the same shape, and the shared driver inherited it rather than introducing it.

`od_touch_gt911_init()` is the only entry point that reconciles `s_rt` against a config, and both
targets call it exactly once, from boot (`targets/esp32-idf/src/main.cpp:225`,
`targets/nordic-zephyr/src/opendisplay_ble.c:1028`). A config write that reloads
`struct od_config` in place (`targets/esp32-idf/src/communication.cpp:178`,
`targets/nordic-zephyr/src/opendisplay_ble.c:940`) therefore changes what the driver READS on its
next pass without changing anything it has already BOUND. Four consequences, in severity order:

1. **A controller moved to another `bus_id` keeps transacting on the old bus.** `touch_service_one()`
   uses `rt->bus_id`, fixed at bring-up; nothing re-runs `touch_bus_ok()`. If something answers the
   same address on the old bus, the device reports plausible-but-wrong contacts — the same failure
   `DIVERGENCE_MATRIX` § 13 exists to prevent, reached by reload instead of by a `0xFF` sentinel.
   Init's retained branch already takes the NEW config's bus for exactly this reason; the reload
   path never reaches it.
2. **A controller ADDED by the reload is never brought up.** Its runtime is `!ok`, and `service()`
   skips `!ok`. `od_touch_gt911_reestablish()` does bring up an `!ok`-but-not-disabled runtime, so
   a refresh that reaches it heals this — but which refreshes those are differs by target, and
   **an ESP32 partial refresh is not one of them**. `od_xfer_app_begin_partial()` never calls
   `touchSuspendForEpdRefresh()` (`targets/esp32-idf/src/display_service.cpp:1901`) and the PARTIAL
   arm of `od_xfer_app_refresh()` clears `xferApp` directly instead of going through
   `xferAppClear()` (`:1963`), so neither half of the bracket runs: a device fed only partial
   writes stays dead until a full or boot refresh, or a reboot. Nordic's post-refresh call sits
   after both arms (`targets/nordic-zephyr/src/opendisplay_display.cpp:819`) and heals either way.
3. **A controller REMOVED by the reload keeps its ISR.** `touch_cfg()` returns NULL, `service()`
   consumes the bit and moves on; nothing detaches, because detach-by-record lives in `init()`.
4. **A changed `int_pin` is honoured by neither the trigger nor the held-low read.** Both follow
   `int_pin_attached` until a lifecycle event reconciles them. That half is deliberate and is what
   the held-low check was fixed to do — polling the pin the config now names would service the
   controller on every pass if a stranger holds it low — but it does mean the runtime and the
   loaded config disagree about the pin for as long as the reload goes unreconciled.

**Not fixed in passing.** The fix is to call `od_touch_gt911_init()` from each target's reload
path, and init is not free: it can run the ~500 ms reset dance per controller, and on ESP32 it
would run inside whatever context handles a config write. The retained-runtime branch exists to
make that cheap for the common case, and is already exercised at boot on the ordinary path: when
a boot screen is rendered, the FIRST GT911 bring-up happens inside `initDisplay()`'s boot-refresh
resume (`targets/esp32-idf/src/display_service.cpp:1493` → `od_touch_gt911_reestablish()`) before
`initTouchInput()` runs, so the init that follows takes the retained branch. Deep-sleep wake,
`CLEAR_ON_BOOT`, an absent display and any early return reach `initTouchInput()` first and take the
full bring-up instead. Wiring reload to init needs its own change and its own hardware gate, on the
one target where any of it can be observed.

## 24. `Firmware` — the boot screen calls a disabled key "hidden"

Found 2026-08-28, on a flashed ESP32 running this repo's port; the defect is the donor's and was
inherited rather than introduced. Fixed here (`DIVERGENCE_MATRIX` § 26), reported there.

`../Firmware/src/boot_screen.cpp:152-173`. `bootFormatKeyLine()` and `formatBootKeyDisplay()`
branch on `bootKeyIsAllZero()` and `OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN`, and never read
`securityConfig.encryption_enabled`. A device with a stored key and encryption switched off
therefore prints `KEY1: hidden` / `KEY2: hidden`, which an owner reads as "this device is
protected and I need to find the key" — for a device that will accept every command
unauthenticated.

That state is legal and reachable: the 0x27 arm normalises only the other direction (a zero key
clears the enable flag), and disabling encryption is not supposed to destroy the key.

The same call site feeds the QR, so it is not only cosmetic: `bootBuildUrl()` embeds the key in
the `opendisplay.org/l/` payload when the show flag is set, whether or not the device will ever
ask for it.

Fix shape, if upstream wants the one taken here: derive the key-in-force condition once
(`encryption_enabled != 0 && !bootKeyIsAllZero()`) and treat the key as absent everywhere in the
boot screen when it is false, leaving both formatters' strings and their inputs alone.

**Second, smaller item in the same area: the flag's documentation is stale.**
`OD_SECURITY_FLAG_SHOW_KEY_ON_SCREEN` is described as "(future feature)" in
`../opendisplay-protocol/src/opendisplay_structs.h:903` and in all four generated bindings
(`.py:479`, `.js:692`, `.d.ts:318`, `.swift:742`), and the same words reach an owner through
`../opendisplay.org/httpdocs/firmware/toolbox/config.yaml:1418`. It is not a future feature: it is
implemented and shipping on every target this repo builds — ESP32 and Nordic through
`od_boot_screen_render()`, BG22 through its own renderer. Someone reading the toolbox has been
told the switch does nothing.

Canonical-first, so the header changes in `opendisplay-protocol`, then the bindings regenerate and
`tools/sync_protocol_header.py` brings it down here; the `config.yaml` wording is the website's own.

Not fixable from this repo — sibling repositories are read-only references.

## 25. `opendisplay.org` — `getPrimaryService()` has no timeout, so a stale Chrome GATT link hangs connect for ever

Found 2026-08-28, on hardware, after a long misdirected hunt through the firmware. **Confirmed
browser-side**: fully quitting Chrome fixes it; clearing the macOS Bluetooth cache does not, and
neither does rebooting the device.

`httpdocs/js/ble-common.js:807`, in `_doConnectToGATT()`:

```js
this.log(`GATT Server state: connected=${this.gattServer.connected}`, 'info');
this.service = await this.gattServer.getPrimaryService(this.serviceUUID);   // no timeout
this.characteristic = await this.waitForEncryptionAndGetCharacteristic(5, 400);  // guarded
await this.enableNotificationsWithRetry(5, 400);                                 // guarded
```

The two steps AFTER it retry with attempt counts (`:686`, `:724`). The one that actually hangs does
not. Chrome keeps one OS-level GATT link per device per profile, shared across tabs; when a stale
page still holds it, service discovery never completes and that await never settles. The user sees
the log stop dead after `GATT Server state: connected=true` with no error, because nothing rejected
— `handleError()` was never reached.

The file already knows this state exists. `:794-796` reads "Browser may still hold an open GATT link
while our app state was reset (failed service discovery, mid-reconnect race, etc.)" — it handles
finding the link already open, but not the link being open and unusable.

**Fix shape:** race `getPrimaryService()` against a timeout (the 5 x 400 ms budget its neighbours
use is the house style). On expiry, log that discovery stalled, call `device.gatt.disconnect()` to
drop the stale link, and retry — which is what quitting Chrome achieves by force. Anything is better
than a silent unsettled promise, because the symptom as it stands points the user at the device.

**Firmware is exonerated, and the evidence should not be re-litigated.** From two device captures:
one boot session (uptime 131 s and 3817 s, monotonic, no reset between) served a frozen connection
and a fully working config read; frozen and working connections are byte-identical device-side
through `GAP CONNECT`, the 2M-PHY refusal, and the ATT MTU exchange, which proves ATT itself was
working; and none of `repeat pairing`, `encryption change` or `passkey action`
(`targets/esp32-idf/ble/od_ble_nimble.cpp:538-566`, all `ESP_LOGW`) ever fired, which rules out the
stale-bond class that `:750-772` exists to fix.

Not fixable from this repo — sibling repositories are read-only references.

---

## 26. `opendisplay.org` — no LM20A preset for the ePaper Driver Board V2, whose only difference is BUSY

**Status: verified 2026-09-01, on hardware.** Found while debugging a XIAO nRF54LM20A that
refreshed its panel correctly but timed out every refresh wait.

The toolbox ships exactly one LM20A preset,
`nrf54lm20-xiao` / "Seeed XIAO ePaper Breakout nRF54LM20A"
(`opendisplay.org/httpdocs/firmware/toolbox/simple-config-presets.json`), with
`displayPins.busy = 0x17`. There is no preset for the **ePaper Driver Board V2**
(Seeed p-6374), which is a different carrier from the ePaper Breakout Board (p-5804).

The two boards differ in **exactly one pin**:

| Signal | Breakout (p-5804) | Driver Board V2 (p-6374) |
|---|---|---|
| RST / CS / DC / SCK / MOSI | D0 / D1 / D3 / D8 / D10 | identical |
| **BUSY** | **D5** → P1.7 → `0x17` | **D2** → P1.30 → `0xBE` |

That single difference is what makes this expensive to diagnose. Every line that carries data
is correct on both boards, so a V2 board running the breakout preset **renders perfectly** —
SPI, reset and DC all work — while `wait_for_refresh()`
(`targets/nordic-zephyr/src/opendisplay_display.cpp:226`) never sees BUSY assert and burns its
full timeout on every refresh. The device reports
`refresh: BUSY NEVER ASSERTED in <n> ms` and, at boot,
`boot display: still running after 30000 ms - advertising anyway`. Nothing in the symptom
points at the pin map; the display looks healthy.

Two nearby facts that are *not* the cause, both checked so they are not re-litigated:

- **The `i2c22` collision is already fixed.** `i2c22` is `xiao_i2c` on this board and its
  `TWIM_SCL` psel is P1.07 — the D5 BUSY line — but
  `targets/nordic-zephyr/zephyr/boards/xiao_nrf54lm20a_nrf54lm20a_cpuapp.overlay:45-53`
  disables the node, and the generated `zephyr.dts` of the flashed build carries
  `status = "disabled"` attributed to that line. `i2c22` is also the only node in the board
  pinctrl with a psel on P1.07.
- **Polarity is correct.** `ic=0x0027` is 800x480, and both 800x480 entries in
  `third_party/bb_epaper/src/bb_ep.inl:4118-4147` are `BBEP_CHIP_SSD16xx`, so
  `bbepIsBusy()` (`:4339-4347`) uses `busy_idle = LOW` — busy is active-HIGH, which is right
  for SSD16xx.

**Fix shape (sibling repo, not this one):** add a second LM20A preset for the Driver Board V2
that is `nrf54lm20-xiao` with `displayPins.busy = 0xBE`, named so the carrier is
unambiguous, and rename the existing one so "Breakout" versus "Driver Board" is a choice the
user makes deliberately rather than a default they inherit. P1.30 is free: no board pinctrl
node claims it, and it is outside the reserved `port 1, pins 10-14` mic/UART range that
`od_board_epd_pin_reserved()` enforces
(`targets/nordic-zephyr/src/platform/nrf54/od_board_nrf54lm20a.c:42`).

Because the pins are runtime config, a V2 board needs no firmware change — only a config
write with `busy = 0xBE`. This is a toolbox data gap, not a firmware defect.

Not fixable from this repo — sibling repositories are read-only references.

## 27. `Firmware_Unified` / nordic-zephyr — deep sleep is silent, and the host reads silence as success

Recorded by `plans/PLAN_NORDIC_DEAD_CODE_2026-09-03.md` step 0. Not a defect introduced here;
three separable questions the dead-code sweep surfaced, with the decisions taken.

**What the target does.** `od_cmd_app_deep_sleep()` (`targets/nordic-zephyr/src/od_cmd_device.c:140`)
is recognised and silent: it calls `opendisplay_ble_schedule_deep_sleep()`
(`opendisplay_ble.c:1109`), whose entire body is `opendisplay_sensor_npm1300_enter_hibernate()`,
and returns `OD_CMD_OK` without a reply. On a board with no nPM1300 the command does nothing at
all.

**Q1 — follow `Firmware`'s silent arm, or restore `Firmware_NRF`'s System OFF? DECIDED: stay
silent.** The two upstream references disagree:

- `../Firmware/src/device_control.cpp:931-933` is deliberately silent and says so — *"The
  protocol permits a NACK here … but we intentionally stay silent to preserve existing behavior
  — leave as-is unless a caller needs the NACK."*
- `../Firmware_NRF/EPD/EPD_service.c:607` ACKs with `{0x00, RESP_DEEP_SLEEP}`, waits 100 ms, and
  calls `enter_deep_sleep()` (`main.c:309`) → `sd_power_system_off()` (`:359`, `:365`) →
  `nrf_power_system_off()` (`:373`).

CLAUDE.md does **not** arbitrate this pair: its authority rule names `Firmware` over
`Firmware_NRF54` (line 248), and decision 8 calls `Firmware_NRF` a compat floor only in terms of
features it lacks. So this is decided on the merits, not inherited: implementing System OFF is a
feature addition with no hardware verification behind it on any board in this fleet, and it is
not the business of a dead-code cleanup. The silent arm stands, matching the field-proven
`Firmware` behaviour.

**Consequence:** `opendisplay_display_power_off()` and `opendisplay_buzzer_stop()` have no future
caller and are deleted as dead code. Reopen this item before adding either back.

**Q2 — how should nPM1300 hibernate be represented on the wire? OPEN.** It is a real partial
sleep on nRF54 boards that have the PMIC, reached through an opcode the target answers with
silence. Needs a protocol decision, not a firmware change.

**Q3 — the host reads silence as success. OPEN, and the one with a sharp edge.**
`../py-opendisplay/src/opendisplay/device.py:1301-1310` catches the read-side disconnect/timeout
and logs *"device is sleeping"*; `:1286-1296` already treats a write-time `BLEConnectionError`
the same way. The wire contract permits both readings —
`shared/protocol/opendisplay_protocol.h:457-464` allows a successful sleep and an unsupported
target to be equally silent.

Today the damage is limited because py-opendisplay still sends the obsolete `0x0052` while this
target answers `0x0053`. **Updating the host to `0x0053` — which `od_cmd_device.c`'s own comment
asks for — would make a Nordic board without an nPM1300 stay awake while the host reports it
asleep.** The fix is the NACK `Firmware` left unused: `[0xFF][0x53][OD_ERR_DEEP_SLEEP_UNSUPPORTED][0x00]`
on targets that cannot sleep. That is a wire-behaviour change needing its own plan and a host
update in step, so it is filed rather than done here.

**Sequencing:** answer Q3 before py-opendisplay moves to `0x0053`, not after.

---

## Duplicate `0xB2` action tables resolve by first-match, silently

**Status: fix (1) done, host-tested** — `0x004C` byte 9 `tables` counts the
`0xB2` packets (needs the canonical `ActionInfoResponse` updated); (2) and (3)
open. Observed on OD58FFC4, 2026-11-06.

`od_cfg_find` returns the first packet with a given id, so a config carrying two
action tables runs the **older** one and ignores the newer one. Nothing reports
it: `0x004C` faithfully describes the table it loaded, and a shadowed table is
indistinguishable from a write that never happened.

This is not a theoretical ordering concern — the obvious client code produces it.
py-opendisplay round-trips unknown `0x80+` packets through `unknown_ex_packets`,
so `interrogate()` → append → `write_config()` keeps the old table and adds a new
one. Three successive writes left **four** tables on the device, the config grew
by exactly 24 B each time (1964 → 1988 → 2012 B), and the device ran the original
table throughout. Against the BG22's 2048-byte cap, that path also walks the
config into an outright refusal in a few more writes.

Debugging it cost most of a session, because every individual signal looked fine:
the write returned success, a modeled field written alongside it read back
changed, and `0x004C` reported a valid table with a plausible entry count.

**Three separable fixes, none done:**

1. **Make it observable.** `0x004C` should report how many `0xB2` packets the
   index found. A count of 2 is then a diagnosis instead of a mystery. Cheapest
   of the three and worth doing even if the others are rejected.
2. **Decide the semantics and state them.** First-match is defensible, but so is
   last-wins (a newer table replacing an older one is what a client writing one
   intends). Either way `od_cfg_index` should not leave it implicit.
3. **Fix the host.** py-opendisplay should model the action table, or refuse to
   serialize two packets with an id the device resolves by first-match.

Until (1) lands, a client replacing the table must drop the existing entries
rather than append — see `docs/BG22_ACTION_SYSTEM.md`.

---

## Temperature action triggers chatter at the window edge

**Status: FIXED in firmware, host-tested only** — per-entry state and 3 C
exit-side hysteresis in `od_action.c`, `tests/host/action_test.c`. Needs a
hardware re-run of the ramp. Measured on OD58FFC4, 2026-11-06.

A 32..48 C window, cooled through its lower edge **once**, fired **four times**
— alternating EXIT/ENTER. `od_action.c`'s `temp_in_window()` is a bare
`t >= lo && t <= hi` with no deadband, `TEMP_POLL_MS` is 2000, and the BG22 die
reading dithers by about +/-2 C (`39 40 38 39 ... 35 34 36 35 ... 33 32 33`
across one slow ramp). A reading parked near an edge crosses it repeatedly, and
each crossing is a genuine edge to the runner.

This cancels the reason the trigger is an edge. `docs/BG22_ACTION_SYSTEM.md`
argues edges over levels because a level "would re-fire every poll and turn a
warm room into a refresh loop that flattens the battery" — chatter rebuilds that
loop in a narrow band around the boundary. A `DISPLAY_SLOT` step on a
temperature trigger is several 20-second panel refreshes, at the board's peak
current, each time ambient drifts past the edge.

**Fix: a deadband, not a faster poll.** Enter at `lo`, leave only below
`lo - N`, symmetrically at `hi`; or require N consecutive samples on the new
side. One byte of state either way. N must exceed the sensor noise, so 3 C is
the floor given these measurements.

**Also: `0x004C` cannot diagnose this.** One cumulative `fires` count and a
`last` trigger make "fired once" and "fired four times, alternating"
indistinguishable. Per-trigger counters would have shown the chatter in a single
poll. Same observability gap as the duplicate-`0xB2` item above, and worth
fixing in the same change.

**Test-harness note, so the next person does not repeat it:** a BLE poll every
~38 s cannot order events that the firmware generates every 2 s. The run that
found this reported "WRONG TRIGGER" — it expected EXIT first and sampled
`last=TEMP_ENTER` — which was the harness being too slow, not the firmware
picking the wrong trigger. The real signal was `fires` jumping 0 -> 4. Any
future edge test should assert on per-trigger counts, not on `last`.

---

## MCUboot on nRF52840: dual-slot is cramped, firmware-updater mode is blocked upstream

> **SUPERSEDED by `ee1e783` (2026-11-06).** Erasing the s140 SoftDevice moves the application
> start to 0x1000 and gives dual-slot 440 kB slots (app 85% full at the 3.0 build). BLE OTA and
> rollback are verified on an EN04 (checklist § "`xiao_ble` / EN04 — BLE OTA via dual-slot
> MCUboot"), and dual-slot is the nRF52840 default from 3.0. The firmware-updater analysis
> below is kept as a record of the dead end; nothing in it is open.

**Status (as written before `ee1e783`): BLOCKED on an NCS v3.3.1 inconsistency, not on our configuration.** Measured
2026-11-06 against an EN04. Everything below is opt-in behind `OD_NRF52840_MCUBOOT=1`; the
default build is unchanged and verified at 356,956 B.

### The flash is fixed at both ends

The Adafruit bootloader sits at `0xF4000` and jumps to `0x27000`, with MBR + SoftDevice s140
below. MCUboot must therefore be chained at `0x27000`, leaving `0x27000..0xF4000` for MCUboot,
the application and settings. Measured on the board: bootloader 0.10.6 + s140 7.3.0, **serial
DFU only, no mass-storage interface**, so a failed bootloader rewrite has no UF2 fallback. That
is why MCUboot is chained rather than installed at `0x0`.

The application is 356,956 B and MCUboot is 27,660 B of a 48 kB slot.

### Dual-slot works and is tight

Two equal slots give **368 kB each, about 5% headroom**. It builds, but there is no room to
grow and no margin for a debug build.

### Firmware-updater mode would fix that, and cannot be made to work

`SB_CONFIG_MCUBOOT_MODE_FIRMWARE_UPDATER` replaces the staging copy with a small permanent
loader, which should give the application ~540 kB (35% headroom). Getting there needed four
Partition Manager constraints, all now encoded in `pm_static_nrf52840_mcuboot.yml`:

1. A static map named `pm_static_<board>.yml` is auto-applied to EVERY build of that board and
   broke the default one. Pass it explicitly with `-DPM_STATIC_YML_FILE`.
2. Hand-written `mcuboot_pad` / `mcuboot_primary_app` displace the entries the signing rules
   attach to: `'_sysbuild/mcuboot_primary_app_hex' ... missing and no known rule to make it`.
3. PM needs **exactly one gap** in a static map to place dynamic partitions into.
4. PM creates `mcuboot_secondary` with `share_size` even in this mode, halving that gap and
   leaving the application 278 kB -- *smaller* than dual-slot. Pinning the secondary to a 4 kB
   stub reclaims it, and the application then builds at 357,272 B in a 552,448 B slot.

**The loader image is where it dies.** `zephyr/subsys/dfu/boot/mcuboot.c` resolves which slot
it is running from by comparing `PM_ADDRESS` against `PM_MCUBOOT_PRIMARY_ADDRESS` and
`PM_MCUBOOT_SECONDARY_ADDRESS` and nothing else; an image in a `firmware_loader` partition
matches neither and stops at `#error Missing partition definitions`. Moving the loader into
`mcuboot_secondary` to satisfy that comparison is refused outright by Partition Manager:

> Partition image 'firmware_loader' is a container with a span of one or more images, but has
> the same name of its image. Container partitions are not allowed to share the name of the
> image that defines it.

So PM insists the loader lives in `firmware_loader`, and the DFU library the loader exists to
run refuses to compile anywhere but primary or secondary. Two Nordic components disagree and
no configuration reconciles them.

**Ways forward, none attempted:** teach `dfu/boot/mcuboot.c` about `PM_FIRMWARE_LOADER_ADDRESS`
and carry it as an NCS patch or upstream it; write a loader that does not use Zephyr's
`img_mgmt`; or stay on dual-slot and accept 5%.

### What to use meanwhile

Nothing here is required for updates today. `CMD_ENTER_DFU` now reboots into the Adafruit
bootloader over BLE (hardware-verified round trip), so a device is reflashable over serial DFU
without physical access. That closed the problem this work was chasing; MCUboot would only add
atomic rollback and signature enforcement.

## `Firmware_Silabs` — Unified implements three sequence escapes the Silabs branch still refuses

Firmware_Unified's shared `od_epd` executor now runs `CS_SELECT` (`0x08`), `READ_SCRATCH`
(`0x09`) and `WRITE_SCRATCH` (`0x0A`); Firmware_Silabs `feat/od-epd-driver` still has them
capability-absent / refused at pre-scan. A `panels.yaml` sequence using them therefore drives a
Unified BG22 device and is refused (`07 SEQ_UNSUPPORTED`) by a Firmware_Silabs one -- the same
config, two answers.

Either backport `seq_start()`, the two escape arms and the `read_bytes` io hook (plus
`od_epd_io_silabs_set_cs2/_cs_select/_read`) to `newdriver/Firmware_Silabs`, or retire that
branch in favour of Unified on BG22. Also extend `panels/seq_conformance.{c,py}` with the
cases in `tests/host/epd_seq_test.c`, so the Python model agrees with the executor.

Neither escape has run on hardware: no split-controller or read-back panel is on the bench
(`HARDWARE_VERIFICATION_CHECKLIST.md`, BG22 parity section).

## `Firmware_Unified` / BG22 — action-system defects found while landing `0xB2` canonically

Found while specifying protocol 2.4 / structs 2.3 from `od_action.{h,c}` and `od_cmd_flash.c`;
none is fixed here.

- **BUTTON_PRESS matches by equality on `1 << button_id`** (FIXED, host-tested: now a mask
  match), so a multi-button mask (as the trigger's documented `arg`) never fired, and `button_id` is masked to 3 bits, so buttons on
  different BinaryInputs instances alias.
- **BUTTON_LONG is never emitted** (now reported INACTIVE at load, host-tested; emitting it is still open).
- **Comments disagree with the walk:** they say a bad slot / LED argument is rejected and one bad
  entry is dropped "never the table"; the code validates neither and stops the whole walk at the
  first malformed entry. `temp_poll` claims per-entry edge state; one shared bit is used.
- **`ACTION_INFO.rejected` is 0 or 1**, and nothing reports how many `0xB2` copies a config holds
  (see "Duplicate `0xB2` action tables" above).
- **Silent failures:** `FLASH_INFO` returned stale stride/capacity when the store is unmounted (FIXED: zeros unless mounted);
  `FLASH_DISPLAY` and the DISPLAY_SLOT effect fail without a report.
- **Wire ambiguity, now in the canonical spec:** a `FLASH_ERASE` of all slots ACKs `[00][49][FF]`,
  and an `ACTION_FIRE` `host_id` of `0xFE`/`0xFF` echoes as `[00][4D][FE|FF]` -- both the same
  bytes as the session gate's 3-byte refusal frames. py-opendisplay disambiguates (accepts the
  erase-all ACK only with no live session; limits `host_id` to `0x00`-`0xFD`); a cleaner fix is a
  protocol change.

## `Firmware_Unified` / telink-tlsr — what the provisional Telink target still needs outside it

The target (`targets/telink-tlsr/`, README there) builds and is host-tested; these are the
pieces that belong elsewhere or wait on hardware.

- **`../opendisplay-protocol`:** reserve `OD_IDENT_TARGET_TELINK` = `0x06` (READ_IDENT
  `fw_target`, `docs/PROTOCOL_CHANGES_3.0.md` row 10), then sync the vendored header and drop the
  number from the target's `CMakeLists.txt`.
- **`py-opendisplay` and the website:** map `fw_target` `0x06` to "Telink TLSR825x".
- **`shared/profiles.cmake`:** move `OD_PROFILE_TELINK` there from the target's `CMakeLists.txt`
  once the target is accepted, so one file defines every profile.
- **OTA trust:** the updater is SEC2-gated (README § Updater) but images are not signed, and it
  is outside the `od_health` rule: trusting a new image only after it has served a GATT request
  is open design.
- **SEC2 randomness:** keys and nonces come from the SDK's `generateRandomNum()`, a
  multiply-with-carry generator seeded once from two analog registers -- not a CSPRNG. Telink
  SEC2 is reduced strength until an entropy design lands (options and costs in the Telink review
  follow-up, not in the repo).
- **Hardware-only questions:** whether the ROM falls back to the image at `0x40000` when sector 0
  has no boot flag, which is what protects a power cut during install; whether a BLE link survives
  p256-m key generation and agreement; the raw entropy of the analog noise source; whether a link
  survives the per-sector erase with interrupts off.
- **Panel temperature read:** every panel-up sends 0x40 and reads two bytes, outside the
  config's drive packets. Gating it needs a config bit for command-driven panels (the 0xB3
  `TEMP_SENSOR` flag exists only for built-in controllers, and Telink does not index 0xB3).
- **CI:** `build.yml` builds the target with Telink's own TC32 tarball (pinned by SHA-256) and
  the SDK at a pinned commit. The tarball is fetched over plain HTTP from a single host and
  cached for 7 days; a mirror the project controls would remove both risks.
  `tools/check.sh --telink` builds it locally when `TC32_DIR` and `TELINK_SDK_DIR` are set.

## BWRY measured palettes — what the presets' 0xB0 still needs outside `panels/`

- **`py-opendisplay` ignores a single-pass mode's 0xB0.** `prepare_multipass` reads 0xB0 only for
  passes > 1, so the stock-colour 0xB0 on each BWRY `full` mode is carried but unused until the
  4-colour path dithers against it.
- **No wire flag for a measured type default.** `cal_flags` bit 0 means "measured on this unit",
  and the host keeps such a packet across preset updates, so the presets ship bit 0 = 0 even for
  i1Pro values. A second bit ("measured, on another unit of this type") needs
  `../opendisplay-protocol` first.
- **1.54in (0x0038) sweep temperature:** its first six states (100, 222, 213, 130, 102 and the
  first white) read at 28-30 C, the rest at 25-27 C. 213 is in the palette (111 is also
  read later in the run); a re-read of 213 at 25 C would settle whether it carries a warm offset.
- **2.0in Telink 0xF001** has its stock 0xB0 in `panels.yaml` (OD05B911) but is not in the
  generated presets while its id is provisional.
- **Website presets** (`opendisplay.org`) still ship no mode-0 0xB0 and the photo colour16
  palette; `tests/panels/test_panels.py` `website_packets()` states the difference.

## BWRY partials — held black on the 2.66in and 2.9in

- **The fade is unit-specific.** OD18FCAA fades; ODBDD245 and OD6A1908 do not, with the same
  firmware, drive data and temperature. Both fading units (OD18FCAA, the 2.66in OD6FACF2) ran a
  64-state colour16 sweep. Open: does a series of stock refreshes or a rest restore them, and
  does a second 2.66in unit need the top-up at all.

- **py-opendisplay: 0xAE tail byte [5] `held_k_code`.** `ModeExt` keeps it in `extra`;
  `prior.mask_unchanged` should send that code for an unchanged pixel whose prior code is 0 and
  the lowest hold code for the rest. Until it does, the 2.66in partial holds K plainly and K fades
  a step per update. The field is provisional here; `../opendisplay-protocol` owns the layout.
- **Lean cycle on BG22** (rail up and no reset between back-to-back partials, rail down on a
  timeout) is the fix for the fade itself; the top-up only repairs it after each update. It also
  needs a firmware A/B to tell the rail-up from the reset pulse.

## 4-gray is a mode of the BW panel — what the hosts still need

`panels/generated/drive_presets.json` (schema_minor 5) has no entry for the 13 4-gray keys
(`removed`); each BW panel carries one `gray4`, the 4-gray enum's full flow, as a
color_scheme-5 mode. The 0x003B `gray4` is in `refresh_modes.json` (experimental): the GEN2 OTP
4-gray of 0x003C draws only K and W on GDEY075T7 glass.

- **py-opendisplay: encode a single-pass mode in its own scheme.** `prepare_multipass` refuses a
  mode whose color_scheme is not the display's ("cannot be encoded yet"), so no gray mode is
  reachable from the host. Firmware already sizes the frame by the mode's scheme. The gray codes
  are u8Colors_4gray (3, 1, 2, 0) for every merged mode, including 0x0027 / 0x0047 (their planes
  are swapped in the data); `_GRAY4_CODES_BY_PANEL` keyed by the old 4-gray ids no longer applies.
  The "not a known 4-gray panel" warning fires for every BW key.
- **py-opendisplay / `opendisplay.org`: the v3 migration** must tell a device configured with a
  `removed` key to move to `use` (display preset and color_scheme 0) by hand; the website still
  lists `ep75-800x480-4gray`, `ep426-800x480-4g` and `ep397-800x480-4gray` as displays.
- **`../Firmware` 2.x boot screen** special-cases 0x0028 / 0x0048 (`od_boot_screen.c` here too);
  harmless once no device carries those ids, removable then.
- **Glass:** only 0x003B `gray4` has been on glass (checklist § 7.5" GEN2 4-gray). Every merged
  mode is bb_epaper-equivalent, not seen.

## Website preset `ep29-128x296` disables partial on a panel that supports it

The simple-config display `ep29-128x296` (panel 0x0017, 2.9in flex BW) has
`partial_update_support` 0, so py-opendisplay never takes the partial path and every partial is
a full refresh. The 0x0017 partial mode works on glass (HARDWARE_VERIFICATION_CHECKLIST.md
§ 2.9" flex BW (0x0017)). External follow-up: set it to 1 in the website presets.

## No website preset for the Seeed 2.9in mono panel (0x0005)

Seeed lists its 2.9in 128x296 mono panel as id 5 (EP293_128x296), and 0x0005 works on glass
(HARDWARE_VERIFICATION_CHECKLIST.md § Seeed 2.9" BW (0x0005)), but no simple-config display
references 0x0005; the only 2.9in mono entry is the flexible `ep29-128x296` (0x0017). External
follow-up: add a display preset for it, with `partial_update_support` 1.

## Website preset `ep213-122x250` names a panel id that does not drive Seeed's 2.13in mono glass

`ep213-122x250` uses panel id 3 (EP213_122x250), which draws only a faint noisy image on the
Seeed 2.13in mono panel; id 4 (EP213B_122x250) drives it correctly
(HARDWARE_VERIFICATION_CHECKLIST.md § 2.13" BW (0x0004)). External follow-up: confirm which glass
the preset is sold with and switch it to id 4, keeping a migration for devices configured as 3.

## 5.79in CrowPanel EP579_792x272 (0x0033): `fast` is not checked on glass

OpenDisplay/Firmware#191, #508. The panel has two SSD1683s, each owning a 400-column half.
`panels.yaml` carries a per-half sequence transcribed from bb_epaper `bbepWriteHalf` (`24` +
IMAGE_SLICE 0/2, `91`/`C4`/`C5`/`CE`/`CF` + `A4` + IMAGE_SLICE 1/2) with `frame_split` HALVES,
part_width 400, part_stride 392, COLUMN_MAJOR. No unit is on the bench.

- `full` draws right with it on a CrowPanel DIS08792E (#508, firmware 3.4.0): both halves, not
  mirrored, no seam.
- `fast` ran to its end there (0.9 s, `full` takes 1.7 s) and changed nothing. Either its waveform
  depends on the `26` / `A6` planes, which bb_epaper zeroes and we do not write, or the waveform
  loaded before the picture was not the one that ran. It now ends like GxEPD2's fast refresh of the
  GDEY0579T93 (same size, two SSD1683s): `21 40 10` takes those planes as 0, `22 D7` loads the
  waveform in the same step. If that is not enough, write zeros in `26` / `A6` as bb_epaper does.
- Once both modes are seen: a record in `panels/glass_reports.yaml`.
- Not tried: the linear layout (CLAUDE.md decision 16). Data entry `11 01` / `91 00` (X first)
  takes the halves as plain rows and drops COLUMN_MAJOR. bb_epaper's second-controller window is
  `C4 30 00` (49 bytes) with the counter at `CE 31`; with X-first entry a 50-byte row would wrap
  mid-row, so check that window first.

## IT8951 native drive modes — what the hosts and the protocol still need

Firmware side: `od_cmd_drive.c` (`OD_DRIVE_NATIVE`) and `display_it8951.cpp`. On an IT8951 display,
a `0xAE` with `seq_len` 0 and `passes` 1 is a native mode. `lut_slot[0]` is the controller's
waveform number, which belongs to the panel's waveform file: 0 INIT, 1 DU, 2 GC16, 3 GL16, 4 GLR16,
5 GLD16, 6 A2, 7 DU4 on the ED103TC2. `color_scheme` is MONO or GRAY16, or 0xFF to inherit it. Both
markers are firmware-local and contradict the canonical `lut_slot` wording
(`opendisplay_structs.h`, "references 0xAF"). Do not publish them if the config-driven route
below is taken.

The controller's record of what the glass shows (the state every waveform but INIT and GC16 draws
against) is lost with its supply. The firmware finds it in SDRAM at the first full refresh and
writes it back from host data, so the host must be able to send the frame the glass shows:

- **Drive modes ask for it.** A native mode whose waveform needs the record, sent with
  `DRIVE_WRITE_FLAG_ETAG` and a non-zero `old_etag` that matches, while the record is lost, is
  refused `OD_ERR_DRIVE_ETAG_MISMATCH`. The host then sends the frame it claimed in a mode whose
  `lut_slot[0]` is `0xFE` (`OD_DRIVE_NATIVE_LOAD_STATE`: loads the record, draws nothing),
  claiming that frame's etag again as `old_etag` and setting it as `END` `new_etag`, and retries
  the original write. The refusal keeps the displayed etag, so a stale prior (the glass changed
  since, e.g. a boot screen) is refused at the load-state write and the record is never loaded
  wrong. A write that claims no prior runs GC16 instead. A controller that keeps its record (warm
  rail) never asks.
- **`0x0076` partials work natively**, cold or warm: the old plane rebuilds the record under the
  rectangle, the new plane is drawn with DU (GC16 if the record was never found). The existing
  etag guard on `0x0076` already makes the host's old plane the frame the glass shows.

- `../py-opendisplay`: the host side is on the fork branch `local/presets-test` (not pushed,
  checklist § IT8951 native drive modes): the ask-and-retry in `show()`, each drive frame packed at
  its mode's scheme, the migration planner writing a native panel's `0xAE` modes, and load-state
  modes hidden from the offered list. Still to do there:
  - re-vendor `panel_drive_presets.json.gz` from this repo's `panels/generated/drive_presets.json`
    (schema minor 6, the E1003 entries now carry 12 native modes) and move the sha pin in
    `panels/SOURCE.md` and `test_panel_database`;
  - an E1003 preset that wants partials needs a MONO scheme and `partial_update_support` 1 in
    `0x20`: `compute_partial_region` refuses on either, before asking the device.
- `opendisplay.org` (website-v3): its copy of `drive_presets.json` must follow the same regeneration,
  and the E1003 simple-config preset has to choose between a GRAY16 scheme (16-gray full frames,
  no `0x0076` partials) and MONO with `partial_update_support` 1. Drive modes give both depths on
  either.
- `../opendisplay-protocol`:
  - document `lut_slot[0]` `0xFE` as "load the controller's record of the glass" for native
    controllers, and the ask-by-`ETAG_MISMATCH` flow. No new opcode or wire field is needed;
  - for the config-driven route: an IT8951 class and framing in `0xB3` (16-bit preamble words with
    an HRDY wait instead of D/C), a bounded wait-on-register escape (LUTAFSR == 0), a data-only
    scratch write or the image-buffer address as a preset literal, a memory-burst write for the
    record, and a capability bit. Each mode then becomes a short sequence carrying its own
    LD_IMG_AREA format and DPY_AREA mode words. Mirroring and the 1-bit bit order move to the host
    through the `0x20` frame-layout fields. That is the path that lets an nRF target drive this
    panel; it needs about 150 B of RAM there, with BLE throughput as the limit.
- **Drive-mode rectangles** (plans/PLAN_MODE_PARTIALS_2026-11-29.md): `0x0085` flag bit4 RECT
  (`[x][y][w][h]` u16 LE after `old_etag`, claim required, never substituted) and the `0xAE` tail's
  `mode_flags` bit1 AREA / bit2 FAST plus byte [6] `rect_align` (after the 2.66in `held_k_code`
  at [5]) are firmware-local (`shared/core/od_drive_rect.h`, `#ifndef` fallbacks). Still to do:
  - `../OpenDisplay_org/opendisplay-protocol` (PR #22, protocol 2.6 / structs 2.9): canonise RECT,
    the tail and the `0xFE` load-state marker; then sync the headers, drop the
    fallbacks (BG22's handler takes RECT too, by the same `OD_DRIVE_FLAG_RESERVED_NO_RECT` mask),
    and the native `lut_slot[1]` clear waveform;
  - py: `show(region=...)` on top of `drive_write(rect=...)` (diff, pad to `rect_align`, crop,
    old + new planes for a FAST sequence mode, fallback FAST → AREA → full), a capability check
    before sending RECT, and the canonical tail fields in `drive_ext.py`;
  - the `0x0070` FAST and `0x0076` paths on the IT8951 still pick DU/GC16 themselves, and
    `0x0076` on sequence panels still finds its mode by the name `"partial"`; move both onto
    the mode flags;
  - AREA/FAST presets for one SSD16xx mono, one BWR and one BWY panel, checked on glass;
  - `write_and_verify` reported False on the E1003 config although every length-prefixed packet
    read back byte for byte; find which field it compares differently.
- **4-bit `0xB0` codes for 16-gray palettes** (structs 2.10, cal_flags bit2 `CODES_4BIT`, pass p in
  bits [4p+3:4p]): `panels/tools/pdlib.py` emits them for native modes with their own scheme, from
  `panels/palettes/gray16_3000_OD505CD8.json`. The device skips `0xB0`, so firmware needs nothing.
  Still to do:
  - `../OpenDisplay_org/opendisplay-protocol`: local branch `feat/cal-codes-4bit` (stacked on
    PR #22's `feat/drive-rect`), not pushed; open its PR, then sync the header;
  - py: the fork branch `local/presets-test` reads the flag and dithers a single-pass GRAY16/MONO
    mode to its own `0xB0`, falling back to the panel table; upstream has neither;
  - DU4 is not measured (see the checklist: it drew nothing after the ask), so `du4` carries no
    palette.
- The record's offset (`img_buf - w*h - gap`) and the 1-bit memory mapping were measured on one
  E1003 only. The M5Paper (ED047TC1, unmirrored) is untested: if calibration finds no offset there,
  it degrades to GC16 everywhere, which is safe but slow.
- The parallel FastEPD panels (Inkplate 5 V2, Inkplate 10, M5PaperS3) are not portable to nRF.
  The MCU is their timing controller, so it needs the image locally (FastEPD allocates
  w*h/2 + w*h/4), and the nRF52/nRF54 parts have no parallel bus peripheral. On ESP32 their
  description can move to `0xB3`/`0xAF` while the drive engine stays in the target. A new nRF
  design should use an IT8951-class controller.

## CMD_DRIVE_WRITE_START — the substitution NACK on a compressed START, outside this repo

Firmware now refuses a compressed 0x0085 START that `SUBSTITUTE` would turn into mode 0 with
`[FF 85 06 00]` — TEMP_RANGE naming mode 0 — instead of `[FF 85 04 <requested>]`
(`shared/core/od_drive_subst.h`, `docs/CONFIG_DRIVEN_DISPLAY.md` § Fallback to mode 0). verified
by `tests/host/drive_cmd_test.c`; not yet on glass (checklist § ESP32 + Nordic shared `od_epd_cfg`).
Still to do elsewhere:

- `opendisplay-protocol`: the 0x0085 `@errors` line and the `OD_ERR_DRIVE_TEMP_RANGE` comment say
  the NACK mode byte echoes the request and 0x06 means policy REJECT; add "or SUBSTITUTE whose
  mode 0 the compressed START was not sized for: the mode byte then names mode 0", and the same
  sentence in `OD_DRIVE_TEMP_SUBSTITUTE`'s doc ("The ACK's mode byte reports the substitution").
- `py-opendisplay` (8.13.1, `device/drive_write.py`): maps 0x06 to `DriveModeTemperatureError`.
  Read a 0x06 whose mode byte differs from the request as `DriveModeSubstitutedError(actual=0)`;
  the uncompressed retry after 0x04 can stay for older firmware. Until then the user sees a
  temperature error rather than "substituted", which is still correct and drives nothing.
- opendisplay.org (`httpdocs/js/ble-common.js`): already words 0x06 with the window and the last
  temperature; it may name mode 0 when the mode byte differs from the request.
