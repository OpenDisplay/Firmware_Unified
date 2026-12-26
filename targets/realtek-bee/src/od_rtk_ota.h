/* Firmware update for RTL8752H tags over BLE: stage, verify, install.
 *
 * The image is the application bank's raw binary (the build's opendisplay_rtk.bin, linked at
 * 0x836000). It is staged in OTA Tmp below the record store (od_rtk_layout.h) and checked.
 * INSTALL only leaves an install request (length and SHA-256) in retained RAM and resets; the
 * next boot checks the staged image again and copies it over the application bank from RAM
 * before the OS and the BLE stack start (od_rtk_install.c), so nothing else uses the flash
 * during the copy. Until then the running image is never touched, so a failed or interrupted
 * upload leaves it as it was. A power cut during the copy itself (about two seconds) leaves no
 * bootable application; the ROM's UART download mode then still reflashes the tag.
 *
 * Checks before INSTALL is accepted:
 *  - the length, against the staging area and the application bank (OD_RTK_IMAGE_MAX);
 *  - the SHA-256 the host sent with BEGIN, over every staged byte;
 *  - the vendor image header (patch_header_check.h layout) against the running image's: the
 *    same IC type and image id, executed in place and not encrypted, the same ROM symbol-table
 *    UUID (an image built against another SDK or ROM would call into the wrong addresses), the
 *    application bank as its base and an entry point inside the image.
 * Images are not signed.
 *
 * SEC2 gate, as on telink (od_tlsr_ota.h): while od_sec2_dfu_needs_unlock() every op except
 * STATUS is refused with E_LOCKED until an authenticated CMD_ENTER_DFU on the same link
 * (od_rtk_ota_unlock()). BEGIN and INSTALL also need the session that sent it to be live.
 *
 * Wire (one GATT characteristic, write with response; replies are notifications):
 *   0x01 BEGIN  u32 len, sha256[32]   erase staging; notify 81 00 <len> when ready
 *   0x02 DATA   u32 off, bytes        sequential; an error latches and is reported by FINISH
 *   0x03 FINISH                       verify; notify 83 00 <len> when the image checks out
 *   0x04 INSTALL                      notify 84 00 <len>, then reset; the next boot installs
 *   0x05 STATUS                       notify 85 <state> <u32 next> <u32 len> <u8 err>
 *                                            <u8 boot cause> <u8 0xFF>
 *   0x06 ABORT                        back to idle
 * Integers little-endian. Reply: op|0x80, status (0 ok, else enum od_rtk_ota_err), u32 arg.
 *
 * Plain C over od_rtk_flash.h and the SEC2/notify hooks below, so tests/host runs it. */
#ifndef OD_RTK_OTA_H
#define OD_RTK_OTA_H

#include <stdbool.h>
#include <stdint.h>

enum od_rtk_ota_state {
    OD_RTK_OTA_IDLE = 0,
    OD_RTK_OTA_ERASING,
    OD_RTK_OTA_RECEIVING,
    OD_RTK_OTA_VERIFYING,
    OD_RTK_OTA_VERIFIED,
    OD_RTK_OTA_INSTALLING,
    OD_RTK_OTA_FAILED
};

enum od_rtk_ota_err {
    OD_RTK_OTA_OK = 0,
    OD_RTK_OTA_E_STATE = 1,
    OD_RTK_OTA_E_LENGTH = 2,
    OD_RTK_OTA_E_OFFSET = 3,
    OD_RTK_OTA_E_FLASH = 4,
    OD_RTK_OTA_E_HEADER = 5,
    OD_RTK_OTA_E_HASH = 6,
    OD_RTK_OTA_E_OPCODE = 7,
    OD_RTK_OTA_E_LOCKED = 8,
    OD_RTK_OTA_E_SUPPLY = 9
};

#define OD_RTK_OTA_REPLY_MAX 13u
/* An image shorter than its header and the first code page is not an application. */
#define OD_RTK_OTA_IMAGE_MIN 0x800u
/* The part of the vendor image header od_rtk_ota_header_ok() reads. */
#define OD_RTK_OTA_HDR_LEN   0x1DCu

void od_rtk_ota_reset(void);
/* One characteristic write. Returns the reply length (0: nothing to notify now). */
uint8_t od_rtk_ota_write(const uint8_t *data, uint16_t len, uint8_t reply[OD_RTK_OTA_REPLY_MAX]);
/* One bounded step of erase or verify, or the install once it is due. */
void od_rtk_ota_service(uint32_t now_ms);
/* An authenticated CMD_ENTER_DFU on this link opened the gate. */
void od_rtk_ota_unlock(void);
/* The link closed: the gate shuts; a verified image stays staged; anything else is dropped. */
void od_rtk_ota_link_closed(void);
enum od_rtk_ota_state od_rtk_ota_state(void);
/* Erasing, verifying or installing: the app task keeps polling and the chip stays awake. */
bool od_rtk_ota_busy(void);

/* The staged header `st` against the running image's `run` for an image of `len` bytes. */
bool od_rtk_ota_header_ok(const uint8_t *st, const uint8_t *run, uint32_t len);

/* Target hooks. */
bool od_rtk_ota_app_needs_unlock(void);
bool od_rtk_ota_app_unlock_live(void);
void od_rtk_ota_app_notify(const uint8_t *reply, uint8_t len);
/* Leave the install request for the next boot and reset. Does not return on the target. */
void od_rtk_ota_app_install(uint32_t len, const uint8_t sha[32]);
/* STATUS byte 11: 0 power-on, 1 planned, 2 other. */
uint8_t od_rtk_ota_app_boot_cause(void);
/* od_rtk_install.c: at boot, before the OS starts. Installs a requested and re-verified staged
 * image (does not return then); otherwise clears the request and returns. */
void od_rtk_install_boot(void);

#endif /* OD_RTK_OTA_H */
