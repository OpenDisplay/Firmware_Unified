/* Flash map of a 1 MB OM6626 tag under OpenDisplay (offsets into the internal flash, which the
 * CPU reads at 0x00400000 + offset).
 *
 *   0x00000 +---------------------+
 *           | OPT, MBR, MBR copy, |  the ROM's and the factory's: never written
 *           | CPFT calibration    |
 *   0x04000 +---------------------+
 *           | app slot            |  OD_OM66_APP_MAX; written only by the ISP flasher
 *   0x55000 +---------------------+
 *           | (free: staging for  |
 *           |  a later update)    |
 *   0xEE000 +---------------------+
 *           | ROM stack NVDS      |  3 x 4 KB, the BLE stack's own settings store; the ROM
 *           |                     |  writes it directly, so it never points at stock's
 *   0xF1000 +---------------------+
 *           | config bank A, B    |  2 x 8 KB: a 4096-byte config plus record header
 *   0xF5000 +---------------------+
 *           | secrets bank A, B   |  2 x 4 KB
 *   0xF7000 +---------------------+
 *           | (free)              |
 *   0xF9000 +---------------------+
 *           | Reto board config,  |  the stock firmware's per-device data: never written, so
 *           | NVDS, BKUP, CONF    |  a tag can go back to stock. CONF holds the factory MAC.
 *  0x100000 +---------------------+
 *
 * od_om66_flash_writable() admits the four banks and nothing else. */
#ifndef OD_OM66_LAYOUT_H
#define OD_OM66_LAYOUT_H

#define OD_OM66_SECTOR          0x1000u
#define OD_OM66_PAGE            0x100u

#define OD_OM66_APP_BASE        0x04000u
#define OD_OM66_APP_MAX         0x51000u

/* The ROM BLE stack's settings store (nvds_init), written by ROM code past our guard. */
#define OD_OM66_NVDS_BASE       0xEE000u
#define OD_OM66_NVDS_SIZE       0x3000u

#define OD_OM66_CFG_BANK_A      0xF1000u
#define OD_OM66_CFG_BANK_B      0xF3000u
#define OD_OM66_CFG_BANK_SIZE   0x2000u
#define OD_OM66_SEC_BANK_A      0xF5000u
#define OD_OM66_SEC_BANK_B      0xF6000u
#define OD_OM66_SEC_BANK_SIZE   0x1000u

/* The one writable range, [start, end). */
#define OD_OM66_WR_START        OD_OM66_CFG_BANK_A
#define OD_OM66_WR_END          (OD_OM66_SEC_BANK_B + OD_OM66_SEC_BANK_SIZE)

/* Read only: the stock firmware's CONF sector; records [tag][len LE16][value] from +0x100,
 * tag 1 = the 6-byte factory MAC, least significant byte first. */
#define OD_OM66_CONF_ADDR       0xFE000u
#define OD_OM66_FACTORY_START   0xF9000u

#if (OD_OM66_APP_BASE + OD_OM66_APP_MAX) > OD_OM66_NVDS_BASE
#error "app slot overlaps the ROM stack NVDS"
#endif
#if (OD_OM66_NVDS_BASE + OD_OM66_NVDS_SIZE) > OD_OM66_CFG_BANK_A
#error "ROM stack NVDS overlaps the config banks"
#endif
#if (OD_OM66_CFG_BANK_B + OD_OM66_CFG_BANK_SIZE) > OD_OM66_SEC_BANK_A
#error "config banks overlap the secrets banks"
#endif
#if OD_OM66_WR_END > OD_OM66_FACTORY_START
#error "the store reaches the factory region"
#endif

#endif /* OD_OM66_LAYOUT_H */
