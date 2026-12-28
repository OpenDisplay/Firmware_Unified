/* od_sec2.h -- SEC2: device key, claim, authenticated sessions, sealed records.
 *
 * The normative text is docs/SECURITY_V3.md. This module implements sections 2-6,
 * 8, 9 and 11 for one BLE application connection:
 *   - the key records OS2K / OS2S and the claim evidence part of the boot decision (10.1);
 *   - SEC_STATUS 0x0054, SEC_AUTH 0x0056 (plaintext, whole values);
 *   - SEC_KEY 0x0057 (sealed only);
 *   - the record layer: per-direction CCM keys and counters (9.4, 9.5);
 *   - the handshake rate limiter (8.7).
 * BLE claim admission and proof are handled by od_ble_claim_service.h.
 *
 * NO KEY IN THIS HEADER'S STRUCTS. Record keys live in od_hal_crypto slots 0 (h2d) and 1 (d2h).
 *
 * WHAT IS NOT HERE: claim-mode entry, the boot history and the setup screens (od_claim_mode.h),
 * the config-side rules (od_cfg_policy.h: secrets, 0x27 at rest, the secret scan of rows 5-7),
 * factory reset (od_factory_reset.h). All reached through od_sec2_app.h.
 *
 * CONTEXT: single loop/main task. No locks, no allocation.
 */
#ifndef OD_SEC2_H
#define OD_SEC2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "od_caps.h"
#include "od_cmd.h"
#include "od_hal_crypto.h"
#include "od_hal_secret.h"
#include "od_sec2_wire.h"
#include "od_span.h"
#include "od_txq.h"
#include "opendisplay_structs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------------- sizes --- */

#define OD_SEC2_UID_LEN        8u
#define OD_SEC2_POINT_LEN      64u
#define OD_SEC2_TA_LEN         178u   /* "OD2/auth"(8)  02 dflags uid Qc Qd Nc Nd */
#if OD_CAP_BLE_CLAIM_V2
#define OD_SEC2_BODY_MAX       128u
#else
#define OD_SEC2_BODY_MAX       82u
#endif
#define OD_SEC2_REC_HDR        4u     /* ctr:4 LE */
#define OD_SEC2_TAG_LEN        OD_HAL_CRYPTO_TAG_LEN
#define OD_SEC2_H2D_MIN        (OD_SEC2_REC_HDR + OD_SEC2_TAG_LEN)          /* 16 after cmd */
#define OD_SEC2_D2H_OVERHEAD   (1u + OD_SEC2_REC_HDR + OD_SEC2_TAG_LEN)     /* 17 */
#define OD_SEC2_SEALED_MAX     (OD_BLE_MAX_FRAME - 3u)                      /* 253 */
#define OD_SEC2_PLAIN_RESP_MAX (OD_SEC2_SEALED_MAX - OD_SEC2_D2H_OVERHEAD)  /* 236 */
#define OD_SEC2_PLAIN_MAX      (OD_SEC2_SEALED_MAX - 2u - OD_SEC2_H2D_MIN)  /* 235, H->D payload */
/* The last usable record counter (section 9.5). OD_SEC2_TEST_CTR_MAX exists only so a host
 * suite can reach exhaustion without four billion seals; no target sets it. */
#ifdef OD_SEC2_TEST_CTR_MAX
#define OD_SEC2_CTR_MAX        OD_SEC2_TEST_CTR_MAX
#else
#define OD_SEC2_CTR_MAX        0xFFFFFFFEu
#endif

#define OD_SEC2_OS2K_LEN       28u
#define OD_SEC2_OS2S_LEN       16u

OD_STATIC_ASSERT(OD_SEC2_TA_LEN == 8u + 1u + 1u + 8u + 64u + 64u + 16u + 16u, "Ta is 178 bytes");
OD_STATIC_ASSERT(OD_SEC2_TAG_LEN == 12u, "SEC2 records carry a 12-byte tag");
OD_STATIC_ASSERT(OD_SEC2_PLAIN_RESP_MAX == 236u, "a sealed D->H frame carries 236 bytes");
OD_STATIC_ASSERT(OD_SEC2_STATUS_LEN == 2u + 1u + 1u + 1u + 2u + 8u + 2u + 1u + 1u,
                 "SEC_STATUS is 19 bytes");

