/* The slideshow preference object of od_hal_nvs.h, on the od_records partition
 * (pm_static_nrf52840_mcuboot.yml): its second 8 kB, as two 4 kB copies (od_ab_record.h); the
 * first 8 kB is unused. Separate from settings_storage, so the claim purge, a settings erase and
 * config clear leave it intact.
 *
 * Loop thread only: the one writer of each object. */
#include "od_hal_nvs.h"

#include <zephyr/storage/flash_map.h>

#include <pm_config.h>

#include "od_ab_record.h"
#include "od_log.h"

#if !defined(PM_OD_RECORDS_ID) || PM_OD_RECORDS_SIZE != 0x4000
#error "the qualified-store build needs the 16 kB od_records partition"
#endif

#define COPY_SIZE   0x1000u
#define WRITE_BLOCK 4u

static const od_ab_media_t s_slideshow = { 2u * COPY_SIZE, COPY_SIZE, WRITE_BLOCK };

static const struct flash_area *s_area;
static bool s_prepared;

static const struct flash_area *area(void)
{
	if (s_area == NULL && flash_area_open(PM_OD_RECORDS_ID, &s_area) != 0) {
		s_area = NULL;
	}
	return s_area;
}

/* A device moved from the older partition layout can hold that layout's settings bytes here.
 * The first access erases the object only when both its copies hold bytes this format never
 * wrote (od_ab_prepare); any trace of a record is left for the read to report. */
static void prepare(void)
{
	bool initialized;

	if (s_prepared || area() == NULL) {
		return;
	}
	s_prepared = true;
	if (od_ab_prepare(&s_slideshow, &initialized) == OD_HAL_NVS_ENOENT && initialized) {
		od_log_warn("od_records: erased foreign bytes in the slideshow object");
	}
}

int od_ab_flash_read(uint32_t off, void *buf, uint32_t len)
{
	const struct flash_area *fa = area();

	return fa != NULL ? flash_area_read(fa, (off_t)off, buf, len) : -1;
}

int od_ab_flash_write(uint32_t off, const void *buf, uint32_t len)
{
	const struct flash_area *fa = area();

	return fa != NULL ? flash_area_write(fa, (off_t)off, buf, len) : -1;
}

int od_ab_flash_erase(uint32_t off, uint32_t len)
{
	const struct flash_area *fa = area();

	return fa != NULL ? flash_area_erase(fa, (off_t)off, len) : -1;
}

int od_hal_nvs_slideshow_read(void *record, uint32_t len)
{
	uint32_t stored = 0u;
	int rc;

	prepare();
	rc = od_ab_size(&s_slideshow, &stored);

	if (rc != OD_HAL_NVS_OK) {
		return rc;
	}
	return stored != len ? OD_HAL_NVS_E2BIG : od_ab_read(&s_slideshow, 0u, record, len);
}

int od_hal_nvs_slideshow_write(const void *record, uint32_t len)
{
	prepare();
	return od_ab_write(&s_slideshow, record, len);
}

int od_hal_nvs_slideshow_erase(void)
{
	prepare();
	return od_ab_erase(&s_slideshow);
}
