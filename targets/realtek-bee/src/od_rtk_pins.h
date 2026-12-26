/* Config pin bytes on this target are the SDK's pin numbers (rtl876x.h): port * 8 + bit for
 * P0_0..P4_3, so P0_0 = 0, P3_3 = 27, P4_0 = 32; the two port-5 pads are 37 (P5_1) and 38
 * (P5_2), as the SDK numbers them. 0xFF is "not present"; anything else is refused:
 *  - numbers the RTL8752H does not bond out (10, 13, 31, 36 is the analog MICBIAS pad H_0, 39+),
 *  - P1_0/P1_1 (8, 9): SWD, the debugger's way into a tag whose image is broken,
 *  - P3_0/P3_1 (24, 25): the debug UART, which also carries the "ODDL" download request; a
 *    config naming one as a panel or rail pin would cut the only wired recovery path that needs
 *    no DL pin. */
#ifndef OD_RTK_PINS_H
#define OD_RTK_PINS_H

#include <stdbool.h>
#include <stdint.h>

static inline bool od_rtk_pin_valid(uint8_t p)
{
    switch (p) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7:
    case 11: case 12: case 14: case 15:
    case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 23:
    case 26: case 27: case 28: case 29: case 30:
    case 32: case 33: case 34: case 35:
    case 37: case 38:
        return true;
    default:
        return false;
    }
}

#endif /* OD_RTK_PINS_H */
