#pragma once

#include <stddef.h>
#include <sys/types.h>

int settings_subsys_init(void);
ssize_t settings_load_one(const char *name, void *value, size_t len);

int settings_storage_get(void **storage);
int settings_save_one(const char *name, const void *value, size_t len);
int settings_delete(const char *name);
