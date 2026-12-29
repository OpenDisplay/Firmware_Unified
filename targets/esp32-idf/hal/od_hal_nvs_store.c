/* Playback preference and cursor on ESP-IDF. See shared/hal/od_hal_nvs.h.
 *
 * They live in the NVS partition "odstore". An installed table without one keeps them in the
 * default partition: the settings purge writes every live entry back, and the bond erase belongs
 * to a factory reset, which clears them anyway. A present but unusable "odstore" is no reason to
 * use the default partition: INITIALIZE can still free it. */

#include "od_hal_nvs.h"

#include "esp_err.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "od_partition_esp.h"

#include <string.h>

#define STORE_PARTITION "odstore"
#define STORE_NAMESPACE "od_store"
#if OD_STORE_SLIDESHOW
#define SLIDESHOW_KEY   "slideshow"
#endif
#if OD_STORE_ORDERED_NAV
#define CURSOR_KEY      "cursor"
#endif

/* Settled once: the installed table does not change while the firmware runs. */
static enum { STORE_UNKNOWN, STORE_OWN, STORE_DEFAULT } s_store;

/* ENOENT only when the partition is readable and holds no object. */
static int store_open(nvs_open_mode_t mode, nvs_handle_t *h)
{
    if (s_store == STORE_UNKNOWN) {
        const od_esp_settings_state_t state = od_partition_esp_settings_state();
        if (state == OD_ESP_SETTINGS_ABSENT) {
            s_store = STORE_DEFAULT;
        } else if (state == OD_ESP_SETTINGS_READY && nvs_flash_init_partition(STORE_PARTITION) == ESP_OK) {
            s_store = STORE_OWN;
        } else {
            return OD_HAL_NVS_EIO;
        }
    }
    /* Asked every time: purge and bond erase deinitialize the default partition. */
    if (s_store == STORE_DEFAULT && od_hal_nvs_init() != OD_HAL_NVS_OK) {
        return OD_HAL_NVS_EIO;
    }
    const esp_err_t err = s_store == STORE_OWN
        ? nvs_open_from_partition(STORE_PARTITION, STORE_NAMESPACE, mode, h)
        : nvs_open(STORE_NAMESPACE, mode, h);
    if (err == ESP_ERR_NVS_NOT_FOUND && mode == NVS_READONLY) {
        return OD_HAL_NVS_ENOENT;
    }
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

/* Config clear erases only its own key. */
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
