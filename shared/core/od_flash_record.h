#ifndef OD_FLASH_RECORD_H
#define OD_FLASH_RECORD_H

#include <stdbool.h>
#include <stddef.h>

#include "opendisplay_structs.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OD_SD_RECORD_NONE,
    OD_SD_RECORD_SELECTED,
    OD_SD_RECORD_CONFLICT,
} od_sd_record_result_t;

/* Select from parsed FlashConfig records. On NONE or CONFLICT, *selected is NULL. */
od_sd_record_result_t od_sd_record_select(const struct FlashConfig *records, size_t count,
                                          const struct FlashConfig **selected);

/* NULL when no NOR record qualifies or the lowest qualifying instance conflicts.
 * If conflict is non-NULL, set it to whether the lowest qualifying instance conflicts. */
const struct FlashConfig *od_nor_record_select(const struct FlashConfig *records, size_t count,
                                              bool *conflict);

#ifdef __cplusplus
}
#endif
#endif
