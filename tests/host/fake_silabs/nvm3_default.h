/* Enough of the NVM3 surface for BG22 config and recovery-key storage tests.
 *
 * ECODE_NVM3_ERR_KEY_NOT_FOUND is a macro aliased to SL_STATUS_NOT_FOUND in Simplicity SDK
 * 2025.12.2 (nvm3_generic.h:66). Reproduced as an alias rather than a distinct value so the
 * storage file's `sc == ECODE_NVM3_ERR_KEY_NOT_FOUND` comparison is tested in the shape it ships.
 */

#ifndef OD_TEST_FAKE_SILABS_NVM3_DEFAULT_H
#define OD_TEST_FAKE_SILABS_NVM3_DEFAULT_H

#include "sl_status.h"
#include "nvm3_hal_flash.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint32_t nvm3_ObjectKey_t;

/* The real handle is a static object the SDK binds nvm3_defaultHandle to at link time, so the
 * pointer is NEVER null and `hasBeenOpened` is the only thing that says whether the instance is
 * usable (nvm3_generic.h:239). Modelled that way here: a fake whose "unmounted" state is a null
 * pointer would validate an adapter that cannot work on silicon. */
typedef struct nvm3_Handle {
    size_t nvmSize;           /* the ring fields od_nvm3_purge.c reads (nvm3_generic.h) */
    size_t totalNvmPageCnt;
    size_t validNvmPageCnt;
    size_t fifoFirstIdx;
    const nvm3_HalHandle_t *halHandle;
    bool hasBeenOpened;
} nvm3_Handle_t;

#define ECODE_NVM3_ERR_KEY_NOT_FOUND SL_STATUS_NOT_FOUND
#define NVM3_OBJECTTYPE_DATA 0u

extern nvm3_Handle_t *nvm3_defaultHandle;

sl_status_t nvm3_writeData(nvm3_Handle_t *h, nvm3_ObjectKey_t key,
                           const void *value, size_t len);
sl_status_t nvm3_readData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, void *value, size_t len);
sl_status_t nvm3_readPartialData(nvm3_Handle_t *h, nvm3_ObjectKey_t key,
                                 void *value, size_t offset, size_t len);
sl_status_t nvm3_getObjectInfo(nvm3_Handle_t *h, nvm3_ObjectKey_t key,
                               uint32_t *type, size_t *len);
sl_status_t nvm3_deleteObject(nvm3_Handle_t *h, nvm3_ObjectKey_t key);
typedef struct {
    void *nvmAdr;
    size_t nvmSize;
    const nvm3_HalHandle_t *halHandle;
} nvm3_Init_t;
extern nvm3_Init_t *nvm3_defaultInit;
sl_status_t nvm3_initDefault(void);
sl_status_t nvm3_deinitDefault(void);
/* Ring-model operations used by the purge tests. */
sl_status_t nvm3_repack(nvm3_Handle_t *h);
bool nvm3_repackNeeded(nvm3_Handle_t *h);
sl_status_t nvm3_getEraseCount(nvm3_Handle_t *h, uint32_t *eraseCnt);

/* ---- test control ---- */

#define NVM3_FAKE_MAX_OBJECT 2112u

void nvm3_fake_reset(void);
/* Present the instance as never opened, and make nvm3_initDefault() fail -- what an NVM3 whose
 * flash region is unusable looks like. */
void nvm3_fake_set_mounted(bool mounted);
/* Present the instance as closed but openable, so that on-demand initialisation is observable. */
void nvm3_fake_set_opened(bool opened);

extern sl_status_t nvm3_fake_write_status;
extern sl_status_t nvm3_fake_info_status;
extern sl_status_t nvm3_fake_read_status;
extern sl_status_t nvm3_fake_delete_status;

/* The exact image handed to nvm3_writeData, so a test can assert the record layout the device
 * would actually persist rather than re-deriving it. */
extern uint8_t nvm3_fake_last_write[NVM3_FAKE_MAX_OBJECT];
extern size_t nvm3_fake_last_write_len;
extern unsigned nvm3_fake_writes;
extern unsigned nvm3_fake_deletes;

/* Flash contents, for corruption injection. */
typedef struct {
    bool present;
    uint8_t bytes[NVM3_FAKE_MAX_OBJECT];
    size_t len;
    uint32_t type;
} nvm3_fake_object_t;

extern nvm3_fake_object_t nvm3_fake_config, nvm3_fake_key;
extern nvm3_fake_object_t *nvm3_fake_cached_key;
extern sl_status_t nvm3_fake_open_status;
extern bool nvm3_fake_cursor_stale, nvm3_fake_cursor_reused;
extern unsigned nvm3_fake_closes;
enum nvm3_fake_fault { FLASH_OK, COPY_ERROR, ERASE_TIMEOUT, HEADER_TIMEOUT, HEADER_PENDING };
extern enum nvm3_fake_fault nvm3_fake_fault;
extern unsigned nvm3_fake_after_fault, nvm3_fake_lost_deletes;
extern uint32_t nvm3_fake_msc, nvm3_fake_second_sample, nvm3_fake_after_write;

#endif /* OD_TEST_FAKE_SILABS_NVM3_DEFAULT_H */
