# OpenDisplay security specification V3

**V3 is the security document version.** The secure session protocol remains SEC2 with wire version `0x02`, its existing key hierarchy, sealed records and persistent formats. No SEC3 negotiation, key conversion or forced reclaim is introduced.

**[BLE claiming with SEC2 FINISH, Revision 13](BLE_CLAIM_SEC2_SPEC.md) is authoritative for claiming.** It supersedes `BLE_CLAIM_DESIGN.md` and `BLE_CLAIM_IMPLEMENTATION.md`. Those documents are retired. This specification replaces the V2 security document and its implementation plan. Use the [R13 acceptance checks](BLE_CLAIM_SEC2_SPEC.md#required-changes-and-qualification) and [hardware release gates](HARDWARE_VERIFICATION_CHECKLIST.md#ble-claim-release-gates).

## 0. Scope and compatibility

Firmware before protocol 4.0 used the older claim paths (0x0055, then 0x0059) and fragmented authentication. The canonical protocol repository owns opcode, flag and transcript assignments; the [BLE claim wire contract](BLE_CLAIM_SEC2_SPEC.md#wire-contract) points to them. Section numbers for retained SEC2 rules are stable.

| Area | Authority |
|---|---|
| Enrollment, ownership evidence, provisional authentication, interruptions and recovery | [Revision 13](BLE_CLAIM_SEC2_SPEC.md) |
| Ordinary SEC2 authentication, sealed commands, access control, rotation and configuration | This specification |
| Physical recovery and durable reset marker | [Factory reset](FACTORY_RESET.md), subject to the R13 ordering of an accepted installation and a later reset |

## 1. Security model

Protect the owner key, session keys, configuration secrets, device mutations and firmware update access. A provisioned display without an owner permits initial setup under the unclaimed gates. Ownership requires the displayed secret and the [R13 proof sequence](BLE_CLAIM_SEC2_SPEC.md#cryptographic-boundary). The firmware decides ownership from durable evidence. A host must retain the credential needed to recover from a lost reply.

Treat BLE, advertisements, status, display names and unauthenticated errors as untrusted. Authenticate the full UID and both roles. Never use a short display ID as a credential index. A claimed device requires a fresh authenticated session for protected operations. Never automatically downgrade, erase a candidate on a plaintext error or log a key or challenge.

### 1.4 Limits

The display and user input path must be trusted. Observation of the digits, relay, physical key extraction, compromised hosts, access to owner backups or images of a deliberately displayed key remain risks. Advertised data is public. Denial of service, loss of power, destructive physical reset, firmware replacement and backend rollback require separate controls. CRC detects corruption but provides no authentication. Check actual storage atomicity and residual secret copies on every target. Migration cannot undo earlier disclosure.

## 2. SEC2 primitives

These primitives apply to SEC_AUTH and sealed records. The [claim profile](BLE_CLAIM_SEC2_SPEC.md#cryptographic-boundary) separately requires balanced SPAKE2 with P-256, SHA-256, HKDF and HMAC. Its 65-byte uncompressed points include the SEC1 prefix. SEC_AUTH uses 64-byte coordinates.

| Name | Definition | Reference |
|---|---|---|
| `AES` | AES-128 block cipher | FIPS 197 |
| `CMAC(k, m)` | AES-128-CMAC, full 16-byte output | NIST SP 800-38B, RFC 4493 |
| `CCM(k, n, a, p)` | AES-128-CCM, 13-byte nonce (L = 2), **12-byte tag** (M = 12); output `c \|\| t` | NIST SP 800-38C, RFC 3610 |
| `ECDH(d, Q)` | P-256 (secp256r1) ECC CDH primitive. The output Z is the 32-byte big-endian x-coordinate of d·Q | NIST SP 800-56A Rev 3 § 5.7.1.2 |
| `Q` on the wire | 64 bytes `X \|\| Y`, each 32 bytes big-endian: the SEC1 uncompressed form without its `04` prefix. Implementations prepend `04` for PSA / WebCrypto import | SEC1 § 2.3.3 |
| `RAND(n)` | n bytes from the target's CSPRNG/TRNG (`od_hal_crypto_random`, fail-closed) | — |
| `equal` | comparison of equal-length byte strings | — |

**Point validation (normative, A18.9).** A received `Q` is valid only if all of these hold:
- `X < p`;
- `Y < p`;
- `Y² ≡ X³ − 3X + b (mod p)`, with the P-256 constants.

The identity has no `X || Y` encoding, and (0, 0) fails the equation. P-256 has cofactor 1, so
these checks are full public-key validation (SP 800-56A § 5.6.2.3.3). The check runs in
`shared/` code or in the HAL wrapper **before any vendor ECC call**, and fails with BAD_POINT. No
target relies on its vendor library to validate (§ 19).

### 2.1 Key derivation function

**Expansion.** This is modelled on NIST SP 800-108 KDF in counter mode, with PRF = AES-128-CMAC,
8-bit counter and 16-bit length fields, and **always exactly one output block** (L = 128):

```
KDF(K_in, Label, Context) = CMAC(K_in, 0x01 || Label || 0x00 || Context || 0x00 0x80)
```

- `0x01` is [i]_8, the block counter. It is constant because L = 128 bits = one block.
- `Label` is an ASCII string from § 2.3. It never contains 0x00.
- `0x00 0x80` is [L]_16 = 128, big-endian.
- The input is injective: Labels are NUL-free and followed by 0x00, and for each Label the
  Context is one of the fixed-length forms listed in § 2.3.

This defines the existing SEC2 construction without a claim of standards conformance.

**Extraction.** This follows the NIST SP 800-56C Rev 2 § 5.1 two-step key derivation:
randomness extraction with MAC = AES-128-CMAC, where the 128-bit salt is the CMAC key.

```
PRK = CMAC(salt, Z)
```

For SEC_AUTH use `K_ext` as the extraction salt. Use the result as the expansion key. Claim share processing and owner derivation follow R13.

### 2.2 Key hierarchy

K_dev is never used directly as a CMAC or CCM key. The device derives the keys below at boot,
and again on claim and rotation. The client derives them when it stores the key.

```
uid    = 8-byte device identity (§ 4.3)
K_ext  = KDF(K_dev, "OD2/k-ext",     uid)   salt for session extraction
K_conf = KDF(K_dev, "OD2/k-conf",    uid)   rotation confirmation
K_lan  = KDF(K_dev, "OD2/k-lan",     uid)   TLS-PSK for the LAN transport (§ 12)
K_v1   = KDF(K_dev, "OD2/v1-compat", uid)   0x27 key at rest, for downgrade (§ 10.2); NOT a key any 3.0 code uses
```

### 2.3 Label registry (lengths are normative, A18.1-2)

All Labels and prefixes are ASCII with no NUL terminator. Each Label is used for exactly one
purpose.

| Label | Bytes | K_in | Context (length) | Output use |
|---|---|---|---|---|
| `OD2/k-ext` | 9 | K_dev | uid (8) | K_ext |
| `OD2/k-conf` | 10 | K_dev | uid (8) | K_conf |
| `OD2/k-lan` | 9 | K_dev | uid (8) | K_lan |
| `OD2/v1-compat` | 13 | K_dev | uid (8) | K_v1 |
| `OD2/h2d` | 7 | PRK_auth | Ta (178) | host->device record key |
| `OD2/d2h` | 7 | PRK_auth | Ta (178) | device->host record key |
| `OD2/sid` | 7 | PRK_auth | Ta (178) | 16-byte session id; it binds SEC_KEY and is never on the wire |
| `OD2/auth-c` | 10 | PRK_auth | Ta (178) | client's handshake proof |
| `OD2/auth-d` | 10 | PRK_auth | Ta (178) | device's handshake proof |
| `OD2/rotate-c` | 12 | K_conf_new | uid (8) \|\| sid (16) = 24 | client's rotation confirmation |

The authentication transcript prefix is `OD2/auth` (8 bytes). Keep all existing SEC2 labels unchanged.

## 3. Wire framing

| Command | Encoding |
|---|---|
| SEC_STATUS 0x0054 | Plaintext snapshot, § 5 |
| 0x0055 | Withdrawn. Never initiate or resume enrollment here. |
| SEC_AUTH 0x0056 | HELLO and FINISH, § 9 |
| SEC_KEY 0x0057 | Sealed rotation and release, § 11 |
| BLE claim | Distinct opcode and subcommands assigned under R13. No automatic fallback. |

### 3.3 One complete value per message

For BLE claim and SEC_AUTH, accept one complete value from the public BLE driver regardless of ATT write type. The frame is `[00][cmd_lo][sub][80][body]` in hexadecimal. Require the fixed fourth byte and exact body length. The driver handles transport fragmentation. Never dispatch raw Prepare chunks or reassemble separate application writes. Each successful exchange returns a single application notification. A transport acknowledgment alone cannot establish success.

| Exchange | Maximum write bytes | Maximum notify bytes | Minimum ATT MTU |
|---|---:|---:|---:|
| Claim including installation | 101 | 97 | 104 |
| Ordinary SEC_AUTH including recovery | 86 | 85 | 89 |

These include the application header. The display verifies its connection limits and the subscription before admission and refuses a link below them. A host enables notifications first and need not know its limits. Use [R13 framing and buffer rules](BLE_CLAIM_SEC2_SPEC.md#complete-successful-path). These minima say nothing about the size of other application commands.

### 3.4 Refusals

SEC_AUTH errors use four plaintext bytes `[FF][56][sub][err]` with sub zero if absent. Existing SEC_KEY errors inside a session are sealed. Claim refusal, mismatch and terminal errors follow R13. Do not reinterpret legacy gesture or accept-pending errors as authorization.

| Error | Meaning |
|---|---|
| 01 / 02 | MALFORMED / BAD_STATE |
| 03 | RATE_LIMITED |
| 05 / 06 | ALREADY_CLAIMED / NOT_CLAIMED |
| 07 / 08 | AUTH_FAILED / EXPIRED |
| 09 / 0A | BAD_POINT / CRYPTO_ERROR |
| 0B / 0C | STORAGE_ERROR / BUSY |
| 0E / 0F | LOCKED / WRONG_TRANSPORT |

Errors cannot prove the absence of an owner write. Preserve the staged key after possible FINISH delivery.

## 4. Device state and identity

### 4.1 Persistent and volatile state

Retain the existing secret-record layouts outside the configuration.

| Record | Layout | Written |
|---|---|---|
| **OS2K** key | `"OS2K"(4) \| ver 0x02 \| origin (1: 0x01 CLAIMED, 0x02 LEGACY) \| gen (2 LE) \| K_dev (16) \| crc32 (4)` = 28 B | claim, migration, rotation; erased by UNCLAIM and factory reset |
| **OS2S** state | `"OS2S"(4) \| ver 0x01 \| flags (1) \| short_boots (1) \| reserved (1) \| key_gen (2 LE) \| reserved (2) \| crc32 (4)` = 16 B. flags: bit0 FRESH, bit1 LEGACY_SECRETS (accepted at the first 3.0 boot), bit2 MIGRATED (first 3.0 boot done), bit3 PURGE (superseded secrets still in the raw medium, § 10.4a; revision 4, internal), bits 4-6 update windows used, 0-7 (§ 6.1, BG22 and Telink), others 0 | first 3.0 boot; reset boot counter (§ 7.2); key_gen on claim/rotation; set FRESH by factory reset |
| **OS2R** reset marker | FACTORY_RESET.md § 5.2 | factory reset only |
| **OS2B** button snapshot (revision 6) | `"OS2B"(4) \| ver 0x01 \| n (1, 0..8) \| 8 x { pin (1), flags (1: bit0 pressed-is-low, bit1 pull-up, bit2 pull-down) } \| crc32 (4)` = 26 B | legacy only, erase on factory reset if present |

CRC32 uses ISO-HDLC over the preceding bytes. Distinguish an absent or fully read malformed record from an I/O failure. The latter blocks evaluation. OS2B and FRESH are legacy compatibility data. Neither authorizes claim entry. No persistent claim transaction, code or resume record is added.

### 4.2 Device security states

Expose UNCLAIMED, CLAIMED or LOCKED. A restricted legacy unclaimed configuration retains its secret protections. The [R13 evaluator](BLE_CLAIM_SEC2_SPEC.md#recovery-decision-table) governs both boot and live reconciliation. While storage is inconclusive, block access and expose CHECKING_STORAGE under the profile capability. A transaction phase cannot authorize device access.

### 4.3 Device identity `uid` (A18.3)

The uid is 8 bytes, stable for the life of the silicon, not secret, and visible on the wire in
SEC_STATUS. **It MUST NOT change between 3.x firmware versions on the same chip.** A changed uid
is a different device to every client and strands its stored key.

| Target | uid |
|---|---|
| efr32bg22-slc | `SYSTEM_GetUnique()` (uint64), as 8 bytes big-endian |
| nordic-zephyr (nRF52840, nRF54) | the first 8 bytes `hwinfo_get_device_id(buf, 8)` writes, in buffer order. The exact bytes per SoC are recorded from a real board before vectors are frozen (§ 19), because the driver's byte order is not verified here |
| esp32-idf | `0x00 0x00` followed by the 6 bytes `esp_efuse_mac_get_default(mac)` writes, `mac[0]` first. Example: a MAC printed `24:6F:28:AB:CD:EF` has `mac[0] = 0x24` and gives uid `00 00 24 6F 28 AB CD EF` |

Pin the full UID from READY, compare any expected UID, authenticate it through both proof sequences and store it with the credential. For later logins use that stored UID.

The 6-hex-digit display id `OD1A2B3C` (`od_boot_app_device_id24()`, derived from the hardware
address) is independent of the uid. It is the only identity drawn on setup screens (§ 7.8).

### 4.4 `dflags` — device capability byte, included in every transcript

| Bit | Name | Meaning |
|---|---|---|
| 0 | HAS_PANEL | a display is configured, its mode 0 is drawable (not NEEDS_MIGRATION), and the device will try to render the code |
| 1 | HAS_RESET_PIN | the reset pin is enabled in 0x27 |
| 2 | KEY_LEGACY | K_dev's origin is LEGACY, i.e. migrated from 2.x. **Always 0 in a claim transcript** |

Use the authenticated INSTALL flag assigned by the canonical protocol only for the provisional HELLO reply. Require it clear in ordinary login and recovery. Bind the exact received dflags in Ta. Legacy claim-mode bits cannot substitute for INSTALL.

## 5. Status and discovery

### 5.1 SEC_STATUS

Request `[00][54]`. The 19-byte plaintext response keeps the original UID and session layout.

| Offset | Field |
|---|---|
| 0–2 | 00, 54, SEC2 version 02 |
| 3 | UNCLAIMED 0, CLAIMED 2, LOCKED 3 |
| 4 | SESSION_ACTIVE (bit 1), RESET_PENDING (2), LEGACY_SECRETS_OPEN (3), ROTATION_SUGGESTED (4) and R13 claim capability (7) |
| 5–6 | Admission wait seconds, little endian, under the capability |
| 7–14 | UID |
| 15–16 | Session lifetime in seconds, little endian |
| 17 | Device flags |
| 18 | Eligibility under the capability |

Under R13 leave retired claim-mode flags clear and never emit state 1 (CLAIM_PENDING). Decode eligibility first when supported. CHECKING_STORAGE overrides a LOCKED placeholder. Keep credentials and suspend login, claim and reset advice. No claim countdown, attempts counter or polling protocol is carried by status. A fresh selection requires no preliminary status round.

### 5.2 READ_IDENT

Preserve SEC_V2 (0x08), CLAIMED (0x10, including locked) and LEGACY_SECRETS_OPEN (0x40). Legacy CLAIM_MODE is never a prerequisite for R13.

### 5.3 Advertising

#### 5.3.1 Security hints

Set MSD bit 3 (SESSION_REQUIRED) for CLAIMED or LOCKED. Ignore legacy bit 2 (CLAIM_MODE) for selection. Legacy discovery hints do not establish eligibility. Never start a challenge from advertising, boot or a connection.

#### 5.3.2 "No display configured" in 3.0 (the 0xFF rule)

Protocol 2.2: *`dynamic[11]` is all 0xFF when no display is configured.* 3.0 applies it on every
target and defines the condition as **no drivable display**:

> The config record is absent or not loaded, **or** it has no display packet (0x20), **or** no
> display packet of the config is drivable. A display is drivable when its instance has drive
> data (a 0xB1 panel packet and a mode-0 0xAE packet, `od_cfg_has_drive_data()`), or when the
> firmware drives it with a built-in controller driver selected by 0xB3 (ESP32 only, READ_IDENT
> BUILTIN_DRIVER).

Equivalently: READ_IDENT reports `display_count = 0`, or every display record would report
NEEDS_MIGRATION. The same predicate sets `dflags.HAS_PANEL` (§ 4.4) and decides whether the
SETUP screen can be drawn (§ 7.8), so a client never sees "drivable" in one place and not in
another.

- A 2.x device upgraded to 3.0 that has no drive packets yet advertises FF × 11 until its config
  is migrated. Its button, touch and sensor slots are **not reported** in that state. Clients MUST
  treat FF × 11 as "unconfigured" and MUST NOT decode the slots (a 0xFF button byte would decode
  as button 7, 15 presses, pressed; SHT40 `FF FF FF` as a read failure).
- 0xFF is the whole-area rule only. A slot that holds 0xFF on a configured device keeps its
  slot meaning; a configured device whose eleven bytes all happen to be 0xFF is not possible with
  today's slot encodings (it would need every slot in use with identical 0xFF values).

#### 5.3.3 Advertising PDU and scan response, per target (31-byte legacy PDUs)

AD structure size = 1 (length) + 1 (type) + payload: flags 3 B, name `OD`+6 hex 10 B, MSD
2 + 16 = 18 B, UUID16 4 B, UUID128 18 B.

| Target | ADV PDU | used | Scan response |
|---|---|---|---|
| esp32-idf (NimBLE) | flags + name (complete) + MSD | 31 / 31 | UUID16 0x2446 (4 B) |
| efr32bg22-slc | flags + MSD + name (complete) | 31 / 31 | UUID16 0x2446 (4 B) |
| nordic-zephyr: nRF54L15, nRF54LM20A, XIAO nRF52840 (**revision 5**) | flags + MSD + name (complete) | 3 + 18 + 10 = **31 / 31** | UUID16 0x2446 (4 B) [+ UUID16 Ranging 0x185B with Channel Sounding (4 B)] = 4-8 / 31 |
| Firmware 2.x ESP32 / nRF52840 (Bluefruit) | flags + name + MSD | 31 / 31 | none |
| legacy Firmware_NRF | flags + full name + MSD | 31 / 31 | UUID128 |

Revision 5 moved the Zephyr name from the scan response into the ADV PDU, so passive scanners,
passive ESPHome proxies and HA's `name.startswith("OD")` discovery check see it on every target.
The name is always exactly 8 characters (`"OD"` + 6 upper-case hex), so the PDU is exactly full;
a build-time assert in `targets/nordic-zephyr/src/opendisplay_ble.c` and the shared constants in
`od_advert.h` (`OD_ADVERT_AD_*`, host-tested) hold the arithmetic. Other advertising sets are
unaffected: Zephyr runs one legacy advertiser and no FindMy/FMDN set; BG22's FindMy "A" and FMDN
"G" sets (`od_hal_adv2.c`) are separate sets with their own payloads, and the ESP32 has no second
set. A second MSD element with the same company id would replace the first in bleak/HA's
per-company dictionary, so none is added anywhere.

Changing the local name was rejected as a signal: on ESP32, BG22 and the 2.x fleet any longer
name overflows the full PDU (ESP32 then drops the name, BG22 truncates it), and HA matches on the
`OD` prefix (`config_flow.py:82-87`).

### 5.4 Connection lifetime

Allow one application connection. Bind callbacks, access and session state to the connection instance. Ignore stale work after handle reuse. The accepted writer retains an independent identity and owns its record through quiescence. It cannot reopen a retired link.

## 6. Command gating

The following table applies outside a claim reservation. During admission, installation, cleanup and uncertain storage, enforce the stronger [R13 exclusion rules](BLE_CLAIM_SEC2_SPEC.md#admission-barrier-and-key-generation) across all origins before touching shared resources. Only claim-owned work, its installation authentication and permitted status reads can proceed. Config changes, panel jobs, scripts and firmware updates cannot interleave.

U is unclaimed, C/no is claimed without a live session, C/s is claimed with a live session and L is locked. Open means plaintext. FE means SESSION_REQUIRED `[00][cmd_lo][FE]`. Sealed requires authenticated dispatch under § 9. Additional claim traffic is plaintext under R13, confined to BLE and refused on an owned or locked device.

| Opcode | Name | U | C/no | C/s | L | Notes |
|---|---|---|---|---|---|---|
| 0x000F | REBOOT | open | FE | sealed | FE | |
| 0x0040 | CONFIG_READ | open | FE | sealed | FE | A claimed device's config is readable only in a session, and that read is complete (§ 10.3) |
| 0x0041 | CONFIG_WRITE | open; secret → NACK 0x10 | FE | sealed; key must be 0 or K_dev, else 0x11; reset pin sticky (§ 10.6) | FE | CONFIG_WRITE BUSY 0x01 (`v3/decisions`) applies unchanged |
| 0x0042 | CONFIG_CHUNK | as 0x0041 (checked at the last chunk) | FE | sealed | FE | |
| 0x0043 | FIRMWARE_VERSION | open | open | **plaintext** | open | unchanged |
| 0x0044 | READ_MSD | open | open | **plaintext** | open | public by design: exactly the 16 advertised MSD bytes, nothing more (rule 5) |
| 0x0045 | CONFIG_CLEAR | open | FE | sealed | FE | preserves 0x27's reset-pin fields and the claim evidence (§ 10.6); never touches OS2K/OS2S |
| 0x0046 | READ_IDENT | open | open | **plaintext** | open | SEC bits (§ 5.2) |
| 0x0047..0x004D | FLASH_* / ACTION_* | open | FE | sealed | FE | image store and actions can put pixels on the panel |
| 0x0050 | AUTHENTICATE (v1) | `[00][50][03]` NOT_CONFIG | `[00][50][05]` V2_REQUIRED | `[00][50][05]` (plaintext; no teardown) | `[00][50][05]` | the v1 machine is deleted |
| 0x0051 | ENTER_DFU | **FC** CLAIM_FIRST, and every DFU transport is refused, except in the update window of BG22 and Telink (§ 6.1) | FE | sealed | FE | |
| 0x0052 | POWER_OFF | open | FE | sealed | FE | |
| 0x0053 | DEEP_SLEEP | open | FE | sealed | FE | ESP32 returns BUSY (`FF 53 0C`) for both short and extended requests while claim history or unresolved storage requires the clock. The device stays awake and leaves the sleep cycle unchanged. |
| 0x0054 | SEC_STATUS | open | open | **plaintext** | open | |
| 0x0056 | SEC_AUTH | NOT_CLAIMED | open (handshake) | open; a HELLO tears the live session down (§ 9.6) | LOCKED | BLE only |
| 0x0057 | SEC_KEY | NOT_CLAIMED (4-byte error) | FE | sealed | FE | rotation / unclaim, BLE only |
| 0x0070..0x0072 | DIRECT_WRITE_* | open | FE | sealed | FE | |
| 0x0073 | LED_ACTIVATE | open | FE | sealed | FE | |
| 0x0075 | LED_STOP | open | FE | sealed | FE | |
| 0x0076 | PARTIAL_WRITE_START | open | FE | sealed | FE | |
| 0x0077 | BUZZER | open | FE | sealed | FE | |
| 0x0080..0x0082 | PIPE_WRITE_* | open | FE | sealed | FE | |
| 0x0083 | NFC_ENDPOINT | open | FE | sealed | FE | not needed for setup |
| 0x0084 | SPI_RAW | open | FE | sealed | FE | can drive the panel directly |
| 0x0085 | DRIVE_WRITE_START | open | FE | sealed | FE | |
| any other | unknown | unknown-opcode behaviour (Unified: no reply) | FE | sealed, then unknown-opcode behaviour | FE | the gate runs before routing, so an unknown opcode cannot be used to probe |
| LAN | — | § 12 | § 12 | § 12 | WiFi not started | |

1. The **plaintext set** on a claimed device is exactly {0x0043, 0x0044, 0x0046, the 0x0050
   refusal, 0x0054, the R13 claim opcode, 0x0056}. These are always sent and answered in
   plaintext, even inside a session. A client MUST NOT seal them. The device parses a frame for
   one of these opcodes as plaintext whatever it looks like (§ 9.5 rule 1): a sealed-looking
   one is malformed plaintext and gets that opcode's own malformed answer, never FE and never an
   open. So there is no second encoding of the same command.
2. A device MUST NOT execute any part of a gated handler before the frame's tag has verified.
   That includes partial parsing with side effects, such as arming a flash PRELOAD.
3. A claimed device answers FE, never a NACK or silence, to a plaintext gated command, so that a
   client always learns "session required" in one shape.

4. **Repeated FE closes the link** (measured, revision 4). A run of consecutive FE answers on one
   BLE connection ends that connection:

   | Target | Run that closes | How |
   |---|---|---|
   | efr32bg22-slc | 3 | the third gated command is refused and the link closed at once (`OD_AUTH_ABUSE_LIMIT`); the third FE may not arrive |
   | esp32-idf | 10 | the tenth FE is sent, then the link drops within 500 ms (`OD_AUTH_ABUSE_THRESHOLD`, `OD_AUTH_ABUSE_FLUSH_MS`); on the bench the link went at the eleventh command |
   | nordic-zephyr | none | no auth-abuse drop |

   Any answered command (ACK or handler NACK) and a completed SEC_AUTH reset the run. Plaintext-set
   commands neither reset nor advance it; LAN traffic never counts. **What a client concludes:** a
   disconnect right after one or more FE answers means "this peer kept sending gated commands
   without a session". It is not a crash, not a lost key and not evidence about the device's
   state, so a client deletes nothing (§ 8.8). It reconnects and runs SEC_AUTH **before** any
   gated command. A client MUST NOT send more than two gated commands without a session.
5. **Advertised data is public** (maintainer decision, revision 4). Everything the device
   broadcasts in its advertisement can be read by anyone in range without connecting. Answering
   the same bytes over a connection without a session therefore discloses nothing, and lets a
   client or HA read a claimed device's sensor values without its key. So READ_MSD (0x0044), and
   any future opcode that returns **only** advertised data, is in the plaintext set. Such an
   opcode MUST NOT return anything beyond the advertisement. READ_MSD returns exactly the 16-byte
   MSD that is (or is about to be) on air, on every target:
   - company id (2 B);
   - `dynamic[11]`: config-owned sensor bytes (buttons, touch, SHT40, BQ27220 fuel gauge);
   - temperature (1 B);
   - battery (1 B, with bit 8 in the status byte);
   - status bits: REBOOT, CONNECTION_REQUESTED, ENCRYPTION_ENABLED (claimed or LOCKED), and the loop counter.

   On Nordic the reply is the staging copy, which may be one update newer than the copy on air.
   What this costs: a claimed device's sensor values and battery are public, which they already
   were over the air (§ 1.4).

### 6.1 DFU (claimed devices, and BG22 and Telink just after power-on)

- **Claimed device**: DFU is reachable only after a **sealed** ENTER_DFU, as before.
  - esp32-idf SMP then stays unlocked for **any peer until reboot**
    (`targets/esp32-idf/src/od_smp.cpp`, `od_smp_unlock`).
  - nordic-zephyr SMP is unlocked for **any peer, for one session** (maintainer, 2026-11-15,
    revising Q6 for Nordic: review H3 option (b)). ENTER_DFU drops the link that sent it, so
    the unlock covers the next connection. It ends when that link closes, or after 120 s if no
    link opens. An open session is never cut. `targets/nordic-zephyr/src/od_smp_lock.h`.
  - efr32bg22-slc reboots into the Gecko AppLoader, which accepts any peer and any unsigned GBL.
  - telink-tlsr opens its updater for the link and the session that sent ENTER_DFU.
  - No connection binding (maintainer Q6 = (a)), and no time limit on ESP32 and BG22.
    Residual: § 1.4.
- **Unclaimed device, including during enrollment** (revision 6, maintainer decision): **no
  update over the air**, except in the update window below. One predicate,
  `od_sec2_dfu_needs_unlock()`, is true in every security state, and only ENTER_DFU unlocks.
  An unclaimed device refuses it:
  - ENTER_DFU in normal mode answers `[FF][51][FC]` CLAIM_FIRST (§ 3.4) and the handler does
    not run. During enrollment enforce the reservation first.
  - esp32-idf refuses every SMP request (`RC_DENIED`);
  - nordic-zephyr MCUboot builds unregister the SMP service before advertising starts, so it
    is never in the GATT table of an unclaimed device;
  - the nRF52840 composition without MCUboot (Adafruit bootloader) does not reboot into the
    serial bootloader on ENTER_DFU. The bootloader stays reachable by double-tapping reset,
    which is physical access (§ 1.4);
  - efr32bg22-slc does not enter the AppLoader on ENTER_DFU;
  - telink-tlsr refuses every updater operation except STATUS.

  A client that gets CLAIM_FIRST tells the user that the display must be claimed before it can
  be updated, and offers the claim (§ 13). On BG22 and Telink, taking the battery out and
  updating within 10 minutes works too. A LOCKED device answers FE and is updated after a
  factory reset and a claim, or by wire.
- **Update window, BG22 and Telink only.** An unclaimed device takes a plaintext ENTER_DFU until
  10 min after power-on. During that time anyone in range can install firmware on it.
  - Only a reset cause of power-on alone opens it. A software, watchdog, lockup or pin reset and
    a wake from sleep do not, nor does a reconnect. BG22 reports a brown-out separately, and it
    does not open the window. Telink cannot tell one from a power-on. On both, a supply that
    drops far enough looks like a new battery, so OS2S counts the windows: after seven there is
    none until a factory reset.
  - It opens with the write that ends the boot count (§ 7.2), normally at T_CLEAR (10 s), and
    that write counts it. If it fails, the window stays shut, as it does with the power-cycle
    pattern turned off in the config.
  - An accepted claim START shuts it for the rest of the boot. LOCKED, undecided ownership and
    pending erasure (PURGE) keep it shut.
  - efr32bg22-slc enters the AppLoader, which has no time limit of its own.
  - telink-tlsr opens its updater for that link. BEGIN and INSTALL are refused from 15 min after
    power-on, so an update that started in time can finish. A verified image that was not
    installed is dropped when the link closes.
- **BG22, the health-forced AppLoader entry** (revision 6). The firmware enters the AppLoader
  by itself when it judges that the running image cannot serve GATT (`shared/core/od_health.h`:
  a stack heap failure on a link without ATT, or three consecutive links of at least 8 s without
  ATT). A peer produces the second by connecting and staying silent, and the AppLoader takes
  any unsigned image from any peer. So the entry is open **only while the running image is
  unproven**: it has never served a GATT write since it was installed. The first write a peer
  sends to the OpenDisplay characteristic stores a "proven" marker (one NVM3 object holding an
  id of the image's version and build strings, so an update starts unproven again), and from
  then on the verdict is never acted on, on a claimed and an unclaimed device alike. The
  opt-in power-cycle escape (`OD_HEALTH_UPDATE_PATTERN_SHORT_BOOTS`, off in every build)
  follows the same rule. What remains: § 1.4.
- No firmware signing in 3.0 (maintainer Q5 = (a)).

## 7. Physical reset and setup

### 7.1 Entry

Provision a drawable panel before selection. After factory reset, evaluate durable evidence and return to unclaimed setup. Only an explicit START may draw a challenge. There is no power-cycle claim gesture, hold-to-accept step, automatic claim window or claim reboot.

### 7.2 Counting boots for physical reset

Use the existing boot counter only for the physical reset policy. Preserve timing during slow refresh. The counter never starts a claim.

**What counts as a power-cycle.** A boot counts only if its reset cause is one of:
- power-on;
- the external reset pin;
- brown-out, but only on hardware that cannot tell brown-out from power-on.

Everything else does not count. In particular, a remote peer cannot cause a counted boot,
except by inducing a brown-out (§ 1.4).

| Target | Counted | Not counted |
|---|---|---|
| esp32-idf (`esp_reset_reason()`) | `ESP_RST_POWERON` (also the EN/CHIP_PU button on ESP32 parts), `ESP_RST_EXT` | `ESP_RST_BROWNOUT`, `ESP_RST_SW`, `ESP_RST_PANIC`, `ESP_RST_INT_WDT`, `ESP_RST_TASK_WDT`, `ESP_RST_WDT`, `ESP_RST_DEEPSLEEP`, `ESP_RST_SDIO`, `ESP_RST_USB`, `ESP_RST_JTAG`, unknown |
| nordic-zephyr nRF52840 (`hwinfo_get_reset_cause()`) | no flag set (power-on **or** brown-out: RESETREAS cannot separate them), `RESET_PIN` | `RESET_SOFTWARE`, `RESET_WATCHDOG`, `RESET_CPU_LOCKUP`, `RESET_LOW_POWER_WAKE` (System OFF wake, by pin or otherwise), `RESET_DEBUG`, any other flag |
| nordic-zephyr nRF54L15 / LM20A | `RESET_POR` if the driver reports it, `RESET_PIN` | as nRF52840; `RESET_BROWNOUT` if reported separately. **To be verified per SoC (§ 19)** |
| efr32bg22-slc (`RMU_ResetCauseGet()` / EMU reset cause) | POR, PIN | AVDD/DVDD/DEC brown-out, SYSREQ (software), WDOG, LOCKUP, EM4 wake, any other |

**Algorithm** (one 16-byte OS2S record; at most two small writes per counted boot):

```
constants  T_ARM = 2 000 ms uptime, T_CLEAR = 10 000 ms uptime

k = OS2S.short_boots: the consecutive previous counted boots that lived 2-10 s

at boot, every state (UNCLAIMED, CLAIMED, LOCKED):
   if cause is counted:
       if k >= 4 and the pattern is on:      # five quick power-cycles (§ 7.10; off: § 7.10.1)
           factory reset
       at uptime T_ARM:   write short_boots = k + 1
       at uptime T_CLEAR: write short_boots = 0
   else:
       if k != 0: write short_boots = 0      # any other reset breaks the sequence

   a 0 that the store refuses is written again at T_CLEAR, then each time a little later

before deep sleep / System OFF / EM4 / power-off / planned reboot, while armed:
   write short_boots = 0 first               # the on-period ends here

before the panel powers up, if k != 0 and that 0 is not stored, where brown-outs count:
   write short_boots = 0 first               # own pictures wait until T_CLEAR: somebody asked for it
   if that fails, the panel stays off        # for an hour; until T_CLEAR if k + 1 was not stored
```

### 7.8 Setup and reset displays

Keep reset and provisioning content free of secrets. Only the authorized claim renderer may draw fresh digits. Isolate challenge pixels from other content and readback. A stale e-paper image cannot revive a retired code.

#### 7.8.1 The setup/recovery URL (revision 5, normative; decision F)

The QR on the SETUP and RESET screens is **frozen forever** in every device that is never
updated. So its grammar is designed for longevity:

- **One entry point** for every firmware-generated QR code: `https://opendisplay.org/l/`. The
  path names no behaviour; the kind is a field.
- An explicit **format version** `f` is the first field. It is the URL format's version, not the
  firmware's.
- **Append-only, named fields**, and a page ignores fields it does not know.
- **Numbers only**: no config-supplied text ever enters the URL (review A1).
- Short: worst case 83 bytes, QR version 6, ECC level M.

**Why `/l/` and not a new path.** `/l/` is already a frozen contract: every 2.x and 3.0 normal boot
screen links to `https://opendisplay.org/l/?<payload>`, where `<payload>` is the base64url (no
padding) of a 23-byte record (`od_boot_payload_build()`: tag type 2 B BE, device id 3 B, key
16 B, manufacturer id 2 B BE; 31 characters). The website must serve `/l/` for those devices for
as long as they exist, so a second path would be a second contract to keep alive forever for the
same job ("a firmware QR was scanned; identify the device and start the right flow"). The two
grammars cannot be confused: a legacy query is one 31-character base64url token with no `=`;
the setup grammar's first field is `f=<digits>`. `/s/` (revision 2) never shipped on any device
and is withdrawn. The normal boot screen keeps the legacy payload byte for byte (it is what 2.x
showed, and it carries the key when SHOW_KEY_ON_SCREEN is set, § 10.7, which the setup grammar
never does).

**Grammar (format 1)**

```
url      = "https://opendisplay.org/l/?" "f=1" "&k=" kind "&i=" id "&t=" target "&v=" fw
           [ "&b=" index ] [ "&d=" index ] [ "&p=" index ]
kind     = "1"        ; SETUP screen (provisioning)
         / "2"        ; RESET screen (factory reset, then provisioning)
id       = 6 HEXUP    ; od_boot_app_device_id24(): the suffix of the advertised name "OD1A2B3C"
target   = 1*2DIGIT   ; READ_IDENT fw_target, 1..99: 1 ESP32, 2 NRF54, 3 SILABS, 4 NRF52811,
                      ;   5 NRF52840; the field is omitted for a value outside 1..99
fw       = dec "." dec "." dec        ; firmware major.minor.patch, each 0..255
index    = 1*4DIGIT   ; 1..9999, decimal, no leading zero
b        = ManufacturerData.simple_config_driver_index   (no 0x02 packet, 0, or > 9999: omitted)
d        = ManufacturerData.simple_config_display_index  (0 or > 9999: omitted)
p        = ManufacturerData.simple_config_power_index    (0 or > 9999: omitted)
dec      = "0" / %x31-39 *2DIGIT ; no leading zeros
HEXUP    = DIGIT / %x41-46
```

The firmware emits the fields in exactly this order, so the string is deterministic. Builder:
`od_setup_url_build()` (`shared/core/od_boot_payload.c`), host vectors in
`tests/host/boot_payload_test.c`.

**Byte budget.** Prefix 27 + `f=1` 3 + `&k=2` 4 + `&i=FFFFFF` 9 + `&t=99` 5 + `&v=255.255.255` 14
+ 3 × `&b=9999` 21 = **83 bytes**, the revision 4 bound. QR version 6 at ECC M holds 106 bytes in
byte mode; the renderer hard-codes version 6 / ECC M. Version 6 + a 4-module quiet zone is 49
modules: 4 px/module on a 200 × 200 1.54in panel (196 px), 3 px on 152 × 152 (147 px), 2 px on a
128-px-wide 2.9in (98 px). The smallest supported panel (1.54in, 152 × 152 or 200 × 200) is
covered with 23 bytes of capacity to spare for appended fields.

**Test vectors** (also in `tests/host/boot_payload_test.c`):

| # | Inputs | URL | Bytes |
|---|---|---|---|
| U1 | SETUP, id 0x1A2B3C, t 3, 3.0.0, b 16, d 10, p 2 | `https://opendisplay.org/l/?f=1&k=1&i=1A2B3C&t=3&v=3.0.0&b=16&d=10&p=2` | 69 |
| U2 | RESET, id 0x00ABCD, t 1, 3.0.0, no 0x02 packet | `https://opendisplay.org/l/?f=1&k=2&i=00ABCD&t=1&v=3.0.0` | 55 |
| U3 | RESET, id 0xFFFFFF, t 99, 255.255.255, b = d = p = 9999 (worst case) | `https://opendisplay.org/l/?f=1&k=2&i=FFFFFF&t=99&v=255.255.255&b=9999&d=9999&p=9999` | 83 |
| U4 | SETUP, id 0x000001, t 5, 3.1.12, b 10000, d 0, p 7 | `https://opendisplay.org/l/?f=1&k=1&i=000001&t=5&v=3.1.12&p=7` | 60 |

**Evolution rules** (normative for firmware and website):
1. `f`, `k` and `i` are the **core**: their names, position (`f` first) and meaning are the same
   in every format version. A new kind gets the next number; a number is never reused.
2. A new optional field is **appended** after the existing ones with a new letter. A letter is
   never reused or redefined. Appending does not change `f`.
3. `f` is incremented only for a change an old page would misread (a changed meaning of a
   non-core field). Firmware never emits a URL above 83 bytes worst case without a QR version
   change that every supported panel can draw.

**Rules for the `/l/` page** (website; review § 5 phishing advice):
1. **Dispatch.** The query's first field is `f=<1-3 digits>` → setup grammar. Otherwise the
   legacy device link: today's 23-byte payload decoding, unchanged.
2. **Known format (`f=1`).** Parse every field strictly: `k` ∈ {1, 2}; `i` exactly 6 hex digits;
   `t`, `b`, `d`, `p` decimal in range; `v` three decimal integers 0..255. An optional field that
   fails its check is ignored (as if absent); a bad `i` or `k` → rule 3's generic flow. Ignore
   unknown fields; when a field repeats, the first occurrence wins. Render values as text, never
   as HTML.
3. **Unknown format (`f` ≥ 2, or not 1-3 digits).** Use only the core: `k` (an unknown kind is
   treated as 1) and `i` (if it is 6 hex digits). Preselect nothing. Say: *"This display shows a
   newer setup code than this page knows. You can still set it up."* and start the generic setup
   wizard, filtered to the name `OD<i>` when `i` is valid.
4. **Never ask for a secret on this page.** WiFi passwords and FindMy keys are entered only in
   the wizard, after a successful claim, inside the session (§ 13.1).
5. Show the board, display and power option that will be preselected (`b`, `d`, `p`), by name,
   and ask the user to confirm them before anything is written. A crafted link on the genuine
   domain could otherwise preselect a wrong drive recipe.

6. Confirm the genuine setup origin. Only use a newly refreshed challenge on the selected display.

7. No analytics or third-party requests that would leak the id. The page works from the query
   string alone.
8. `k=2` (RESET): say *"This display was reset to factory settings. Its settings and key were
   erased."* and run the same wizard as `k=1` (§ 15, recovery is setup).
9. For `v` < 3: explain that 2.x firmware has no setup screen and link to the normal toolbox.

### 7.10 Factory reset

The configured reset pin and enabled five-cycle pattern retain the [factory reset procedure](FACTORY_RESET.md). Four qualifying short boots followed by a fifth counted boot trigger the pattern. A reset request after FINISH acceptance waits for writer quiescence and ownership resolution. An existing durable reset marker has boot precedence.

#### 7.10.1 Pattern control

The pattern is enabled by default where supported. SecurityConfig bit 6 NO_RESET_PATTERN disables it except on LOCKED devices. A claimed owner disabling it without a reset pin must be warned that lost-key recovery may require wired erasure. Hardware power instability can trigger destructive reset.

## 8. BLE claim and ownership

ESP32, Nordic, BG22 and Telink builds enable BLE claiming by default. To disable new claims while keeping owner login and recovery, pass `-DOD_CAP_BLE_CLAIM_V2=OFF` to ESP-IDF, BG22 CMake or Telink `build.sh`, or `-Dzephyr_OD_CAP_BLE_CLAIM_V2=OFF` to Nordic sysbuild. Direct CMake invocations retain cached settings, including OFF from earlier builds. To enable claiming there, pass the same option with `=ON`. The BG22 wrapper always sets it to ON. The Telink wrapper defaults to ON on each invocation. Look for `od: R13 BLE claiming ON` or `OFF` during CMake configuration.

Follow [Revision 13](BLE_CLAIM_SEC2_SPEC.md) for the complete four-exchange flow. START returns READY with the display share. SUBMIT carries the host share and confirmation. A correct proof allows the host to verify the device and stage the derived candidate durably. Only then send the unchanged SEC_AUTH HELLO, require INSTALL in the reply and complete FINISH. No owner key is transmitted during enrollment.

Use one [180-second deadline](BLE_CLAIM_SEC2_SPEC.md#single-claim-deadline) on each endpoint, from selection on the host and admission on the device. Two inline corrections share the original time and code with fresh shares. No phase timer, extension or automatic retry. Cleanup and an authorized write may outlive the interaction.

### 8.7 Admission and rate limits

Apply the [R13 admission and cooldown policy](BLE_CLAIM_SEC2_SPEC.md#limits-outside-the-claim-timer) independently of the ordinary SEC_AUTH ring. Count ordinary well-formed HELLOs including BUSY and failed authentication proofs. Refuse when ten counted events remain in the rolling 60,000 ms window. RATE_LIMITED precedes BUSY and does not count. Only the single admitted installation handshake bypasses ordinary HELLO admission. Never clear ordinary history for a claim.

### 8.8 Client key retention

Use [atomic host staging, promotion and recovery](BLE_CLAIM_SEC2_SPEC.md#host-recovery-with-one-atomic-save). Preserve uncertain credentials from invocation of the FINISH write. Never resend installation FINISH. Use ordinary authentication with INSTALL clear on reconnect. Never delete a key based on plaintext status, refusal or silence.

## 9. Session establishment and records — `CMD_SEC_AUTH` 0x0056

### 9.1 Decision: device key + fresh ECDH (forward secrecy)

Session keys are derived from K_dev **and** a fresh ephemeral-ephemeral ECDH, not from K_dev and
nonces alone. The reasons:
- **Forward secrecy against X (G3).** A stolen HA backup or a later client compromise must not
  decrypt recordings of every past session, which v1 allowed (review W8).
- **No offline guessing for an unauthenticated peer (G6).** The client proves first (§ 9.3), so
  the device reveals nothing that depends on K_dev until the client has proven it knows K_dev.

### 9.2 Messages

| Sub | Direction | Body | Len |
|---|---|---|---|
| 0x01 HELLO | H->D | `[ver=0x02][legacy_ceiling:1][Qc:64][Nc:16]` | 82 |
| 0x01 HELLO reply | D->H | `[dflags:1][Qd:64][Nd:16]` | 81 |
| 0x02 FINISH | H->D | `[tag_c:16]` | 16 |
| 0x02 FINISH reply | D->H | `[tag_d:16][timeout_s:2 LE]` | 18 |

Updated hosts send 86 for legacy_ceiling. Accept 85 through 244 inclusive and discard the value after validation.

### 9.3 Computations

```
HELLO (client):   dc, Qc <- fresh; Nc <- RAND(16)
HELLO (device):   ordinary login: claimed? else NOT_CLAIMED (LOCKED -> LOCKED). rate limit (§ 8.7).
                  tear down any live session (§ 9.6)
                  validate Qc -> BAD_POINT
                  dd, Qd <- fresh; Nd <- RAND(16)
                  Z  = ECDH(dd, Qc); destroy dd
                  Ta = "OD2/auth" || 0x02 || dflags || uid || Qc || Qd || Nc || Nd     (178 B)
                  PRK = CMAC(K_ext, Z)
                  precompute exp_c = KDF(PRK, "OD2/auth-c", Ta), tag_d = KDF(PRK, "OD2/auth-d", Ta),
                  k_h2d, k_d2h, sid; keep only these (not Qc/Qd/Z/PRK)
                  reply [dflags][Qd][Nd]
HELLO reply (client): Z = ECDH(dc, Qd); destroy dc; uid = the STORED uid for this key;
                  dflags = the byte just received
                  same Ta, PRK (K_ext from the stored K_dev), tag_c = KDF(PRK, "OD2/auth-c", Ta)
                  send FINISH
FINISH (device):  equal(tag_c, exp_c) else AUTH_FAILED (counts in the rate limiter; discard)
                  session OPEN: install k_h2d, k_d2h in HAL slots; tx_ctr = rx_last = 0
                  reply [tag_d][timeout_s]
FINISH reply (client): equal(tag_d, KDF(PRK, "OD2/auth-d", Ta)) else "device failed mutual
                  authentication" (wrong device or attacker): disconnect, keep every key (§ 8.8)
```

For installation only, substitute the provisional owner candidate for the stored credential, require the authenticated INSTALL bit and use the pinned READY UID. Apply [R13 FINISH ordering](BLE_CLAIM_SEC2_SPEC.md#finish-ordering-and-crash-safety) in place of immediate session opening. Only the authorized provisional handshake can run on an eligible unclaimed display. Consume client authorization once. After acceptance retire pending HELLO expiry, preserve the private session material and let the accepted writer settle even on expiry or disconnect. Activate and release the server proof only on timely exact durable authorization. A partial or ambiguous reply never authorizes retransmission.

For every HELLO the client validates Qd before ECDH. Ordinary login requires INSTALL clear. Use the saved credential and stored UID. The two directional proofs authenticate the same transcript. Disconnect on proof failure and retain candidate keys. The four-byte frame prefix and legacy receive ceiling are specified in [R13 framing](BLE_CLAIM_SEC2_SPEC.md#remove-the-fragmentation-machinery).

The device proves second. An attacker who connects and sends HELLO learns only Qd and Nd, which
do not depend on K_dev.

An attacker who **impersonates a device** to a real client learns tag_c. That is a function of
K_ext and of an ECDH secret the attacker shares, so it allows an offline guess of a weak key at a
few AES operations per guess. Claimed keys are 128-bit random and cannot be guessed. Migrated
legacy keys may be weak (§ 10.5, residual R4), which is why clients rotate them by default.

Apply § 3.4 refusals and § 8.7 rate limits. For a pending authentication exchange, apply these additional rules.
- FINISH without a pending HELLO → BAD_STATE;
- FINISH more than 30 s after the HELLO reply → EXPIRED.

### 9.4 Sealed record format

Keys: `k_h2d` and `k_d2h`, different for every session and direction. Counters: 32-bit, one per
direction. The first sealed frame of a session in each direction uses counter **1**.

```
nonce13(dir, ctr) = dir:1 || ctr:4 LE || 0x00 * 8           dir = 0x48 'H' (host->device), 0x44 'D'

H->D sealed frame:
   [cmd_hi][cmd_lo][ctr:4 LE][C][T:12]
   C||T = CCM(k_h2d, nonce13('H', ctr), a = 0x02 || cmd_hi || cmd_lo, p = command payload)

D->H sealed frame:
   [0xE5][ctr:4 LE][C][T:12]
   C||T = CCM(k_d2h, nonce13('D', ctr), a = 0x02 || 0xE5, p = the complete plaintext response
          frame [status][cmd_echo][data...] as it would have been sent without a session)
```

- **What each frame authenticates:**
  - the opcode (AAD, H->D), or the whole response including its status and echo (plaintext,
    D->H);
  - the exact payload length (CCM encodes it in its first block B0, so v1's inner `[len:1]` byte
    is dropped);
  - the direction (a separate key, plus the `dir` nonce byte);
  - the counter (nonce);
  - the session (keys are unique per handshake);
  - the protocol version (AAD byte 0x02).
- `0xE5` is a status value no response uses: 0x00 ACK, 0xFF NACK, 0xFE auth required, and BG22's
  defective 0x01. On a connection with a live session, every device->host frame is either sealed
  (first byte 0xE5) or one of the plaintext frames of § 9.5.
- **Empty payloads are legal** (CCM with zero-length plaintext). For example, a sealed
  CONFIG_READ request is `[00][40][ctr:4][T:12]`, 18 bytes. The HAL accepts an empty plaintext
  (`shared/hal/od_hal_crypto.h`).
- **Tag length 12 bytes (96 bits).** The forgery probability is 2⁻⁹⁶ per attempt. A session is
  torn down after 3 bad tags, so an online forger's total success probability is about 2⁻⁹⁴·⁴.
  96 bits keeps the existing HAL slot policy (`OD_HAL_CRYPTO_TAG_LEN 12`).
- **Overhead**: H->D 2 + 4 + 12 = 18 bytes; D->H 1 + 4 + 12 = 17 bytes (v1: 29). The largest
  sealed payload in one 253-byte frame is 235 bytes H->D, and a 236-byte plaintext response D->H.
  The header's encrypted chunk budget of 154 bytes may be raised to 230 under SEC2; until the
  header says so, clients keep 154.
- **MTU**: sealed frames are not fragmented. A sealed frame needs `len + 3 <= ATT MTU`, exactly as for any ATT notification. Check each command separately.

- **Response binding (review A17) is not adopted.** Reasons include the following.
  - PIPE keeps many frames outstanding, and SACKs answer sets of them, so "the request this
    answers" is ill-defined;
  - a trial decryption against two candidate bindings would complicate strike counting;
  - per-handshake keys separate connections, and inside a session one ATT
    bearer, a strictly increasing device counter and the authenticated cmd echo order the
    responses.

### 9.5 Receive rules, counters, retries

**Counter range (A14).** Usable values are 1 .. 0xFFFFFFFE. A receiver rejects 0 and 0xFFFFFFFF.
A sender that has used 0xFFFFFFFE seals nothing more: the device tears the session down, and the
client runs a new HELLO.

**Device: counter consumption.** A device counter value is consumed when a frame is sealed. A
sealed frame that is then dropped (TXQ full, a deferred outcome that never runs) is lost. The
device never seals different content under a counter it has used. Clients tolerate gaps.

**Device (host->device):**

1. If the opcode is in the plaintext set (§ 6 rule 1), process the frame as plaintext. A frame
   for such an opcode that is long enough to be sealed is still parsed as plaintext.
2. Otherwise, with no live session: FE.
3. With a live session, a gated frame shorter than 18 bytes cannot be a sealed record. It gets
   the sealed NACK `[FF][cmd_lo][0xF1]` (`OD_SEC_ERR_RECORD`, provisional), not FE, because the
   session exists, and it counts nothing.
4. Counter check **before** decrypt, with `od_nonce_window` semantics unchanged: accept a counter
   greater than rx_last, or one within the 256-entry backward window that has not been seen yet.
   Reject 0 and 0xFFFFFFFF. A rejected counter gets the sealed NACK `[FF][cmd_lo][0xF2]` (REPLAY)
   and does not count as a strike, per the lossy-link rule of `od_session.h`. The backward window
   exists because write-without-response frames can arrive out of order across retries.
5. CCM decrypt-and-verify. On failure: the sealed NACK `[FF][cmd_lo][0xF3]` (INTEGRITY), and
   strike + 1. At 3 strikes the session is torn down (§ 9.6): **the third failure's F3 is still
   sealed and sent under the session, and the teardown follows it**; the next frame gets FE. The
   plaintext of a failed frame is never read.
5b. **A crypto-engine fault** (the HAL returns an error that is not a tag mismatch, or the
   plaintext does not fit): the sealed `[FF][cmd_lo][0x00]`. It counts no strike, and the counter
   is not committed, so the client may retry the identical frame. A no-ack frame stays silent.
   The crypto HAL contract (`shared/hal/od_hal_crypto.h`): the plaintext and ciphertext buffers
   are **never NULL**, also for an empty plaintext. A NULL buffer is refused before the backend
   on every target (BG22 PSA returned an error for a tag-only CCM decrypt with NULL on hardware).
6. Only after the tag has verified: commit the counter to the window, then dispatch (and apply
   the reservation rules, § 6).

**No-ack frames (A6).** Write-without-response exists on every target:
- `targets/esp32-idf/src/od_ble_nimble.cpp:363,380`;
- `targets/nordic-zephyr/src/opendisplay_ble.c:572`;
- `targets/efr32bg22-slc/opendisplay_ble.c:1696`.

Some frames get no response even in plaintext:
- SPI_RAW DATA_NOACK;
- PIPE DATA 0x0081 between SACKs;
- the fire-and-forget DEEP_SLEEP;
- direct-write data frames on targets that do not ack each one.

For such frames the device sends **no** sealed NACK of any kind:
- REPLAY is silent (as today's PIPE rule in `od_gate.c`);
- INTEGRITY is silent but still counts a strike;
- RECORD is silent.

The third strike tears the session down, and the next frame gets FE. The transfer's own
completion check (SACK, END) tells the client what arrived.

**Client (device->host)**, while a session is live:

1. First byte 0xE5 and length ≥ 17: the counter must be **strictly greater** than the last
   accepted device counter. The device emits in order on one ATT bearer, so a gap is allowed but
   a repeat or decrease is not. Decrypt and verify. On failure, discard the frame and count it;
   after 3 failures, disconnect. Then parse the decrypted plaintext exactly like an unencrypted
   response.
2. Exactly `[0x00][cmd_lo][0xFE]` (3 bytes): **session gone** (expired, torn down, device
   rebooted). Drop the session state (§ 9.7).
3. A plaintext response to an opcode of the plaintext set (§ 6 rule 1) that the client sent:
   accept it as plaintext. It is unauthenticated by design and must not be trusted for security.
4. A 4-byte `[FF][cmd_lo][sub][err]` to a SEC opcode the client sent: accept it, as advisory
   (§ 8.8).
5. **Anything else is discarded.** This replaces py-opendisplay's "any notification < 31 bytes is
   plaintext" rule (review W7).

The sealed NACK codes 0xF1..0xF3 travel inside a sealed D->H frame, so a client can trust them.
0xF4 (revision 1's ROTATION_REQUIRED) is **reserved and never sent** (§ 10.5).

**Client retries (A14).**
- A retried command is either the identical sealed bytes or a re-seal under a new counter. A new
  counter is recommended. A client never re-seals different content under a counter it has used.
- **REPLAY (0xF2)** means: a frame with that counter was already accepted, the command may have
  executed, and its response may have been lost.
  - For idempotent commands (reads, a whole config write, an image upload from its START), the
    client re-sends under a new counter.
  - Otherwise it re-reads the state before deciding.

### 9.6 Session lifetime and teardown

- **Lifetime** is absolute, counted from session activation.
  - `timeout_s` = `SecurityConfig.session_timeout_seconds`. On 3.0, **0 means the default
    3600 s** (on 2.x it meant "never"). Values 1..59 are raised to 60.
  - It is snapshotted at session open, and reported in the FINISH reply and in
    SEC_STATUS.
- **Teardown** (device). Teardown releases both HAL slots and zeroes the state. It happens on:
  - a BLE disconnect of the session's connection;
  - reaching the lifetime (checked on every inbound frame, as `od_session_alive` does now);
  - 3 bad tags;
  - a counter that would pass 0xFFFFFFFE in either direction;
  - a HELLO (a new handshake replaces the session immediately; the client asked for it);
  - a successful ROTATE_CONFIRM or UNCLAIM (after the sealed reply is queued, § 11);
  - a factory reset.

  A config save does **not** tear the session down: the key is not in the config record.
- **One connection, one session** (§ 5.4). A session never survives the connection it was made
  on.
- On disconnect, the device MUST also:
  - retire the interaction and clear provisional secrets while preserving accepted storage operations;
  - **drop notifications still queued for that connection** (od_txq), so nothing of an old
    connection can be delivered on a new one.
- **Deep sleep, power-off, reboot**: all RAM state is gone. The client's next connection starts
  with a HELLO. There is no session resumption.

### 9.7 Client rules for reconnects (py-opendisplay#141, opendisplay.org#95)

1. Session state lives in the connection object. On **any** disconnect, the client deletes it
   (keys, counters, sid). That includes the client's own disconnect, a proxy drop, and the device
   going to sleep.
2. On every new connection to a claimed device, the client sends SEC_AUTH HELLO before its first
   gated command. It does not "try the old session first".
3. Before HELLO, the client drains pending notifications. While a handshake is running, it
   accepts only complete values with the expected opcode and sub and discards anything else. A
   failed ordinary login may restart once from HELLO within ordinary limits. Never repeat installation FINISH or automatically resume claim.
4. On SESSION_REQUIRED during a session: delete the session, run one HELLO, then retry the failed
   command **once** if it is idempotent. A mid-stream PIPE or direct-write data frame is not
   retried; the transfer restarts.
5. Proactive renewal: at 90 % of `timeout_s`, between transfers, run HELLO (which replaces the
   session).
6. A client never sends v1 (0x0050 step 1/2) to a device it has ever seen report firmware major
   ≥ 3 or READ_IDENT SEC_V2. It never uses a SEC2 K_dev as a v1 key, except K_v1 after a
   deliberate downgrade.

Every handshake binds both fresh ephemeral keys, both nonces, the uid and dflags. So a reply
from an earlier handshake or connection cannot complete a new one: it fails the tag check with
AUTH_FAILED, instead of producing a confusing "mutual authentication" error on a session that
half-exists.

---

## 10. Key storage, migration and config interaction

### 10.1 The boot decision (normative; fail-closed by construction)

Resolve a durable reset marker before ownership evaluation. Then use the ordered [R13 recovery decision table](BLE_CLAIM_SEC2_SPEC.md#recovery-decision-table) before opening access on boot and on live recheck. Generation rollback locks the device. Repair missing or stale secondary metadata only under R13 ordering. An outstanding writer or an I/O error blocks access. An invalid record after a completed read carries no trusted key or generation.

The two independent sources of evidence besides the key are the SEC2 marker in configuration 0x27 and the OS2S generation floor. A 2.x configuration with encryption disabled has no active key. Clear a stale key on migration. A definitive lock refuses gated operations and ordinary authentication. It leaves only authorized physical recovery. While storage is uncertain do not advise reset.

- Residual (§ 19): two coincident corruptions, such as an older OS2K plus an older OS2S, or
  an old 2.x config plus a missing OS2K, can bring back an older key. That key's holder then
  regains access. Each needs a backend that returns old entries; this is tested by injection.

### 10.2 Config packet 0x27 on 3.0: what is stored and what is read

**At rest (the config record):**

| Device | `encryption_enabled` | `encryption_key` | `reserved[0]` | other fields |
|---|---|---|---|---|
| CLAIMED | 1 | **K_v1**: = K_dev while the origin is LEGACY and the key was never rotated; otherwise `KDF(K_dev, "OD2/v1-compat", uid)` | **0x02** (`OD_SEC27_AT_REST_SEC2`, provisional) | `session_timeout_seconds`, `flags`, `reset_pin` as stored (§ 10.6) |
| UNCLAIMED | 0 | 16 x 0x00 | 0x00 (a written non-zero value is stored as 0x00) | as written |

Why, review A5: if 2.x firmware boots on this config (an owner rollback, or an attacker on the
DFU path), it sees encryption on with K_v1 and fails closed. It does not hand out the WiFi password
and FindMy keys to anyone. A client holding K_dev computes K_v1 and can still talk v1 to a
deliberately downgraded device, after the user clears its pin. A migrated, never
rotated device downgrades to exactly its 2.x state. Whether 2.x parses a 3.0 config at all is
an open compatibility question.

**3.0 code never takes a security decision from these bytes**, except the boot decision of
§ 10.1. The gate, MSD bit 3, the SMP predicate and READ_IDENT all come from the security state.

**Read view (CONFIG_READ, "truthful"):**

| Device | `encryption_enabled` | `encryption_key` | `reserved[0]` |
|---|---|---|---|
| CLAIMED (sealed read; a plaintext read gets FE) | 1 | **K_dev** | 0x00 (the read image is a 2.x-format backup) |
| UNCLAIMED (open read) | 0 | 16 x 0x00 | 0x00 |

On a claimed device the stored config always contains 0x27 (§ 10.1, § 10.3), so the read
only substitutes values in place. WiFi passwords and FindMy keys read as 0 on every device
(§ 10.4). The config CRC is computed over what is returned; a wrong stored one stays wrong.

### 10.3 Config writes: the key field

The key is set **only** through the claim (§ 8) and rotation (§ 11). The 0x27 key field of a
written config must **match**:

| Device | 0x27 in the written config | Result |
|---|---|---|
| CLAIMED | absent | accepted; the stored 0x27 at rest is inserted **immediately before the first packet whose type byte is greater than 0x27, or at the end if there is none** (A18.8) |
| CLAIMED | key all-zero, or key == K_dev | accepted. The key is unchanged. `encryption_enabled` and `reserved[0]` in the blob are **ignored**. Stored at rest per § 10.2; reset pin per § 10.6 |
| CLAIMED | any other non-zero key | **NACK `[FF][41\|42][0x11]` `OD_ERR_CONFIG_KEY_MISMATCH`**, nothing stored |
| UNCLAIMED | `encryption_enabled == 0` and key all-zero | accepted |
| UNCLAIMED | `encryption_enabled != 0` or a non-zero key | **NACK `[FF][41\|42][0x10]` `OD_ERR_CONFIG_SECRET_NEEDS_CLAIM`**, nothing stored (§ 10.4) |

0x10 and 0x11 are CONFIG_WRITE error bytes in namespace 4g, next to `v3/decisions`'
`OD_ERR_CONFIG_WRITE_FAILED 0x00` and `OD_ERR_CONFIG_WRITE_BUSY 0x01`. The NACK frame is
`[0xFF][0x41|0x42][err][0x00]`, the 4-byte 4g shape.

The rule is "must match" rather than "ignored". A silently ignored key leaves a device the user
believes carries the key they wrote, whereas a mismatch is loud. Accepting the all-zero key lets
clients that blank the field write without knowing the key. Accepting an equal key makes
read → edit → write round-trip exactly.

To restore a backup onto a *different* (or re-claimed) device, the client must zero the 0x27 key
and `encryption_enabled` before writing; otherwise it gets 0x10 or 0x11.

`flags` bit 0 (REWRITE_ALLOWED) is **reserved**: the device stores it as sent, returns it as sent,
and gives it no effect. Clients write 0.

`flags` bit 1 **SHOW_KEY_ON_SCREEN** is honoured again (revision 5, decision E; § 10.7):

| Device | A written bit 1 | Stored | Effect |
|---|---|---|---|
| CLAIMED (the write is sealed, so it comes from a session) | 0 or 1 | as sent | 1: the normal boot screen shows K_dev (§ 10.7) |
| UNCLAIMED (open write before claim) | 1 | **0** | none: there is no key to show, and an open writer must not pre-arm a key display for the device's future owner |
| a 0x27 that a claimed write omits (inserted at rest, above) | — | the stored value | unchanged |

- The bit is part of 0x27 and is changed only by a config write. It is **not** sticky like the
  reset pin (§ 10.6): CONFIG_CLEAR on a claimed device keeps the stored 0x27, and with it the bit.
- The default is 0. Factory-embedded configs must not set it (a set bit is stored as 0 on the
  unclaimed device they configure).
- A 2.x device migrated with its v1 key (§ 10.5 b) keeps a stored bit 1 = 1 and goes on showing
  its key, now as K_dev (which equals the v1 key until the first rotation) — as on 2.x.
- The read view returns the stored bit. The Nordic
"erase and replace without a session" path (`targets/nordic-zephyr/src/od_cmd_config.c`) is
deleted.

Factory-embedded configs (ESP32 `tryProvisionFactoryEmbed`, Nordic `factory_config.c`) must carry
neither a key nor any § 10.4 secret. A factory config that does is rejected like a write: it is
logged and not loaded.

### 10.4 Secrets need a key

An **unclaimed** device refuses to **store** secrets (decision 9).

**The closed list.** There are no FindMy/FMDN provisioning opcodes (header on `v3/decisions`;
BG22 syncs `od_net_a` / `od_net_g` only from config 0x2D), so every secret enters through a
config write or a factory config. **This list is closed.** Any future packet that carries a
secret must be added here, and to the protocol header's packet table, before it ships (A13).

| Packet | Field(s) | "Carries a secret" when |
|---|---|---|
| 0x26 WifiConfig | `password[32]`, `password_ext[29]` | any byte of `password` is non-zero |
| 0x27 SecurityConfig | `encryption_enabled`, `encryption_key[16]` | `encryption_enabled != 0` or any key byte is non-zero (§ 10.3) |
| 0x2D FindMyConfig | `eik[32]`, `net_a_adv_key[28]`, `advertisement_key[20]` | any byte of any of the three is non-zero |

The check covers **every** instance of the packet in the blob; singletons are not trusted to be
single.

`password_ext` holds bytes 33 to 61 of a WiFi password. It counts only behind a full `password`
(whose last byte is not 0) and is stored as 0 otherwise, so on its own it is not a secret.

Not secrets:
- the SSID, `encryption_type`, `server_host` / `server_port` (an open network with an SSID and no
  password is storable);
- FindMy flags, `fmdn_k`, the curve and the time bases, when the key material is zero;
- everything else.

`net_a_adv_key` and `advertisement_key` are broadcast, so they are not confidential. They are
gated anyway: an open device must not be turnable by anyone in range into a beacon registered to
*their* tracker account.

**They stay in the display.** Since READ_IDENT level 11 a CONFIG_READ returns no WiFi password and
no FindMy key: not to an owner, not on the LAN, not before a claim. They read as 0, and
`password_ext[0]` of 0x26 and `keys_set` of 0x2D say which are stored. What the TLV walk cannot
reach reads as 0 too. The 0x27 key is still returned to its owner (§ 10.2).

**An empty secret keeps the stored one**, so a client can write back what it read:

| Written | Result |
|---|---|
| a WiFi password | replaces the stored one |
| an empty one, `ssid` and `encryption_type` as stored | the stored password stays |
| an empty one, another `ssid` or `encryption_type` | the network has no password |
| `eik` or `advertisement_key` | both are replaced; they are one pair |
| `eik` and `advertisement_key` empty | the stored pair stays, also when the tracker is switched off |
| `net_a_adv_key` empty | the stored one stays |
| no 0x26 / 0x2D packet | its secrets are deleted |

A name of 32 bytes and the same name cut to 31 are one network, because clients have cut it. The
display stores the whole name again when it keeps the password. A `password_ext` that starts with
the sign of a read (1) is no part of a new password. If a config has several 0x26 or 0x2D packets,
the last stored one that fits counts. A kept secret is not a new one: it needs no claim. If the
stored record cannot be read, the write is refused with 0x00. A backup made from a CONFIG_READ
holds no secrets, so a client that restores one onto an empty display has to ask for the WiFi
password.

What to tell users: *"Claim a display in a place you trust. If somebody may have recorded the
claim, change the WiFi password."*

**One walk (A13).** The scan is a callback inside the **same TLV walk the loader uses to store
and apply the config**, over the same assembled blob. It is not a second parser. If the walk does
not end exactly at the end of the blob (a truncated packet, or a length that runs past the end),
the write is refused with `OD_ERR_CONFIG_WRITE_FAILED` (0x00) on every device. That includes a
dangling byte between the last packet and the CRC, and an unknown legacy id, which abandons the
rest of the walk. A packet type the loader skips by its length is skipped identically by the
scan. The host wire corpus must contain
only clean blobs, which is checked when WP4 lands.

**What the device answers.** The whole write is refused with `[FF][41][10][00]` (single frame),
or `[FF][42][10][00]` on the last chunk of a chunked write, where the complete blob is first
known. Nothing is stored, and the previous config stays.
- Clients turn 0x10 into: *"Claim this display first, then enter the WiFi / FindMy settings."*
- Old clients see a NACK and report a failed write: loud, not silent.

Rejecting the whole write is deliberate, rather than dropping the secret fields. A dropped field
would be a device that ACKed a WiFi password and then never joins the network, with nothing
telling the user why.

**Exception for flagged 2.x devices.** On an unclaimed device with LEGACY_SECRETS (§ 10.5), a write
whose secret fields are **byte-identical** to the stored ones is accepted, because it adds no
secret. Per packet instance: every 0x26 / 0x2D instance in the write that carries a secret must
equal (in its secret fields) one stored instance; a write with fewer of them is accepted. This is what lets a client read the config, add drive packets and write it back before claiming. Different or additional secret bytes still get 0x10. A write without the packets
removes them, and the LEGACY_SECRETS flag is cleared at the next boot (§ 10.1).

**On a claimed device** secrets are stored normally (the write is sealed).

**Scrub procedure** (used by SEC_KEY UNCLAIM and factory-reset step R1b):
1. One **atomic** config rewrite that:
   - zeroes every 0x26 `password` and `password_ext`;
   - zeroes every 0x2D `eik`, `net_a_adv_key` and `advertisement_key`;
   - sets 0x27 to the UNCLAIMED form (`encryption_enabled` 0, key 0, `reserved[0]` 0, `flags`
     bit 1 SHOW_KEY_ON_SCREEN 0), keeping `session_timeout_seconds`, the other `flags` and
     `reset_pin`;
   - keeps everything else.
2. esp32-idf: erase the ESP-IDF WiFi namespace `nvs.net80211` (A16).
3. efr32bg22-slc: delete any FMDN runtime NVM3 objects kept outside the config, if any exist.

**ESP32 WiFi copy (A16).** 3.0 calls `esp_wifi_set_storage(WIFI_STORAGE_RAM)` before any
`esp_wifi_set_config` (`src/wifi_service.cpp`), so ESP-IDF keeps no second copy of the password.
The first 3.0 boot erases `nvs.net80211` once, because 2.x left a copy there with
`CONFIG_ESP_WIFI_NVS_ENABLED=y`. Every scrub and factory reset erases it again.

### 10.4a Superseded secrets in the raw storage (revision 4)

Every target's storage is log-structured: ESP-IDF NVS, Silabs NVM3 and Zephyr NVS append a new
copy and only mark the old one deleted. An old copy stays readable in the raw flash until its
page is reclaimed. On the ESP32-S3 run, after UNCLAIM the raw NVS still held 6 old WiFi-password
copies and the last K_dev; before the R5 fix, a factory reset left 3 password copies and the key.
The scrub (§ 10.4) and the key erase are logical only. So they are followed by a **purge**:

1. SEC_KEY UNCLAIM and factory-reset step R6 set OS2S flag bit 3 **PURGE** in the same write that
   ends them. On ESP32, UNCLAIM also writes and verifies PURGE before the scrub and key
   erase. It keeps the current generation until erase, except at wrap, which prepares zero.
   A failed preparation returns STORAGE_ERROR and leaves the owner in place.
2. The next boot, in `od_security_boot()` before the radio starts, sees PURGE and calls
   `od_claim_app_storage_purge()`. Only when that succeeds does it clear PURGE. A purge that fails
   or is cut by a power loss is retried at the following boot if PURGE survives.
3. **ESP32 restarts itself after UNCLAIM**, as soon as the link has ended. Claiming returns BUSY
   with zero wait while PURGE is pending. If selection still ends with BUSY after the restart,
   reboot again to retry a failed purge. If an upgrade or interrupted release leaves PURGE alongside
   an owner, ESP32 defers the partition rewrite until the device is unclaimed.

| Target | Purge | Power cut in between |
|---|---|---|
| esp32-idf | read every live entry of the NVS partition into RAM (dropping `nvs.net80211`), erase the partition, write them back. The factory reset already erases the whole partition at R5 | the device boots with whatever was written back. At worst it is blank and unclaimed, which UNCLAIM and the reset already made it |
| efr32bg22-slc | append a throw-away 64 B NVM3 object until NVM3 has repacked and erased every page once (`fifoFirstIdx` advanced by the page count), then delete it. Live objects (config, OS2S, bonds) survive | NVM3's own power-safe repack; PURGE is still set, so the next boot continues |
| nordic-zephyr | rewrite a throw-away settings key with changing bytes until the NVS write sector has moved once per sector; each move garbage-collects a sector, copying only live entries | NVS's own power-safe GC; retried at the next boot |

UNCLAIM keeps the config, so erasing the whole store there (the factory reset's choice on ESP32)
is not an option on BG22 and Nordic. Residuals:
- **Not verified on hardware.** No raw-flash census has been taken after a purge on any target
  (§ 19).
- On Nordic, a store whose live entries nearly fill a sector cannot complete the purge. It then
  retries at every boot, costing a few writes and a GC each time, until the config shrinks.
- Between UNCLAIM and the next boot, the old secrets are still in the raw medium.
- Where supported, a claim before reboot keeps the purge pending. One overlap is
  unhandled. If the new owner reaches generation 65535 and an authenticated rotation or
  release wraps to zero but stops before replacing or removing the key, the records look
  like an interrupted release with the old owner still present. Recovery protects that
  owner and can discard the earlier purge request, leaving retired credentials in raw storage.
- Flash encryption is not used on any target. A device with a flash read-out port open is read
  by anyone who holds it; the purge only removes what is no longer current.

### 10.5 Devices upgraded from 2.x (decided)

A 2.x config is stored verbatim and may hold a v1 key (0x27), a WiFi password and FindMy key
material. Nothing is written away silently at upgrade, except a stale, never-enabled key (§ 10.1).

**(a) No v1 key, with stored WiFi/FindMy secrets: keep working, flagged** (option A1). The
secrets keep working: WiFi joins, FindMy advertises.
- SEC_STATUS flags bit 3, READ_IDENT bit 6 and the legacy state flag mark the device.
  claimed. Anyone nearby can read them. Select this display and claim it now."*
- After a successful claim, the client adds: *"Change your WiFi password: it was readable while
  the display was unclaimed."* (residual R8) Since READ_IDENT level 11 they are no longer readable
  (§ 10.4), but they were before.
- A new write that carries *new* secret bytes gets 0x10. An identical write is accepted (§ 10.4).
  So drive packets can be added before claiming.

**(b) A v1 key: migrated as the device key (B2).** The first 3.0 boot (§ 10.1):
1. writes OS2K `{origin LEGACY, gen 1, K_dev = the 0x27 key}`;
2. writes `OS2S {key_gen 1, MIGRATED}`;
3. rewrites 0x27 at rest with the SEC2 marker and K_v1 = K_dev.

Each step is idempotent, and a power cut repeats at most one of them. The device
is then CLAIMED:
- `dflags.KEY_LEGACY = 1`, and SEC_STATUS flags bit 4 is ROTATION_SUGGESTED;
- sessions are fully functional; nothing is restricted;
- revision 1's forced rotation, sealed NACK 0xF4 and allow-list are **deleted** (0xF4 is
  reserved).

**Client default rotation** (maintainer decision; addresses residual R4). On the first SEC2
session with a device whose `KEY_LEGACY = 1`, the client rotates (§ 11) by default, following the
§ 8.8 persistence rules:

| Client | Default | Opt-out |
|---|---|---|
| Home Assistant | rotates automatically after the first successful SEC_AUTH. The new key is written to `entry.data` (checked) **before** ROTATE_CONFIRM | options flow: "Keep the migrated key" |
| website | rotates on connect and stores the new key under the uid; offers the key file download first if storage is not persistent | toolbox setting "Do not rotate migrated keys" |
| py-opendisplay | rotates on the first SEC2 session, but **only into a durable store**: the configured `key_store` (default: a 0600 JSON file in the user config directory) or the caller's `on_key_rotated(uid, new_key)` callback. The new key's location is logged | `rotate_legacy_key=False`; CLI `--no-rotate` |

py-opendisplay never rotates into memory only: a library caller with a hard-coded key and no
store would be locked out (A2). It uses the default file store and says where it is.

Rotation needs no gesture and no claim. It happens inside a session. Clients need SEC2 support to use a claimed device.

### 10.6 CONFIG_CLEAR 0x0045 and the reset pin (review A9)

The reset-pin fields are 0x27 `flags` bits 2-5 and `reset_pin` (FACTORY_RESET.md § 2).

- **Claimed device: sticky-enabled.**
  - CONFIG_CLEAR is one atomic replace of the config record with a config that holds **only** the
    stored 0x27 at rest: marker, K_v1, timeout, flags, reset pin. So the claim evidence and the
    reset pin survive.
  - A config write that omits 0x27, or that carries `RESET_PIN_ENABLED = 0` while the stored 0x27
    has it set, is accepted with the **stored** reset-pin fields kept.
  - A write may enable the pin, move it to another pin, or change polarity and pulls, as long as
    it stays enabled. To disable it, the owner unclaims first.
  - The read shows the effective values.
- **Unclaimed device**: CONFIG_CLEAR erases the config record, as today. OS2S is not touched, so
  the device does not become fresh.
- SEC_KEY UNCLAIM keeps the config (minus secrets), and therefore the reset pin. A factory reset
  erases everything.
- This stops CONFIG_CLEAR or a careless write from removing the owner's recovery path. It does
  **not** stop someone holding the key from installing firmware that ignores the pin (§ 1.4). Recovery from a takeover is guaranteed only by a USB/SWD reflash.

CONFIG_CLEAR never touches OS2K, OS2S or the image store.

### 10.7 Where the key can be read

The device can return key material through these authenticated operations.

  1. sealed in the ROTATE reply (§ 11);
  2. sealed in CONFIG_READ on an owned device (§ 10.2), or over TLS LAN (§ 12).

Enrollment derives the owner key independently at both ends.

- **The panel shows the key only when the owner asked for it** (revision 5, decision E,
  reversing revisions 3-4): 0x27 `flags` bit 1 SHOW_KEY_ON_SCREEN set **and** the security state
  CLAIMED. Then, and only on the NORMAL boot screen, permanently while the bit is set:
  - the key lines show K_dev exactly as 2.x did: on the zone layout `KEY1: <hex of bytes 0-7>`
    and `KEY2: <hex of bytes 8-15>` (upper-case hex); on the small layout two lines of 16 hex
    digits;
  - the `/l/` QR payload bytes 5..20 carry K_dev (2.x byte layout, § 7.8.1), so the website's
    device link opens with the key.

  The key shown is **K_dev**, from the OS2K key record (`od_sec2_k_dev()`), never the 0x27 key
  field at rest (which holds K_v1, § 10.2).

  | State | bit 1 | Key lines (zone / small) | QR key bytes |
  |---|---|---|---|
  | UNCLAIMED (incl. LEGACY_SECRETS) | any (stored 0) | `KEY1: not set` `KEY2: not set` / two lines of 16 `-` | zero |
  | CLAIMED | 0 (default) | `KEY1: hidden` `KEY2: hidden` / two lines of 16 `X` | zero |
  | CLAIMED | 1 | `KEY1: <16 hex>` `KEY2: <16 hex>` / two lines of 16 hex digits | K_dev |
  | LOCKED | any | as CLAIMED with bit 1 = 0 (the key is unreadable) | zero |

  Every target renders the same lines: ESP32 and Nordic through `od_boot_screen_render()`, BG22
  (small layout only) through its own renderer; both ask `od_boot_screen_key()` for the decision.
  K_dev that cannot be read is rendered as `hidden`.

- **Never on the setup screen family.** SETUP, CODE and RESET never show a key (§ 7.8): they
  belong to unclaimed or resetting devices, and their "no attacker-writable text next to the
  code" property is unchanged.
- **Rotation redraws the boot screen** when bit 1 is set: after ROTATE_CONFIRM persisted the new
  key (§ 11), the device redraws the NORMAL boot screen with the new K_dev, replacing whatever the
  panel shows (an uploaded image included), so the panel never shows a dead key. The redraw runs
  from the loop after the reply has left and the session is torn down (`od_sec2_app_key_screen_changed()`);
  a client re-authenticating meanwhile may get BUSY (§ 8.7) and retries.
- **Changing bit 1 by a config write** on a claimed device redraws the boot screen the same way,
  once the write is stored: setting it shows the key, clearing it removes the key from the panel
  at once (not only at the next boot). A write that leaves the bit as it was redraws nothing
  beyond what the target already does after a config write.
- **Cleared** by a factory reset (the config is erased) and by UNCLAIM's scrub (the device is
  unclaimed, so a later read shows the bit cleared, § 10.4 scrub step 1).
- **Client follow-up (normative for every client that offers the option):** before enabling it,
  warn *"Anyone who can see the display, or a photo of it, has the key: they can change the
  display, update its firmware, and read your WiFi password and FindMy keys."* and require an
  explicit confirmation; show the option as off by default; offer "rotate the key" after turning it
  off (a photo taken meanwhile stays valid until a rotation). Threat model: § 1.4. Since READ_IDENT
  level 11 the key no longer reads the WiFi password and the FindMy keys (§ 10.4).
- Clients MAY show a key to their own user so it can be moved to a second client (HA options flow
  "Show key", `opendisplay key export`). That is client UX and the user's responsibility.

### 10.8 Keys in website URLs (`?key=`)

`?key=` is kept, by maintainer decision: restoring a device from a link that carries its key is
wanted. The exposure is real. A key in a query string lands in:
- browser history and sync;
- the web server's and any proxy's access logs;
- the `Referer` of requests the page makes;
- screenshots, and every place the link is pasted.

Anyone with the link holds the device. Recommended mitigations that keep the feature (review R6:
"adopt at least the first, third and fourth"):
1. After reading the parameter, remove it from the address bar (`history.replaceState`).
2. Never put a key into a link the site generates unless the user explicitly asks for a "link
   with key", and label such a link as containing the key.
3. Also accept the key in the fragment (`#key=`), which browsers do not send to the server, and
   prefer it in generated links. Keep accepting `?key=` for existing links.
4. Send `Referrer-Policy: no-referrer` (or `same-origin`) on the toolbox pages.
5. Offer "forget this key" for the browser's stored keys.

---

## 11. Key rotation and unclaim — `CMD_SEC_KEY` 0x0057 (sealed only, BLE only)

Sealed requests are `[00][57][ctr][CCM(sub || body)][T]`. The decrypted plaintext response frames
are `[00][57][sub][...]` and `[FF][57][sub][err]`, inside a sealed D->H frame. **The device does
the work and persists first, and only then replies** (review A10).

| Sub | Request body | Device, in this order | Sealed response |
|---|---|---|---|
| 0x01 ROTATE | empty | K_new = RAND(16), held pending in RAM (it replaces any earlier pending K_new) | `[K_new:16]` |
| 0x02 ROTATE_CONFIRM | `[tag:16]`, tag = KDF(K_conf_new, "OD2/rotate-c", uid \|\| sid), with K_conf_new = KDF(K_new, "OD2/k-conf", uid) | (1) verify the tag, else AUTH_FAILED (the pending key is dropped); (2) persist OS2K `{origin CLAIMED, gen + 1, K_new}` atomically, else see readback below; (3) `OS2S.key_gen = gen + 1`; (4) rewrite 0x27 at rest with the new K_v1. Failures of (3) and (4) are repaired at boot (§ 10.1); the new key is in force once (2) succeeded | empty success, sealed under the **current** session; then teardown |
| 0x03 UNCLAIM | `[0xA5][0x5A]` (a guard against a stray frame) | (1) scrub (§ 10.4), one atomic config rewrite, else STORAGE_ERROR (still claimed); (2) erase OS2K, else see readback below; (3) `OS2S.key_gen = gen + 1`, a tombstone, so that an erased OS2K which a backend brings back is caught by § 10.1 (a failure here is harmless), with OS2S PURGE set, so the next boot purges the raw medium (§ 10.4a) | empty success; then teardown. The device is UNCLAIMED in **normal mode**, open. A new claim needs explicit selection |

Rules:

- If an OS2K write or erase reports failure, read it back. A confirmed replacement or erase
  completes normally. A confirmed retained owner gets STORAGE_ERROR (after scrub, § 10.1 repairs
  the marker at boot). If storage is inconclusive, close the session without replying and block
  access until recovery. The client follows the lost-reply rules below.
- Rotation uses its own pending key:
  - a lost ROTATE reply, or an abandoned rotation, leaves the old key in force;
  - a new ROTATE replaces the pending K_new;
  - the pending key dies with the session.
- The client stores K_new as a **candidate** (durably, § 8.8) before ROTATE_CONFIRM. It then
  re-runs SEC_AUTH with K_new. If that fails or the reply was lost, it keeps both keys and tries
  them in order next time (§ 8.8). It deletes the old key only after an authenticated
  success with K_new.
- `sid` binds the confirmation to this session. A confirmation captured from one session is
  useless in another.
- After rotation, a client that held the old key (M) can no longer authenticate.
- **Re-claim by a new owner:**
  - with the current owner's cooperation, send UNCLAIM, then make a new explicit claim.
    On ESP32, UNCLAIM verifies PURGE before step (1). Disconnect and let the restart complete
    the purge before selecting the new claim (§ 10.4a).
  - without it: factory reset, provisioning and explicit claim.

  There is no remote re-claim of a claimed device.
- **Rotation leaves the old key in the raw medium** (revision 4, analysed, not fixed). After
  ROTATE_CONFIRM, the superseded OS2K copy and the old K_v1 in the previous 0x27 stay readable in
  raw flash until the storage reclaims their page, on all three targets. Rotation does not purge:
  - Whoever can read the flash already reads the **current** key, so the old one gives them no
    access they do not have.
  - The only extra exposure is retrospective: with the old key, recorded traffic from before the
    rotation can be decrypted, but only v1 (2.x) traffic, which had no forward secrecy. SEC2
    sessions use fresh ECDH, so the old K_dev does not open recorded SEC2 sessions.
  - On ESP32 a purge means erasing and rewriting the whole NVS partition with the claimed config.
    A power cut in between would leave a claimed device without its config. That costs more than
    the residual above.
  A hand-over to a new owner should therefore use UNCLAIM (purged) or a factory reset, not a
  rotation.

---

## 12. LAN transport (review A12)

| Device state | Plaintext TCP (port 2446) | TLS-PSK |
|---|---|---|
| UNCLAIMED, normal mode | open, as today (the § 10.4 rules apply) | not offered: there is no K_lan |
| Active claim reservation | Block competing mutations | Block competing mutations |
| CLAIMED | closed: the display listens on one port only | on the next port up (2447). PSK = K_lan (§ 2.2) instead of v1's `CMAC(K, "opendisplay-tls-psk")`. A TLS connection is "C/s" for gating (as today, `od_dispatch.c` origin check). CONFIG_READ over TLS is truthful (it returns K_dev) |
| LOCKED | WiFi is not started | — |

- BLE claim, SEC_AUTH and SEC_KEY from any LAN origin get WRONG_TRANSPORT. Sessions, claims and
  rotation are BLE-only.
- The TLS ciphersuite is ECDHE-PSK-AES128-CBC-SHA256, for forward secrecy. It is verified on a
  claimed ESP32-S3 display. The plaintext port is unverified on hardware.


## 13. Client flows

### 13.1 Provisioning and claiming

Configure the display without adding new secrets. Select it over direct BLE, enter the six digits and click Claim. The code is valid only for that live transaction. Use a new explicit selection after interruption before FINISH invocation. If FINISH might have reached the device, preserve the recoverable key and follow [host recovery](BLE_CLAIM_SEC2_SPEC.md#interruptions). On success continue with the encrypted session. No confirmation gesture or reboot is needed.

### 13.6 Older clients

A claimed device remains claimed on upgrade. Qualify saved-owner access with a client supporting whole SEC_AUTH values before deployment. An older host that splits its handshake must be updated. Neither the old enrollment command nor a physical reset is an upgrade path.

## 15. Setup

### 15.2 Recovery

Reset erases configuration and ownership under the existing marker procedure. Recovery uses ordinary provisioning and a new explicit selection. A missing or blank panel must be made usable before claiming. A setup URL contains no owner secret.

## 17. Timing and limits

| Scope | Rule |
|---|---|
| Live enrollment | Strict elapsed time below 180,000 ms on each endpoint. Include sleep. Corrections and retries never renew it. |
| Ordinary pending HELLO | FINISH more than 30 seconds after the reply expires. No pending HELLO means BAD_STATE. Existing ordinary stall compensation cannot extend claim time. |
| Installation HELLO | Ordinary pending expiry can end the handshake earlier, only until serialized acceptance. The original claim deadline still gates the live response. |
| Admission and ordinary authentication | Separate policies under § 8.7. No periodic status check. |
| Sealed session | Snapshot lifetime on session open under § 9.6. No resumption. |
| Accepted writer and cleanup | Existing backend and driver contracts survive interaction expiry. No claim timer cancels a write or releases borrowed storage. |

## 18. Conformance

Retain SEC2 authentication, record, rotation, migration and reset vectors for unchanged operations. Replace legacy claim and fragmented-handshake expectations with the [R13 acceptance cases](BLE_CLAIM_SEC2_SPEC.md#required-changes-and-qualification). Add canonical vectors for each ordinal, authenticated INSTALL and expiry immediately before and after FINISH acceptance. Never use real credentials in test logs.

## 19. Release gates

The R13 profile still needs independent cryptographic review, canonical values, cross-implementation tests, full firmware links, measured RAM and flash, sleep and wake tests, transport qualification and power-cut testing. Historical device results do not qualify this profile. Follow the [hardware checklist](HARDWARE_VERIFICATION_CHECKLIST.md#ble-claim-release-gates).