/* Timing (section 17). */
#define OD_SEC2_HELLO_TO_FINISH_MS  30000u
#define OD_SEC2_RATE_WINDOW_MS      60000u
#define OD_SEC2_RATE_EVENTS         10u
#define OD_SEC2_STRIKES             3u
#define OD_SEC2_DEFAULT_TIMEOUT_S   3600u
/* A gap this long between two od_sec2_pump() / handshake calls means the loop itself was blocked
 * (a blocking display pass on BG22, a synchronous refresh elsewhere); a pending handshake's
 * timers are moved forward by the gap, so the device's own stall never expires a peer's step. A
 * connected loop runs far more often than this (every connection event). */
#define OD_SEC2_STALL_MS            2000u

/* --------------------------------------------------------------------------- key records --- */

#define OD_SEC2_ORIGIN_CLAIMED 0x01u
#define OD_SEC2_ORIGIN_LEGACY  0x02u

#define OD_SEC2_OS2S_FRESH          0x01u
#define OD_SEC2_OS2S_LEGACY_SECRETS 0x02u
#define OD_SEC2_OS2S_MIGRATED       0x04u
/* Superseded copies of secrets may still sit in the raw storage medium (SECURITY_V2 10.4a): run
 * od_claim_app_storage_purge() at the next boot, then clear. Set by UNCLAIM and factory-reset R6.
 * Firmware that predates the bit ignores it. */
#define OD_SEC2_OS2S_PURGE          0x08u
/* Bits 4-6 count the update windows since the last factory reset (od_claim_mode.h). Bit 7 is never
 * stored: an eighth window would carry into it. */
#define OD_SEC2_OS2S_WINDOW_ONE     0x10u
#define OD_SEC2_OS2S_WINDOW_FULL    0x80u

struct od_sec2_key_rec {
    uint8_t  origin;
    uint16_t gen;
    uint8_t  key[16];
};

struct od_sec2_state_rec {
    uint8_t  flags;
    uint8_t  short_boots;
    uint16_t key_gen;
};

void od_sec2_os2k_encode(const struct od_sec2_key_rec *k, uint8_t out[OD_SEC2_OS2K_LEN]);
bool od_sec2_os2k_decode(const uint8_t in[OD_SEC2_OS2K_LEN], struct od_sec2_key_rec *k);
void od_sec2_os2s_encode(const struct od_sec2_state_rec *s, uint8_t out[OD_SEC2_OS2S_LEN]);
bool od_sec2_os2s_decode(const uint8_t in[OD_SEC2_OS2S_LEN], struct od_sec2_state_rec *s);

/* X < p, Y < p, Y^2 = X^3 - 3X + b (section 2). */
bool od_sec2_point_valid(const uint8_t q[64]);

/* ------------------------------------------------------------------------------- state --- */

enum od_sec2_state {
    OD_SEC2_UNCLAIMED = 0,
    OD_SEC2_CLAIMED,
    OD_SEC2_LOCKED
};

/* The boot decision without the secret scan (section 10.1 rows 1-4 and 8; rows 5-7 evaluate as
 * row 8). Reads OS2K and OS2S; `sec` is the 0x27 as stored (NULL when there is none). Row 4 (an
 * unmigrated 2.x key) migrates by writing OS2S and then OS2K. Resets all RAM state. Targets call
 * od_security_boot() (od_claim_mode.h), which uses od_sec2_boot_ex(); tests use either. */
enum od_sec2_state od_sec2_boot(const struct SecurityConfig *sec);

/* The full boot decision: as od_sec2_boot(), plus rows 5-7. `has_secrets` says the stored config
 * carries a WiFi password or FindMy key material (od_cfg_policy_stored_has_secrets()). */
enum od_sec2_state od_sec2_boot_ex(const struct SecurityConfig *sec, bool has_secrets);

/* A single quiescent read of both records. The caller wipes the snapshot
 * after consuming it. An idle check after boot has no expected generation. */
struct od_sec2_records {
    enum od_secret_status key_status, state_status;
    uint8_t key[OD_SEC2_OS2K_LEN], state[OD_SEC2_OS2S_LEN];
};

struct od_sec2_evidence {
    enum od_sec2_state state;
    bool known, durable;
};

/* Evaluate without changing live state or repeating migration or reset. */
struct od_sec2_evidence od_sec2_evaluate(const struct od_sec2_records *records,
                                         const struct SecurityConfig *sec, bool has_secrets,
                                         const struct od_sec2_key_rec *expected);
