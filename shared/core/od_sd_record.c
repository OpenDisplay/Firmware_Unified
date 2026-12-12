#include "od_sd_record.h"

#include <stdbool.h>
#include <string.h>

static bool wired(uint8_t pin)
{
    return pin != 0u && pin != 0xFFu;
}

static bool qualifies(const struct FlashConfig *record)
{
    return record->flash_ic_type == OD_FLASH_IC_SD_CARD &&
           (record->flags & OD_FLASH_FLAG_ENABLED) == 0u && record->mode == 0u &&
           wired(record->mosi_pin) && wired(record->sck_pin) &&
           wired(record->cs_pin) && wired(record->miso_pin) &&
           (!wired(record->power_pin) || record->power_active <= 1u);
}

od_sd_record_result_t od_sd_record_select(const struct FlashConfig *records, size_t count,
                                          const struct FlashConfig **selected)
{
    const struct FlashConfig *best = NULL;
    bool conflict = false;

    for (size_t i = 0; i < count; i++) {
        const struct FlashConfig *record = &records[i];
        if (!qualifies(record)) {
            continue;
        }
        if (best == NULL || record->instance_number < best->instance_number) {
            best = record;
            conflict = false;
        } else if (record->instance_number == best->instance_number &&
                   memcmp(best, record, sizeof *best) != 0) {
            conflict = true;
        }
    }
    *selected = conflict ? NULL : best;
    if (conflict) {
        return OD_SD_RECORD_CONFLICT;
    }
    return best != NULL ? OD_SD_RECORD_SELECTED : OD_SD_RECORD_NONE;
}
