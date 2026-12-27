/* od_hal_secret.h -- four small security records kept OUTSIDE the config record.
 *
 * SECURITY_V2 section 4.1: OS2K (the device key, 28 B), OS2S (state, 16 B), OS2R (the factory
 * reset marker, 12 B) and OS2B (the claim-button snapshot, 26 B). The record bytes, their magic
 * and CRC are built and checked in shared code (od_sec2_rec.c, od_claim_mode.c); the target only
 * stores opaque blobs of at most 32 bytes under four ids. A target without buttons may refuse
 * OS2B.
 *
 * BOOLEAN READS SAY ONLY "GOT EXACTLY len BYTES" OR NOT. A missing object, a short one, a read error and a
 * backend that silently dropped a corrupt entry give the same answer. Claim-capable profiles
 * use typed ownership lookups instead.
 *
 * WRITES ARE ATOMIC in the od_hal_nvs_write sense: after a power cut the id holds either the old
 * blob or the new one, never a mix. Erase of an absent id succeeds.
 *
 * Media: ESP32 NVS namespace "od_sec"; Nordic its own NVS ids (see the target file for the
 * H13 caveat); BG22 NVM3 keys outside the config object.
 *
 * CONTEXT: main loop only, like od_hal_nvs. May block for a flash write.
 */
#ifndef OD_HAL_SECRET_H
#define OD_HAL_SECRET_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum od_hal_secret_id {
    OD_HAL_SECRET_KEY = 0,     /* OS2K */
    OD_HAL_SECRET_STATE = 1,   /* OS2S */
    OD_HAL_SECRET_MARKER = 2,  /* OS2R */
    OD_HAL_SECRET_BUTTONS = 3  /* OS2B */
};

/* Ownership reconciliation must distinguish an absent record from a failed
 * lookup. A write error after submission leaves publication uncertain.
 * The serialized consumer requires idle after all submitted writes have
 * drained. Lookup must read the medium independently of any write cache. */
enum od_secret_status {
    OD_SECRET_OK,
    OD_SECRET_MISSING,
    OD_SECRET_MALFORMED,
    OD_SECRET_IO,
    OD_SECRET_UNCERTAIN
};

bool od_hal_secret_idle(void);
enum od_secret_status od_hal_secret_lookup(enum od_hal_secret_id id, uint8_t *buf, uint16_t len);
enum od_secret_status od_hal_secret_put(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len);

bool od_hal_secret_read(enum od_hal_secret_id id, uint8_t *buf, uint16_t len);
bool od_hal_secret_write(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len);
bool od_hal_secret_erase(enum od_hal_secret_id id);

#ifdef __cplusplus
}
#endif

#endif /* OD_HAL_SECRET_H */
