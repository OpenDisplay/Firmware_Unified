/* Where this firmware writes in the RTL8752H's internal flash: the record store (config/flash_map.h
 * user data areas, carved from the top of OTA Tmp) and the update staging area (the rest of OTA
 * Tmp). od_rtk_flash.c refuses any erase or program outside [OD_RTK_WR_START, OD_RTK_WR_END) and
 * [OD_RTK_STAGE_BASE, OD_RTK_STAGE_BASE + OD_RTK_STAGE_SIZE), so the application, the system
 * image and the stack's FTL are never written through it. Only the RAM install routine
 * (od_rtk_install.c) writes the application bank.
 *
 *   0x85C000 +---------------------+
 *            | update staging      |  120 KB: OTA Tmp below the record store
 *   0x87A000 +---------------------+
 *   0x87A000 +---------------------+
 *            | config bank A, B    |  2 x 8 KB: a 4096-byte config plus record headers
 *   0x87E000 +---------------------+
 *            | secrets bank A, B   |  2 x 4 KB
 *   0x880000 +---------------------+  end of the 512 KB flash
 */
#ifndef OD_RTK_LAYOUT_H
#define OD_RTK_LAYOUT_H

#include "flash_map.h"

#define OD_RTK_SECTOR          0x1000u
#define OD_RTK_PAGE            0x100u

#define OD_RTK_CFG_BANK_SIZE   0x2000u
#define OD_RTK_CFG_BANK_A      USER_DATA1_ADDR
#define OD_RTK_CFG_BANK_B      (USER_DATA1_ADDR + OD_RTK_CFG_BANK_SIZE)
#define OD_RTK_SEC_BANK_SIZE   0x1000u
#define OD_RTK_SEC_BANK_A      USER_DATA2_ADDR
#define OD_RTK_SEC_BANK_B      (USER_DATA2_ADDR + OD_RTK_SEC_BANK_SIZE)

#define OD_RTK_WR_START        USER_DATA1_ADDR
#define OD_RTK_WR_END          (USER_DATA2_ADDR + USER_DATA2_SIZE)

#define OD_RTK_STAGE_BASE      OTA_TMP_ADDR
#define OD_RTK_STAGE_SIZE      OTA_TMP_SIZE
/* The largest image an update takes: what fits both the staging area and the application bank. */
#define OD_RTK_IMAGE_MAX       (OTA_TMP_SIZE < BANK0_APP_SIZE ? OTA_TMP_SIZE : BANK0_APP_SIZE)
#define OD_RTK_APP_BASE        BANK0_APP_ADDR

#if OD_RTK_STAGE_BASE + OD_RTK_STAGE_SIZE > OD_RTK_WR_START
#error "the staging area overlaps the record store"
#endif

#if 2u * OD_RTK_CFG_BANK_SIZE != USER_DATA1_SIZE
#error "the config banks must fill user data1"
#endif
#if 2u * OD_RTK_SEC_BANK_SIZE != USER_DATA2_SIZE
#error "the secrets banks must fill user data2"
#endif
#if USER_DATA1_ADDR + USER_DATA1_SIZE != USER_DATA2_ADDR
#error "user data1 and user data2 must be adjacent"
#endif
#if OTA_TMP_ADDR + OTA_TMP_SIZE > USER_DATA1_ADDR || FTL_ADDR + FTL_SIZE > OTA_TMP_ADDR
#error "the record store overlaps OTA Tmp or the FTL"
#endif
#if OD_RTK_WR_END > FLASH_ADDR + FLASH_MAX_SIZE
#error "the record store runs past the end of flash"
#endif

#endif /* OD_RTK_LAYOUT_H */
