#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "od_config.h"
#include "od_store.h"
#include "od_store_mark.h"
#include "od_imgstore.h"
#include "od_sec2.h"
#include "od_sec2_app.h"
#if !HISTORICAL
#include "od_slideshow.h"
#include "od_slideshow_sources.h"
#include "od_store_adopt.h"
#include "od_store_display.h"
#include "od_store_inventory_app.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif
void record_write(const char *path);
void save_bytes(const char *path, const void *data, size_t size);
void read_bytes(const char *path, void *data, size_t size);
void save_config(unsigned board, bool expanded);
void host_rewrite(bool socket);
void expect_legacy(uint8_t slot, uint8_t fill);
bool legacy_queued(void);
void owner(bool create, bool changed);
void image_slot(uint8_t slot, uint8_t fill, uint32_t size, bool create);
#if !HISTORICAL
void erase_visible(void);
extern const char *preference_path;
void preference(bool set, bool ordered);
void inspect(uint8_t id, uint8_t fill, bool adopt);
#endif
#ifdef __cplusplus
}
#endif
