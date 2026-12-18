/* NVM3 implementation of od_hal_secret: four small objects beside the config object.
 * Contract: shared/hal/od_hal_secret.h. nvm3_writeData replaces an object atomically. */

#include "od_hal_secret.h"

#include <stddef.h>

#include "nvm3_default.h"
#include "sl_status.h"
#include "em_device.h"
#if OD_CAP_BLE_CLAIM
#include "od_bg22_secret.h"
#include "od_factory_reset.h"
#include "od_hal_reset.h"
#include "nvm3_hal_flash.h"
#include "nvm3_page.h"
#endif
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
static bool marker_io, fault, scanning;
static uint8_t retries;
static void *erase_page;

/* fifoWriteWrapper can append a delete after a failed repack. A tombstone
 * there would be lost when initialize discards incomplete copies. Stop
 * the entire instance on the first flash error, including SDK attempts
 * to mark a timed-out page bad or continue writing its header. */
static sl_status_t finish(sl_status_t sc)
{
  fault = sc != SL_STATUS_OK || !od_hal_secret_idle();
  return fault ? SL_STATUS_FAIL : SL_STATUS_OK;
}

static sl_status_t program(void *addr, const void *src, size_t words)
{
  if (fault) {
    return SL_STATUS_FAIL;
  }
  sl_status_t sc = finish(nvm3_halFlashHandle.writeWords(addr, src, words));
  /* The SDK publishes a new page header by programming word zero last. */
  if (sc == SL_STATUS_OK && addr == erase_page) {
    erase_page = NULL;
  }
  return sc;
}

static sl_status_t erase(void *addr)
{
  if (fault) {
    return SL_STATUS_FAIL;
  }
  erase_page = addr;
  return finish(nvm3_halFlashHandle.pageErase(addr));
}

static void recovery_close(void)
{
  if (od_hal_secret_idle()) {
    nvm3_halFlashHandle.close();
  }
}

static sl_status_t recovery_open(void *base, size_t len)
{
  if (!scanning || !od_hal_secret_idle() || len != 3u * FLASH_PAGE_SIZE) {
    return SL_STATUS_FAIL;
  }
  /* The SDK can recover an interrupted copy or erase. A blank or
   * partially programmed header is expected only on our erase page. */
  for (size_t off = 0; off < len; off += FLASH_PAGE_SIZE) {
    nvm3_PageHdr_t *page = (nvm3_PageHdr_t *)((uint8_t *)base + off);
    nvm3_PageState_t state = nvm3_pageGetState(page);
    if (!nvm3_pageStateIsGood(state) && !(page == erase_page && nvm3_pageStateIsInvalid(state))) {
      return SL_STATUS_FAIL;
    }
  }
  return nvm3_halFlashHandle.open(base, len);
}

static void guard(void)
{
  static nvm3_HalHandle_t flash;
  if (nvm3_defaultInit->halHandle != &flash) {
    flash = nvm3_halFlashHandle;
    flash.open = recovery_open;
    flash.close = recovery_close;
    flash.writeWords = program;
    flash.pageErase = erase;
    nvm3_defaultInit->halHandle = &flash;
    nvm3_defaultHandle->halHandle = &flash;
  }
}

/* The default instance also serves config and Bluetooth. Their own
 * writes must not inherit ownership error handling. */
static void restore(void)
{
  nvm3_defaultInit->halHandle = &nvm3_halFlashHandle;
  nvm3_defaultHandle->halHandle = &nvm3_halFlashHandle;
  erase_page = NULL;
  retries = 0;
}

/* Called under NVM3's bare-metal exclusion. Keep the shared handle
 * closed until a complete independent scan. initialize can ignore
 * repair failures, so check both the HAL and the controller as well. */
static bool recover(void)
{
  if (nvm3_defaultHandle->hasBeenOpened) {
    (void)nvm3_deinitDefault();
  }
  if (od_hal_secret_idle()) {
    scanning = true;
    fault = false;
    sl_status_t sc = nvm3_initDefault();
    scanning = false;
    if (sc == SL_STATUS_OK && !fault && od_hal_secret_idle()) {
      restore();
      return true;
    }
    if (nvm3_defaultHandle->hasBeenOpened) {
      (void)nvm3_deinitDefault();
    }
  }
  fault = true;
  return false;
}

/* Restore the shared handle without waiting for another owner lookup.
 * After three passes leave further retries to explicit secret requests. */
uint32_t od_bg22_secret_poll(uint32_t now_ms)
{
  CORE_DECLARE_IRQ_STATE;
  static uint32_t last;
  const uint32_t retry_ms = 1000u;
  if (!fault || retries >= 3u) {
    return UINT32_MAX;
  }
  if (retries && now_ms - last < retry_ms) {
    return retry_ms - (now_ms - last);
  }
  /* Keep the final attempt for a normal wake after a long drain. */
  if (retries == 2u && !od_hal_secret_idle()) {
    return UINT32_MAX;
  }
  CORE_ENTER_CRITICAL();
  last = now_ms;
  ++retries;
  (void)recover();
  CORE_EXIT_CRITICAL();
  return fault && retries < 3u ? retry_ms : UINT32_MAX;
}
#endif

static bool ready(bool marker_read)
{
#if OD_CAP_BLE_CLAIM
  CORE_DECLARE_IRQ_STATE;
  if (marker_io && !marker_read) {
    return false;
  }
  CORE_ENTER_CRITICAL();
  bool ok = fault ? recover() : od_hal_secret_idle() &&
            (nvm3_defaultHandle->hasBeenOpened || nvm3_initDefault() == SL_STATUS_OK);
  CORE_EXIT_CRITICAL();
  return ok;
#else
  (void)marker_read;
  return nvm3_defaultHandle->hasBeenOpened || nvm3_initDefault() == SL_STATUS_OK;
#endif
}

static bool submit(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
#if OD_CAP_BLE_CLAIM
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  guard();
#endif
  sl_status_t sc = buf ? nvm3_writeData(nvm3_defaultHandle, key_of(id), buf, len)
                       : nvm3_deleteObject(nvm3_defaultHandle, key_of(id));
  bool ok = sc == SL_STATUS_OK || (!buf && sc == ECODE_NVM3_ERR_KEY_NOT_FOUND);
#if OD_CAP_BLE_CLAIM
  if (!ok || fault || !od_hal_secret_idle()) {
    ok = false;
    if (id == OD_HAL_SECRET_MARKER) {
      marker_io = true;
    }
    (void)recover();
  } else {
    restore();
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
#if OD_CAP_BLE_CLAIM
  /* A failed boot or resume probe is not absence. Retry before the
   * first ownership record, and let normal boot resume a durable reset
   * before any owner access. Mutations stay fenced throughout. */
  if (id == OD_HAL_SECRET_KEY && marker_io && od_fr_pending(NULL)) {
    marker_io = true;
    od_hal_reset_reboot();
    return OD_SECRET_IO;
  }
#endif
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
