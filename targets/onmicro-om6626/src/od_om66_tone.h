/* od_om66_tone.h -- the buzzer's timer arithmetic and pin map, without SDK headers so the host
 * tests cover them.
 *
 * A tone is TIMER0 in PWM mode 1 counting at OD_OM66_TONE_CLK_HZ: drv_tim loads ARR with
 * period_cnt - 1, so one period is `period` counts, and the output is high while the count is
 * below `compare`. Only TIMER0 has plain IO outputs on GPIO pins (IO1..IO4); TIMER1 and TIMER2
 * reach them only as complementary outputs. */
#ifndef OD_OM66_TONE_H
#define OD_OM66_TONE_H

#include <stdbool.h>
#include <stdint.h>

#define OD_OM66_TONE_CLK_HZ 1000000u

/* Period and compare counts for a tone in centi-Hz at a duty in percent (0 or above 100: the
 * 50 % default). false for silence or a tone the 16-bit period cannot hold (below 16 Hz, or so
 * high that a period has fewer than two counts). */
static inline bool od_om66_tone_counts(uint32_t centihz, uint8_t duty_percent, uint16_t *period,
                                       uint16_t *compare)
{
    uint64_t p;
    uint64_t c;

    if (centihz == 0u) {
        return false;
    }
    if (duty_percent == 0u || duty_percent > 100u) {
        duty_percent = 50u;
    }
    p = ((uint64_t)OD_OM66_TONE_CLK_HZ * 100u + centihz / 2u) / centihz;
    if (p < 2u || p > 0xFFFFu) {
        return false;
    }
    c = (p * duty_percent + 50u) / 100u;
    if (c == 0u) {
        c = 1u;
    }
    if (c >= p) {
        c = p - 1u;
    }
    *period = (uint16_t)p;
    *compare = (uint16_t)c;
    return true;
}

/* The TIMER0 channel (0..3 for IO1..IO4) whose output a config pin can carry, or -1. GPIO4-6
 * also reach TIMER0 but are BOOT and the ISP UART, which no config may drive. */
static inline int od_om66_tone_channel(uint8_t pin)
{
    switch (pin) {
    case 16u: case 24u: return 0;
    case 17u: case 25u: return 1;
    case 18u:           return 2;
    case 7u: case 19u:  return 3;
    default:            return -1;
    }
}

#endif
