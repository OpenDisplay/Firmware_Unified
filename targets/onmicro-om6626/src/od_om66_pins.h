/* Config pin bytes on this target: the GPIO number, 0..25. 0xFF is "not present"; anything
 * else is refused. GPIO0/1 (SWD), GPIO4 (the ROM's BOOT strap) and GPIO5/6 (the ROM ISP UART)
 * are refused too: they are the ways back into a tag whose image is broken, and a config naming
 * one as a panel or rail pin would drive it. */
#ifndef OD_OM66_PINS_H
#define OD_OM66_PINS_H

#include <stdbool.h>
#include <stdint.h>

#define OD_OM66_PIN_COUNT 26u

static inline bool od_om66_pin_usable(uint8_t p)
{
    return p < OD_OM66_PIN_COUNT && p != 0u && p != 1u && p != 4u && p != 5u && p != 6u;
}

/* The image-store flash bus may borrow the SWD pads (the SlideTag's flash is on GPIO0..3); the
 * BOOT strap and the ISP UART stay out of reach. */
static inline bool od_om66_flash_pin_usable(uint8_t p)
{
    return p < OD_OM66_PIN_COUNT && p != 4u && p != 5u && p != 6u;
}

#endif /* OD_OM66_PINS_H */
