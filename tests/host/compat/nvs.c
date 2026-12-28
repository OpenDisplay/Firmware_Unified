#include "records.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <unistd.h>

static char prefix[80], pending[120];
static bool opened, writable;
static uint8_t blob[8192];
static size_t size;
extern void check_partition(const char *label);

bool nvs_init_fails;
esp_err_t nvs_flash_init(void) { check_partition("nvs"); return nvs_init_fails ? ESP_FAIL : ESP_OK; }
esp_err_t nvs_flash_init_partition(const char *label) { check_partition(label); return ESP_OK; }

esp_err_t nvs_open_from_partition(const char *part, const char *name, nvs_open_mode_t mode,
                                  nvs_handle_t *handle)
{
    check_partition(part);
    assert(!opened && strlen(part) + strlen(name) + 3 < sizeof prefix);
    snprintf(prefix, sizeof prefix, "%s.%s.", part, name);
    writable = mode == NVS_READWRITE;
    opened = true;
    *handle = 1;
    return ESP_OK;
}

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle)
{
    return nvs_open_from_partition("nvs", name, mode, handle);
}

esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *dst, size_t *len)
{
    char path[120];
    assert(opened && h == 1 && strlen(key) < 40);
    snprintf(path, sizeof path, "%s%s", prefix, key);
    FILE *f = fopen(path, "rb");
    if (!f) return ESP_ERR_NVS_NOT_FOUND;
    assert(fseek(f, 0, SEEK_END) == 0);
    size_t n = ftell(f);
    assert(fclose(f) == 0);
    if (dst && *len < n) return ESP_ERR_NVS_INVALID_LENGTH;
    if (dst) read_bytes(path, dst, n);
    *len = n;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *data, size_t len)
{
    assert(opened && writable && h == 1 && !size && len <= sizeof blob && strlen(key) < 40);
    snprintf(pending, sizeof pending, "%s%s", prefix, key);
    memcpy(blob, data, len);
    size = len;
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t h)
{
    assert(opened && writable && h == 1);
    if (size) {
        if (!HISTORICAL || strcmp(prefix, "nvs.od_sec.")) record_write(pending);
        save_bytes(pending, blob, size);
    } else {
        assert(HISTORICAL && unlink(pending) == 0);
    }
    size = 0;
    return ESP_OK;
}

void nvs_close(nvs_handle_t h)
{
    assert(opened && h == 1 && !size);
    opened = false;
}

esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    assert(opened && writable && h == 1 && !strcmp(key, "os2k"));
    snprintf(pending, sizeof pending, "%s%s", prefix, key);
    return ESP_OK;
}

esp_err_t nvs_flash_erase(void) { assert(false); }
