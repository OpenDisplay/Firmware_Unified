#include "od_hal_nvs.h"
#include "od_hal_secret.h"
#include "od_settings.h"
#include <settings/settings_nvs.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) abort(); } while (0)

static struct settings_nvs backend;
static uint16_t fail_id;
static unsigned locked, bonds, writes;
static ssize_t available;
static const char *names[] = {"bt/keys", "od/os2k", "od/config"};
static uint8_t config[1400] = {42}, owner[28] = {1}, bond[160] = {2};

static int save(struct settings_store *, const char *, const char *, size_t);
static bool full = true;

int settings_subsys_init(void)
{
    static const struct settings_store_itf itf = {.csi_save = save};
    backend.cf_store.cs_itf = &itf;
    return 0;
}
bool od_sec2_owner_pending(void) { return true; }
int settings_storage_get(void **out) { *out = &backend.cf_nvs; return 0; }
void settings_lock_take(void) { ++locked; }
void settings_lock_release(void) { CHECK(locked); --locked; }
ssize_t nvs_calc_free_space(struct nvs_fs *fs)
{
    CHECK(locked && fs == &backend.cf_nvs);
    return available;
}

ssize_t nvs_read(struct nvs_fs *fs, uint16_t id, void *out, size_t cap)
{
    CHECK(fs == &backend.cf_nvs);
    if (id == fail_id) return -EIO;
    uint16_t last = NVS_NAMECNT_ID + 3;
    if (id == NVS_NAMECNT_ID) {
        memcpy(out, &last, sizeof(last));
        return sizeof(last);
    }
    const void *values[] = {bond, owner, config};
    size_t sizes[] = {sizeof(bond), sizeof(owner), sizeof(config)};
    bool value = id >= NVS_NAMECNT_ID + NVS_NAME_ID_OFFSET;
    unsigned i = id - NVS_NAMECNT_ID - 1 - (value ? NVS_NAME_ID_OFFSET : 0);
    CHECK(i < 3);
    size_t n = value ? sizes[i] : strlen(names[i]);
    memcpy(out, value ? values[i] : names[i], n < cap ? n : cap);
    return n;
}

int settings_call_set_handler(const char *name, size_t len, settings_read_cb read_cb,
                              void *arg, const struct settings_load_arg *load)
{
    if (load->subtree) {
        if (strcmp(name, load->subtree)) return 0;
        return read_cb(arg, load->out, load->cap);
    }
    if (strcmp(name, "bt/keys")) return 0;
    uint8_t data[sizeof(bond)];
    CHECK(len == sizeof(data) && read_cb(arg, data, sizeof(data)) == (ssize_t)len);
    CHECK(!memcmp(data, bond, len));
    ++bonds;
    return 0;
}

ssize_t settings_load_one(const char *name, void *out, size_t cap)
{
    CHECK(!strcmp(name, "od/config"));
    const struct settings_load_arg load = {name, out, cap};
    return backend.cf_store.cs_itf->csi_load(&backend.cf_store, &load);
}

int settings_delete(const char *name) { (void)name; abort(); }
int settings_save_one(const char *name, const void *data, size_t len)
{
    struct settings_store *store = &backend.cf_store;
    settings_lock_take();
    int rc = store->cs_itf->csi_save(store, name, data, len);
    settings_lock_release();
    return rc;
}

static int save(struct settings_store *store, const char *name, const char *data, size_t len)
{
    CHECK(locked && store == &backend.cf_store && data);
    ++writes;
    if (!strcmp(name, "bt/keys")) return 0;
    if (!strcmp(name, "od/config")) return full ? -ENOSPC : 0;
    CHECK(locked && !strcmp(name, "od/os2k") && len == sizeof(owner));
    return 0;
}

int main(void)
{
    const struct settings_load_arg all = {0};
    struct settings_store *store = &backend.cf_store;
    fail_id = NVS_NAMECNT_ID;
    CHECK(!od_settings_init());
    fail_id = 0;
    CHECK(od_settings_init() && od_settings_init());
    for (unsigned i = 0; i < 2; ++i) {
        fail_id = NVS_NAMECNT_ID + 2 + i * NVS_NAME_ID_OFFSET;
        CHECK(store->cs_itf->csi_load(store, &all) == -EIO);
        CHECK(backend.last_name_id == NVS_NAMECNT_ID + 3 && !writes && bonds == 2 * i + 1);
        fail_id = 0;
        CHECK(store->cs_itf->csi_load(store, &all) == 0 && bonds == 2 * i + 2);
        uint8_t key[sizeof(owner)];
        CHECK(od_hal_secret_read(OD_HAL_SECRET_KEY, key, sizeof(key)));
        CHECK(!memcmp(key, owner, sizeof(key)));
    }

    uint32_t len;
    fail_id = NVS_NAMECNT_ID + 3 + NVS_NAME_ID_OFFSET;
    CHECK(od_hal_nvs_size(&len) == OD_HAL_NVS_EIO && !writes);
    fail_id = 0;
    CHECK(od_hal_nvs_size(&len) == OD_HAL_NVS_OK && len == sizeof(config));

    uint8_t replacement[sizeof(config) + 66] = {7};
    available = -EIO;
    CHECK(!od_settings_claim_fits());
    available = 1800;
    CHECK(od_settings_claim_fits());
    available -= sizeof(bond);
    CHECK(!od_settings_claim_fits());
    CHECK(od_hal_secret_put(OD_HAL_SECRET_KEY, owner, sizeof(owner)) == OD_SECRET_UNCERTAIN);
    CHECK(!writes);
    available = 1800;
    CHECK(od_hal_secret_put(OD_HAL_SECRET_KEY, owner, sizeof(owner)) == OD_SECRET_OK);
    available -= 112;
    CHECK(settings_save_one("bt/keys", bond, sizeof(bond)) == -ENOSPC);
    CHECK(od_hal_nvs_write(replacement, sizeof(replacement)) == OD_HAL_NVS_EIO);
    CHECK(writes == 2 && !locked);
    CHECK(od_hal_nvs_read(0, replacement, sizeof(config)) == OD_HAL_NVS_OK);
    CHECK(!memcmp(replacement, config, sizeof(config)));
    CHECK(settings_save_one("bt/keys", bond, sizeof(bond)) == -ENOSPC);
    full = false;
    CHECK(od_hal_nvs_write(replacement, sizeof(replacement)) == OD_HAL_NVS_OK);
    CHECK(settings_save_one("bt/keys", bond, sizeof(bond)) == 0);
    CHECK(writes == 4 && !locked);
    return 0;
}
