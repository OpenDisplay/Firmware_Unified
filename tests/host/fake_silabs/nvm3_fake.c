/* Keyed NVM3 stand-in for BG22 config and recovery objects. */

#include "nvm3_default.h"
#include "nvm3_page.h"
#include "em_device.h"

#include <string.h>

static nvm3_Handle_t s_handle;
nvm3_Handle_t *nvm3_defaultHandle = &s_handle;
static bool s_mountable = true;
static uint32_t s_pages[3][FLASH_PAGE_SIZE / sizeof(uint32_t)];
static nvm3_Init_t s_init = { s_pages, sizeof s_pages, &nvm3_halFlashHandle };
nvm3_Init_t *nvm3_defaultInit = &s_init;
nvm3_fake_object_t *nvm3_fake_cached_key;
sl_status_t nvm3_fake_open_status;
bool nvm3_fake_cursor_stale, nvm3_fake_cursor_reused;

static sl_status_t flash_open(void *base, size_t len)
{
    (void)base;
    (void)len;
    return nvm3_fake_open_status;
}

static void flash_close(void)
{
    fake_cmu.CLKEN1_CLR = CMU_CLKEN1_MSC;
}

enum nvm3_fake_fault nvm3_fake_fault;
unsigned nvm3_fake_after_fault, nvm3_fake_lost_deletes;
static bool failed;

static sl_status_t flash_program(void *addr, const void *src, size_t words)
{
    if (failed) ++nvm3_fake_after_fault;
    if (nvm3_fake_fault == COPY_ERROR || nvm3_fake_fault == HEADER_TIMEOUT ||
        nvm3_fake_fault == HEADER_PENDING) {
        bool pending = nvm3_fake_fault == HEADER_PENDING;
        if (nvm3_fake_fault != COPY_ERROR) nvm3_fake_msc = MSC_STATUS_PENDING;
        failed = true;
        nvm3_fake_fault = FLASH_OK;
        return pending ? SL_STATUS_OK : SL_STATUS_FAIL;
    }
    memcpy(addr, src, words * sizeof(uint32_t));
    return SL_STATUS_OK;
}

static sl_status_t flash_erase(void *addr)
{
    if (failed) ++nvm3_fake_after_fault;
    if (nvm3_fake_fault == ERASE_TIMEOUT) {
        nvm3_fake_msc = MSC_STATUS_BUSY;
        failed = true;
        nvm3_fake_fault = FLASH_OK;
        return SL_STATUS_FAIL;
    }
    memset(addr, 0xff, FLASH_PAGE_SIZE);
    return SL_STATUS_OK;
}

const nvm3_HalHandle_t nvm3_halFlashHandle = {
    flash_open, flash_close, flash_program, flash_erase
};
unsigned nvm3_fake_closes;
uint32_t nvm3_fake_msc, nvm3_fake_second_sample, nvm3_fake_after_write;
fake_cmu_t fake_cmu;

fake_msc_t *fake_msc_sample(void)
{
    static fake_msc_t msc;
    msc.STATUS = nvm3_fake_msc;
    if (nvm3_fake_second_sample) {
        nvm3_fake_msc = nvm3_fake_second_sample;
        nvm3_fake_second_sample = 0;
    }
    return &msc;
}

sl_status_t nvm3_fake_write_status;
sl_status_t nvm3_fake_info_status;
sl_status_t nvm3_fake_read_status;
sl_status_t nvm3_fake_delete_status;

uint8_t nvm3_fake_last_write[NVM3_FAKE_MAX_OBJECT];
size_t nvm3_fake_last_write_len;
unsigned nvm3_fake_writes;
unsigned nvm3_fake_deletes;

nvm3_fake_object_t nvm3_fake_config, nvm3_fake_key;
static nvm3_fake_object_t s_recovery, s_purge, s_records[3], s_bond;
static uint32_t s_purge_writes;

#define FAKE_PURGE_KEY 0x0F441Fu
#define FAKE_WRITES_PER_PAGE 113u

static nvm3_fake_object_t *object_at(nvm3_ObjectKey_t key)
{
    if (key == 0x0F4410u) {
        return nvm3_fake_cached_key ? nvm3_fake_cached_key : &nvm3_fake_key;
    }
    if (key >= 0x0F4411u && key <= 0x0F4413u) {
        return &s_records[key - 0x0F4411u];
    }
    if (key == 0x40000u) {
        return &s_bond;
    }
    if (key == 0x0F4401u) {
        return &nvm3_fake_config;
    }
    if (key == FAKE_PURGE_KEY) {
        return &s_purge;
    }
    return key == 0x0F4421u ? &s_recovery : NULL;
}

