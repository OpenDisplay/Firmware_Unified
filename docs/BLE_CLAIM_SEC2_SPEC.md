# BLE claiming with SEC2 FINISH · Final specification · Revision 13

**Superseded documents.** Revision 13 replaces both `BLE_CLAIM_DESIGN.md` and `BLE_CLAIM_IMPLEMENTATION.md`. See [Security V3](SECURITY_V3.md) for SEC2 sessions, storage and reset rules.

**One three-minute budget covers the entire live claim.** The host starts on explicit selection. Firmware starts when it admits START. Both use the same fixed 180,000 ms duration on their own monotonic clocks. Preparing the display, entering the code, correcting it, saving the candidate and exchanging SEC2 proofs all consume the original budget. Nothing restarts it.

| Event | Required behavior |
|---|---|
| User selects the display | Start the host countdown before connecting. Send START once if supported and still live. |
| Firmware admits START | Pin the existing admission timestamp. Draw and send READY as soon as possible. |
| Wrong confirmation on submission 1 or 2 | Send the fresh share with MISMATCH while live. Keep the code, screen, connection and original deadline. |
| Firmware deadline expires before FINISH acceptance | Close the link, discard provisional material and restore safely. No owner write. A new explicit selection can start over when eligible. |
| Firmware deadline expires after FINISH acceptance but before reply handoff | Close the link and suppress the reply. Finish or reconcile the single authorized write. |
| Host invokes the FINISH write | Delivery is possible even if the call fails. Preserve the credential. If the outcome is uncertain, close the link and recover by ordinary SEC2. |

**Scope.** BLE claim and SEC2 only. Keep one fixed deadline per endpoint, the existing five controller phases and the existing storage operation. Reuse the main pump or one wakeup for that same deadline. No new protocol exchange, timer, state machine or persistent claim flag. Safe cleanup and an authorized write can outlive the interaction.

## Claim and recovery rules

| Topic | Rule in this specification |
|---|---|
| 1 · SEC2 expiry | Pending HELLO expiry applies only until serialized FINISH acceptance. Retain the private reply material across the write. |
| 2 · Host interruption | The platform write invocation is the point of possible delivery. After START, disconnect ends that selection. |
| 3 · Sleep and dispatch | Count elapsed sleep. Arrange prompt expiry service even without BLE traffic. Measure wake lateness separately from the strict acceptance boundary. |
| 4 · Timing language | READY carries a transcript sample. All live work uses the original remaining budget. |
| 5 · Final reply | Accepted enqueue is handoff. Borrow release is drain. On ambiguous enqueue close the session and retain ownership. |
| 6 · Cooldown | Decide once when the third qualifying failure settles. Keep that decision even when an admission ages out. |
| 7 · Saved candidates | Retain uncertain keys, remove only a verified match or a provably unsent candidate, and qualify store growth. |
| 8 · Wire clarity | The tables specify body and framed sizes separately. All required rules are included here. |

