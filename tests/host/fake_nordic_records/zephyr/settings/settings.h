#pragma once

#include <stddef.h>
#include <sys/types.h>

int settings_subsys_init(void);
ssize_t settings_load_one(const char *name, void *value, size_t len);

int settings_storage_get(void **storage);
int settings_save_one(const char *name, const void *value, size_t len);
int settings_delete(const char *name);

#define SETTINGS_FULL_NAME_LEN 64
struct settings_store;
struct settings_load_arg { const char *subtree; void *out; size_t cap; };
typedef ssize_t (*settings_read_cb)(void *, void *, size_t);
struct settings_store_itf {
    int (*csi_save)(struct settings_store *, const char *, const char *, size_t);
    int (*csi_load)(struct settings_store *, const struct settings_load_arg *);
};
struct settings_store { const struct settings_store_itf *cs_itf; };
int settings_call_set_handler(const char *name, size_t len, settings_read_cb read_cb,
                              void *arg, const struct settings_load_arg *load);
