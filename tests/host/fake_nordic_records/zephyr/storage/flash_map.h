/* The flash_area calls od_hal_nvs_records.c makes, implemented by nordic_ab_record_test.c. */
#ifndef ZEPHYR_STORAGE_FLASH_MAP_H_FAKE
#define ZEPHYR_STORAGE_FLASH_MAP_H_FAKE
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
struct flash_area {
    uint8_t fa_id;
};
int flash_area_open(uint8_t id, const struct flash_area **fa);
void flash_area_close(const struct flash_area *fa);
int flash_area_read(const struct flash_area *fa, off_t off, void *dst, size_t len);
int flash_area_write(const struct flash_area *fa, off_t off, const void *src, size_t len);
int flash_area_erase(const struct flash_area *fa, off_t off, size_t len);
#endif
