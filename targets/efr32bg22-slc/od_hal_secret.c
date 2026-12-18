/* NVM3 implementation of od_hal_secret: four small objects beside the config object.
 * Contract: shared/hal/od_hal_secret.h. nvm3_writeData replaces an object atomically. */

#include "od_hal_secret.h"

#include <stddef.h>

#include "nvm3_default.h"
#include "sl_status.h"
#include "em_device.h"
#include "nvm3_hal_flash.h"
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
static bool marker_io;

/* A timeout can leave the FIFO cursor at a submission that lands later.
 * The shared handle must close before returning to Bluetooth or config.
 * Leave the clock alone while a command is pending, and gate every
 * client's nvm3_initDefault() at the SDK flash HAL open callback. */
static void recovery_close(void)
{
  if (od_hal_secret_idle()) {
    nvm3_halFlashHandle.close();
  }
}

static sl_status_t recovery_open(void *base, size_t len)
{
  if (!od_hal_secret_idle() || len != 3u * FLASH_PAGE_SIZE) {
    return SL_STATUS_FAIL;
  }
  /* nvm3_open recovers interrupted repacks on an established instance,
   * including erase-in-progress pages. Do not let it format unknown
   * media or infer absence after skipping a bad page. */
  for (size_t off = 0; off < len; off += FLASH_PAGE_SIZE) {
    nvm3_PageHdr_t *page = (nvm3_PageHdr_t *)((uint8_t *)base + off);
    if (!nvm3_pageStateIsGood(nvm3_pageGetState(page))) {
      return SL_STATUS_FAIL;
    }
  }
  return nvm3_halFlashHandle.open(base, len);
}

static void recover(void)
{
  static nvm3_HalHandle_t flash;
  flash = nvm3_halFlashHandle;
  flash.open = recovery_open;
  flash.close = recovery_close;
  nvm3_defaultInit->halHandle = &flash;
  nvm3_defaultHandle->halHandle = &flash;
  /* The SDK closes an open handle synchronously. Failure to reopen
   * leaves it closed, so the next user must retry the same guarded open. */
  if (nvm3_deinitDefault() == SL_STATUS_OK && od_hal_secret_idle()) {
    (void)nvm3_initDefault();
  }
}
#endif

static bool ready(bool marker_read)
{
#if OD_CAP_BLE_CLAIM
  /* Boot and reset resume use a boolean marker probe. An inconclusive
   * probe must block ownership rechecks and all mutations until another
   * marker probe resolves it or the next boot retries. */
  if ((marker_io && !marker_read) || !od_hal_secret_idle()) {
    return false;
  }
#else
  (void)marker_read;
#endif
  return nvm3_defaultHandle->hasBeenOpened || nvm3_initDefault() == SL_STATUS_OK;
}

static bool submit(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
#if OD_CAP_BLE_CLAIM
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
#endif
  sl_status_t sc = buf ? nvm3_writeData(nvm3_defaultHandle, key_of(id), buf, len)
                       : nvm3_deleteObject(nvm3_defaultHandle, key_of(id));
  bool ok = sc == SL_STATUS_OK || (!buf && sc == ECODE_NVM3_ERR_KEY_NOT_FOUND);
#if OD_CAP_BLE_CLAIM
  if (!ok || !od_hal_secret_idle()) {
    ok = false;
    if (id == OD_HAL_SECRET_MARKER) {
      marker_io = true;
    }
    recover();
  }
  CORE_EXIT_CRITICAL();
#endif
  return ok;
}

static enum od_secret_status lookup(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
  uint32_t type = 0;
  size_t n = 0;
  sl_status_t sc;

  if (buf == NULL || (unsigned)id > OD_HAL_SECRET_BUTTONS || !ready(id == OD_HAL_SECRET_MARKER)) {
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

enum od_secret_status od_hal_secret_lookup(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
  enum od_secret_status status = lookup(id, buf, len);
#if OD_CAP_BLE_CLAIM
  if (id == OD_HAL_SECRET_MARKER) {
    marker_io = status == OD_SECRET_IO;
  }
#endif
  return status;
}

enum od_secret_status od_hal_secret_put(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
  if (buf == NULL || (unsigned)id > OD_HAL_SECRET_BUTTONS || !ready(false)) {
    return OD_SECRET_IO;
  }
  return submit(id, buf, len) ? OD_SECRET_OK : OD_SECRET_UNCERTAIN;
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
  return (unsigned)id <= OD_HAL_SECRET_BUTTONS && ready(false) && submit(id, NULL, 0);
}
