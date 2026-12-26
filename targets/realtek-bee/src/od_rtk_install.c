/* The install: at boot, before the OS and the BLE stack start, copy a requested and re-verified
 * staged image over the application bank and reset.
 *
 * The updater only leaves a request (length and SHA-256, in the retained record) and resets
 * (od_rtk_ota.h). Here, with nothing else running, the request is taken and cleared, the staged
 * image is checked again -- length, SHA-256 and vendor header, read through the memory-mapped
 * flash -- and the flash's block protection must be off. Any failure boots the running image
 * normally.
 *
 * The copy runs from data RAM with interrupts off, because it erases the flash the application
 * executes from. It calls nothing in the application bank: flash access goes through the ROM's
 * flash_nor_*_locked function pointers (they point into ROM or the system image, which this never
 * touches; with no task running, their lock is always free), the reset is a register write, and
 * the loops are written out so the compiler emits no memcpy/memcmp call (both live in the bank).
 * Each 4 KB sector is erased, written page by page and read back; a sector that does not read
 * back is redone, up to three times. A power cut during the copy (about two seconds) leaves no
 * bootable application; UART download mode recovers it. */
#include "od_rtk_layout.h"
#include "od_rtk_log.h"
#include "od_rtk_ota.h"
#include "od_rtk_target.h"

#include "bearssl_hash.h"
#include "flash_device.h"
#include "flash_nor_device.h"
#include "rtl876x.h"

#include <string.h>

#define PAGE     256u
#define ATTEMPTS 3u
/* Cortex-M AIRCR: VECTKEY | SYSRESETREQ. */
#define AIRCR        (*(volatile uint32_t *)0xE000ED0Cu)
#define AIRCR_RESET  0x05FA0004u

#define RAM_TEXT __attribute__((section(".app.data_ram.text"), noinline, \
                                optimize("no-tree-loop-distribute-patterns")))

static RAM_TEXT bool copy_sector(uint32_t off, uint32_t len)
{
    uint8_t src[PAGE], got[PAGE];

    if (flash_nor_erase_locked(OD_RTK_APP_BASE + off, FLASH_NOR_ERASE_SECTOR) !=
        FLASH_NOR_RET_SUCCESS) {
        return false;
    }
    for (uint32_t p = 0u; p < OD_RTK_SECTOR && off + p < len; p += PAGE) {
        if (flash_nor_read_locked(OD_RTK_STAGE_BASE + off + p, src, PAGE) != FLASH_NOR_RET_SUCCESS ||
            flash_nor_write_locked(OD_RTK_APP_BASE + off + p, src, PAGE) != FLASH_NOR_RET_SUCCESS ||
            flash_nor_read_locked(OD_RTK_APP_BASE + off + p, got, PAGE) != FLASH_NOR_RET_SUCCESS) {
            return false;
        }
        for (uint32_t i = 0u; i < PAGE; ++i) {
            if (src[i] != got[i]) {
                return false;
            }
        }
    }
    return true;
}

static RAM_TEXT void copy_and_reset(uint32_t len)
{
    __asm volatile("cpsid i" ::: "memory");
    for (uint32_t off = 0u; off < len; off += OD_RTK_SECTOR) {
        for (uint32_t a = 0u; a < ATTEMPTS && !copy_sector(off, len); ++a) {
        }
    }
    AIRCR = AIRCR_RESET;
    for (;;) {
    }
}

void od_rtk_install_boot(void)
{
    uint32_t len;
    uint8_t want[32], got[32];
    uint8_t bp = 0xFFu;
    br_sha256_context h;

    if (!od_rtk_hal_install_take(&len, want)) {
        return;
    }
    if (len < OD_RTK_OTA_IMAGE_MIN || len > OD_RTK_IMAGE_MAX ||
        !od_rtk_ota_header_ok((const uint8_t *)OD_RTK_STAGE_BASE, (const uint8_t *)OD_RTK_APP_BASE,
                              len)) {
        od_rtk_log("od: install request dropped: the staged image's length or header is wrong\n");
        return;
    }
    br_sha256_init(&h);
    br_sha256_update(&h, (const void *)OD_RTK_STAGE_BASE, len);
    br_sha256_out(&h, got);
    if (memcmp(got, want, sizeof got) != 0) {
        od_rtk_log("od: install request dropped: the staged image no longer matches its SHA-256\n");
        return;
    }
    if (!flash_get_block_protect_locked(&bp) || bp != 0u) {
        od_rtk_log("od: install request dropped: flash block protection is %u\n", (unsigned)bp);
        return;
    }
    od_rtk_log("od: installing the staged image, %lu bytes\n", (unsigned long)len);
    /* Let the line leave the UART before the interrupts go off. */
    for (volatile uint32_t t = 0u; t < 200000u; ++t) {
    }
    copy_and_reset(len);
}
