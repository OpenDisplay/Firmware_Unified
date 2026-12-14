#ifndef OD_BOOT_PAYLOAD_H
#define OD_BOOT_PAYLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "od_claim_app.h"   /* enum od_setup_screen */

#ifdef __cplusplus
extern "C" {
#endif

#define OD_BOOT_PAYLOAD_SIZE 23u
#define OD_BOOT_KEY_SIZE 16u
#define OD_BOOT_KEY_HEX_SIZE 33u
#define OD_BOOT_URL_SIZE 64u

bool od_boot_key_is_zero(const uint8_t key[OD_BOOT_KEY_SIZE]);

/* What the NORMAL boot screen says about the key, as one decision (SECURITY_V2 10.7). Every
 * renderer asks this rather than re-deriving it: the panel layouts differ, the policy does not.
 *   unclaimed                                  -> NOT_SET   ("not set", "----", QR key zero)
 *   claimed, SHOW_KEY_ON_SCREEN clear (default) -> HIDDEN    ("hidden", "XXXX", QR key zero)
 *   claimed, SHOW_KEY_ON_SCREEN set            -> SHOWN     (K_dev as hex, and in the QR)
 *   LOCKED                                     -> HIDDEN    (the key is unreadable)
 * The setup screen family never asks: it shows no key at all. */
enum od_boot_key_state {
    OD_BOOT_KEY_NOT_SET = 0,
    OD_BOOT_KEY_HIDDEN,
    OD_BOOT_KEY_SHOWN
};

/* The pure policy above; `sec_flags` is 0x27 SecurityConfig.flags. */
enum od_boot_key_state od_boot_key_policy(bool claimed, bool locked, uint8_t sec_flags);

/* The live answer for the renderers (od_boot_key.c, APP_SESSION tier): the policy over the
 * security state and the parsed 0x27, and K_dev into key[] when SHOWN (zeros otherwise). A
 * SHOWN whose key cannot be read is reported HIDDEN. */
enum od_boot_key_state od_boot_screen_key(uint8_t key[OD_BOOT_KEY_SIZE]);

/* The small-layout key text, 32 characters: "----..." NOT_SET, "XXXX..." HIDDEN, hex SHOWN. */
void od_boot_format_key_display(enum od_boot_key_state st, const uint8_t key[OD_BOOT_KEY_SIZE],
                                char out[OD_BOOT_KEY_HEX_SIZE]);

/* "<label> not set", "<label> hidden" or "<label> <hex of key_part>" (upper-case hex, the 2.x
 * zone-layout KEY1/KEY2 lines). Hand-built (no snprintf: BG22). */
void od_boot_format_key_line(const char *label, enum od_boot_key_state st,
                             const uint8_t *key_part, size_t key_part_len,
                             char *out, size_t out_size);

/* The normal boot screen's version line. The build ID never widens the text block, so a line
 * with an ID is capped at the width the other middle lines already have:
 *   full     "FW:   M.m.p <id>"        at most OD_BOOT_FW_LINE_FULL_MAX characters
 *   reduced  "FW:<tag> M.m.p <id>"     at most OD_BOOT_FW_LINE_REDUCED_MAX characters
 * Without an ID the line is "FW:   OD ver M.m.p" (full) or "FW:<tag> M.m.p" (reduced).
 * <id> is the leading hex of build_id (od_boot_app_build_id()) in lower case, at most
 * OD_BOOT_BUILD_ID_MAX characters, cut to what the cap leaves, then '+' when the hex is followed
 * by '+' (a dirty tree). The marker counts against the cap and is never dropped: with fewer than
 * OD_BOOT_BUILD_ID_MIN hex characters available no ID is shown. Hand-built (no
 * snprintf: BG22). Returns the length; out is "" (0) when out_size cannot hold the version. */
#define OD_BOOT_FW_LINE_FULL_MAX    21u   /* "URL:  OpenDisplay.org" */
#define OD_BOOT_FW_LINE_REDUCED_MAX 16u   /* the 16-character key lines */
#define OD_BOOT_BUILD_ID_MAX 7u
#define OD_BOOT_BUILD_ID_MIN 4u
size_t od_boot_format_fw_line(bool full, char tag, uint8_t major, uint8_t minor, uint8_t patch,
                              const char *build_id, char *out, size_t out_size);

/* The 23-byte /l/ payload (2.x layout): tag type BE, device id 3 B, key 16 B, manufacturer BE.
 * `key` NULL means zeros; a renderer passes K_dev only when the state is SHOWN. */
void od_boot_payload_build(uint16_t legacy_tag_type, uint32_t device_id24,
                           const uint8_t key[OD_BOOT_KEY_SIZE], uint16_t manufacturer_id,
                           uint8_t out[OD_BOOT_PAYLOAD_SIZE]);

size_t od_boot_base64url_encode(const uint8_t *data, size_t len, char *out, size_t out_size);

bool od_boot_url_build(uint16_t legacy_tag_type, uint32_t device_id24,
                       const uint8_t key[OD_BOOT_KEY_SIZE], uint16_t manufacturer_id,
                       char *out, size_t out_size);

/* ------------------------------------------------- the setup screen family (7.8) --- */

/* SECURITY_V2 7.8.1, format 1:
 *   https://opendisplay.org/l/?f=1&k=<1|2>&i=<6 HEX>&t=<1..99>&v=<a.b.c>[&b=][&d=][&p=]
 * Worst case 83 bytes, inside QR v6 ECC-M (106). /l/ is shared with the legacy device link, which
 * is one 31-character base64url token: the leading "f=" tells the two apart. */
#define OD_SETUP_URL_SIZE 96u
#define OD_SETUP_URL_WORST 83u
#define OD_SETUP_URL_TARGET_MAX 99u
#define OD_SETUP_URL_INDEX_MAX  9999u

/* kind 's' (SETUP, k=1) or 'r' (RESET, k=2). t is omitted outside 1..99; b / d / p are omitted
 * when 0 or above 9999. Hand-built (no snprintf: BG22). false = kind invalid or out_size too
 * small (out is then ""). */
bool od_setup_url_build(char kind, uint32_t device_id24, uint8_t target,
                        uint8_t fw_major, uint8_t fw_minor, uint8_t fw_patch,
                        uint16_t driver_index, uint16_t display_index, uint16_t power_index,
                        char *out, size_t out_size);

#define OD_SETUP_LINES_MAX 6u
#define OD_SETUP_NO_BIG    0xFFu

/* One screen of the family, as fixed firmware text: no config string ever appears (review A1).
 * The renderers only lay this out. */
struct od_setup_content {
    const char *line[OD_SETUP_LINES_MAX];   /* top to bottom */
    uint8_t     n;
    uint8_t     big;           /* index of the line drawn at the largest scale (CODE digits) */
    bool        qr;            /* url is shown as a QR, which wins over text when space runs out */
    char        id_line[16];   /* "ID:  OD1A2B3C" (full) or "OD1A2B3C" (reduced) */
    char        code_line[8];  /* "123 456" */
    char        url[OD_SETUP_URL_SIZE];
};

/* full = the >= 400x300 logical layout; otherwise the reduced one. code is 0..999999 (CODE only;
 * larger values are taken mod 10^6). The QR inputs are those of od_setup_url_build. false = kind
 * not SETUP / CODE / RESET / LOW_BATTERY, or the URL did not build. LOW_BATTERY has no QR; its
 * nonzero code selects the replace-battery text over the charge one. For RESET it adds the
 * incomplete image erase warning. */
bool od_setup_content_build(enum od_setup_screen kind, bool full, uint32_t code,
                            uint32_t device_id24, uint8_t target,
                            uint8_t fw_major, uint8_t fw_minor, uint8_t fw_patch,
                            uint16_t driver_index, uint16_t display_index, uint16_t power_index,
                            struct od_setup_content *out);

#ifdef __cplusplus
}
#endif

#endif
