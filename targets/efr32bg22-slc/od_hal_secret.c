/* NVM3 implementation of od_hal_secret: four small objects beside the config object.
 * Contract: shared/hal/od_hal_secret.h. nvm3_writeData replaces an object atomically. */

#include "od_hal_secret.h"

#include <stddef.h>

#include "nvm3_default.h"
#include "sl_status.h"
#include "em_device.h"
#include "nvm3_page.h"
#include "sl_core.h"

/* Next to OD_NVM3_CONFIG_KEY 0x0F4401 (od_hal_nvs.c). */
static nvm3_ObjectKey_t key_of(enum od_hal_secret_id id)
{
  return (nvm3_ObjectKey_t)(0x0F4410u + (uint32_t)id);
}

/* The flash HAL is synchronous. As in MSC_WriteWord and MSC_ErasePage,
 * require two clear samples, including commands queued behind the writer. */
bool od_hal_secret_idle(void)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  const uint32_t mask = MSC_STATUS_BUSY | MSC_STATUS_PENDING;
  bool gated = !(CMU->CLKEN1 & CMU_CLKEN1_MSC);
  if (gated) {
    CMU->CLKEN1_SET = CMU_CLKEN1_MSC;
  }
  bool idle = !(MSC->STATUS & mask) && !(MSC->STATUS & mask);
  if (gated) {
    CMU->CLKEN1_CLR = CMU_CLKEN1_MSC;
  }
  CORE_EXIT_CRITICAL();
  return idle;
}

#if OD_CAP_BLE_CLAIM
static bool rescan;

/* SDK initialize() can erase invalid pages, pages mid-erase and even
 * populated pages if fewer than pagesRepack() are unused. On BG22 the
 * 3136-byte maximum fits one page, so it reserves two. Never initiate
 * such repairs on the shared config and Bluetooth bonding store. */
static bool safe_to_reopen(void)
{
  const size_t words = FLASH_PAGE_SIZE / sizeof(uint32_t);
  uint32_t *page = nvm3_defaultInit->nvmAdr;
  unsigned used = 0;

  if (nvm3_defaultInit->nvmSize != 3u * FLASH_PAGE_SIZE ||
      nvm3_defaultInit->maxObjectSize > 3136u) {
    return false;
  }
  for (unsigned i = 0; i < 3; ++i, page += words) {
    if (nvm3_pageGetState((nvm3_PageHdr_t *)page) != nvm3_PageStateGood) {
      return false;
    }
    for (size_t j = NVM3_PAGE_HEADER_WSIZE; j < words; ++j) {
      if (page[j] != UINT32_MAX) {
        if (++used > 1) {
          return false;
        }
        break;
      }
    }
  }
  return true;
}

static bool ready(void)
{
  CORE_DECLARE_IRQ_STATE;
  if (!rescan) {
    return od_hal_secret_idle() &&
           (nvm3_defaultHandle->hasBeenOpened || nvm3_initDefault() == SL_STATUS_OK);
  }

  /* The bare-metal consumer serializes default-instance users. Keep the
   * same exclusion as NVM3 across the close/open gap too. Reinitializing
   * an open handle is a no-op, even if another user opened it on retry. */
  CORE_ENTER_CRITICAL();
  rescan = !(od_hal_secret_idle() && safe_to_reopen() &&
             (!nvm3_defaultHandle->hasBeenOpened || nvm3_deinitDefault() == SL_STATUS_OK) &&
             nvm3_initDefault() == SL_STATUS_OK && od_hal_secret_idle());
  CORE_EXIT_CRITICAL();
  return !rescan;
}

static bool completed(bool ok)
{
  rescan = !ok || !od_hal_secret_idle();
  return !rescan;
}
#else
/* The legacy profile reads through a boolean API that treats any
 * failure as absence. Keep its synchronous NVM3 behavior. */
static bool completed(bool ok)
{
  return ok;
}

static bool ready(void)
{
  return nvm3_defaultHandle->hasBeenOpened || nvm3_initDefault() == SL_STATUS_OK;
}
#endif

enum od_secret_status od_hal_secret_lookup(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
  uint32_t type = 0;
  size_t n = 0;
  sl_status_t sc;

  if (buf == NULL || (unsigned)id > OD_HAL_SECRET_BUTTONS || !ready()) {
    return OD_SECRET_IO;
  }
  sc = nvm3_getObjectInfo(nvm3_defaultHandle, key_of(id), &type, &n);
  if (sc != SL_STATUS_OK) {
    return sc == ECODE_NVM3_ERR_KEY_NOT_FOUND ? OD_SECRET_MISSING : OD_SECRET_IO;
  }
  if (type != NVM3_OBJECTTYPE_DATA || n != len) {
    return OD_SECRET_MALFORMED;
  }
  return nvm3_readData(nvm3_defaultHandle, key_of(id), buf, len) == SL_STATUS_OK
         ? OD_SECRET_OK : OD_SECRET_IO;
}

enum od_secret_status od_hal_secret_put(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
  if (buf == NULL || (unsigned)id > OD_HAL_SECRET_BUTTONS || !ready()) {
    return OD_SECRET_IO;
  }
  return completed(nvm3_writeData(nvm3_defaultHandle, key_of(id), buf, len) == SL_STATUS_OK)
         ? OD_SECRET_OK : OD_SECRET_UNCERTAIN;
}

bool od_hal_secret_read(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
  return od_hal_secret_lookup(id, buf, len) == OD_SECRET_OK;
}

bool od_hal_secret_write(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
  return od_hal_secret_put(id, buf, len) == OD_SECRET_OK;
}

bool od_hal_secret_erase(enum od_hal_secret_id id)
{
  sl_status_t sc;

  if ((unsigned)id > OD_HAL_SECRET_BUTTONS || !ready()) {
    return false;
  }
  sc = nvm3_deleteObject(nvm3_defaultHandle, key_of(id));
  return completed(sc == SL_STATUS_OK || sc == ECODE_NVM3_ERR_KEY_NOT_FOUND);
}
