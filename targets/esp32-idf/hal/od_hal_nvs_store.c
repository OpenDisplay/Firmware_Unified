/* Store evidence object for OD_STORE_RECORDS on ESP-IDF. See shared/hal/od_hal_nvs.h.
 *
 * The object lives in its own NVS partition. Factory reset, bond erase and settings purge erase
 * the default partition with nvs_flash_erase(), so evidence kept there would not survive them. */

#include "od_hal_nvs.h"

#include "esp_err.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "od_store_records.h"

#include <string.h>

#define STORE_PARTITION "odstore"
#define STORE_NAMESPACE "od_store"
#define STORE_KEY       "records"
#if OD_STORE_SLIDESHOW
#define SLIDESHOW_KEY   "slideshow"
#endif
#if OD_STORE_ORDERED_NAV
#define CURSOR_KEY      "cursor"
#endif

static bool s_ready;

/* Never erases: a reformatted partition would report absence that is not durable truth. */
static bool store_init(void)
{
    if (!s_ready) {
        s_ready = nvs_flash_init_partition(STORE_PARTITION) == ESP_OK;
    }
    return s_ready;
}

/* ENOENT only when the partition is readable and holds no object. */
static int store_open(nvs_open_mode_t mode, nvs_handle_t *h)
{
    if (!store_init()) {
        return OD_HAL_NVS_EIO;
    }
    const esp_err_t err = nvs_open_from_partition(STORE_PARTITION, STORE_NAMESPACE, mode, h);
    if (err == ESP_ERR_NVS_NOT_FOUND && mode == NVS_READONLY) {
        return OD_HAL_NVS_ENOENT;
    }
    return err == ESP_OK ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
}

int od_hal_nvs_store_size(uint32_t *len_out)
{
    if (len_out == NULL) {
        return OD_HAL_NVS_EIO;
    }
    *len_out = 0u;
    nvs_handle_t h;
    const int rc = store_open(NVS_READONLY, &h);
    if (rc != OD_HAL_NVS_OK) {
        return rc;
    }
    size_t stored = 0u;
    const esp_err_t err = nvs_get_blob(h, STORE_KEY, NULL, &stored);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return OD_HAL_NVS_ENOENT;
    }
    if (err != ESP_OK) {
        return OD_HAL_NVS_EIO;
    }
    *len_out = (uint32_t)stored;
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_store_read(uint32_t offset, void *buf, uint32_t len)
{
    /* NVS reads a blob whole. Each call reads the medium afresh, so a read after a failed
     * write reports the object actually stored. */
    static uint8_t whole[OD_STORE_RECORD_BYTES];
    if (buf == NULL) {
        return OD_HAL_NVS_EIO;
    }
    nvs_handle_t h;
    const int rc = store_open(NVS_READONLY, &h);
    if (rc != OD_HAL_NVS_OK) {
        return rc;
    }
    size_t stored = 0u;
    esp_err_t err = nvs_get_blob(h, STORE_KEY, NULL, &stored);
    if (err == ESP_OK && stored > sizeof whole) {
        nvs_close(h);
        return OD_HAL_NVS_E2BIG;
    }
    if (err == ESP_OK) {
        err = nvs_get_blob(h, STORE_KEY, whole, &stored);
    }
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return OD_HAL_NVS_ENOENT;
    }
    if (err != ESP_OK) {
        return OD_HAL_NVS_EIO;
    }
    if (offset > stored || len > stored - offset) {
        return OD_HAL_NVS_E2BIG;
    }
    memcpy(buf, whole + offset, len);
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_store_write(const void *record, uint32_t len)
{
    if (record == NULL || len == 0u || len > OD_STORE_RECORD_BYTES) {
        return OD_HAL_NVS_EIO;
    }
    nvs_handle_t h;
    if (store_open(NVS_READWRITE, &h) != OD_HAL_NVS_OK) {
        return OD_HAL_NVS_EIO;
    }
    /* set_blob keeps the old entry until the new one is complete. Durable only after commit. */
    esp_err_t err = nvs_set_blob(h, STORE_KEY, record, (size_t)len);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
}

#if OD_STORE_SLIDESHOW
/* The exact stored size or E2BIG; ENOENT only for a readable partition without the key. */
static int blob_read(const char *key, void *buf, uint32_t len)
{
    if (buf == NULL) {
        return OD_HAL_NVS_EIO;
    }
    nvs_handle_t h;
    const int rc = store_open(NVS_READONLY, &h);
    if (rc != OD_HAL_NVS_OK) {
        return rc;
    }
    size_t stored = 0u;
    esp_err_t err = nvs_get_blob(h, key, NULL, &stored);
    if (err == ESP_OK && stored != len) {
        nvs_close(h);
        return OD_HAL_NVS_E2BIG;
    }
    if (err == ESP_OK) {
        err = nvs_get_blob(h, key, buf, &stored);
    }
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return OD_HAL_NVS_ENOENT;
    }
    return err == ESP_OK && stored == len ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
}

static int blob_write(const char *key, const void *record, uint32_t len)
{
    if (record == NULL || len == 0u) {
        return OD_HAL_NVS_EIO;
    }
    nvs_handle_t h;
    if (store_open(NVS_READWRITE, &h) != OD_HAL_NVS_OK) {
        return OD_HAL_NVS_EIO;
    }
    esp_err_t err = nvs_set_blob(h, key, record, (size_t)len);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
}

/* Opening read-write would create a missing namespace, so absence is settled read-only. */
static int blob_erase(const char *key)
{
    nvs_handle_t h;
    const int rc = store_open(NVS_READONLY, &h);
    if (rc != OD_HAL_NVS_OK) {
        return rc == OD_HAL_NVS_ENOENT ? OD_HAL_NVS_OK : rc;
    }
    nvs_close(h);
    if (store_open(NVS_READWRITE, &h) != OD_HAL_NVS_OK) {
        return OD_HAL_NVS_EIO;
    }
    esp_err_t err = nvs_erase_key(h, key);
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
}

/* The preference lives beside the store evidence: config clear, settings purge and bond erase
 * erase only the default partition. */
int od_hal_nvs_slideshow_read(void *record, uint32_t len)
{
    return blob_read(SLIDESHOW_KEY, record, len);
}

int od_hal_nvs_slideshow_write(const void *record, uint32_t len)
{
    return blob_write(SLIDESHOW_KEY, record, len);
}

/* Factory reset and unclaim clear the preference here; the persisted cursor goes with it. */
int od_hal_nvs_slideshow_erase(void)
{
    const int rc = blob_erase(SLIDESHOW_KEY);
#if OD_STORE_ORDERED_NAV
    const int cursor = blob_erase(CURSOR_KEY);
    return rc != OD_HAL_NVS_OK ? rc : cursor;
#else
    return rc;
#endif
}
#endif

#if OD_STORE_ORDERED_NAV
int od_hal_nvs_store_cursor_read(void *record, uint32_t len)
{
    return blob_read(CURSOR_KEY, record, len);
}

int od_hal_nvs_store_cursor_write(const void *record, uint32_t len)
{
    return blob_write(CURSOR_KEY, record, len);
}

int od_hal_nvs_store_cursor_erase(void)
{
    return blob_erase(CURSOR_KEY);
}
#endif
