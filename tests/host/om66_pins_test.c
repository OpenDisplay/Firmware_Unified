/* om66_pins_test.c -- which OM6626 GPIOs a config may name (targets/onmicro-om6626/src/od_om66_pins.h).
 * GPIO0/1 are SWD, GPIO4 is the ROM's BOOT strap, GPIO5/6 the ISP UART: a config driving any of
 * them could lock the tag out of recovery. The chip has GPIO0..25; 0xFF is "not present". */
#include "od_om66_pins.h"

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
    static const uint8_t refused[] = { 0u, 1u, 4u, 5u, 6u, 26u, 31u, 0x7Fu, 0xFEu, 0xFFu };
    static const uint8_t slidetag[] = { 9u, 10u, 16u, 17u, 18u, 19u, 21u, 22u };
    unsigned i;

    for (i = 0u; i < sizeof refused; ++i) {
        CHECK(!od_om66_pin_usable(refused[i]));
    }
    for (i = 0u; i < sizeof slidetag; ++i) {
        CHECK(od_om66_pin_usable(slidetag[i]));
    }
    CHECK(od_om66_pin_usable(2u) && od_om66_pin_usable(3u) && od_om66_pin_usable(25u));
    /* The image-store flash bus: the SlideTag's flash on GPIO0..3 shares the SWD pads. */
    for (i = 0u; i < 4u; ++i) {
        CHECK(od_om66_flash_pin_usable((uint8_t)i));
    }
    CHECK(!od_om66_flash_pin_usable(4u) && !od_om66_flash_pin_usable(5u) &&
          !od_om66_flash_pin_usable(6u) && !od_om66_flash_pin_usable(26u) &&
          !od_om66_flash_pin_usable(0xFFu));
    printf("om66_pins: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
