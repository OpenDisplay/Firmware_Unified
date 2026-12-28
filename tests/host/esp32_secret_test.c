#include "od_hal_secret.h"
#include "od_hal_nvs.h"
#include "nvs.h"

#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) abort(); } while (0)

static int init_rc, open_rc, read_rc, set_rc, commit_rc;
static unsigned opens, closes, commits;
static enum nvs_open_mode_t access_mode;
static uint8_t blob[28];
static size_t stored;
static bool cache_only;

int od_hal_nvs_init(void) { return init_rc; }

esp_err_t nvs_open(const char *name, enum nvs_open_mode_t mode, nvs_handle_t *handle)
{
    CHECK(strcmp(name, "od_sec") == 0 && opens == closes);
    if (open_rc == ESP_OK) {
        *handle = ++opens;
        access_mode = mode;
    }
    return open_rc;
}

void nvs_close(nvs_handle_t h)
{
    CHECK(h == opens && opens == closes + 1);
    ++closes;
}

esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    CHECK(h == opens && access_mode == NVS_READONLY && strcmp(key, *len == 12 ? "os2r" : "os2k") == 0);
    if (read_rc == ESP_OK) {
        CHECK(*len >= stored);
        memcpy(out, blob, stored);
        *len = stored;
    }
    return read_rc;
}

esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *value, size_t len)
{
    CHECK(h == opens && access_mode == NVS_READWRITE && strcmp(key, "os2k") == 0);
    CHECK(len == sizeof(blob));
    if (!cache_only) memcpy(blob, value, len);
    stored = len;
    return set_rc;
}

esp_err_t nvs_commit(nvs_handle_t h)
{
    CHECK(h == opens && access_mode == NVS_READWRITE);
    ++commits;
    return commit_rc;
}

esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    (void)h;
    (void)key;
    abort();
}

int main(void)
{
    uint8_t out[28], data[28] = {1};
    const enum od_hal_secret_id id = OD_HAL_SECRET_KEY;

    init_rc = OD_HAL_NVS_EIO;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_IO);
    init_rc = 0;
    open_rc = ESP_FAIL;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    open_rc = ESP_ERR_NVS_NOT_FOUND;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MISSING);
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_IO);
    open_rc = ESP_OK;
    read_rc = ESP_ERR_NVS_NOT_FOUND;
    CHECK(od_hal_secret_lookup(OD_HAL_SECRET_MARKER, out, 12) == OD_SECRET_MISSING);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MISSING);
    read_rc = ESP_ERR_NVS_INVALID_LENGTH;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MALFORMED);
    read_rc = ESP_ERR_NVS_TYPE_MISMATCH;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MALFORMED);
    read_rc = ESP_FAIL;
    CHECK(od_hal_secret_lookup(OD_HAL_SECRET_MARKER, out, 12) == OD_SECRET_IO);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    read_rc = ESP_OK;
    stored = 27;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MALFORMED);

    set_rc = ESP_FAIL;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_UNCERTAIN && commits == 0);
    set_rc = ESP_OK;
    commit_rc = ESP_FAIL;
    data[0]++;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_UNCERTAIN && commits == 1);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_OK);
    CHECK(memcmp(out, data, sizeof(data)) == 0);
    commit_rc = ESP_OK;
    data[0]++;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_OK && commits == 2);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_OK);
    CHECK(memcmp(out, data, sizeof(data)) == 0 && opens == closes);
    cache_only = true;
    data[0]++;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_OK);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_OK);
    CHECK(memcmp(data, out, sizeof(data)) != 0);
    cache_only = false;
    return 0;
}
