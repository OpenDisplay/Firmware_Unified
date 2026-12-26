/* Flash layout of the RTL8752H's 512 KB for this application, under the names the Realtek SDK's
 * headers and linker script use. Only bank 0 exists. The system areas below BANK0_APP_ADDR are
 * described by the OEM header at 0x801000 and are never written by this firmware.
 *
 * The SDK's own layout for this part gives OTA Tmp 144 KB. OpenDisplay takes the top 24 KB of it:
 * user data 1 holds the config (2 x 8 KB banks), user data 2 the SEC2 secrets (2 x 4 KB banks).
 * Only the stack's own DFU would write OTA Tmp from the OEM header, and it is not run here. */
#ifndef OD_RTK_FLASH_MAP_H
#define OD_RTK_FLASH_MAP_H

#define FLASH_ADDR       0x00800000
#define FLASH_MAX_SIZE   0x00080000

#define BANK0_APP_ADDR   0x00836000
#define BANK0_APP_SIZE   0x00021000   /* 132 KB */
#define BANK1_APP_ADDR   0x00000000
#define BANK1_APP_SIZE   0x00000000

#define FTL_ADDR         0x00858000   /* the BLE stack's bond storage */
#define FTL_SIZE         0x00004000
#define OTA_TMP_ADDR     0x0085C000   /* update staging */
#define OTA_TMP_SIZE     0x0001E000   /* 120 KB */
#define USER_DATA1_ADDR  0x0087A000
#define USER_DATA1_SIZE  0x00004000
#define USER_DATA2_ADDR  0x0087E000
#define USER_DATA2_SIZE  0x00002000

#endif /* OD_RTK_FLASH_MAP_H */