void nvm3_fake_reset(void)
{
    nvm3_defaultHandle = &s_handle;
    s_mountable = true;
    memset(s_pages, 0xff, sizeof s_pages);
    for (unsigned i = 0; i < 3; ++i) s_pages[i][0] = nvm3_PageStateGood;
    memset(s_records, 0, sizeof s_records);
    memset(&s_bond, 0, sizeof s_bond);
    nvm3_fake_cached_key = NULL;
    s_init.halHandle = s_handle.halHandle = &nvm3_halFlashHandle;
    nvm3_fake_cursor_stale = nvm3_fake_cursor_reused = false;
    nvm3_fake_open_status = SL_STATUS_OK;
    nvm3_fake_closes = 0;
    nvm3_fake_after_fault = nvm3_fake_lost_deletes = 0;
    nvm3_fake_fault = FLASH_OK;
    failed = false;
    nvm3_fake_msc = nvm3_fake_second_sample = nvm3_fake_after_write = 0;
    fake_cmu = (fake_cmu_t){ .CLKEN1 = CMU_CLKEN1_MSC };
    s_handle.hasBeenOpened = true;
    s_handle.nvmSize = 24576u;
    s_handle.totalNvmPageCnt = 3u;
    s_handle.validNvmPageCnt = 3u;
    s_handle.fifoFirstIdx = 0u;
    s_purge_writes = 0u;
    nvm3_fake_write_status = SL_STATUS_OK;
    nvm3_fake_info_status = SL_STATUS_OK;
    nvm3_fake_read_status = SL_STATUS_OK;
    nvm3_fake_delete_status = SL_STATUS_OK;
    memset(nvm3_fake_last_write, 0, sizeof nvm3_fake_last_write);
    nvm3_fake_last_write_len = 0u;
    nvm3_fake_writes = 0u;
    nvm3_fake_deletes = 0u;
    memset(&nvm3_fake_key, 0, sizeof nvm3_fake_key);
    memset(&nvm3_fake_config, 0, sizeof nvm3_fake_config);
    memset(&s_recovery, 0, sizeof s_recovery);
    memset(&s_purge, 0, sizeof s_purge);
}

void nvm3_fake_set_mounted(bool mounted)
{
    s_mountable = mounted;
    s_handle.hasBeenOpened = mounted;
}

void nvm3_fake_set_opened(bool opened)
{
    s_handle.hasBeenOpened = opened;
}

/* The SDK refuses every operation on a handle that was never opened. Modelled so that an adapter
 * which stopped initialising on demand fails here instead of silently working. */
static bool handle_usable(const nvm3_Handle_t *h)
{
    return h != NULL && h->hasBeenOpened;
}

sl_status_t nvm3_initDefault(void)
{
    if (!s_mountable) {
        return SL_STATUS_FAIL;
    }
    if (s_handle.hasBeenOpened) return SL_STATUS_OK;
    s_handle.halHandle = s_init.halHandle;
    sl_status_t sc = s_handle.halHandle->open(s_init.nvmAdr, s_init.nvmSize);
    if (sc != SL_STATUS_OK) return sc;
    failed = false;
    const nvm3_HalHandle_t *hal = s_handle.halHandle;
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t *page = s_pages[i];
        if (page[0] != nvm3_PageStateGoodEip && !nvm3_pageStateIsInvalid(page[0])) continue;
        uint32_t good = nvm3_PageStateGood, bad = nvm3_PageStateBad;
        /* initialize ignores the repair error and may still report success. */
        sl_status_t repair = hal->pageErase(page);
        if (repair == SL_STATUS_OK) {
            /* Header publication is last, even after an earlier error. */
            repair = hal->writeWords(page + 4, &good, 1);
            if (hal->writeWords(page, &good, 1) != SL_STATUS_OK) repair = SL_STATUS_FAIL;
        }
        if (repair != SL_STATUS_OK) (void)hal->writeWords(page, &bad, 1);
    }
    /* Discard the interrupted repack destination, including any unique
     * delete the SDK appended after a failed copy. */
    if (s_pages[2][NVM3_PAGE_HEADER_WSIZE] != UINT32_MAX) {
        nvm3_fake_object_t *obj = object_at(s_pages[2][NVM3_PAGE_HEADER_WSIZE]);
        if (obj) {
            obj->present = true;
            ++nvm3_fake_lost_deletes;
        }
        s_pages[2][NVM3_PAGE_HEADER_WSIZE] = UINT32_MAX;
    }
    nvm3_fake_cursor_stale = false;
    nvm3_fake_cached_key = NULL;
    s_handle.hasBeenOpened = true;
    return SL_STATUS_OK;
}

sl_status_t nvm3_deinitDefault(void)
{
    ++nvm3_fake_closes;
    if (!s_handle.hasBeenOpened) return SL_STATUS_NOT_INITIALIZED;
    s_handle.halHandle->close();
    s_handle.hasBeenOpened = false;
    return SL_STATUS_OK;
}

