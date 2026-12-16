/* ESP-IDF NVS implementation of od_hal_secret. Contract: shared/hal/od_hal_secret.h.
 *
 * Namespace "od_sec", separate from the config namespace so a config erase cannot reach it.
 * nvs_set_blob + nvs_commit replaces an entry atomically. */

#include "od_hal_secret.h"
#include "od_hal_nvs.h"

#include "nvs.h"

static const char *const s_keys[4] = { "os2k", "os2s", "os2r", "os2b" };

static enum od_secret_status open_ns(nvs_open_mode_t mode, nvs_handle_t *h)
{
    esp_err_t err;

    if (od_hal_nvs_init() != OD_HAL_NVS_OK) {
        return OD_SECRET_IO;
    }
    err = nvs_open("od_sec", mode, h);
    if (mode == NVS_READONLY && err == ESP_ERR_NVS_NOT_FOUND) {
        return OD_SECRET_MISSING;
    }
    return err == ESP_OK ? OD_SECRET_OK : OD_SECRET_IO;
}

enum od_secret_status od_hal_secret_lookup(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
    nvs_handle_t h;
    size_t n = len;
    enum od_secret_status status;
    esp_err_t err;

    if (buf == NULL || (unsigned)id > OD_HAL_SECRET_BUTTONS) {
        return OD_SECRET_IO;
    }
    status = open_ns(NVS_READONLY, &h);
    if (status != OD_SECRET_OK) {
        return status;
    }
    err = nvs_get_blob(h, s_keys[id], buf, &n);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return OD_SECRET_MISSING;
    }
    if (err == ESP_ERR_NVS_INVALID_LENGTH || err == ESP_ERR_NVS_TYPE_MISMATCH ||
        (err == ESP_OK && n != len)) {
        return OD_SECRET_MALFORMED;
    }
    return err == ESP_OK ? OD_SECRET_OK : OD_SECRET_IO;
}

/* The serialized consumer closes the handle after synchronous set/commit.
 * IDF NVS does not enqueue work retaining the caller's blob. */
bool od_hal_secret_idle(void)
{
    return true;
}

enum od_secret_status od_hal_secret_put(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
    nvs_handle_t h;
    bool ok;

    if (buf == NULL || (unsigned)id > OD_HAL_SECRET_BUTTONS ||
        open_ns(NVS_READWRITE, &h) != OD_SECRET_OK) {
        return OD_SECRET_IO;
    }
    ok = nvs_set_blob(h, s_keys[id], buf, len) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok ? OD_SECRET_OK : OD_SECRET_UNCERTAIN;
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
    nvs_handle_t h;
    esp_err_t err;
    bool ok;

    if (id > OD_HAL_SECRET_BUTTONS || open_ns(NVS_READWRITE, &h) != OD_SECRET_OK) {
        return false;
    }
    err = nvs_erase_key(h, s_keys[id]);
    ok = (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}
