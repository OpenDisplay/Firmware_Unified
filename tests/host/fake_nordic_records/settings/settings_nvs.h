#pragma once

#include <stdint.h>
#include <sys/types.h>

#define NVS_NAMECNT_ID 0x8000
#define NVS_NAME_ID_OFFSET 0x4000

struct nvs_fs { int unused; };
ssize_t nvs_read(struct nvs_fs *fs, uint16_t id, void *data, size_t len);

#include <zephyr/settings/settings.h>
#define CONTAINER_OF(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
struct settings_nvs {
    struct settings_store cf_store;
    struct nvs_fs cf_nvs;
    uint16_t last_name_id;
};
ssize_t nvs_calc_free_space(struct nvs_fs *fs);
