#include "nvs.c"

/* NCS 3.3.1, settings mutex held. Start the new sector with the
 * replacement so GC skips the superseded entry. Mount rolls back to
 * the closed sector until GC writes its completion marker, then
 * keeps the new sector. */
int od_nvs_replace(struct nvs_fs *fs, uint16_t id, const void *data, size_t len)
{
	uint8_t byte;
	struct nvs_ate close;
	int rc = -ENOSPC;

	k_mutex_lock(&fs->nvs_lock, K_FOREVER);
	if (!fs->ready || fs->sector_count != 2 || !len || len > fs->sector_size ||
	    fs->ate_wra < fs->data_wra) {
		goto cleanup;
	}
	ssize_t old = nvs_read(fs, id, &byte, 1);
	if (old <= 0) {
		goto cleanup;
	}
	const size_t ate = nvs_al_size(fs, sizeof(close));
	const uint32_t end = (fs->ate_wra & ADDR_SECT_MASK) + fs->sector_size - ate;
	const uint16_t offset = (fs->ate_wra + ate) & ADDR_OFFS_MASK;

	/* ENOSPC follows compaction. Require the GC marker as the last
	 * entry. GC omits it on copy, leaving exactly enough space for its
	 * successor even when the new value consumes all remaining bytes. */
	if (nvs_flash_ate_rd(fs, fs->ate_wra + ate, &close) ||
	    !nvs_ate_valid(fs, &close) || close.id != 0xffff || close.len != 0 ||
	    nvs_al_size(fs, len + NVS_DATA_CRC_SIZE) >
	    nvs_al_size(fs, old + NVS_DATA_CRC_SIZE) + (fs->ate_wra - fs->data_wra)) {
		goto cleanup;
	}
	/* Verify the close, whose flash write result nvs_sector_close ignores. */
	rc = -EIO;
	if (nvs_sector_close(fs) || nvs_flash_ate_rd(fs, end, &close) ||
	    !nvs_close_ate_valid(fs, &close) || close.offset != offset ||
	    nvs_flash_wrt_entry(fs, id, data, len) || nvs_gc(fs)) {
		fs->ready = false; /* Only a remount can decide which copy survived. */
		goto cleanup;
	}
	rc = 0;
cleanup:
	k_mutex_unlock(&fs->nvs_lock);
	return rc;
}
