#include "od_hal_nvs.h"
#include "od_hal_secret.h"
#include "od_settings.h"
#include "od_sec2.h"
#include "factory_config.h"
#include "opendisplay_protocol.h"
#include <zephyr/storage/flash_map.h>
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
static bool full = true, pending = true, fail_owner, fail_state, malformed;
static unsigned counter_reads, fail_reads, saves;
static enum od_sec2_state state = OD_SEC2_LOCKED;

const factory_flash_cfg_t g_factory_embed = {FACTORY_CFG_MAGIC, 4, {4, 0, 0x0f, 0x1d}};
static factory_flash_cfg_t slot;
static bool fail_retire;
static uint8_t workspace[16 + OD_CONFIG_MAX_SIZE];
static uint8_t save_error;

int flash_area_open(uint8_t id, const struct flash_area **fa)
{
    static const struct flash_area area = {1};
    CHECK(id == 1);
    *fa = &area;
    return 0;
}
void flash_area_close(const struct flash_area *fa) { CHECK(fa->fa_id == 1); }
int flash_area_read(const struct flash_area *fa, off_t off, void *dst, size_t len)
{
    CHECK(fa->fa_id == 1 && off + len <= sizeof(slot));
    memcpy(dst, (uint8_t *)&slot + off, len);
    return 0;
}
int flash_area_erase(const struct flash_area *fa, off_t off, size_t len)
{
    CHECK(fa->fa_id == 1 && !off && len == FACTORY_SLOT_BYTES);
    if (fail_retire) return -EIO;
    memset(&slot, 0xff, sizeof(slot));
    return 0;
}
int flash_area_write(const struct flash_area *fa, off_t off, const void *src, size_t len)
{
    CHECK(fa->fa_id == 1 && !off && len == 4 && src && fail_retire);
    return -EIO;
}
uint8_t *opendisplay_config_workspace(uint32_t *cap)
{
    *cap = sizeof(workspace);
    return workspace;
}
bool saveConfig(uint8_t *data, uint32_t len)
{
    CHECK(len == 4 && !memcmp(data, g_factory_embed.data, len));
    ++saves;
    return !full;
}
uint8_t od_config_store_save_error(void) { return save_error; }

int od_nvs_replace(struct nvs_fs *fs, uint16_t id, const void *data, size_t len)
{
    CHECK(locked && fs == &backend.cf_nvs && id == NVS_NAMECNT_ID + NVS_NAME_ID_OFFSET + 3);
    if (len > sizeof(config)) return -ENOSPC;
    memcpy(config, data, len);
    return 0;
}

int settings_subsys_init(void)
{
    static const struct settings_store_itf itf = {.csi_save = save};
    backend.cf_store.cs_itf = &itf;
    backend.cf_nvs.ready = 1;
    return 0;
}
bool od_sec2_owner_pending(void) { return pending; }
enum od_sec2_state od_sec2_state(void) { return state; }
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
    if (!fs->ready) return -EIO;
    if (id == fail_id) return -EIO;
    uint16_t last = NVS_NAMECNT_ID + 3;
    if (id == NVS_NAMECNT_ID) {
        if (++counter_reads <= fail_reads) return -EIO;
        if (malformed) return 1;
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
    if (!strcmp(name, "od/os2s")) return fail_state ? -EIO : 0;
    if (!strcmp(name, "od/os2r")) return 0;
    CHECK(locked && !strcmp(name, "od/os2k") && len == sizeof(owner));
    return fail_owner ? -EIO : 0;
}

int main(int argc, char **argv)
{
    const struct settings_load_arg all = {0};
    struct settings_store *store = &backend.cf_store;
    if (argc > 1) {
        malformed = !strcmp(argv[1], "malformed");
        fail_reads = malformed ? 0 : 3;
        CHECK(od_settings_init() == OD_SETTINGS_LOCKED && counter_reads == 3);
        CHECK(store->cs_itf->csi_load(store, &all) == -EIO);
        CHECK(settings_save_one("bt/keys", bond, sizeof(bond)) == -EROFS);
        CHECK(settings_save_one("od/config", NULL, 0) == -EROFS);
        CHECK(!od_settings_claim_fits() && !tryProvisionFactoryEmbed() && !saves && !writes);
        CHECK(od_hal_secret_lookup(OD_HAL_SECRET_KEY, owner, sizeof(owner)) == OD_SECRET_IO);
        return 0;
    }
    fail_reads = 2;
    CHECK(od_settings_init() == OD_SETTINGS_READY && counter_reads == 3);
    CHECK(od_settings_init() == OD_SETTINGS_READY);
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
    CHECK(!tryProvisionFactoryEmbed() && !saves);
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
    fail_state = true;
    CHECK(settings_save_one("od/os2s", owner, 16) == -EIO);
    full = false;
    CHECK(od_hal_nvs_write(replacement, sizeof(replacement)) == OD_HAL_NVS_OK);
    CHECK(settings_save_one("bt/keys", bond, sizeof(bond)) == 0);
    CHECK(writes == 5 && !locked);
    available = 320;
    CHECK(settings_save_one("bt/keys", bond, sizeof(bond)) == -ENOSPC);
    fail_state = false;
    CHECK(settings_save_one("od/os2s", owner, 16) == 0);
    CHECK(settings_save_one("bt/keys", bond, sizeof(bond)) == 0);

    available = 1900;
    fail_owner = true;
    CHECK(od_hal_secret_put(OD_HAL_SECRET_KEY, owner, sizeof(owner)) == OD_SECRET_UNCERTAIN);
    od_settings_reconcile();
    CHECK(settings_save_one("bt/keys", bond, sizeof(bond)) == -ENOSPC);
    pending = false;
    od_settings_reconcile();
    CHECK(settings_save_one("bt/keys", bond, sizeof(bond)) == -ENOSPC);
    state = OD_SEC2_UNCLAIMED;
    od_settings_reconcile();
    CHECK(settings_save_one("bt/keys", bond, sizeof(bond)) == 0);

    full = true;
    replacement[0] = 17;
    CHECK(od_hal_nvs_write(replacement, sizeof(config)) == OD_HAL_NVS_OK && config[0] == 17);
    CHECK(!tryProvisionFactoryEmbed() && !saves);
    slot = g_factory_embed;
    CHECK(!tryProvisionFactorySlot() && slot.magic == FACTORY_CFG_MAGIC && saves == 1);
    full = false;
    CHECK(tryProvisionFactorySlot() && !tryProvisionFactorySlot() && saves == 2);
    slot = g_factory_embed;
    fail_retire = true;
    CHECK(settings_save_one("od/os2r", owner, 12) == -EIO);
    CHECK(settings_save_one("od/os2r", NULL, 0) == -EIO);
    fail_retire = false;
    CHECK(settings_save_one("od/os2r", owner, 12) == 0 && !tryProvisionFactorySlot());
    slot = g_factory_embed;
    full = true;
    save_error = OD_ERR_CONFIG_WRITE_BUSY;
    CHECK(!tryProvisionFactorySlot() && slot.magic == FACTORY_CFG_MAGIC);
    save_error = OD_ERR_CONFIG_SECRET_NEEDS_CLAIM;
    CHECK(!tryProvisionFactorySlot() && slot.magic != FACTORY_CFG_MAGIC);

    CHECK(od_hal_nvs_write(replacement, sizeof(replacement)) == OD_HAL_NVS_EIO);
    names[2] = "bt/other";
    full = false;
    CHECK(tryProvisionFactoryEmbed() && saves == 5 && !locked);
    return 0;
}
