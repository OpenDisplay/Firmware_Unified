#include "od_flash_record.h"

#include <string.h>

static bool wired(uint8_t pin)
{
    return pin != 0u && pin != 0xFFu;
}

static bool qualifies(const struct FlashConfig *record, enum FlashIcType type)
{
    if (record->flash_ic_type != type) {
        return false;
    }
    if (type == OD_FLASH_IC_AUTO) {
        return (record->flags & OD_FLASH_FLAG_ENABLED) != 0u;
    }
    return (record->flags & OD_FLASH_FLAG_ENABLED) == 0u && record->mode == 0u &&
           wired(record->mosi_pin) && wired(record->sck_pin) &&
           wired(record->cs_pin) && wired(record->miso_pin) &&
           (!wired(record->power_pin) || record->power_active <= 1u);
}

static const struct FlashConfig *select_record(const struct FlashConfig *records, size_t count,
                                               enum FlashIcType type, bool *conflict)
{
    const struct FlashConfig *best = NULL;
    *conflict = false;

    for (size_t i = 0; i < count; i++) {
        const struct FlashConfig *record = &records[i];
        if (!qualifies(record, type)) {
            continue;
        }
        if (best == NULL || record->instance_number < best->instance_number) {
            best = record;
            *conflict = false;
        } else if (record->instance_number == best->instance_number &&
                   memcmp(best, record, sizeof *best) != 0) {
            *conflict = true;
        }
    }
    return *conflict ? NULL : best;
}

od_sd_record_result_t od_sd_record_select(const struct FlashConfig *records, size_t count,
                                          const struct FlashConfig **selected)
{
    bool conflict;

    *selected = select_record(records, count, OD_FLASH_IC_SD_CARD, &conflict);
    if (conflict) {
        return OD_SD_RECORD_CONFLICT;
    }
    return *selected != NULL ? OD_SD_RECORD_SELECTED : OD_SD_RECORD_NONE;
}

const struct FlashConfig *od_nor_record_select(const struct FlashConfig *records, size_t count,
                                              bool *conflict)
{
    bool ignored_conflict;

    return select_record(records, count, OD_FLASH_IC_AUTO,
                         conflict != NULL ? conflict : &ignored_conflict);
}
