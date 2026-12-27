#ifndef OD_MODULE_MARK_H
#define OD_MODULE_MARK_H

#include <string.h>
#include "od_hal_spi.h"
#include "od_store_mark.h"

static bool filled(const uint8_t *p, uint32_t n, uint8_t v)
{
	for (uint32_t i = 0u; i < n; i++) {
		if (p[i] != v) {
			return false;
		}
	}
	return true;
}

/* JEDEC bytes, then the unique ID twice (4Bh and four dummy bytes, P25Q16H section 10.41), on
 * the module bus the caller has open with the part awake. */
static bool module_read_ids(uint8_t jedec[3], uint8_t uid[16])
{
	static const uint8_t uid_cmd[5] = { 0x4Bu, 0u, 0u, 0u, 0u };
	const uint8_t jedec_cmd = 0x9Fu;
	uint8_t again[16];

	return od_hal_spi_xfer(&jedec_cmd, 1u, jedec, 3u) == OD_HAL_SPI_OK
	       && od_hal_spi_xfer(uid_cmd, sizeof uid_cmd, uid, 16u) == OD_HAL_SPI_OK
	       && od_hal_spi_xfer(uid_cmd, sizeof uid_cmd, again, sizeof again) == OD_HAL_SPI_OK
	       && memcmp(uid, again, sizeof again) == 0 && !filled(uid, 16u, 0x00u)
	       && !filled(uid, 16u, 0xFFu);
}

/* The medium identity a mark names (protocol 13.5): the JEDEC bytes, then the 16-byte unique ID
 * folded into the 13 bytes left, its last three bytes XORed onto its first three. */
static void medium_of(const uint8_t jedec[3], const uint8_t uid[16],
		      uint8_t out[OD_STORE_MARK_ID_SIZE])
{
	memcpy(out, jedec, 3u);
	memcpy(&out[3], uid, OD_STORE_MARK_ID_SIZE - 3u);
	for (unsigned i = 0u; i < 3u; i++) {
		out[3u + i] ^= uid[OD_STORE_MARK_ID_SIZE - 3u + i];
	}
}

#endif
