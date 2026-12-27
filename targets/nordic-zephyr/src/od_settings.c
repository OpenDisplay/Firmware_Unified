#include "od_settings.h"

#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <settings/settings_nvs.h>
#include <zephyr/settings/settings.h>

#include "factory_config.h"
#include "od_hal_nvs.h"
#include "od_sec2.h"

static struct settings_store_itf s_itf;
static struct nvs_fs *s_fs;
static const struct settings_store_itf *s_backend;
static size_t s_config_reserved, s_state_reserved;
static bool s_settling;

int od_nvs_replace(struct nvs_fs *fs, uint16_t id, const void *data, size_t len);

struct value {
	struct nvs_fs *fs;
	uint16_t id;
};

static ssize_t read_value(void *arg, void *data, size_t len)
{
	struct value *v = arg;
	ssize_t n = nvs_read(v->fs, v->id, data, len);

	return n > (ssize_t)len ? (ssize_t)len : n;
}

/* NCS 3.3.1's settings_nvs_load reclaims an incomplete pair even on a
 * transient read failure. Keep every scan read-only, including Bluetooth's
 * settings_load and the settings_load_one fallback used by od/config. */
static int scan(struct settings_store *store, const struct settings_load_arg *arg)
{
	struct settings_nvs *backend = CONTAINER_OF(store, struct settings_nvs, cf_store);
	struct value v = { .fs = &backend->cf_nvs };
	char name[SETTINGS_FULL_NAME_LEN];
	uint8_t byte;
	int error = 0;

	if (!s_fs || !s_fs->ready) {
		return -EIO;
	}

	for (uint16_t id = backend->last_name_id; id > NVS_NAMECNT_ID; --id) {
		ssize_t n = nvs_read(v.fs, id, name, sizeof(name));

		if (n == -ENOENT) {
			continue;
		}
		if (n <= 0 || (size_t)n >= sizeof(name)) {
			error = -EIO;
			continue;
		}
		name[n] = '\0';
		v.id = id + NVS_NAME_ID_OFFSET;
		n = nvs_read(v.fs, v.id, &byte, sizeof(byte));
		if (n <= 0) {
			error = -EIO;
			continue;
		}
		int rc = settings_call_set_handler(name, n, read_value, &v, arg);
		if (rc) {
			return rc;
		}
	}
	return error;
}

static int save(struct settings_store *store, const char *name, const char *data, size_t len);

enum od_settings_status od_settings_init(void)
{
	void *storage = NULL;
	uint16_t last;

	if (s_backend) {
		return s_fs ? OD_SETTINGS_READY : OD_SETTINGS_LOCKED;
	}
	if (od_hal_nvs_init() != OD_HAL_NVS_OK || settings_storage_get(&storage) || !storage) {
		return OD_SETTINGS_UNAVAILABLE;
	}
	/* The backend treats a failed counter read as an empty partition.
	 * Verify it before any save can reuse an occupied name ID. */
	struct settings_nvs *backend = CONTAINER_OF((struct nvs_fs *)storage,
						   struct settings_nvs, cf_nvs);
	s_backend = backend->cf_store.cs_itf;
	s_itf = *s_backend;
	s_itf.csi_save = save;
	s_itf.csi_load = scan;
	backend->cf_store.cs_itf = &s_itf;
	for (unsigned attempt = 0; attempt < 3; ++attempt) {
		ssize_t n = nvs_read(storage, NVS_NAMECNT_ID, &last, sizeof(last));
		if (n == -ENOENT) {
			last = NVS_NAMECNT_ID;
		} else if (n != sizeof(last) || last < NVS_NAMECNT_ID ||
			   last >= NVS_NAMECNT_ID + NVS_NAME_ID_OFFSET) {
			continue;
		}
		backend->last_name_id = last;
		s_fs = storage;
		return OD_SETTINGS_READY;
	}
	backend->cf_nvs.ready = false;
	return OD_SETTINGS_LOCKED;
}

enum { BLOCK = 16, SECRET = (2 + 2 + 3) * BLOCK };

