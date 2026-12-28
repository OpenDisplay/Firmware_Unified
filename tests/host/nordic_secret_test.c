#include "od_hal_secret.h"
#include "od_hal_nvs.h"
#include <settings/settings_nvs.h>
#include <zephyr/settings/settings.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) abort(); } while (0)

static struct nvs_fs fs;
static int locked, init_rc, storage_rc, save_rc;
static uint16_t last, fail_id;
static uint8_t blob[32];
static size_t stored;
static bool cache_only;
static bool duplicate;

int od_hal_nvs_init(void) { return init_rc; }
void settings_lock_take(void) { CHECK(!locked); locked = 1; }
void settings_lock_release(void) { CHECK(locked); locked = 0; }

int settings_storage_get(void **storage)
{
    *storage = &fs;
    return storage_rc;
}

int settings_delete(const char *name)
{
    (void)name;
    abort();
}

int settings_save_one(const char *name, const void *value, size_t len)
{
    CHECK(strcmp(name, "od/os2k") == 0 && len <= sizeof(blob));
    if (!cache_only) memcpy(blob, value, len);
    last = NVS_NAMECNT_ID + 3;
    stored = len;
    return save_rc;
}

ssize_t nvs_read(struct nvs_fs *handle, uint16_t id, void *data, size_t len)
{
    CHECK(locked && handle == &fs);
    if (id == fail_id) {
        return -EIO;
    }
    if (id == NVS_NAMECNT_ID && last) {
        CHECK(len == sizeof(last));
        memcpy(data, &last, len);
        return sizeof(last);
    }
    if (id == NVS_NAMECNT_ID + 1 || (duplicate && id == NVS_NAMECNT_ID + 3)) {
        memcpy(data, "od/os2k", 7);
        return 7;
    }
    if (id == NVS_NAMECNT_ID + 3) {
        memcpy(data, "od/os2k/", 8);
        return 12;
    }
    if (id == NVS_NAMECNT_ID + 1 + NVS_NAME_ID_OFFSET && stored) {
        memcpy(data, blob, len < stored ? len : stored);
        return (ssize_t)stored;
    }
    return -ENOENT;
}

int main(void)
{
    uint8_t out[28], data[28] = {1};
    const enum od_hal_secret_id id = OD_HAL_SECRET_KEY;

    init_rc = OD_HAL_NVS_EIO;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_IO);
    init_rc = 0;
    storage_rc = -EIO;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    storage_rc = 0;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MISSING);
    last = NVS_NAMECNT_ID;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MISSING);
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_OK);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_OK);
    CHECK(memcmp(data, out, sizeof(data)) == 0);
    cache_only = true;
    data[0]++;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_OK);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_OK);
    CHECK(memcmp(data, out, sizeof(data)) != 0);
    cache_only = false;
    save_rc = -EIO;
    data[0]++;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_UNCERTAIN);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_OK);
    CHECK(memcmp(data, out, sizeof(data)) == 0);
    CHECK(od_hal_secret_lookup(OD_HAL_SECRET_MARKER, out, 12) == OD_SECRET_MISSING);
    fail_id = NVS_NAMECNT_ID;
    CHECK(od_hal_secret_lookup(OD_HAL_SECRET_MARKER, out, 12) == OD_SECRET_IO);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    fail_id++;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    fail_id += NVS_NAME_ID_OFFSET;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    fail_id = 0;
    duplicate = true;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    duplicate = false;
    stored = 27;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MALFORMED);
    stored = 29;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MALFORMED);
    stored = 0;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    CHECK(!locked);
    return 0;
}
