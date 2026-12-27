#include "od_raw_recovery.h"

#include "nvm3_default.h"
#include "nvm3_default_config.h"
#include "od_hal_nvs.h"

/* A live application object. The reset purge repacks live objects, and config,
 * secret and bond deletion use their own keys. */
#define OD_NVM3_RECOVERY_KEY ((nvm3_ObjectKey_t)0x0F4421u)

_Static_assert(OD_RAW_RECOVERY_KEY_SIZE <= NVM3_DEFAULT_MAX_OBJECT_SIZE,
               "The NVM3 instance must hold an entire recovery record");

static bool key_store_ready(void)
{
  /* A skipped bad page could have held the recovery record. */
  return od_hal_nvs_init() == OD_HAL_NVS_OK &&
         nvm3_defaultHandle->totalNvmPageCnt != 0u &&
         nvm3_defaultHandle->validNvmPageCnt == nvm3_defaultHandle->totalNvmPageCnt;
}

od_raw_key_state_t od_raw_app_key_read(od_mut_span_t bytes)
{
  uint32_t type;
  size_t size;

  if (bytes.p == NULL || bytes.n != OD_RAW_RECOVERY_KEY_SIZE ||
      !key_store_ready()) {
    return OD_RAW_KEY_IO;
  }

  const sl_status_t status = nvm3_getObjectInfo(nvm3_defaultHandle, OD_NVM3_RECOVERY_KEY,
                                              &type, &size);
  if (status == ECODE_NVM3_ERR_KEY_NOT_FOUND) {
    return OD_RAW_KEY_CLEAN;
  }
  if (status != SL_STATUS_OK) {
    return OD_RAW_KEY_IO;
  }
  if (type != NVM3_OBJECTTYPE_DATA || size != OD_RAW_RECOVERY_KEY_SIZE) {
    return OD_RAW_KEY_MALFORMED;
  }
  return nvm3_readPartialData(nvm3_defaultHandle, OD_NVM3_RECOVERY_KEY, bytes.p, 0u,
                              bytes.n) == SL_STATUS_OK ? OD_RAW_KEY_PRESENT : OD_RAW_KEY_IO;
}

/* NVM3 publishes a complete replacement or deletion object. Shared recovery
 * reads back and confirms each successful mutation before proceeding. */
bool od_raw_app_key_replace(od_span_t bytes)
{
  return bytes.p != NULL && bytes.n == OD_RAW_RECOVERY_KEY_SIZE &&
         key_store_ready() &&
         nvm3_writeData(nvm3_defaultHandle, OD_NVM3_RECOVERY_KEY,
                        bytes.p, bytes.n) == SL_STATUS_OK;
}

bool od_raw_app_key_clear(void)
{
  if (!key_store_ready()) {
    return false;
  }

  const sl_status_t status = nvm3_deleteObject(nvm3_defaultHandle, OD_NVM3_RECOVERY_KEY);
  return status == SL_STATUS_OK || status == ECODE_NVM3_ERR_KEY_NOT_FOUND;
}
