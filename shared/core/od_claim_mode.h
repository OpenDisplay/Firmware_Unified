/* Security boot and reset history. The main loop calls od_security_boot()
 * before starting the radio and ticks the count thereafter. A counted boot
 * arms OS2S at T_ARM and clears it at T_CLEAR. Short boots can trigger a
 * factory reset. Only a BLE Start can admit a claim. */
#ifndef OD_CLAIM_MODE_H
#define OD_CLAIM_MODE_H

#include <stdbool.h>
#include <stdint.h>

#include "od_sec2.h"
#include "od_sec2_app.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ----------------------------------------------------------------------- constants --- */

/* Compile-time. A target or board may override any of them. */
#ifndef OD_CM_WINDOW_MS
#define OD_CM_WINDOW_MS            600000u  /* claim mode lasts 10 minutes from each ENTER */
#endif
#ifndef OD_CM_MAX_RENDERS
#define OD_CM_MAX_RENDERS          3u       /* code renders per claim-mode session */
#endif
#ifndef OD_CM_MAX_RESTARTS
#define OD_CM_MAX_RESTARTS         3u       /* planned reboots that continue a session */
#endif
#ifndef OD_CM_T_ARM_MS
#define OD_CM_T_ARM_MS             2000u    /* an on-period counts from this uptime ... */
#endif
#ifndef OD_CM_T_CLEAR_MS
#define OD_CM_T_CLEAR_MS           10000u   /* ... until this one */
#endif
#ifndef OD_CM_T_GIVE_UP_MS
#define OD_CM_T_GIVE_UP_MS         3600000u /* no picture waits longer for a store that refuses */
#endif
#ifndef OD_CM_GESTURE_SHORT_BOOTS
#define OD_CM_GESTURE_SHORT_BOOTS  1u       /* two quick power-cycles */
#endif
#ifndef OD_FR_PATTERN_SHORT_BOOTS
#define OD_FR_PATTERN_SHORT_BOOTS  4u       /* five quick power-cycles; 0 disables the pattern */
#endif
#ifndef OD_CM_BOOST_MS
#define OD_CM_BOOST_MS             60000u   /* fast advertising for this long after each ENTER */
#endif
#ifndef OD_CM_BOOST_REARM_MS
#define OD_CM_BOOST_REARM_MS       1000u    /* re-arm period of the 3 s od_adv_app_boost() window */
#endif
#ifndef OD_CM_END_FLUSH_MS
#define OD_CM_END_FLUSH_MS         500u     /* the END reply flush before the reboot */
#endif
#ifndef OD_CM_HOLD_BUTTONS
#define OD_CM_HOLD_BUTTONS         8u       /* buttons watched for the claim hold; 0 = none */
#endif
#ifndef OD_CM_HOLD_NEEDS_LINK
#define OD_CM_HOLD_NEEDS_LINK      1        /* the entry hold counts only on an open connection */
#endif
#ifndef OD_CM_ACCEPT_MS
#define OD_CM_ACCEPT_MS            60000u   /* the accept hold must complete this soon after CONFIRM */
#endif
#ifndef OD_CM_HOLD_BLANK_MS
#define OD_CM_HOLD_BLANK_MS        1000u    /* accept samples stay ignored this long after activity */
#endif
#ifndef OD_CM_HOLD_GAP_MS
#define OD_CM_HOLD_GAP_MS          100u     /* accept: a longer pause between samples is activity */
#endif
#ifndef OD_CM_QUARANTINE_MS
#define OD_CM_QUARANTINE_MS        600000u  /* after a session that ended without a claim */
#endif
#ifndef OD_CM_CODE_FLUSH_MS
#define OD_CM_CODE_FLUSH_MS        500u     /* the NONCE reply flush before the CODE render */
#endif

#if OD_FR_PATTERN_SHORT_BOOTS != 0 && OD_FR_PATTERN_SHORT_BOOTS <= OD_CM_GESTURE_SHORT_BOOTS + 1u
#error "the factory-reset pattern must be clearly longer than the claim gesture"
#endif
OD_STATIC_ASSERT(OD_CM_T_ARM_MS < OD_CM_T_CLEAR_MS, "an on-period window must not be empty");
OD_STATIC_ASSERT(OD_CM_QUARANTINE_MS <= 65535u * 1000u, "the quarantine is retained as LE16 seconds");

/* ------------------------------------------------------------------- boot history --- */

/* Is this reset cause (od_hal_reset.h bitmask) a person switching power or pressing nRESET?
 * True only when every set bit is POWER_ON, PIN or POWER_ON_OR_BROWNOUT. */
bool od_claim_cause_counted(uint32_t cause);

/* The verdict of one counted / uncounted boot, for tests and the boot log. */
enum od_boot_pattern {
    OD_PATTERN_NONE = 0,       /* not counted, or no short on-period before it */
    OD_PATTERN_COUNTING,       /* a pattern is in progress (k short on-periods before this boot) */
    OD_PATTERN_CLAIM,          /* reserved */
    OD_PATTERN_FACTORY_RESET   /* k reached the reset pattern */
};

/* ------------------------------------------------------------------------- session --- */

enum od_claim_kind {
    OD_CLAIM_KIND_NONE = 0,
    OD_CLAIM_KIND_FRESH,
    OD_CLAIM_KIND_GESTURE,
    OD_CLAIM_KIND_HOLD         /* entered by a button hold; the claim needs a second one (7.11) */
};

