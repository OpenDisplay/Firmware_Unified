#ifndef OD_STORE_RESET_H
#define OD_STORE_RESET_H

#include "od_caps.h"

#if OD_STORE_FACTORY_RESET
#include <stdbool.h>
#include <stdint.h>

#include "od_store_registry.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Protocol 13.4: the image-store step of factory reset. For each fixed raw store in the registry,
 * erase the format sector and verify it reads FF in every byte, then erase and verify every other
 * sector of the image region. Programs nothing; a sector that fails is left and the loop moves
 * on. Touches no removable store. Returns the number of stores not verified erased throughout. */
unsigned od_store_reset_run(void);

/* Own every store route, with image work quiescent. A failed acquire holds nothing. */
bool od_store_reset_app_acquire(void);
void od_store_reset_app_release(void);

/* Under the reset hold: re-prove the medium identity, approved bounds and continuity of this
 * fixed raw store and pin it, reporting its image region's size in bytes (a whole number of
 * erase sectors, the format sector first). False leaves it untouched in this attempt. */
bool od_store_reset_app_open(const od_store_binding_t *binding, uint32_t *region_bytes);
/* Erase one OD_NOR_SECTOR_SIZE sector at this offset of the pinned region. False on any loss of
 * identity, bounds or continuity, or a failed erase. */
bool od_store_reset_app_erase(uint32_t offset);
/* Read the range back uncached: true only when every byte reads FF. */
bool od_store_reset_app_erased(uint32_t offset, uint32_t len);
/* Unpin. Cached evidence for the store is retired. */
void od_store_reset_app_close(void);

#ifdef __cplusplus
}
#endif
#endif /* OD_STORE_FACTORY_RESET */
#endif /* OD_STORE_RESET_H */
