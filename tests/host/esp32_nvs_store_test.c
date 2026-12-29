#include "od_partition_esp.h"
/* The odstore partition beside the store evidence, or the default one ("default" argument) where
 * the installed table has no odstore: the slideshow preference and the persisted
 * ordered cursor, each under its own key, with the results od_hal_nvs.h asks for. Of the config
 * record only its size. */
#include "nvs.h"
#include "nvs_flash.h"
#include "od_hal_nvs.h"
#include "od_hal_nvs_esp.h"

#include <assert.h>
#include <stdbool.h>
#include <string.h>

int od_hal_nvs_store_cursor_read(void *record, uint32_t len);
int od_hal_nvs_store_cursor_write(const void *record, uint32_t len);
int od_hal_nvs_store_cursor_erase(void);

enum { KEYS = 4, BLOB_MAX = 64, CONFIG_LEN = 5000 };

static od_esp_settings_state_t partition_state = OD_ESP_SETTINGS_READY;

od_esp_settings_state_t od_partition_esp_settings_state(void)
{
    return partition_state;
}

static bool default_writable;
static unsigned default_inits, default_erases;
static bool in_default, default_ready;

bool od_partition_esp_nvs_writable(void) { return default_writable; }
esp_err_t nvs_flash_init(void)
{
    ++default_inits;
    if (default_inits == 1) return ESP_ERR_NVS_NO_FREE_PAGES;
    if (default_inits == 2) return ESP_ERR_NVS_NEW_VERSION_FOUND;
    default_ready = true;
    return ESP_OK;
}
esp_err_t nvs_flash_erase(void) { ++default_erases; return ESP_OK; }
const char *esp_err_to_name(esp_err_t err) { (void)err; return "NVS"; }
static esp_err_t open_store(const char *name, enum nvs_open_mode_t mode, nvs_handle_t *handle);
esp_err_t nvs_open(const char *name, enum nvs_open_mode_t mode, nvs_handle_t *handle)
{
    assert(default_ready);
    if (in_default && strcmp(name, "opendisplay") != 0) return open_store(name, mode, handle);
    assert(strcmp(name, "opendisplay") == 0 && mode == NVS_READONLY);
    *handle = mode;
    return ESP_OK;
}

static struct {
    char key[16];
    uint8_t data[BLOB_MAX];
    size_t len;
    bool used;
} s_keys[KEYS];
static bool s_namespace, s_init_fails, s_read_fails;
static unsigned s_writes, s_rw_opens;
static const char *s_erase_fails;

static int find(const char *key)
{
    for (int i = 0; i < KEYS; ++i) {
        if (s_keys[i].used && strcmp(s_keys[i].key, key) == 0) return i;
    }
    return -1;
}

esp_err_t nvs_flash_init_partition(const char *label)
{
    assert(!in_default && strcmp(label, "odstore") == 0);
    return s_init_fails ? ESP_FAIL : ESP_OK;
}

esp_err_t nvs_open_from_partition(const char *part, const char *name, enum nvs_open_mode_t mode,
                                  nvs_handle_t *handle)
{
    assert(!in_default && strcmp(part, "odstore") == 0);
    return open_store(name, mode, handle);
}