enum od_claim_end {
    OD_CLAIM_END_NONE = 0,
    OD_CLAIM_END_CLAIMED,
    OD_CLAIM_END_TIMEOUT,
    OD_CLAIM_END_CANCEL,       /* SEC_CLAIM EXIT before a claim */
    OD_CLAIM_END_ATTEMPTS,     /* the third code ended without a claim */
    OD_CLAIM_END_RESTART_CAP   /* a fourth planned reboot */
};

/* What od_security_boot() found, for the target's boot log and its start-up choices. */
struct od_security_boot_report {
    uint32_t              cause;          /* od_hal_reset_cause() */
    uint8_t               short_boots;    /* k, as read */
    enum od_boot_pattern  pattern;
    enum od_sec2_state    state;
    enum od_claim_kind    kind;           /* always NONE */
    bool                  continued;      /* always false */
    bool                  reset_locked;   /* factory reset unresolved: LOCKED */
    bool                  purged;         /* the storage purge ran this boot (SECURITY_V2 10.4a) */
};

/* The whole boot sequence above. `sec` is the parsed 0x27 (NULL when no config);
 * `config_present` says a config record was loaded; `factory_provisioned` that it was provisioned
 * from factory data this boot (both feed "virgin", section 7.1). Returns only if the device boots
 * on (a factory reset reboots from inside). */
void od_security_boot(const struct SecurityConfig *sec, bool config_present,
                      bool factory_provisioned, struct od_security_boot_report *out);

/* Legacy mode is always off, including during a BLE claim. */
bool od_claim_mode_active(void);

/* This boot may be one on-period of a power-cycle pattern in progress (a counted boot with a
 * non-zero count, before T_CLEAR), or the store has not taken the 0 yet (T_GIVE_UP at the latest):
 * the target defers its normal boot-screen refresh until this turns false, so the pattern costs no
 * e-paper refresh per quick boot. */
bool od_claim_mode_defer_boot_screen(void);

/* Time to the next boot-history write, retry or screen deadline, UINT32_MAX if none is due. */
uint32_t od_claim_mode_next_delay_ms(void);

/* Advance the boot count once per loop pass. */
void od_claim_mode_tick(void);

/* A button hold is being watched (the entry hold on an unclaimed device with a link open, or the
 * accept hold of kind HOLD): while this is true the target calls od_claim_mode_tick() at least
 * every OD_FR_SAMPLE_MS (10 ms), which samples the buttons. Cheap; safe from the loop. */
bool od_claim_mode_hold_wanted(void);

/* Only the T_ARM / T_CLEAR writes of od_claim_mode_tick(): no draw, no reboot, no session work,
 * so it is safe from inside a long blocking operation of the loop's own task -- a panel refresh
 * wait. A boot-screen or SETUP refresh that blocks the loop past T_ARM would otherwise move the
 * count to the end of the refresh (5.7 s on the reTerminal Sticky), and an on-period shorter
 * than that, such as the "wait about 5 seconds" of the user instruction (SECURITY_V2 7.2),
 * would not count. Same task only: od_claim_mode is not thread-safe. */
void od_claim_mode_tick_count(void);

/* Advance the same count during blocking panel work. */
void od_claim_mode_tick_wait(void);

/* Before the panel powers up, on a target that holds back its own screens and its start action
 * while od_claim_mode_defer_boot_screen() is true: somebody asked for this picture, with a button
 * or over Bluetooth, and nobody does that during the pattern. The count starts again at 0, so a
 * weak supply that gives way under the panel never completes the pattern. False when the store did
 * not take the 0: the panel must stay off. */
bool od_claim_mode_before_picture(void);

/* Disarm the short-boot count before planned sleep or reboot. */
bool od_claim_mode_before_reboot(void);
bool od_claim_mode_before_sleep(void);

/* od_sec2_app_claim_mode() / od_sec2_app_claim_event() (od_sec2_app.h), forwarded by
 * od_sec2_hooks.c. */
void od_claim_mode_status(struct od_sec2_claim_mode *out);
void od_claim_mode_event(enum od_sec2_claim_event ev, uint32_t arg);

#if OD_CAP_UPDATE_WINDOW
/* The update window (SECURITY_V3 6.1): an unclaimed display takes ENTER_DFU until this many minutes
 * after a power-on, and after no other start. It opens with the write that ends the boot count, at
 * T_CLEAR as a rule, so quick power-cycles use none up. A supply that dips far enough looks like a
 * new battery, so OS2S counts the windows: seven, then none until a factory reset. */
#ifndef OD_UPDATE_WINDOW_MIN
#define OD_UPDATE_WINDOW_MIN       10u
#endif
/* An update that was let in may still be installed until this uptime. */
#ifndef OD_UPDATE_WINDOW_END_MIN
#define OD_UPDATE_WINDOW_END_MIN   15u
#endif

/* The window is open, and this uptime (one of the two above) has not come. */
bool od_claim_mode_update_open(uint32_t minutes);

/* A claim started: no window for the rest of this boot. */
void od_claim_mode_update_close(void);
#endif

/* Inspection, for the boot log and tests. */
enum od_claim_kind od_claim_mode_kind(void);
enum od_claim_end od_claim_mode_end_reason(void);
uint8_t od_claim_mode_renders_used(void);
uint8_t od_claim_mode_restarts_used(void);

/* Host tests only: forget all RAM state (a "power cut"). */
void od_claim_mode_test_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* OD_CLAIM_MODE_H */
