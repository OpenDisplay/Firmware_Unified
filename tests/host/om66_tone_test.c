/* om66_tone_test.c -- the buzzer's TIMER0 arithmetic and pin map (targets/onmicro-om6626/src/
 * od_om66_tone.h): a 1 MHz count, a period of period_cnt counts, PWM mode 1 high while the count
 * is below the compare value. */
#include "od_om66_tone.h"

#include <stdio.h>

static unsigned g_checks, g_failures;
#define CHECK(c)                                                                \
    do {                                                                        \
        ++g_checks;                                                             \
        if (!(c)) {                                                             \
            ++g_failures;                                                       \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                  \
        }                                                                       \
    } while (0)

int main(void)
{
    uint16_t period, compare;

    /* 440 Hz at 50 %: 2273 counts (1e6 / 440 = 2272.7), high for half */
    CHECK(od_om66_tone_counts(44000u, 50u, &period, &compare));
    CHECK(period == 2273u && compare == 1137u);
    /* duty 0 and above 100 mean the 50 % default */
    CHECK(od_om66_tone_counts(44000u, 0u, &period, &compare) && compare == 1137u);
    CHECK(od_om66_tone_counts(44000u, 101u, &period, &compare) && compare == 1137u);
    /* 25 % of a 4 kHz period of 250 counts */
    CHECK(od_om66_tone_counts(400000u, 25u, &period, &compare));
    CHECK(period == 250u && compare == 63u);
    /* 100 % never holds the line high for the whole period; 1 % is at least one count */
    CHECK(od_om66_tone_counts(400000u, 100u, &period, &compare) && compare == 249u);
    CHECK(od_om66_tone_counts(1000000u * 100u / 300u, 1u, &period, &compare) && compare >= 1u);

    /* the 16-bit period bounds the range: 16 Hz fits (62500), 15 Hz does not (66667) */
    CHECK(od_om66_tone_counts(1600u, 50u, &period, &compare) && period == 62500u);
    CHECK(!od_om66_tone_counts(1500u, 50u, &period, &compare));
    /* silence, and a tone too high to leave two counts per period */
    CHECK(!od_om66_tone_counts(0u, 50u, &period, &compare));
    CHECK(!od_om66_tone_counts(100000000u, 50u, &period, &compare));

    /* the pins with a TIMER0 IO output, and its channel (IO1..IO4 = 0..3) */
    CHECK(od_om66_tone_channel(7u) == 3);
    CHECK(od_om66_tone_channel(16u) == 0 && od_om66_tone_channel(17u) == 1);
    CHECK(od_om66_tone_channel(18u) == 2 && od_om66_tone_channel(19u) == 3);
    CHECK(od_om66_tone_channel(24u) == 0 && od_om66_tone_channel(25u) == 1);
    /* GPIO4-6 have one too, but they are BOOT and the ISP UART, never a config pin */
    CHECK(od_om66_tone_channel(4u) < 0 && od_om66_tone_channel(5u) < 0 && od_om66_tone_channel(6u) < 0);
    CHECK(od_om66_tone_channel(11u) < 0 && od_om66_tone_channel(0xFFu) < 0);

    printf("om66_tone: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