sl_status_t nvm3_writeData(nvm3_Handle_t *h, nvm3_ObjectKey_t key,
                           const void *value, size_t len)
{
    nvm3_fake_object_t *object = object_at(key);
    if (!handle_usable(h)) {
        return SL_STATUS_NOT_INITIALIZED;
    }
    if (object == NULL || value == NULL || len > NVM3_FAKE_MAX_OBJECT) {
        return SL_STATUS_INVALID_PARAMETER;
    }
    if (nvm3_fake_cursor_stale) nvm3_fake_cursor_reused = true;
    ++nvm3_fake_writes;
    nvm3_fake_msc = nvm3_fake_after_write;
    /* Record the attempt even when the write is scripted to fail: a caller that computed the
     * image before failing is a different defect from one that never built it. */
    memcpy(nvm3_fake_last_write, value, len);
    nvm3_fake_last_write_len = len;
    if (nvm3_fake_write_status != SL_STATUS_OK) {
        nvm3_fake_cursor_stale = true;
        return nvm3_fake_write_status;
    }
    if (key == 0x0F4401u || key == 0x40000u) {
        failed = false;
        sl_status_t sc = h->halHandle->writeWords(&s_pages[0][NVM3_PAGE_HEADER_WSIZE], &key, 1);
        if (sc != SL_STATUS_OK) return sc;
    }
    memcpy(object->bytes, value, len);
    object->len = len;
    object->present = true;
    object->type = NVM3_OBJECTTYPE_DATA;
    if (key == FAKE_PURGE_KEY && ++s_purge_writes % FAKE_WRITES_PER_PAGE == 0u) {
        h->fifoFirstIdx = (h->fifoFirstIdx + 1u) % h->totalNvmPageCnt;
    }
    return SL_STATUS_OK;
}

sl_status_t nvm3_getObjectInfo(nvm3_Handle_t *h, nvm3_ObjectKey_t key,
                               uint32_t *type, size_t *len)
{
    const nvm3_fake_object_t *object = object_at(key);
    if (!handle_usable(h)) {
        return SL_STATUS_NOT_INITIALIZED;
    }
    if (object == NULL || type == NULL || len == NULL) {
        return SL_STATUS_INVALID_PARAMETER;
    }
    if (nvm3_fake_info_status != SL_STATUS_OK) {
        return nvm3_fake_info_status;
    }
    if (!object->present) {
        return ECODE_NVM3_ERR_KEY_NOT_FOUND;
    }
    *type = object->type;
    *len = object->len;
    return SL_STATUS_OK;
}

sl_status_t nvm3_readData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, void *value, size_t len)
{
    return nvm3_readPartialData(h, key, value, 0, len);
}

sl_status_t nvm3_readPartialData(nvm3_Handle_t *h, nvm3_ObjectKey_t key,
                                 void *value, size_t offset, size_t len)
{
    const nvm3_fake_object_t *object = object_at(key);
    if (!handle_usable(h)) {
        return SL_STATUS_NOT_INITIALIZED;
    }
    if (object == NULL || value == NULL) {
        return SL_STATUS_INVALID_PARAMETER;
    }
    if (!object->present) {
        return ECODE_NVM3_ERR_KEY_NOT_FOUND;
    }
    if (nvm3_fake_read_status != SL_STATUS_OK) {
        return nvm3_fake_read_status;
    }
    if (offset > object->len || len > object->len - offset) {
        return SL_STATUS_INVALID_PARAMETER;
    }
    memcpy(value, &object->bytes[offset], len);
    return SL_STATUS_OK;
}

sl_status_t nvm3_deleteObject(nvm3_Handle_t *h, nvm3_ObjectKey_t key)
{
    nvm3_fake_object_t *object = object_at(key);
    if (!handle_usable(h)) {
        return SL_STATUS_NOT_INITIALIZED;
    }
    if (object == NULL) {
        return SL_STATUS_INVALID_PARAMETER;
    }
    if (nvm3_fake_cursor_stale) nvm3_fake_cursor_reused = true;
    ++nvm3_fake_deletes;
    if (nvm3_fake_fault == COPY_ERROR) {
        /* fifoWriteWrapper ignores repackUntilGood's error and tries
         * the tombstone even if the copy left its header unwritten. */
        uint32_t *header = &s_pages[2][NVM3_PAGE_HEADER_WSIZE];
        (void)h->halHandle->writeWords(header + 1, &key, 1);
        if (h->halHandle->writeWords(header, &key, 1) == SL_STATUS_OK) object->present = false;
        return SL_STATUS_FAIL;
    }
    if (nvm3_fake_delete_status != SL_STATUS_OK) {
        nvm3_fake_cursor_stale = true;
        return nvm3_fake_delete_status;
    }
    if (!object->present) {
        return ECODE_NVM3_ERR_KEY_NOT_FOUND;
    }
    object->present = false;
    object->len = 0u;
    return SL_STATUS_OK;
}

sl_status_t nvm3_getEraseCount(nvm3_Handle_t *h, uint32_t *erase_count)
{
    if (!handle_usable(h)) {
        return SL_STATUS_NOT_INITIALIZED;
    }
    *erase_count = s_purge_writes / FAKE_WRITES_PER_PAGE / (uint32_t)h->totalNvmPageCnt;
    return SL_STATUS_OK;
}