static size_t claim_space(void)
{
	uint32_t record;
	if (!s_fs || od_hal_nvs_size(&record) != OD_HAL_NVS_OK) {
		return 0;
	}
	/* Two sectors leave one for live data. replace_config() needs no room
	 * for a second config. Allow for inserting 0x27,
	 * rounding up the replacement plus its ATE, and creating both OS2K
	 * and OS2S (counter, name and value each with an ATE). At most 16
	 * bytes per aligned block and ATE on nRF52 and nRF54. */
	size_t repair = 2u + sizeof(struct SecurityConfig);
	/* Leave one extra ATE for garbage collection. */
	return repair + (BLOCK - 1u) + BLOCK + 2u * SECRET + BLOCK;
}

bool od_settings_claim_fits(void)
{
	size_t needed = claim_space();
	if (!needed) {
		return false;
	}
	settings_lock_take();
	ssize_t available = nvs_calc_free_space(s_fs);
	settings_lock_release();
	return available >= (ssize_t)needed;
}

/* Main thread, after both normal settlement and advisory rechecks. */
void od_settings_reconcile(void)
{
	if (s_settling && !od_sec2_owner_pending() && od_sec2_state() != OD_SEC2_LOCKED) {
		s_settling = false;
		if (od_sec2_state() == OD_SEC2_UNCLAIMED) {
			settings_lock_take();
			s_config_reserved = s_state_reserved = 0;
			settings_lock_release();
		}
	}
}

/* Resolve exactly one existing value. A missing or ambiguous name cannot
 * be replaced by GC. */
static int replace_config(struct settings_store *store, const char *data, size_t len)
{
	struct settings_nvs *backend = CONTAINER_OF(store, struct settings_nvs, cf_store);
	uint16_t found = 0;
	char name[sizeof("od/config")];

	for (uint16_t id = backend->last_name_id; id > NVS_NAMECNT_ID; --id) {
		ssize_t n = nvs_read(s_fs, id, name, sizeof(name));
		if (n == -ENOENT) continue;
		if (n <= 0) return -EIO;
		if (n == sizeof(name) - 1 && !memcmp(name, "od/config", n)) {
			if (found) return -EIO;
			found = id + NVS_NAME_ID_OFFSET;
		}
	}
	return found ? od_nvs_replace(s_fs, found, data, len) : -ENOSPC;
}

/* settings_save_one holds the settings mutex. Recheck after START, then
 * protect the state and config rewrites from delayed Bluetooth saves.
 * A new setting may need a name, value and counter, each with an ATE. */
static int save(struct settings_store *store, const char *name, const char *data, size_t len)
{
	if (!name) {
		return -EINVAL;
	}
	if (!s_fs || !s_fs->ready) {
		return -EROFS;
	}
	/* Gate both starting and completing a reset, including a resumed
	 * ERASE_REST that only deletes the marker. */
	if (!strcmp(name, "od/os2r") && !retireFactorySlot()) {
		return -EIO;
	}
	size_t reserved = s_config_reserved + s_state_reserved;
	bool key = !strcmp(name, "od/os2k");
	if (key && data && len && od_sec2_owner_pending()) {
		size_t needed = claim_space();
		if (!needed || nvs_calc_free_space(s_fs) < (ssize_t)needed) {
			return -ENOSPC;
		}
		s_config_reserved = needed - 2u * SECRET;
		s_state_reserved = SECRET;
		s_settling = true;
	} else if (reserved && data && len && strncmp(name, "od/", 3)) {
		ssize_t available = nvs_calc_free_space(s_fs);
		size_t overhead = strlen(name) + 7u * BLOCK;
		if (available < 0 || (size_t)available < reserved + overhead ||
		    len > (size_t)available - reserved - overhead) {
			return -ENOSPC;
		}
	}

	int rc = s_backend->csi_save(store, name, data, len);
	if (rc == -ENOSPC && !strcmp(name, "od/config") && data && len) {
		rc = replace_config(store, data, len);
	}
	if (!rc && key && (!data || !len)) {
		s_config_reserved = s_state_reserved = 0;
	} else if (!rc && data && len) {
		if (!strcmp(name, "od/config")) s_config_reserved = 0;
		if (!strcmp(name, "od/os2s")) s_state_reserved = 0;
	}
	return rc;
}
