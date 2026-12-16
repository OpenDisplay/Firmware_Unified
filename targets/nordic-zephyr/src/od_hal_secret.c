/* Zephyr settings implementation of od_hal_secret. Contract: shared/hal/od_hal_secret.h.
 *
 * Three settings keys beside "od/config", in the same NVS partition. SECURITY_V2 H13 asks for a
 * separate area so a config-partition wipe cannot reach the key; that is open (the partition
 * layout is a DTS change on three boards). settings_save_one replaces a value atomically. */

#include "od_hal_secret.h"

#include <errno.h>
#include <string.h>
#include <settings/settings_nvs.h>
#include <zephyr/settings/settings.h>

#include "od_hal_nvs.h"

static const char *const s_keys[4] = { "od/os2k", "od/os2s", "od/os2r", "od/os2b" };

/* NCS 3.3.1 settings_priv.h. Serialize with deferred Bluetooth settings
 * writes while walking the same name/value pairs as settings_nvs_load.
 * Its settings_load_one fallback can delete pairs on a read error. */
extern void settings_lock_take(void);
extern void settings_lock_release(void);

static enum od_secret_status lookup(struct nvs_fs *fs, const char *key, uint8_t *buf, uint16_t len)
{
	char name[sizeof("od/os2k")];
	uint16_t last, found = 0;
	ssize_t n = nvs_read(fs, NVS_NAMECNT_ID, &last, sizeof(last));

	if (n == -ENOENT) {
		return OD_SECRET_MISSING;
	}
	if (n != sizeof(last) || last < NVS_NAMECNT_ID ||
	    last >= NVS_NAMECNT_ID + NVS_NAME_ID_OFFSET) {
		return OD_SECRET_IO;
	}
	for (; last > NVS_NAMECNT_ID; --last) {
		n = nvs_read(fs, last, name, sizeof(name));
		if (n == -ENOENT) {
			continue;
		}
		if (n <= 0) {
			return OD_SECRET_IO;
		}
		if ((size_t)n == strlen(key) && memcmp(name, key, (size_t)n) == 0) {
			if (found != 0) {
				return OD_SECRET_IO;
			}
			found = last;
		}
	}
	if (found == 0) {
		return OD_SECRET_MISSING;
	}
	n = nvs_read(fs, found + NVS_NAME_ID_OFFSET, buf, len);
	if (n < 0) {
		return OD_SECRET_IO;
	}
	return n == len ? OD_SECRET_OK : OD_SECRET_MALFORMED;
}

enum od_secret_status od_hal_secret_lookup(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
	void *fs = NULL;
	enum od_secret_status status;

	if (buf == NULL || (unsigned)id > OD_HAL_SECRET_BUTTONS || len > 32 ||
	    od_hal_nvs_init() != OD_HAL_NVS_OK || settings_storage_get(&fs) != 0 || fs == NULL) {
		return OD_SECRET_IO;
	}
	settings_lock_take();
	status = lookup(fs, s_keys[id], buf, len);
	settings_lock_release();
	return status;
}

enum od_secret_status od_hal_secret_put(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
	if (buf == NULL || (unsigned)id > OD_HAL_SECRET_BUTTONS || len == 0 || len > 32 ||
	    od_hal_nvs_init() != OD_HAL_NVS_OK) {
		return OD_SECRET_IO;
	}
	return settings_save_one(s_keys[id], buf, len) == 0 ? OD_SECRET_OK : OD_SECRET_UNCERTAIN;
}

bool od_hal_secret_read(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
	return od_hal_secret_lookup(id, buf, len) == OD_SECRET_OK;
}

bool od_hal_secret_write(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
	return od_hal_secret_put(id, buf, len) == OD_SECRET_OK;
}

bool od_hal_secret_erase(enum od_hal_secret_id id)
{
	return id <= OD_HAL_SECRET_BUTTONS && od_hal_nvs_init() == OD_HAL_NVS_OK &&
	       settings_delete(s_keys[id]) == 0;
}
