#include "od_wake_info.h"

#include <stddef.h>

OD_STATIC_ASSERT(sizeof(struct MsdWakeInfo) == OD_WAKE_INFO_LEN, "MsdWakeInfo wire size");
OD_STATIC_ASSERT(offsetof(struct MsdWakeInfo, cause_flags) == 0, "MsdWakeInfo.cause_flags");
OD_STATIC_ASSERT(offsetof(struct MsdWakeInfo, sleep_in_s) == 1, "MsdWakeInfo.sleep_in_s");
OD_STATIC_ASSERT(offsetof(struct MsdWakeInfo, next_sleep) == 2, "MsdWakeInfo.next_sleep");

uint8_t od_wake_info_slot(const struct PowerOption *po)
{
    if (po == NULL || (po->sleep_flags & OD_SLEEP_FLAG_ADV_WAKE_INFO) == 0u) {
        return OD_WAKE_INFO_NO_SLOT;
    }
    if (po->wake_info_byte_index > OD_WAKE_INFO_MAX_INDEX) {
        return OD_WAKE_INFO_NO_SLOT;
    }
    return po->wake_info_byte_index;
}

uint16_t od_sleep_span_encode(uint32_t seconds)
{
    if (seconds <= OD_SLEEP_SPAN_VALUE_MASK) {
        return (uint16_t)seconds;
    }
    uint32_t minutes = seconds / 60u + ((seconds % 60u) != 0u ? 1u : 0u);
    /* 32767 minutes would encode as 0xFFFF, which is OD_SLEEP_SPAN_UNKNOWN. */
    if (minutes > OD_SLEEP_SPAN_VALUE_MASK - 1u) {
        minutes = OD_SLEEP_SPAN_VALUE_MASK - 1u;
    }
    return (uint16_t)(OD_SLEEP_SPAN_UNIT_MINUTES | minutes);
}

void od_wake_info_encode(const struct od_wake_info_inputs *in, uint8_t *out)
{
    if (out == NULL) {
        return;
    }
    if (in == NULL) {
        out[0] = OD_WAKE_CAUSE_UNKNOWN;
        out[1] = OD_WAKE_INFO_SLEEP_IN_NONE;
        out[2] = (uint8_t)(OD_SLEEP_SPAN_UNKNOWN & 0xFFu);
        out[3] = (uint8_t)(OD_SLEEP_SPAN_UNKNOWN >> 8);
        return;
    }

    uint8_t b0 = (in->cause <= OD_WAKE_INFO_CAUSE_MASK) ? in->cause : (uint8_t)OD_WAKE_CAUSE_OTHER;
    if (in->external_power) b0 |= OD_WAKE_INFO_FLAG_EXTERNAL_POWER;
    if (in->sleep_override) b0 |= OD_WAKE_INFO_FLAG_SLEEP_OVERRIDE;

    uint8_t b1 = OD_WAKE_INFO_SLEEP_IN_NONE;
    if (in->sleep_scheduled) {
        uint32_t s = in->sleep_in_ms / 1000u + ((in->sleep_in_ms % 1000u) != 0u ? 1u : 0u);
        b1 = (uint8_t)(s > OD_WAKE_INFO_SLEEP_IN_MAX_S ? OD_WAKE_INFO_SLEEP_IN_MAX_S : s);
    }

    const uint16_t span = in->next_sleep_known ? od_sleep_span_encode(in->next_sleep_s)
                                               : (uint16_t)OD_SLEEP_SPAN_UNKNOWN;
    out[0] = b0;
    out[1] = b1;
    out[2] = (uint8_t)(span & 0xFFu);
    out[3] = (uint8_t)(span >> 8);
}