bool od_sec2_owner_read(struct od_sec2_records *records);
/* After the live reply is handed off or abandoned. */
void od_sec2_owner_repair(void);

/* The serialized consumer hands the encoded record to the writer once and
 * wipes it after submission. Only a fresh snapshot after writer drain may
 * settle the same transaction. Disconnect does not release this fence. */
bool od_sec2_owner_begin(uint64_t transaction, const uint8_t owner[16],
                         uint8_t out[OD_SEC2_OS2K_LEN]);
bool od_sec2_owner_pending(void);
#if OD_PURGE_REWRITES_STORAGE
/* UNCLAIM succeeded in this boot. Nobody can claim before the next boot has purged, so the target
 * restarts as soon as the link has ended. False after that boot, whether or not the purge worked. */
bool od_sec2_restart_due(void);
#endif
bool od_sec2_boot_uncertain(void);
/* Only rows without valid OS2K require the stored configuration scan.
 * Pass NULL at boot to perform that scan on claim-capable targets. */
bool od_sec2_owner_config(const struct od_sec2_records *records,
                          const struct SecurityConfig **sec, bool *secrets);
enum od_sec2_state od_sec2_boot_checked(const struct SecurityConfig *sec, const bool *has_secrets);
bool od_sec2_owner_refresh(const struct od_sec2_records *records,
                           const struct SecurityConfig *sec, bool has_secrets);
struct od_sec2_evidence od_sec2_owner_settle(uint64_t transaction,
                                             const struct od_sec2_records *records,
                                             const struct SecurityConfig *sec, bool has_secrets);

/* Initialize LOCKED without reading, migrating or repairing ownership records. */
void od_sec2_boot_locked(void);

/* A factory reset that could not erase the key (FACTORY_RESET.md stage 4): LOCKED for this boot,
 * whatever the records say. */
void od_sec2_force_locked(void);

#if OD_CAP_BLE_CLAIM
/* Retry an unresolved STATE read before clearing history, leaving ownership undecided. */
enum od_secret_status od_sec2_history_refresh(void);
#endif

/* OS2S as od_sec2 holds it (read at boot, kept current). *valid = the record was readable. */
void od_sec2_os2s_get(struct od_sec2_state_rec *out, bool *valid);

/* Replace the flags and short_boots of OS2S (key_gen is od_sec2's) and store it. false = the
 * write failed (the RAM copy still changes: the next boot re-reads the medium). */
bool od_sec2_os2s_put(uint8_t flags, uint8_t short_boots);

/* Constant-time: is `key` the device key? false unless CLAIMED. */
bool od_sec2_key_is(const uint8_t key[16]);

#if OD_STORE_SLIDESHOW
/* Names the current claim or unclaimed period, from the owner key and the key generation, which
 * every claim, rotation and unclaim changes. 0 = it could not be computed. Not for use while
 * LOCKED. */
uint32_t od_sec2_period(void);
#endif

/* UNCLAIMED with the LEGACY_SECRETS flag (section 10.5). */
bool od_sec2_legacy_secrets(void);

enum od_sec2_state od_sec2_state(void);

/* READ_IDENT tail flags bits 3-6 (SEC_V2 always set). */
uint8_t od_sec2_ident_flags(void);

/* MSD status bit 3 on 3.x: CLAIMED or LOCKED. */
bool od_sec2_needs_session(void);

/* Section 6.1: DFU transports (ESP32 / Nordic SMP, the Telink updater) refuse requests until a
 * sealed ENTER_DFU unlocks them. True in every state: only a claimed device can open the session
 * that seals one, so an unclaimed or LOCKED device has no update path over the air, except in the
 * update window of a target that has one (od_claim_mode.h). Never from the 0x27 bytes at rest. */
bool od_sec2_dfu_needs_unlock(void);

/* A session exists, is within its lifetime (an expired one is torn down here) and belongs to
 * this reply target. */
bool od_sec2_session_live(const od_reply_t *rp);

#if OD_CAP_STORE_INVENTORY || (defined(OD_IMGSTORE_GROUPS) && OD_IMGSTORE_GROUPS)
/* Snapshot the live SEC2 generation owned by this BLE route. The session ID
 * is internal. Valid only for the dispatch pump. */