The [single claim deadline](#single-claim-deadline) and [FINISH ordering](#finish-ordering-and-crash-safety) govern expiry and partially completed operations.

## Firmware budget

| Responsibility | Single source in R13 | State or work removed |
|---|---|---|
| Claim attempts | Expected ordinal i | Separate remaining-attempt counter and retry flag |
| Display share | One preparation routine for READY and both corrections | Separate retry preparation path |
| Install handshake | Installing phase and existing SEC2 pending handshake | Duplicate claim HELLO state and timeout |
| Live interaction | Existing START admission timestamp | Separate phase deadline, attempt origin and deadline extension logic |
| Host countdown | Explicit selection timestamp | Per-click timers, transit margins and correction deadlines |
| Restoration | One claim restoration request where ordinary refresh safely handles failure | Claim-specific redraw retry on those targets |
| Claim and SEC_AUTH framing | One complete BLE driver value per message | No application fragmentation or small-MTU fallback |

**Final design.** Use four request/reply exchanges, a single 128-byte logical body buffer and one implementation of ordinary SEC2 authentication. Keep the familiar 65-byte claim points and full confirmations. The display sends its public share B with the code-ready response. The host can now submit its share A and confirmation together. A correction repeats just that submission with fresh shares. No second claim protocol ships alongside this one.

## Complete successful path

**One complete BLE payload per message.** For both claiming and SEC_AUTH login, accept each complete value from the public BLE driver regardless of ATT write type. The driver handles any transport fragmentation. Keep raw Prepare chunks and partial offsets out of dispatch. Never combine separate application writes. Each successful exchange returns one application notification. A transport acknowledgment alone cannot establish success. The table gives required minima for these exchanges. An MTU over 200 is typical here, not a second admission threshold. MTU 23 is unsupported. These rules do not establish capacity for unrelated commands.

| Operation | Largest framed write (bytes) | Largest framed notification (bytes) | Minimum ATT MTU (bytes) |
|---|---:|---:|---:|
| Claim including installation | 101 | 97 | 104 |
| Ordinary SEC2 login or recovery | 86 | 85 | 89 |

Sizes include the four-byte application header. The minimum MTU allows three bytes of overhead for an ordinary write or notification. Before START the host must establish the claim row and enable notifications. Before admitting START the device must establish that row on the subscribed connection. Use the smaller row for ordinary login and recovery. Recheck per connection. A short START cannot demonstrate capacity.

* Native clients, including Python and Home Assistant, use the active adapter’s effective single-write and notification limits, or a qualified platform guarantee covering both directions. A reported MTU alone is insufficient if the API imposes smaller limits.
* Browser clients require a qualified browser, OS and adapter guarantee covering this connection, including delivery of each complete application value. If that guarantee and usable limits are unavailable, report unsupported locally. Do not probe the display.
* Firmware uses its existing connection MTU, characteristic limits, subscription and stack guarantees. Check the smaller of each applicable limit. A platform unable to enforce whole-value delivery cannot qualify. Unknown or insufficient capacity prevents admission without draw, debit, fallback or credential change. Use the refusal rule below if START has already arrived.

Counts start at START and exclude connection setup, optional advisory status and transport acknowledgments. Each row contains exactly one request and one reply.

| Round | Host → firmware (body bytes) | Firmware → host (body bytes) | Application values |
|---|---|---|---:|
| 1 | START with H, 12 bytes | Draw, prepare B₁, return READY including B₁, 93 bytes | 1 + 1 |
| 2 | SUBMIT₁ with A₁ and host confirmation, 97 bytes | Verify, consume code and return PROOF₁ with display confirmation, 32 bytes | 1 + 1 |
| 3 | Verify PROOF₁, durably stage key, send SEC2 HELLO, 82 bytes | Provisional HELLO with INSTALL, 81 bytes | 1 + 1 |
| 4 | Check INSTALL, send SEC2 FINISH, 16 bytes | Verify, install, read back, activate and send SEC2 FINISH, 18 bytes | 1 + 1 |

After the full server reply verifies while the host claim is live, the host durably promotes the key. While live, on a wrong confirmation in round 2, return MISMATCH with the next B in place of PROOF. On the third failure send only the terminal MISMATCH. No new draw or START for corrections.

| Outcome | Application round trips | Application values |
|---|---:|---:|
| First entry succeeds | 4 | 8 |
| Second succeeds | 5 | 10 |
| Third succeeds | 6 | 12 |
| Three wrong entries | 4 | 8 |

## Remove the fragmentation machinery

Use the existing complete-value layout [00][command][subcommand][80 hex][body]. Byte four is a constant. Test it by equality, with no index, LAST-bit decoding or sequence state. Retain the HELLO byte at offset 1 of its body for compatibility. Updated hosts put 86 there as a fixed compatibility value for every login including installation. The unit is a complete SEC_AUTH value including its four-byte header. Accept the legacy range 85 through 244, bounded by the largest reply and the existing SEC2 maximum. The device never sends more than 85 bytes for SEC_AUTH. Check once and discard. No negotiation, per-link size storage or splitting. Preserve existing four-byte SEC_AUTH errors and 19-byte SEC_STATUS. The new claim opcode has no size field.

**Firmware changes against slideshow 9827804.** In shared/core/od_sec2.c replace reassemble and emit_fragment with exact input validation and one queued reply. Validate origin, link, permitted operation, constant header and exact length before copying any body. Keep the existing authorization, admission and rate checks. A split, truncated, extra or out-of-order value cannot advance authentication. Reject malformed current input, retire the affected pending exchange and retain no partial data. Ignore stale links. Preserve installation uncertainty rules after FINISH acceptance.

* Delete the fragment RX command, subcommand, next index, expected total, progress time, gap expiry and associated stall adjustment. Delete TX continuation routing, offset, index, saved maximum and fragment-only busy hooks. Remove the continuation guard in od_dispatch.c once the queue owns the complete reply. Keep normal buffer exclusion until transport release. Preserve sealed record counters and replay history.
* Keep claim service and ordinary stall checks for still-pending SEC2 work in od_sec2_pump or their existing main-loop equivalents on all four target families. Remove only its fragment continuation work. Reserve one reply slot when ready to emit. Never hold a slot through panel or storage work. Firmware may retry an unsent reply only after definite rejection and borrow release while live. Resample the remaining claim milliseconds only when rebuilding unsent READY. An accepted enqueue never repeats.
* Replace the Python SEC_AUTH splitter and collector with one write and one validated response per exchange. Mirror this in every host. Remove the v1 claim fragmentation path. Keep ordinary login timeout and error policies unchanged. On the host during installation each existing SEC2 wait is capped by the remaining claim budget. If either applicable limit expires, use the interruption rules below. Never restart an authentication wait to extend a claim.
* Existing hosts already sending complete values with a sufficient receive ceiling can continue ordinary login. Clients that split HELLO or FINISH, advertise a smaller ceiling or lack sufficient capacity need an updated host or transport. Verify upgrade access with a saved owner key before rollout. Never require reclaim or a key reset to update framing. Advertise the restriction in the canonical protocol and coordinated release notes.
* The 128-byte body is for claim and authentication. SEC_KEY rotation and release already use separate sealed commands. Leave sealed application records, image and config transfers, their chunk sizes and driver queues alone. Those operations have independent payload limits.

## Where firmware gets smaller

Remove both the separate SHARE response path and the wait for a standalone host proof. One SUBMIT handler consumes exactly 97 bytes and produces at most one reply. Use a single expected ordinal i, initially 1. The same routine prepares fresh B for READY and, after wiping failed arithmetic, for the next allowed attempt. Its caller supplies the destination in the existing body. READY uses offset 28 and retry MISMATCH uses offset 3. Retain the prepared share across definite enqueue rejections without rerunning curve work. Reuse the existing arithmetic steps and SEC2 pending handshake. Avoid point conversion, special short retry encodings, queued messages, piggybacked HELLO, extra acknowledgments and a separate claim commit. Keeping HELLO separate lets the host verify the display and save the key before starting SEC2. The net saving depends on the cost of preparing B earlier.

**Transport terms.** Handoff means the local stack accepted the complete value for enqueue. Drain means the stack released every borrow of the source bytes. Neither proves peer delivery. Host invocation of the FINISH write is the earlier, conservative boundary for preserving the key. Firmware FINISH acceptance is the later serialized authorization to write the owner record.

**Buffer ownership.** In the slideshow source at 9827804, od_sec2.c already alternates receive and transmit in one body array. Raise its capacity from 82 to 128 bytes, keeping exact operation lengths and existing frame limits separate. Leave ordinary SEC2 encodings alone. Consume START and save its binding before constructing READY. Keep SUBMIT intact through verification, then reuse the array for the result. Require the existing TX slot to copy the complete framed response synchronously or guarantee release of all borrowed source bytes before the next valid write is dispatched. Acceptance alone does not prove release. Status uses its independent existing storage. Never overwrite pinned bytes or add a queue. If a valid next request reaches dispatch while the source is borrowed, fail target qualification and close the affected exchange safely. Do not classify the peer as malformed. Keep bytes pinned until release. On indeterminate acceptance, never resend. Abandon the live exchange and apply the FINISH uncertainty rule where relevant. The 31 spare bytes after SUBMIT cannot hold B.

**Arithmetic lifetime.** After physical draw completion and safe driver retirement, borrow the existing configuration workspace under the START reservation. In od_claim_crypto.c split SEND_SHARE at the natural dependency. Prepare the password scalar and fresh random display scalar and compute B without A. Keep those scalars and canonical B in the existing scratch fields through entry. Check A against B when A arrives, validate A during the existing unmask step and run multiplication and confirmation. No duplicate point held across entry outside scratch and no new allocation. Wipe failed arithmetic before preparing the next B. Wipe and release on success before HELLO or on abandonment before restoration, after any users drain. Confirm the existing 1,072-byte scratch ceiling, exclusivity through sleep and sufficient RAM on every target. Even an abandoned START now incurs a curve operation. A second workspace or scheduler would defeat the simplicity objective.

## Decision

Use the first successful SEC2 authentication to install the owner and open the first encrypted session. A valid client FINISH authorizes one write. The durable OS2K record commits ownership. Require one conclusive evaluator result, including exact durable readback and all required evidence, to authorize activation and release of the reply before the device claim deadline. A required lookup error blocks both. A subsequent repair failure leaves ownership intact. Drain all repair writers before reset. The host reports success after it verifies that proof and durably promotes its credential.

The display is authoritative about ownership. Both peers derive the same 128-bit owner key through SPAKE2. The host needs a recoverable copy before it can authorize installation. No owner key is transmitted. There is no persistent claim-in-progress flag, reboot continuation, alternate authentication fallback or replacement of an existing owner through claim.

This breaks BLE claim v1 and removes split SEC_AUTH support. Preserve SEC2 version 2 cryptography, existing keys and storage formats, ECDH, authenticated encryption, replay counters, key rotation, authenticated release, locked behavior and physical factory reset. Keep withdrawn 0x0055 disabled. No changes to production code are part of this report.

## User contract

On a configured, drawable, idle, advertising, unclaimed display with budget available, the user selects a display, enters the six digits shown on its panel and clicks **Claim**. This works offline over direct BLE, from idle or after upgrade, without pairing, gestures, prompts, power cycling or a second picker. Permissions, panel provisioning and host storage setup precede selection. Automatic discovery must work within 30 seconds. No challenge starts on boot, connection or timer expiry.

Accept leading zeros and an optional space between triples. Local input errors send nothing. Never send on the sixth digit. Suppress duplicate clicks. Keep the same screen, connection and code through two immediate corrections. Clear and refocus the input, show attempts remaining and repeat only entry and Claim. Do not automatically start a fourth attempt or another challenge. Show one continuous countdown while preparing, entering and confirming. Two corrections are available only while time remains. If setup and drawing take 64 seconds, 116 seconds remain. A mismatch received at second 175 leaves five seconds for everything that follows. Do not promise a fresh correction interval.

## Successful exchange

The four exchanges above are the complete happy path. Check direct BLE support, permissions and durable credential storage before selection. While waiting for READY show Preparing and allow Cancel. On READY require the full body, matching profile and a valid UID. If the host already knows the expected UID, require equality before enabling input. Otherwise pin the first READY UID for this selection. It becomes authenticated through the proofs. Never overwrite an existing credential based on it. If an active or unresolved credential is known before selection, use advisory status to choose ordinary authentication for a claimed display or allow explicit selection for an eligible unclaimed display. If an existing record is discovered only from READY, preserve it. A successful START has already checked for unclaimed status. Stage a different candidate separately and supersede an older credential only after verified success.

Validate the entire initial or replacement B before enabling input. On each click generate fresh A and send SUBMIT. Require fresh validated points and nonces on both sides. Before HELLO, verify the display confirmation, derive the 128-bit candidate and atomically stage and read it back by pinned UID and challenge ID. Firmware releases crypto scratch and keeps only the volatile candidate and required binding. From invocation of the client FINISH write, follow the uncertainty rules below. Keep the resulting encrypted session after success.

**Code retirement.** After a correct proof, consume the challenge before sending PROOF. Wipe reusable challenge secrets and retain only the material needed to finish the exchange. On terminal failure invalidate the challenge immediately. The physical image changes during cleanup. E-paper can retain expired digits after power loss or a failed redraw. The picker must tell the user to use only a newly refreshed code and cancel if the glass did not refresh. A cold boot never resumes a code or retrieves it from the panel. Restore safe local content on the next available normal refresh. Keep challenge pixels out of readback even after cleanup failure.

**Host cancellation and delivery.** Serialize cancellation, expiry and the final eligibility check with invocation of the platform write carrying client FINISH. A candidate is known unsent only if the current live operation can establish that this call never began and prevent all delayed callbacks from starting it. From invocation onward, assume delivery is possible regardless of return value, exception, ATT error, timeout or disconnect. Never resubmit installation FINISH. No sent flag, cancellation opcode or acknowledgment is needed.

At host expiry or cancellation, retire the live callbacks and close the link. If delivery was possible and promotion has not been verified, retain the recoverable key, show Ownership unconfirmed and use ordinary SEC2 on a later connection. Ignore a late reply even if its proof verifies. A foreground cancellation wait may use only the remaining host budget. Pending storage and transport resources still drain safely.

## Wire contract and pending canonical assignments

Numbers below are proposals for the canonical repository. Allocate a **distinct new claim opcode** before implementation. The opcode plus START subcommand in the existing header selects the profile. The 12-byte body contains H alone. No extra profile byte or discovery request.

Send START directly once on explicit selection if link checks pass and existing information does not rule out support. Evaluate UNSUPPORTED first on START only, before shared eligibility. A device recognizing the claim family but unable to support the START profile or link returns REFUSED with reason UNSUPPORTED and zero wait using the existing three-byte writer, if notification is possible. Otherwise close the link. Refuse before reservation, debit or drawing. A correlated unknown-command or unsupported-profile error ends Preparing immediately. After START invocation, disconnect ends this selection. If an older peer stays silent, expire at selection + 180 s and disconnect. Report no response without inferring ownership or incompatibility from silence. Never retry START automatically, probe, downgrade or reset on these errors. Old hosts must never mistake these messages for claim v1. Keep SEC_STATUS (0x0054) and SEC_AUTH (0x0056) opcodes and lengths. A new host must not silently downgrade.

* SEC_STATUS remains a 19-byte plaintext snapshot. Preserve the three ownership values UNCLAIMED, CLAIMED and LOCKED, UID, session and legacy flags. Propose flags bit 7 to signal this profile, bytes 5–6 for little-endian wait seconds and byte 18 for eligibility. Decode those bytes only with the new capability. Verify old client compatibility before assigning reserved bits. A status read alone never grants access, spends a Start or authorizes deleting a credential.
* Reuse the four-byte header. Require constant 0x80, exact length and one value for every claim and authentication message. Check link identity and transaction generation before accessing the one 128-byte body buffer. Silently discard callbacks for stale connections or generations. An ordinal in a newly received request on the current connection is input to validate, even if it refers to a retired attempt. Reject interleaving before buffer use. Apply the SUBMIT rules below. No application retransmission. Use existing SEC2 framing and TX with fixed single-value input checks on this path.
* Before invoking START, connection retries for the selected display consume the same host budget. Once the START write is invoked, never reconnect or issue another START within this selection, even on an API error. Permit one admitted challenge per BLE connection instance. For a new selection, reconnect automatically to the already permitted device without another user decision. Retire queued work before reusing a handle. Bind callbacks to an internal generation. This replaces on-wire transaction serials and two independent submission counters. One attempt number 1–3 is encoded in SUBMIT, PROOF and MISMATCH subcommands. The firmware only admits the exact next number.
* Treat all claim traffic and status as public and unauthenticated until the proofs verify. Never use a plaintext response to conclude that a write succeeded or failed after FINISH invocation.

| Logical operation | Request body | Response body |
|---|---|---|
| START | 12 fresh random host bytes H, first four not all zero | READY = UID (8) + D (16 fresh random bytes) + remaining firmware claim ms (4 LE) + B₁ (65), total 93. REFUSED = reason (1) + wait seconds (2 LE) |
| SUBMIT(i) | Uncompressed SEC1 P-256 Aᵢ (65) + confirmation Aᵢ (32), total 97 | PROOF(i) = confirmation Bᵢ (32). While live, on wrong confirmation return MISMATCH(i) as below |
| Existing SEC_AUTH HELLO | Version, legacy receive ceiling, public key and nonce (82 B) | Device flags, public key and nonce (81 B) |
| Existing SEC_AUTH FINISH | Client proof (16 B) | Device proof and session timeout (18 B) |

All B points use the same 65-byte encoding as A. Derive attempts remaining as 3 − i and use that value to choose whether to append B. Store no second counter or retry flag. Write REFUSED and MISMATCH with one three-byte prefix routine taking a reason or count and the little-endian wait. The subcommand distinguishes the two meanings. MISMATCH(i) starts with remaining attempts (1 byte, 3 − i) and wait seconds (2 LE). For i = 1 or 2 require zero wait and append fresh B for i + 1, total 68. For i = 3 return just the three bytes with actual admission wait. Match the failed ordinal before advancing. Reject inconsistent lengths or metadata.

**SUBMIT decision order.** Use the current connection, controller phase, expected ordinal and existing crypto step.

1. Check the connection generation, live deadline, transport release, access control and one-outstanding-request rule before touching the body. Expiry always wins a tie. Close the expired interaction silently. Discard stale callbacks and late input. A concurrent request before the previous reply is illegal interleaving. Close the exchange without touching borrowed bytes and preserve any accepted writer. A legitimate immediate follow-up after delivery uses the transport release rule above. A dispatchable SUBMIT outside Entry on a still-live claim gets the existing terminal error. Never reopen Entry or spend another attempt.

   During Installing, serialize a stray SUBMIT on the owning link against FINISH acceptance. If SUBMIT wins, clear the pending handshake and candidate, end installation and start cleanup once. Return the terminal error if dispatchable. After FINISH acceptance, a separately dispatchable stray SUBMIT is error-only. Never cancel or repeat the write, release the proof early or restart cleanup. The interleaving rule above still applies while a reply is outstanding.
2. In Entry require the expected operation, fixed header, ordinal i and exactly 97 body bytes. A wrong ordinal, including an old one, wrong length or malformed header ends the current challenge with a terminal error. No correction or ordinal advance.
3. Accepting a valid envelope while live starts the existing crypto calculation. That transition spends the attempt. No separate debit flag or verifying phase. An invalid A, A equal to B or arithmetic failure ends the challenge with a terminal error. Only a valid point with an incorrect confirmation A can produce MISMATCH while the claim is live. A correct proof produces PROOF. Only successful handoff of MISMATCH for i below 3 advances i. Never return to accepting the same attempt.

Use disjoint subcommands for READY, REFUSED, MISMATCH(i) and terminal errors. Send a terminal error only in reply to an outstanding request, such as a draw failure during START. After READY or a retry response, claim expiry while waiting in Entry invalidates the challenge and starts cleanup silently. The host closes entry on its own countdown or disconnect. No asynchronous claim listener is needed. The READY opcode and subcommand identify the fixed profile. Bind the UID to both SPAKE2 and SEC2 and reject a mismatch with any earlier expected UID. READY leaves both original claim deadlines unchanged. No Accepted exchange is needed. Host-local challenge ID H || D stays 28 bytes and can reuse the current pending record layout. It never needs to be repeated on the wire. Eliminate Discover, claim Status, separate submission IDs, Commit, Receipt, ReadinessQuery, Readiness, RecoveryUpdate and cleanup notifications. No background polling after FINISH. Use only existing advisory status opportunities. BUSY with zero wait never starts a polling loop. Never send START on a timer.

After the START support check, use the same ordered eligibility check as SEC_STATUS. UNSUPPORTED never appears as status eligibility. Return the first applicable reason from CHECKING_STORAGE, definitive LOCKED, CLAIMED, GENERATION_EXHAUSTED, BUSY, missing configuration, unusable panel and rate limited, otherwise eligible. During uncertainty expose LOCKED for ordinary access and CHECKING_STORAGE for eligibility. On a capable host decode eligibility before the ownership byte. CHECKING_STORAGE overrides the LOCKED placeholder. Show “Checking ownership”, keep active and pending credentials and the recovery cursor, and suspend START, login and reset advice until a later ordinary evaluation is conclusive. Apply the same rule to that refusal reason. Legacy hosts may show LOCKED because they cannot distinguish this placeholder. Require an updated host for this recovery. Suppress installation while blocked. Only rate limiting carries a nonzero wait. An otherwise unclaimed device with valid OS2S generation 65535 reports GENERATION_EXHAUSTED with zero wait. This is terminal for claiming, with no automatic retry, debit, draw or implicit reset. It does not affect an existing owner's authentication. On refusal show the reason and end the selection.

## Cryptographic boundary

B travels first. Preserve the host A and display B roles, canonical A then B transcript order and host-first confirmation. Never reuse a private scalar on retry. Bind each attempt to the original READY sample and its own pair of shares. H and D remain constant through corrections. B generation uses only inputs available before READY. Immediately before each READY enqueue, sample 180,000 minus elapsed milliseconds since START admission. Send only values from 1 through 180,000 inclusive. The host validates that range and binds the received bytes without rebasing its countdown. Freeze that sample and the exact transmitted bytes on acceptance. Retain the four sampled bytes alongside H and D outside the reused array. Rebuild only after definite rejection and borrow release. The sample is used only for range checking and transcript binding. It starts no interval. Bind identical bytes for every correction. Never hash a rejected sample. Treat the changed send order as a project profile requiring explicit cryptographic review and vectors. The RFC reference alone does not establish equivalence.

Retain the project's balanced SPAKE2 P-256/SHA-256/HKDF/HMAC profile, uniform rejection-sampled digits, existing password mapping mechanics, full 32-byte confirmations, explicit host-first confirmation order, point validation, constant-time proof checks and fresh private randomness per attempt. Use fresh domain labels for the new profile. Bind purpose, roles, profile, suite, SEC2 version, full UID, H, D, exact READY sample, attempt and both shares into the reviewed transcript. Derive a separate owner key from the PAKE shared secret and authenticated context using the profile's owner derivation. Do not derive it directly from digits. Remove commit and receipt keys and tags. Require independent review and cross-implementation vectors before adoption. See [RFC 9382 §§3–4](https://www.rfc-editor.org/rfc/rfc9382.html#section-3).

Only after successful PAKE proofs may the firmware use the candidate for one provisional HELLO on the owning link. Use the existing SEC2 key hierarchy, fresh ECDH and both nonces, original UID and directional tags. Use a new INSTALL bit in the already authenticated HELLO dflags byte for this provisional exchange only. Require the host to check it before sending FINISH and to verify the tag over those same flags. Require it clear on ordinary authentication, including recovery after reconnect. Assign the bit in the canonical repository. This separates installation from ordinary login without changing transcript layout. The candidate is unique to a single confirmed claim. The server may precompute the device tag, as SEC2 already does, but must keep it private until durable readback. The proof attests to firmware having followed this order. It cannot independently attest to physical flash durability.

Keep the display and input path trusted and private. A person who sees the digits can attempt to claim. Relaying a genuine exchange remains possible. Do not log digits or keys, expose challenge pixels through readback or put them in persistent content or caches. Use the existing access-controlled host credential storage policy.

## Firmware control flow

Keep one serialized owner of the transaction. No generic event queues, independent verification machine or recovery session. The display driver, crypto arithmetic and flash backend retain their own necessary bounded progress and drain rules.

| Controller phase | Allowed progress | Exit |
|---|---|---|
| Idle | Read status or admit START | Drawing |
| Drawing | Clear, draw, await physical completion, prepare B and send READY | Entry or cleanup |
| Entry | Accept SUBMIT(i), verify and send at most one result while live. Prepare the next B only on retry | Entry on retry, installing on correct proof, otherwise cleanup |
| Installing | Only one SEC2 HELLO and its FINISH, followed by the serialized write and existing SEC2 reply | Cleanup |
| Cleanup | Drain panel work and request restoration once where ordinary refresh provides safe recovery. Follow the bounded exception below. Release the link pin and only resources whose users have drained | Idle |

Use the expected message and existing crypto step to distinguish input, calculation and proof within Entry. Only admit input after the complete preceding response has drained. Advance i once on successful handoff of a retry MISMATCH(i). Building or re-enqueuing that reply cannot advance it. Within Installing, reuse SEC2’s P_AUTH_HELLOED on the reserved link for the pending installation handshake. Use the existing transaction phase and link binding to select INSTALL. Keep the authenticated INSTALL bit on the wire.

* **Before acceptance.** The earlier of claim expiry and applicable SEC2 pending expiry ends installation. Clear provisional material and start cleanup once. The claim deadline runs even before HELLO. After the first HELLO reply and expiry checks, refuse a duplicate HELLO with SEC_AUTH BUSY without changing the transcript, key or deadlines.
* **At serialized acceptance.** Consume the pending client authorization exactly once. Ordinary pending expiry and stall adjustments no longer apply to this installation. The host owes no further handshake input. A host timeout may close the link but cannot cancel the writer. Reuse the existing accepted ownership operation to distinguish this case. Keep the server proof and session material private in the existing SEC2 context. Never run a pending-handshake teardown that wipes this material during storage. No second HELLO or FINISH may replace or consume it.
* **After acceptance.** Only the original claim deadline governs time to release the live installation reply. Disconnect, authorized reset, storage failure or transport abandonment can suppress the reply. None can retract authorization or initiate a second write. Retire private material on activation or abandonment as appropriate. Keep ordinary session and login expiry rules unchanged. Service BLE and the watchdog during asynchronous work.

Keep SEC2 ownership independent of transaction phase. Existing P_NONE, P_AUTH_HELLOED and P_ROTATE already cover ordinary authentication and rotation. Preserve those, the live session flag and replay protection. Remove claim reservation callbacks in ordinary authentication, special readiness status and post-commit verification timers. Let only the one authorized installation handshake bypass the ordinary HELLO ring and claim-owned display busy condition. A retry or reconnect after durable ownership uses ordinary limits. Never clear the normal ring to permit a claim.

Use the same ownership evaluator for live and detached completions and the same claim cleanup routine for every presentation exit. Detachment ends the foreground wait and starts cleanup once. Late completion may settle ownership but cannot re-enter cleanup or send a reply. Retain independent writer identity, reset ordering and revocation.

**Restoration scope.** Where a failed restore can safely wait for the next normal refresh, omit the claim controller’s optional redraw retry. Retire the code, keep challenge pixels inaccessible, preserve the stale-glass warning and drain every outstanding user. Where that recovery is unsafe, retain at most one safe retry under existing driver constraints. No claim alarm governs cleanup. Do not change the panel driver or normal refresh policy.

### Admission barrier and key generation

SEC_STATUS and refused START requests leave LED patterns and buzzer tones untouched and spend no admission. If a script is running or an effect cannot be stopped safely, return BUSY before debit. For an otherwise eligible START, establish exclusive access before the single admission debit. Once accepted, stop standalone LED patterns and buzzer tones and cancel their pending timers and callbacks before drawing. Keep those outputs off through cleanup and discard the interrupted effects without replay.

At START, serialize all transport and local producers against one reservation. Refuse Busy before spending a Start if any previous mutating operation, pending write, readback, display job, DMA transfer or callback can still change protected state or expose challenge pixels. Include work between steps and queued work unless definitively retired. From reservation through safe cleanup, reject competing mutations on BLE and every other transport, including configuration, scripts, raw writes, display and firmware updates. Enforce the barrier before touching shared buffers, at execution and at each deferred step or commit. Only claim-owned work, its one authentication and nonconflicting status reads may proceed. A physical reset follows the ordering below.

A definitive no-write restores the evaluator’s access policy after safe cleanup. Never replay dropped commands. Durable success releases the barrier under the new owner only. If unresolved, release display resources when safe but keep the ownership access block across disconnect and sleep until reconciliation. Power loss runs boot evaluation before ordinary access.

Use unsigned 16-bit stored generations. Let G be the greatest generation in valid OS2K and OS2S records, including any surviving release tombstone, or zero when neither is valid. A valid OS2K already means claimed or locked, so it always refuses START. For an eligible device G therefore comes from valid OS2S or zero. Reject exhaustion at 65535 before debit and never wrap. Pin G under exclusive ownership of the records, revalidate at FINISH and abort on changed evidence. Install G + 1. For example, a surviving OS2S of 41 gives 42, even if a reset occurred. With both records erased and no other ownership evidence, begin at 1. No reset bypasses the evaluator.

### FINISH ordering and crash safety

1. Validate the complete SEC2 client proof using the pending handshake on the exact link. At the serialized acceptance point require elapsed time since START admission strictly below 180,000 ms, even if the proof was received earlier. Check connection and transaction generations, original reservation, configuration revision, unclaimed state, absence of other writers or reset and generation headroom. No candidate privileges before activation. A competing link cannot cancel or consume the handshake.
2. Serialize acceptance against disconnect, locally observed cancellation, expiry, reset and competing writes. A host cancellation that firmware has not observed cannot retract a delivered FINISH. If any wins before acceptance, erase the candidate and do not write. Keep the START barrier in force. Before any write invalidate queued pre-claim privileges. Advance an authorization generation separate from the BLE connection generation, or atomically discard and drain every prior command if the platform can guarantee that. Recheck at execution. Do not call a teardown that clears the provisional handshake. Once accepted, finish storage even on disconnect. Queue a later authorized factory reset behind writer quiescence and ownership resolution, suppress session promotion if reset is pending, then apply the existing reset procedure. Never retry the installation write automatically.
3. Write the existing 28-byte OS2K with claimed origin, next generation and candidate key. Require atomic replacement on every target. Require positive writer quiescence and fresh matching readback from durable storage, independent of any volatile write cache, including CRC, origin, generation and exact key. On an uncertain result run one fresh ownership check under existing backend service limits and SEC2 evidence rules. The live reply still requires an unexpired claim. Detached reconciliation has no additional claim timeout. A temporary I/O error is not evidence of absence. Never reopen claiming while a delayed write is possible.
4. **Decide once.** After writer quiescence, the evaluator classifies the durable record using all required reads and settles the Start on a conclusive outcome. A required lookup error blocks activation. A different durable owner remains authoritative and gets no installation reply. Keep the reservation and retained SEC2 reply material intact through the decision while the live exchange remains eligible. Never start secondary repair before the live reply decision.
5. **Hand the reply to SEC2 once.** At timely evaluator authorization of the exact expected record on the current live link with no reset pending, recheck the original claim deadline. No new time is allocated. Complete activation, open the session and let the existing SEC2 transmitter send the 18-byte response. Pin the original link instance and response through handoff. Keep transport-owned buffers alive through drain. Retry a busy enqueue only after definitive nonacceptance and source release while still live. If enqueue of the 18-byte reply is indeterminate, abandon it immediately. Never retry. Invalidate the session, close the link and hold borrowed bytes through drain. The durable owner stands. The host recovers by ordinary SEC2 if it cannot confirm success.
6. **Then restore.** Start cleanup immediately after final handoff or abandonment. Retire the firmware claim deadline at final handoff or abandonment. A successful session then uses ordinary SEC2 rules. The host keeps its own deadline through verified durable promotion. A transport borrow remains pinned until release. No panel work can delay the reply. Until restoration ends, return sealed BUSY for conflicting session commands without queuing them. Keep the normal session clock running. Qualify a lifetime covering cleanup and the first command or reauthenticate normally on expiry. A restore failure cannot erase ownership.

**Repair follows handoff or abandonment.** Schedule idempotent OS2S and at-rest marker repair through existing SEC2 maintenance only after the reply has been handed off or abandoned. For detached completion there is no live reply to wait for. Required evidence reads always precede authorization. Secondary repair writes never gate the proof or consume its handoff budget. A failed repair leaves durable ownership intact. Retry under existing evaluation rules. Keep conflicting writes and authorized reset serialized with any active repair until it drains. A pending authorized reset takes precedence over starting deferred repair.

Before reply transmission, serialize handoff against disconnect, reset and expiry. If any wins, discard unsent bytes, invalidate the session and close the affected link. Preserve durable ownership except through the authorized reset procedure. If final handoff wins, any subsequent reset follows ordinary claimed-device rules. Only a full, correctly framed response with a verified device tag received and processed during the live host operation permits starting promotion. A partial reply, even one containing all tag bytes, leaves the host unconfirmed. Recover through fresh ordinary authentication. Never repeat installation FINISH.

### When storage outlives the presentation

The **presentation** covers visible claiming, the original link pin, any permission to send the installation proof and subsequent safe panel restoration. The **ownership operation** begins at accepted FINISH and ends only on conclusive evidence. A storage timeout, disconnect, link reuse or cleanup callback cannot complete it.

* Before launching a write, transfer an independent copy of the 28-byte record to backend-owned storage. Retain a unique operation identity, expected generation, unresolved Start outcome, ownership block and any authorized deferred reset independently of the BLE instance. The backend cannot borrow the claim assembler or depend on a live connection. Keep completion state across retention sleep or inhibit that sleep. After a cold restart, ensure old writes cannot land before evaluating durable records under normal reset precedence.
* On disconnect, pending reset or expiry of the claim **before timely resolution**, end the foreground wait once. Suppress the reply, clear provisional session material, detach outstanding work to the existing evaluator and begin cleanup immediately. Retire the claim wakeup. A completed result handled after detachment can settle ownership only. If ownership is decided and handoff is pending, apply the reply abandonment rule. If restoration cannot use shared hardware safely, skip the conflicting work and record a qualification failure. Keep dependent resources pinned until callbacks drain.
* The serialized SEC2 ownership evaluator consumes the matching backend completion once, even after the claim controller returns to Idle. Ignore stale completions. Once quiescent, reread durable records. A conclusive result settles the Start once, applies ownership and services any deferred authorized reset before deferred repair under the existing reset policy. If required reads remain inconclusive after writer quiescence, keep the block and pending authorized physical reset. Quiescence alone never permits reset. Permanent I/O failure can block reset indefinitely. Preserve existing cold-boot reset marker rules. No reset bypass or retry timer is introduced. On a new connection or explicit status refresh request one coalesced recheck when idle. No periodic retry or automatic installation write. Wipe the backend copy on safe release. Late resolution can never send an old proof, open a session, restore a link or revive a code.
* End claim interaction at handoff or abandonment. Release the link pin when safe under existing transport drain rules. Unsafe driver resources stay quarantined until drained. Continuing ownership exclusion is independent of presentation time. A driver unable to meet its bounded drain contract fails qualification. A restart must apply the existing durable reset marker rules. A merely queued volatile reset request cannot guarantee persistence through power loss.

### Recovery decision table

Classify the backend result before decoding. An outstanding writer or I/O error blocks evaluation. A completed read with wrong length, invalid format or failed CRC yields an invalid record with no usable key or generation. Malformed OS2K alone does **not** count as stored secrets. That predicate comes from the existing configuration secret scan, independent of OS2K and the SEC2 at-rest marker. If the scan cannot establish the evidence, block and recheck. A first installation with invalid OS2K, empty configuration secrets and no marker or legacy key follows the empty row. An interrupted update must never manufacture a valid older owner.

Use the same ordered [SEC2 evaluator](https://github.com/OpenDisplay/Firmware_Unified/blob/9827804/shared/core/od_sec2.c#L253-L273) after power loss and on explicit recheck. OS2S retains independent generation and migration evidence. Never restore an older key simply because the newest record is malformed.

| First applicable durable evidence | Decision |
|---|---|
| Writer may still land, or lookup reports I/O error | Block access and report checking. Repeat evaluation only after quiescence. Timeout never grants access. |
| Valid OS2K older than valid OS2S generation | Lock under existing rollback protection. |
| Valid OS2K with no newer OS2S | Claimed. Schedule live repair only after FINISH handoff or abandonment. At boot or after detachment use ordinary maintenance. Repair missing, malformed or stale OS2S and synchronize the SEC2 at-rest marker idempotently under existing configuration rules. Retry incomplete metadata repair on later evaluation without rewriting the owner key. For a live installation, release the proof only for the exact expected origin, generation and key. Any different key ends the attempt without a proof. |
| No valid key and SEC2 at-rest marker present | Locked. |
| No valid key or marker and valid legacy encryption setting | Apply existing legacy migration and require ordinary authentication. |
| Configuration secrets present, OS2S missing | Unclaimed under the first-legacy-boot exception. Apply existing legacy-secret restrictions and migration bookkeeping. |
| Configuration secrets present, OS2S present but malformed | Same first-legacy-boot classification as missing OS2S, including legacy restrictions. No generation or flags are trusted from that record. |
| Configuration secrets present, valid OS2S | Unclaimed only with the existing LEGACY_SECRETS flag. Otherwise LOCKED and ineligible. |
| Remaining empty case | Unclaimed. Permit a new explicit selection after cleanup and admission checks. |

The three secrets rows run only after all key, marker and migration rows fail. Apply the same access decision on boot and live recheck. Existing SEC2 passes no state to its evaluator for both missing and completely read but invalid OS2S. This preserves that compatibility choice, including its inability to distinguish a first migration from damaged state in this row. Never classify an I/O error as malformed. Before allowing normal access after recheck, install the same legacy restrictions as on boot. All unclaimed outcomes still pass through ordinary eligibility checks. In the empty row, missing or malformed OS2S contributes zero and a valid tombstone still sets the generation floor.

The live path compares the exact expected record before handing out a session. If that evidence is unavailable after the live attempt ends, discard provisional material and recover by normal SEC2 authentication only. If a backend can tear an atomic replacement, it fails qualification. Test actual power cuts, cache-only readback and stale generation recovery on each backend.

## Single claim deadline

Use one rule on each endpoint. The transaction is live only while elapsed time is **strictly less than 180,000 ms** and the operation has not otherwise ended. At 180,000 ms expiry wins. Include sleep in elapsed time. Use full-width monotonic subtraction before narrowing any remaining value. A late wakeup cannot revive the transaction.

* **Host.** Record selection time once before connection setup. Use the remaining time for every wait, including READY, input, both corrections, SUBMIT result, staging, HELLO, FINISH, verification and promotion. Check immediately before sending START, SUBMIT, HELLO or FINISH, and before acting on callbacks. Include suspension using a suspend-inclusive monotonic source. Where unavailable, end the selection on suspension or on detecting it at resume before any callback can progress. If neither can be guaranteed, that host cannot qualify. A resumed selection never gets a fresh budget. The UI countdown is derived from the same timestamp. A displayed rounded value never authorizes a late action.
* **Firmware.** Pin the accepted START timestamp already held in admission history. It must retain millisecond resolution through retention sleep and use the same elapsed clock as the expiry checks. If necessary, change the precision of the existing origin. Never derive it from rounded wait seconds. Do not let a status read or history pruning remove it while live. Use existing main-loop service if it guarantees a prompt dispatch at expiry even with no traffic. Otherwise arrange one wakeup at the original deadline through the existing scheduler. Prevent sleep modes that cannot preserve the clock and wake service. Check elapsed time before dispatch, after deferred work, before drawing or transmitting, and at serialized FINISH acceptance. No phase deadline, per-attempt clock, click timestamp, mismatch alarm, storage timeout or cleanup alarm in the claim controller.
* **No renewal.** READY, MISMATCH, editing, a new click, stack backpressure, ordinary stall compensation, sleep and storage callbacks cannot move either endpoint’s origin. Perform work promptly. Known errors, disconnect, cancellation and ordinary SEC2 handshake failure can terminate early. Never wait out the budget on purpose.
* **Independent clocks.** No clock synchronization or timing exchange. Selection normally precedes admission. A FINISH sent just before host expiry can still reach a live device after host expiry. The host cannot infer rejection from its own timeout. The device checks its own clock when accepting FINISH. No transit allowance or last-second delivery guarantee is needed.

**Expiry service.** At the first dispatch at or after the deadline, retire the live exchange before other claim progress. Start disconnect, secret retirement and safe restoration without waiting for another request. A delayed wake never moves the acceptance boundary. On each supported target, measure lateness from the deadline to first expiry service under idle, retention sleep and worst supported load. Require service at the first available dispatch within the platform’s documented wake and scheduling bound. A live claim path that can sleep indefinitely or depends on the next BLE packet fails qualification. Use test instrumentation only. Do not add a periodic poll or a grace period.

### Wrong code and expiry

After a wrong confirmation wipe failed arithmetic. On attempts 1 and 2 retain the digits, prepare a fresh B and send MISMATCH promptly if still live. Reopen input immediately on a validated response with the original time remaining. A third mismatch retires the code and ends the challenge. If expiry wins during any calculation or while waiting to enqueue, suppress all unsent replies, including terminal errors. Never resend after ambiguous handoff.

1. At local expiry retire live callbacks, invalidate the challenge, close the affected link and begin safe cleanup. No asynchronous expiry message. Keep borrowed buffers pinned. Wipe provisional secrets as soon as existing users drain. No reboot, reset of rate limits or automatic START.
2. If the device deadline expires before firmware acceptance, no owner write is authorized. After acceptance, storage continues under the existing ownership evaluator. Suppress any unsent installation proof, discard provisional session privileges and preserve the writer, ownership block and deferred reset until safe resolution. If final handoff already won, ordinary SEC2 rules apply.
3. If the host can prove it never invoked FINISH, it may remove only its own unsent candidate under the store lock. Otherwise close the link, preserve the credential and ignore late callbacks. If promotion was in flight, keep whichever complete snapshot survives. After possible delivery report Ownership unconfirmed unless durable promotion was verified before expiry. Recover on the next ordinary authentication.

**Example.** Selection is at second 0 and admission at second 3. On this illustrative timeline the host expires at 180 and firmware at 183. The host invokes FINISH at 179.9. Firmware can accept at 180.1 if disconnect has not won. A reply arriving at 181 is too late for that host operation. The host has closed or is closing the link, retains the staged key and ignores the reply. If the write instead completes at 184, firmware can settle ownership but never release a late installation proof.

### Limits outside the claim timer

Discovery precedes selection. Existing admission controls, driver safety and drain rules, ordinary SEC2 pending and session limits, and ownership reconciliation remain in force. The claim deadline guarantees no minimum entry or correction time. It does not bound cleanup or ownership reconciliation. Slow setup consumes time available to the user. Fast setup can leave the code usable for nearly three minutes. Keep the submission limit and code retirement rules.

**Admission and cooldown.** Count START when admitted, before drawing. Permit at most three admissions in the preceding 600 seconds of continuous operation, excluding admissions exactly 600 seconds old. Refusals cost nothing. Retain existing history across disconnect and retention sleep. A cold restart clears volatile admission history.

Settle each admission exactly once on durable ownership or definitive failure, including cancellation or expiry before FINISH acceptance. Unresolved storage blocks admission and cannot be counted as a failed write. At the instant of definitive failure, evaluate the rolling admission history once. If three qualifying admissions are present and all three have failed, fix the existing cooldown end at that instant plus 600 seconds. Later pruning, status reads or reconnects cannot shorten or extend it. A cooldown ends at equality. Check the later of cooldown end and rolling admission availability on demand. Encode only the remaining wait rounded up to seconds. No new wakeup. Settle a terminal mismatch before encoding its wait. Cleanup can independently report BUSY.

For admissions at 0, 200 and 590 seconds with the first two already failed, a third failure at 595 fixes expiry at 1,195. A request at 601 still waits 594 seconds. If the third failure instead occurs at 620, the first admission has already aged out, so no cooldown starts.


## Interruptions

| Last event | Firmware | Host on next contact |
|---|---|---|
| Host can prove FINISH was never invoked | Cancel on observed disconnect or expiry, wipe, drain and restore. No write. | Start over by explicit selection with a new code if eligible. |
| Staging fails or cancellation wins before invocation | Disconnect ends the provisional exchange. | Block delayed sends. Remove only a provably unsent candidate. |
| FINISH invoked, including API failure or unknown delivery | Either no accepted write or one ownership operation. Never resume the old exchange. | Close the affected link, retain the credential and report Ownership unconfirmed. Never resend FINISH. |
| Key written, then power or link lost before response | Recover from OS2K using normal boot rules. | Authenticate normally with the staged key and original UID. Promote on verified success. |
| Readback uncertain or write still draining | Block access. After quiescence reconcile once, then recheck on a later connection or boot if needed. | Keep pending credential. Do not retry claim while blocked. |
| Verified, host exits before promotion or local save fails | Ownership stays durable. | Read the active and pending credentials on restart. Authenticate normally with the saved owner or resume the pending pass as applicable. |
| Panel restore fails | Release only after safe drain. Keep owner. | Report verified ownership independently of panel state. |

### Host recovery with one atomic save

Use the [existing credential store](https://github.com/OpenDisplay/py-opendisplay/blob/2ffdad3/src/opendisplay/sec2/keystore.py#L453-L499). Keep the full UID, stable challenge ID and credential together. Treat every staged key surviving a host restart as possibly installed. Keep the existing per-UID lock and recovery cursor. Do not persist a sent flag or create a separate promotion journal.

**Retention and capacity.** In the live operation, remove a provably unsent record only under the UID lock after fencing off all sends and checking record identity and revision. After a crash there is no such proof. Never expire, overwrite or evict uncertain keys because of age, storage pressure, a status reply or a failed pass. Successful promotion retires only the matching pending record. Preserve unrelated candidates. This deliberately allows the store and recovery time to grow. Use the existing storage preflight and atomic staging failure path. If space is insufficient, stop before FINISH, retain existing records and report the storage failure. No new journal, pruning job, firmware state or recovery exchange.

**On verified success**, under the UID lock recheck the claim deadline if installing, the current operation, candidate identity and store revision. In one atomic durable replacement set the verified active credential, remove only its matching pending copy and clear the recovery pass for that UID. Preserve unrelated pending records, including later arrivals. Reject stale writes if the operation or store changed. Read back the active UID and key and check that the operation is still live before showing success. Ordinary recovery uses its own SEC2 rules after the claim has ended. This changes the Python store's current two-save promotion. Require equivalent atomicity from every participating host.

| What survives interruption | Next action |
|---|---|
| Old snapshot | The candidate stays pending. Resume any frozen pass at its saved cursor. If it predates this candidate, offer explicit recovery with a fresh pass after exhaustion. |
| New snapshot, even before readback or UI success | The active key is recoverable and the old pass is gone. Authenticate the active key normally first. Do not resume an obsolete pass. |
| Save outcome unknown or callback late | Reopen the store under the lock. Use whichever complete snapshot survived. Never roll back or overwrite newer credentials from a late callback. |

**On reconnect**, use advisory status to choose the next operation. With the capability bit set, handle CHECKING_STORAGE first as defined above. A definitive lock blocks access. If unclaimed and eligible, allow explicit reselection without deleting credentials. If claimed, resume an existing pass or start one with the active key first, then pending keys newest first. Freeze the record IDs for that pass. New arrivals wait for the next pass. Keep the cursor durable across waits, reconnects and restarts. Check each response against the current UID, attempt and live link.

| Ordinary SEC2 result | Automated action |
|---|---|
| Full verified FINISH with INSTALL clear | Confirm the matching key and retire the pass in the single save above. |
| Explicit FINISH refusal AUTH_FAILED (0x07) on that exchange | Advance to the next retained candidate once. Persist only the cursor. This is a scheduling hint and never evidence for deleting a key. |
| Busy, rate limit, disconnect, timeout, malformed reply, bad server tag or ambiguous error | Pause on this candidate. Resume on the next authorized opportunity with ordinary rate limits. Never infer a wrong key from silence. |

A completed pass without success ends as **Ownership unconfirmed**. Start another pass only by explicit recovery. If a transport cannot distinguish the FINISH refusal, offer an explicit **Try next saved credential** during recovery only. Move at most one position per request without discarding anything or bypassing rate limits. Never prompt during the three-action happy path. Losing the only usable copy can require a physical reset.

## Required changes and qualification

| Area | Changes |
|---|---|
| Canonical opendisplay-protocol | Revise SEC_AUTH framing and section 15, status capability and field meanings, provisional SEC_AUTH admission and FINISH contract. Assign a noncolliding opcode and subcommands, specify direct START, 93-byte READY with remaining firmware claim milliseconds and updated transcript vectors, 97-byte SUBMIT, 32-byte PROOF and both mismatch lengths, define exact transcript bytes, failure codes including the UNSUPPORTED refusal reason, single-value rules, upgrade behavior and vectors. Publish as a coordinated breaking claim change. |
| Firmware_Unified | Import approved headers. Replace od_ble_claim controller, service and runtime coordination with one serialized flow. Reuse the SEC2 body array and TX. Remove commit/receipt crypto. Update od_sec2.c auth_hello, auth_finish and dispatch gating. Keep a single SEC2 ownership evaluator for boot and recovery. Reuse the pinned START time for expiry. Remove claim phase and attempt clocks. Implement platform revocation, quiescence and timing hooks, panel drain, entropy and workspace ownership. |
| py-opendisplay | Start one countdown on selection. Send START directly for fresh selections. Pin the READY UID. Replace claim.py polling and wire.py v1 framing. Reuse session.authenticate with a guard immediately before invoking FINISH, original UID and cancellation within the remaining host budget. Keep durable staging. Replace two-save promotion with one atomic owner, pending-list and pass update. Map only the current FINISH AUTH_FAILED to automatic advance. Never log success on device tag alone if promotion failed. |
| CLI, browser and Home Assistant | Preserve three actions, immediate inline retries, automatic discovery and availability updates, direct BLE requirements, offline use and unresolved-credential recovery. Require compatible versions. Existing owners continue ordinary SEC2 independent of claim support. |

Acceptance checks before release follow.

1. Cut power before and after OS2K with OS2S absent, at 41, 65534 and 65535. Expect generation 1, 42, 65535 or refusal respectively. Verify reboot before either metadata repair and re-evaluation after each repair.
2. Cross malformed OS2K with absent and present markers, valid legacy configuration, configuration secrets, invalid OS2S and I/O errors. Verify ordered decisions, including the empty row and no proof on nonmatching readback.
3. Pause a mutating operation between steps on each transport. START must refuse without debit. Race reset immediately before and after acceptance. Verify barrier release on definitive no-write, retained block on uncertainty and no stale operation after success.
4. Test local elapsed values 179,999, 180,000 and 180,001 ms at every handoff and serialized FINISH acceptance. Only the first is eligible. Verify sleep, delayed callbacks and stall compensation never extend the claim.
5. Run two corrections, including one received with five seconds remaining. Verify unchanged selection and admission timestamps, immediate refocus, fresh shares and no fourth submission.
6. Delay connection, draw and READY independently. Verify all consume the original time. Exercise a silent peer, cancellation during drawing and expiry before READY. Keep stale pixels inaccessible.
7. With no key, marker or migration and configuration secrets present, verify missing and CRC-bad OS2S both take the restricted legacy row, valid unflagged state locks, valid flagged state stays restricted, and I/O failure blocks. Repeat on boot and recheck. Verify generation exhaustion in both status and refusal without debit.
8. Complete an accepted write after claim expiry with disconnected BLE, recycled handle and queued factory reset. Require one ownership decision before reset, no stale proof or session and safe late buffer release. Repeat with read errors, definitive absence and a duplicate completion.
9. Reproduce the offset-clock example. Force expiry immediately before and after the host invokes the FINISH write. Verify the host keeps any possibly installed key, never resends installation FINISH and recovers normally.
10. Put the matching pending credential beyond the ordinary authentication allowance. Interrupt with a rate limit, reconnect, restart the host and append a newer record. Verify eventual promotion of the older match without evicting unresolved keys. Measure storage growth, usable capacity and elapsed time to the oldest match under ordinary rate limits for each supported host. Exhaust storage during staging and verify no FINISH and no eviction.
11. Compare the wakeup and dispatch checks with the single elapsed-time rule across sleep, uptime wrap, stale generations and a recycled connection handle. Measure the first expiry dispatch with no BLE traffic and with the longest supported sleep. Reject a seconds-only origin. Exercise host suspend during staging and during FINISH delivery.

12. Test an authorized reply handed off just before expiry and an unsent reply still waiting at expiry. Abandon only the latter. Preserve ownership and drain transport borrows.
13. Cut power before and after the single host save and before readback. Recover the pending or active match respectively. Delay an older promotion past a newer one and confirm no overwrite.
14. Confirm only a correlated ordinary FINISH AUTH_FAILED advances automatically. Exercise a generic disconnect, rate limit and invalid device tag. Confirm manual recovery never skips two candidates or deletes a credential.
15. Disconnect while reconciliation is active. Delay backend completion and restoration past three minutes. Require one ownership decision, no stale proof, no claim alarm and no unsafe release.

16. Count application traffic for fresh selection and zero, one and two errors. Verify no mandatory status read, no HELLO on mismatch and one READY value. Test missing values, claim write 100/101 and notify 96/97, auth write 85/86 and notify 84/85, MTU 88/89 and 103/104, negotiated MTU over 200, UID disagreement, incompatible firmware, a known pending credential and an already claimed device. A refusal costs no Start. A UID mismatch discovered after admission uses that Start, wipes the challenge and never overwrites a host key.

17. Trace workspace acquisition through initial and retry B, idle entry, sleep, cancellation, expiry and teardown. Check immediate next messages, stack borrows, stale callbacks, value size boundaries, identical frozen READY bytes and independent A and B on every correction. Expire during retry B preparation. Confirm no late response.

18. Exercise ordinary login, installation and recovery with whole messages from Write Requests, Write Commands and any driver-supported assembled writes. Check that raw Prepare chunks never reach dispatch. Test wrong constants, split application inputs, oversize and truncated values. Check HELLO ceilings 84, 85, 86, 244 and 245. Confirm no continuation state or fragment timeout. Verify ordinary login on an upgraded claimed device and old single-value host. Exercise TX congestion, delayed release, busy READY resampling and immediate SUBMIT.
19. Exercise slow staging on all three ordinals without renewing the deadline. Test exact OS2K with OS2S read error versus later repair failure. Test admissions at 0, 200 and 590 seconds with failures at 60, 260 and 620. Expect no three-admission cooldown at 620. Test recovery with a frozen pass older than a lost installation reply. Repeat with the third failure at 595 instead. Confirm rate limiting at 601 and 1,194.999 and cooldown expiry at 1,195, subject to other eligibility checks.

20. For each ordinal verify one preparation per fresh B, unchanged B and ordinal on rejected enqueue, one advance per accepted correction and no fourth B. Check the body sizes in this report and B offsets 28 and 3. Verify that a sampled value never changes the host countdown.
21. Validate READY remaining-millisecond samples 1 and 180,000. Reject zero and 180,001. Check identical READY sample bytes across corrections, distinct attempt transcripts and no countdown reset. Exercise ordinary SEC2 expiry before claim expiry and vice versa. Delay the write beyond ordinary pending expiry after acceptance while still within the claim deadline. Inject a stall check. Require retained proof material, one write and exactly one eligible reply. Repeat beyond claim expiry and require no reply.
22. Confirm a single cleanup on live and detached exits. Verify one restoration request where safe, the existing bounded exception elsewhere and no driver changes. Confirm late completion never restarts presentation.

### Acceptance checks for claim and recovery

| Finding | Exercise | Required result |
|---|---|---|
| 1 | FINISH accepted at 100 s, ordinary pending expiry would fall at 110 s, durable evidence at 112 s | No pending cleanup at 110. Reply once if still live and authorized. Repeat with expiry before acceptance and expect no write. |
| 2 | Retry connection before START, then disconnect after START. Inject a FINISH API error and a verified reply after host expiry in separate runs. | Same original budget before START, no in-selection reconnect after START, credential survives both uncertain outcomes. No stale promotion. |
| 3 | No BLE traffic through 180,000 ms, retention sleep, host suspension | Deadline wins at equality. Measure dispatch lateness and verify no late acceptance or renewed countdown. |
| 4 | Ordinary authentication wait or cancellation would extend beyond claim expiry | End live work at the original deadline. Retain backend drain obligations. |
| 5 | Simulate definite rejection, accepted enqueue with outstanding borrow and indeterminate final enqueue | Only definite rejection allows retry after release. Pin borrowed bytes. Invalidate the session and close on uncertainty. Preserve ownership. |
| 6 | Settle the third failure at 595 versus 620 s in the admission example | Only the former fixes a cooldown. Later pruning cannot cancel it. |
| 7 | Crash after staging, fill the store and recover an old candidate | No automatic eviction or lost matching key. Measure recovery growth. No FINISH on failed staging. |
| 8 | Check 93-byte READY and 97-byte SUBMIT bodies against 97-byte and 101-byte framed values | Reject invalid samples, bind valid bytes, never restart a countdown. |

### Additional consistency checks

| Case | Expected result |
|---|---|
| Late SUBMIT at device expiry | Silent retirement and link closure. No error sent after expiry. |
| Stray SUBMIT during Installing | End an unaccepted installation. Preserve any accepted writer. |
| Wrong ordinal, invalid A or A equal to B | Terminal while live. No retry B. |
| Duplicate HELLO before FINISH | BUSY after the first reply, preserving the pending transcript and original deadline. |
| Uncertain storage and pending physical reset | Keep credentials and access block. Resolve ownership before reset. |
| Slow secondary repair | Authorize and hand off the installation reply first if live. |
| Unsupported START with other refusal reasons | Check support first. Refuse before debit. A silent peer consumes only the remaining original time. |
| Host expires during atomic promotion | Preserve the complete pending or active snapshot. Never issue a late success callback. |

Test matching and mismatched vectors for all three attempts, invalid fixed headers, duplicate clicks, replay, link handle reuse, expiry boundaries, stale work, competing transports, old clients, full HELLO ring, loss of either FINISH value and every power cut around OS2K/OS2S. Confirm zero writes for wrong codes. Instrument that the device tag cannot leave before readback. Test promotion interruption and two unresolved records for one UID. Exercise all existing lock, migration, rotation, release, reset and encrypted-session tests. Run host gate and integrated release builds. Verify slow panels, entropy, watchdog, BLE service, connected stack, RAM and timing on every target.

## BG22 sizing evidence

**No measured R13 flash savings.** Reuse the existing admission origin, controller phase, pending SEC2 context, writer identity, reply slot and cleanup path. The host handles credential retention and uncertainty. Keep qualification instrumentation out of release firmware. Compare complete paired release links under identical features, optimization, LTO and platform hooks. Check the map for duplicate timer logic, copies of the proof and extra queue storage. Include any cost of improving admission clock precision. The historical estimates below are planning evidence only.

Source baseline is upstream Firmware_Unified slideshow 9827804, canonical protocol f3072d0 and Python host 2ffdad3. Release-size experiments used ARM GCC 12.2.1, LTO, RTT off, build ID 9827804 and the existing panel path. Sizes are bytes from the application origin to the linked storage allocation. The 253,952-byte boundary leaves a 251,904-byte target with the required 2,048-byte margin.

| Configuration | Flash | Saved vs candidate | Over target |
|---|---:|---:|---:|
| Firmware with new claim disabled | 234,820 | — | 17,084 free |
| Current claim candidate | 263,192 | — | 11,288 |
| Simplified sizing model without later ownership recheck | 254,432 | 8,760 | 2,528 |
| Simplified sizing model with recheck | 255,104 | 8,088 | 3,200 |

**Budget around 8 KB gross savings for planning.** The compact model still overflows physical application space by 1,152 bytes. Only the disabled baseline is a successful normal BG22 build. Candidate and model are sizing links with missing od_hal_secret_idle and od_claim_app_revoke hooks. The model approximates timing, error paths, retry and asynchronous recovery, uses placeholder wire values and has not passed conformance tests. No target fit is claimed. An additional experiment retaining the recheck, omitting BearSSL P-256 and force-linking SDK point multiply and add yielded 249,344 bytes. That image lacks a working curve adapter and cannot establish fit or correctness. Measure that separate opportunity with a validated implementation. No Telink, ESP32, Nordic or hardware results were obtained for this proposal.

## Retained decisions and release gates

* Preserve SEC2 rollback, pre-write revocation, missing-key evidence and the authenticated INSTALL purpose. Never infer successful installation from timeout or advisory status.
* Validate the three-minute experience on slow panels. A correction does not grant extra time. Protect unresolved credentials across timeout, restart and cancellation.
* Wrong selections and cancellations consume admission budget. The rolling policy limits admissions. An older challenge can carry submissions into a later window. Preserve up to three submissions per admitted challenge without claiming a strict rolling submission count.
* Keep the ownership recheck. The simplified design still needs roughly 3,200 bytes of additional BG22 savings before integration costs. Do not promise release support until the complete build and qualification pass.

All acceptance checks are proposed tests. Implementation, build, cryptographic validation and hardware qualification remain pending.