static esp_err_t open_store(const char *name, enum nvs_open_mode_t mode, nvs_handle_t *handle)
{
    assert(strcmp(name, "od_store") == 0);
    if (mode == NVS_READONLY && !s_namespace) return ESP_ERR_NVS_NOT_FOUND;
    if (mode == NVS_READWRITE) {
        ++s_rw_opens;
        s_namespace = true;
    }
    *handle = mode;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *length)
{
    (void)handle;
    if (s_read_fails) return ESP_FAIL;
    if (strcmp(key, "config") == 0) {
        assert(out == NULL);
        *length = CONFIG_LEN;
        return ESP_OK;
    }
    const int i = find(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    if (out != NULL) {
        if (*length < s_keys[i].len) return ESP_FAIL;
        memcpy(out, s_keys[i].data, s_keys[i].len);
    }
    *length = s_keys[i].len;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length)
{
    assert(handle == NVS_READWRITE && length <= BLOB_MAX);
    int i = find(key);
    for (int j = 0; i < 0 && j < KEYS; ++j) {
        if (!s_keys[j].used) i = j;
    }
    assert(i >= 0);
    strcpy(s_keys[i].key, key);
    memcpy(s_keys[i].data, value, length);
    s_keys[i].len = length;
    s_keys[i].used = true;
    ++s_writes;
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key)
{
    assert(handle == NVS_READWRITE);
    if (s_erase_fails != NULL && strcmp(key, s_erase_fails) == 0) return ESP_FAIL;
    const int i = find(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    s_keys[i].used = false;
    ++s_writes;
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    assert(handle == NVS_READWRITE);
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle)
{
    (void)handle;
}

/* The settings purge and the bond erase leave the default partition deinitialized. */
static void deinit_default(void)
{
    default_ready = false;
    od_hal_nvs_esp_invalidate();
}

int main(int argc, char **argv)
{
    in_default = argc == 2 && strcmp(argv[1], "default") == 0;
    assert(argc == 1 || in_default);
    assert(od_hal_nvs_init() == OD_HAL_NVS_EIO);
    assert(default_inits == 0u && default_erases == 0u);
    default_writable = true;
    assert(od_hal_nvs_init() == OD_HAL_NVS_EIO);
    assert(od_hal_nvs_init() == OD_HAL_NVS_EIO);
    assert(od_hal_nvs_init() == OD_HAL_NVS_OK);
    assert(default_inits == 3u && default_erases == 0u);

    uint8_t preference[43], cursor[21], got[44];
    memset(preference, 0xa5, sizeof preference);
    memset(cursor, 0x3c, sizeof cursor);

    /* A config record larger than the cache: its size is known, and no read works. */
    uint32_t size;
    assert(od_hal_nvs_size(&size) == OD_HAL_NVS_OK && size == CONFIG_LEN);
    assert(od_hal_nvs_read(0u, got, 4u) == OD_HAL_NVS_E2BIG);

    /* An unreadable partition proves nothing about absence. */
    if (in_default) {
        partition_state = OD_ESP_SETTINGS_ABSENT;
        deinit_default();
        default_writable = false;
    }
    s_init_fails = true;
    assert(od_hal_nvs_slideshow_read(got, sizeof preference) == OD_HAL_NVS_EIO);
    assert(od_hal_nvs_slideshow_write(preference, sizeof preference) == OD_HAL_NVS_EIO);
    assert(od_hal_nvs_slideshow_erase() == OD_HAL_NVS_EIO);
    assert(od_hal_nvs_store_cursor_read(got, sizeof cursor) == OD_HAL_NVS_EIO);
    if (!in_default) {
        /* Nor does an unusable odstore move the objects to the default partition. */
        partition_state = OD_ESP_SETTINGS_INVALID;
        assert(od_hal_nvs_store_cursor_read(got, sizeof cursor) == OD_HAL_NVS_EIO);
        assert(od_hal_nvs_store_cursor_write(cursor, sizeof cursor) == OD_HAL_NVS_EIO);
        partition_state = OD_ESP_SETTINGS_READY;
    }
    s_init_fails = false;
    default_writable = true;

    /* A readable partition without the namespace holds nothing; erasing it writes nothing. */
    assert(od_hal_nvs_slideshow_read(got, sizeof preference) == OD_HAL_NVS_ENOENT);
    assert(od_hal_nvs_slideshow_erase() == OD_HAL_NVS_OK && od_hal_nvs_store_cursor_erase() == OD_HAL_NVS_OK);
    assert(s_rw_opens == 0u && s_writes == 0u);

    assert(od_hal_nvs_slideshow_write(preference, sizeof preference) == OD_HAL_NVS_OK);
    assert(od_hal_nvs_slideshow_read(got, sizeof preference) == OD_HAL_NVS_OK);
    assert(memcmp(got, preference, sizeof preference) == 0);
    assert(od_hal_nvs_slideshow_read(got, sizeof preference - 1u) == OD_HAL_NVS_E2BIG);
    assert(od_hal_nvs_slideshow_read(got, sizeof preference + 1u) == OD_HAL_NVS_E2BIG);
    assert(od_hal_nvs_slideshow_read(NULL, sizeof preference) == OD_HAL_NVS_EIO);
    assert(od_hal_nvs_slideshow_write(NULL, sizeof preference) == OD_HAL_NVS_EIO);
    assert(od_hal_nvs_slideshow_write(preference, 0u) == OD_HAL_NVS_EIO);

    /* Each object has its own key: the cursor is independent of it. */
    assert(od_hal_nvs_store_cursor_read(got, sizeof cursor) == OD_HAL_NVS_ENOENT);
    assert(od_hal_nvs_store_cursor_write(cursor, sizeof cursor) == OD_HAL_NVS_OK);
    assert(od_hal_nvs_store_cursor_read(got, sizeof cursor) == OD_HAL_NVS_OK);
    assert(memcmp(got, cursor, sizeof cursor) == 0);
    assert(od_hal_nvs_store_cursor_read(got, sizeof preference) == OD_HAL_NVS_E2BIG);
    assert(od_hal_nvs_store_cursor_erase() == OD_HAL_NVS_OK);
    assert(od_hal_nvs_store_cursor_read(got, sizeof cursor) == OD_HAL_NVS_ENOENT);
    assert(od_hal_nvs_slideshow_read(got, sizeof preference) == OD_HAL_NVS_OK);

    if (in_default) {
        deinit_default();
        assert(od_hal_nvs_slideshow_read(got, sizeof preference) == OD_HAL_NVS_OK);
        assert(memcmp(got, preference, sizeof preference) == 0);
        deinit_default();
        assert(od_hal_nvs_slideshow_write(preference, sizeof preference) == OD_HAL_NVS_OK);
    }

    s_read_fails = true;
    assert(od_hal_nvs_slideshow_read(got, sizeof preference) == OD_HAL_NVS_EIO);
    s_read_fails = false;

    /* Factory reset and unclaim clear the preference; the persisted cursor goes with it, and a
     * cursor left behind fails the erase. */
    assert(od_hal_nvs_store_cursor_write(cursor, sizeof cursor) == OD_HAL_NVS_OK);
    s_erase_fails = "cursor";
    assert(od_hal_nvs_slideshow_erase() == OD_HAL_NVS_EIO);
    assert(od_hal_nvs_slideshow_read(got, sizeof preference) == OD_HAL_NVS_ENOENT);
    assert(od_hal_nvs_store_cursor_read(got, sizeof cursor) == OD_HAL_NVS_OK);
    s_erase_fails = NULL;
    assert(od_hal_nvs_slideshow_write(preference, sizeof preference) == OD_HAL_NVS_OK);
    assert(od_hal_nvs_slideshow_erase() == OD_HAL_NVS_OK);
    assert(od_hal_nvs_slideshow_read(got, sizeof preference) == OD_HAL_NVS_ENOENT);
    assert(od_hal_nvs_store_cursor_read(got, sizeof cursor) == OD_HAL_NVS_ENOENT);
    const unsigned writes = s_writes;
    assert(od_hal_nvs_slideshow_erase() == OD_HAL_NVS_OK && s_writes == writes);
    return 0;
}