bool od_sec2_session_snapshot(const od_reply_t *rp, uint8_t sid[16],
                             uint32_t *now_ms, uint32_t *remaining_ms);
/* The same answer without side effects: an expired session reads as gone but is left for the
 * pump to tear down. */
bool od_sec2_session_peek(const od_reply_t *rp, uint8_t sid[16]);
#endif

/* Drop the session and the pending handshake or rotation.
 * For disconnect and od_core_reset(). */
void od_sec2_disconnect(void);

/* K_lan = KDF(K_dev, "OD2/k-lan", uid), the LAN TLS-PSK. false unless CLAIMED. */
bool od_sec2_k_lan(uint8_t out[16]);

/* K_v1 (section 10.2), the 0x27 key at rest. Requires a durable owner. */
bool od_sec2_k_v1(uint8_t out[16]);

/* K_dev itself, for the claimed read view of 0x27 (section 10.2; a sealed read only). */
bool od_sec2_k_dev(uint8_t out[16]);

/* ---------------------------------------------------------------------------- commands --- */

/* 0x0050, 0x0054, 0x0056: always plaintext (section 6 rule 1). Spends one unit of `r`
 * at most. Never ACCEPTED. */
od_frame_outcome_t od_sec2_command(od_tx_reservation_t *r, const od_reply_t *rp, uint16_t cmd,
                                   od_span_t body);

/* 0x0057, reached only through the gate with a verified record. */
od_cmd_result_t od_sec2_key_cmd(const od_cmd_ctx_t *ctx, od_span_t body);

/* Service claim work and the ordinary pending-handshake clock. */
void od_sec2_pump(void);
uint16_t od_sec2_owner_generation(void);
bool od_sec2_install_expired(void);
void od_sec2_install_open(void);
void od_sec2_install_hello_sent(void);
void od_sec2_install_reply(uint8_t out[18]);

/* Borrow only under serialized dispatch exclusion. Give back before HELLO. */
od_mut_span_t od_sec2_claim_buffer(void);

/* -------------------------------------------------------------------------- record layer --- */

enum od_sec2_open {
    OD_SEC2_OPEN_OK = 0,
    OD_SEC2_OPEN_NO_SESSION,       /* FE */
    OD_SEC2_OPEN_RECORD,           /* shorter than a record: sealed F1, no strike */
    OD_SEC2_OPEN_REPLAY,           /* counter 0 / 0xFFFFFFFF / seen / out of window: F2, no strike */
    OD_SEC2_OPEN_BAD_TAG,          /* F3, one strike */
    OD_SEC2_OPEN_BAD_TAG_TEARDOWN, /* the third strike: F3 sealed, then the session goes */
    OD_SEC2_OPEN_CRYPTO_ERROR,     /* engine fault: no strike */
    OD_SEC2_OPEN_NO_ROOM
};

/* Open one H->D record: rec is [ctr:4 LE][C][T:12], the frame after the opcode. out receives
 * the payload (rec.n - 16 bytes); ON ANY NON-OK RESULT out IS UNDEFINED. The counter is checked
 * before decrypt and committed only after the tag verified. */
enum od_sec2_open od_sec2_open(uint16_t cmd, od_span_t rec, uint8_t *out, size_t out_cap,
                               uint16_t *out_len);

enum od_sec2_seal {
    OD_SEC2_SEAL_OK = 0,
    OD_SEC2_SEAL_NO_SESSION,
    OD_SEC2_SEAL_TOO_LONG,         /* above OD_SEC2_PLAIN_RESP_MAX */
    OD_SEC2_SEAL_NO_ROOM,
    OD_SEC2_SEAL_CRYPTO_ERROR,     /* the counter value is spent */
    OD_SEC2_SEAL_EXHAUSTED         /* 0xFFFFFFFE already used: the session is torn down */
};

/* Seal one complete plaintext response frame: out = [E5][ctr:4 LE][C][T:12], frame.n + 17
 * bytes. Capacity is checked before a counter is spent. Sealing under 0xFFFFFFFE tears the
 * session down after the frame is produced. */
enum od_sec2_seal od_sec2_seal(od_span_t frame, uint8_t *out, size_t out_cap, uint16_t *out_len);

/* Tear the session down now (third strike after its NACK, rotation, unclaim). */
void od_sec2_teardown(void);

#ifdef __cplusplus
}
#endif

#endif /* OD_SEC2_H */
