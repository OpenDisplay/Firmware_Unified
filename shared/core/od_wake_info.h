/* od_wake_info -- the 4-byte MsdWakeInfo block (structs 2.16) and where it goes in the MSD.
 *
 * Pure: no HAL, no target state. The target decides why it woke and when it will sleep; this
 * turns those facts into the wire bytes and finds the slot PowerOption names for them.
 *
 * The block is opt-in: PowerOption.sleep_flags OD_SLEEP_FLAG_ADV_WAKE_INFO turns it on and
 * PowerOption.wake_info_byte_index (0..7) places it in MsdAdvertisement.dynamic.
 */
#ifndef OD_WAKE_INFO_H
#define OD_WAKE_INFO_H

#include <stdbool.h>
#include <stdint.h>

#include "opendisplay_structs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OD_WAKE_INFO_LEN        4u
#define OD_WAKE_INFO_NO_SLOT    0xFFu
/* The last index the 4-byte block fits at in the 11-byte dynamic area. */
#define OD_WAKE_INFO_MAX_INDEX  7u
/* sleep_in_s tops out one below OD_WAKE_INFO_SLEEP_IN_NONE. */
#define OD_WAKE_INFO_SLEEP_IN_MAX_S 254u

struct od_wake_info_inputs {
    uint8_t  cause;           /* enum MsdWakeCause; values above 15 are sent as OTHER */
    bool     external_power;  /* OD_WAKE_INFO_FLAG_EXTERNAL_POWER */
    bool     sleep_override;  /* OD_WAKE_INFO_FLAG_SLEEP_OVERRIDE */
    bool     sleep_scheduled; /* false: sleep_in_s is OD_WAKE_INFO_SLEEP_IN_NONE */
    uint32_t sleep_in_ms;     /* time left before sleep; rounded up to whole seconds */
    bool     next_sleep_known;/* false: next_sleep is OD_SLEEP_SPAN_UNKNOWN */
    uint32_t next_sleep_s;    /* 0 = no timed wake */
};

/* dynamic[] index of the block, or OD_WAKE_INFO_NO_SLOT when the flag is clear, the index does
 * not leave room for 4 bytes, or po is NULL. */
uint8_t od_wake_info_slot(const struct PowerOption *po);

/* SleepSpan: seconds when they fit in 15 bits, otherwise minutes rounded up (capped at 32766,
 * so the result never reads as OD_SLEEP_SPAN_UNKNOWN). */
uint16_t od_sleep_span_encode(uint32_t seconds);

/* Write the 4 bytes into out[OD_WAKE_INFO_LEN]. */
void od_wake_info_encode(const struct od_wake_info_inputs *in, uint8_t *out);

#ifdef __cplusplus
}
#endif

#endif /* OD_WAKE_INFO_H */
