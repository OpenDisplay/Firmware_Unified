/* Keyed NVM3 stand-in for BG22 config and recovery objects. */

#include "nvm3_default.h"

#include <string.h>

static nvm3_Handle_t s_handle;
nvm3_Handle_t *nvm3_defaultHandle = &s_handle;
static bool s_mountable = true;

sl_status_t nvm3_fake_write_status;
sl_status_t nvm3_fake_info_status;
sl_status_t nvm3_fake_read_status;
sl_status_t nvm3_fake_delete_status;

uint8_t nvm3_fake_last_write[NVM3_FAKE_MAX_OBJECT];
size_t nvm3_fake_last_write_len;
unsigned nvm3_fake_writes;
unsigned nvm3_fake_deletes;

nvm3_fake_object_t nvm3_fake_config, nvm3_fake_key;
static nvm3_fake_object_t s_recovery, s_purge;
static uint32_t s_purge_writes;

#define FAKE_PURGE_KEY 0x0F441Fu
#define FAKE_WRITES_PER_PAGE 113u

static nvm3_fake_object_t *object_at(nvm3_ObjectKey_t key)
{
    if (key == 0x0F4410u) {
        return &nvm3_fake_key;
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
    s_handle.hasBeenOpened = true;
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
    ++nvm3_fake_writes;
    /* Record the attempt even when the write is scripted to fail: a caller that computed the
     * image before failing is a different defect from one that never built it. */
    memcpy(nvm3_fake_last_write, value, len);
    nvm3_fake_last_write_len = len;
    if (nvm3_fake_write_status != SL_STATUS_OK) {
        return nvm3_fake_write_status;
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
    ++nvm3_fake_deletes;
    if (nvm3_fake_delete_status != SL_STATUS_OK) {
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
