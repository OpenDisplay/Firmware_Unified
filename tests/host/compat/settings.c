#include "records.h"
#include <errno.h>
#include <unistd.h>
#include <zephyr/settings/settings.h>
#include <settings/settings_nvs.h>
#include <zephyr/storage/flash_map.h>

static const char *names[] = { "od/config", "od/os2k", "od/os2s" };
static struct nvs_fs storage;
int settings_subsys_init(void) { return 0; }
void settings_lock_take(void) {}
void settings_lock_release(void) {}
int settings_storage_get(void **out) { *out = &storage; return 0; }

static const char *path(const char *name)
{
    for (unsigned i = 0; i < 3; ++i)
        if (!strcmp(name, names[i])) return names[i] + 3;
    assert(false);
}

int settings_save_one(const char *name, const void *value, size_t len)
{
    if (!HISTORICAL || !strcmp(name, "od/config")) record_write(path(name));
    save_bytes(path(name), value, len);
    return 0;
}

int settings_delete(const char *name)
{
    assert(HISTORICAL && !strcmp(name, "od/os2k"));
    return unlink(path(name));
}

ssize_t settings_load_one(const char *name, void *value, size_t len)
{
    FILE *f = fopen(path(name), "rb");
    if (!f) return -ENOENT;
    assert(fseek(f, 0, SEEK_END) == 0);
    size_t n = ftell(f);
    rewind(f);
    size_t take = n < len ? n : len;
    assert(fread(value, 1, take, f) == take && fclose(f) == 0);
    return n;
}

/* NCS reads the same settings through numeric name/value pairs. */
ssize_t nvs_read(struct nvs_fs *fs, uint16_t id, void *data, size_t len)
{
    assert(fs == &storage);
    uint16_t last = NVS_NAMECNT_ID + 3;
    if (id == NVS_NAMECNT_ID) {
        assert(len == sizeof last);
        memcpy(data, &last, len);
        return len;
    }
    bool value = id >= NVS_NAMECNT_ID + NVS_NAME_ID_OFFSET;
    if (value) id -= NVS_NAME_ID_OFFSET;
    assert(id > NVS_NAMECNT_ID && id <= last);
    const char *name = names[id - NVS_NAMECNT_ID - 1];
    if (value) return settings_load_one(name, data, len);
    if (access(path(name), F_OK)) return -ENOENT;
    memcpy(data, name, len < strlen(name) ? len : strlen(name));
    return strlen(name);
}

static uint8_t records[0x4000];
static unsigned writes;
static bool erased;
int flash_area_open(uint8_t id, const struct flash_area **fa)
{
    static const struct flash_area area = {7};
    assert(id == area.fa_id);
    *fa = &area;
    if (access("od_records", F_OK)) memset(records, 255, sizeof records);
    else read_bytes("od_records", records, sizeof records);
    return 0;
}
int flash_area_read(const struct flash_area *fa, off_t off, void *dst, size_t len)
{
    assert(fa->fa_id == 7 && off >= 0x2000 && off + len <= sizeof records);
    memcpy(dst, records + off, len);
    return 0;
}
int flash_area_write(const struct flash_area *fa, off_t off, const void *src, size_t len)
{
    assert(fa->fa_id == 7 && off >= 0x2000 && off + len <= sizeof records);
    static const unsigned offsets[] = {0x2000, 0x2008, 0x2030, 0x2ff0, 0x2ffc};
    static const unsigned lengths[] = {8, 40, 4, 12, 4};
    assert(erased && writes < 5 && off == offsets[writes] && len == lengths[writes]);
    if (++writes == 5) record_write("od_records");
    for (size_t i = 0; i < len; ++i) records[off + i] &= ((const uint8_t *)src)[i];
    save_bytes("od_records", records, sizeof records);
    return 0;
}
int flash_area_erase(const struct flash_area *fa, off_t off, size_t len)
{
    assert(!erased && !writes && fa->fa_id == 7 && off == 0x2000 && len == 4096);
    erased = true;
    memset(records + off, 255, len);
    save_bytes("od_records", records, sizeof records);
    return 0;
}
