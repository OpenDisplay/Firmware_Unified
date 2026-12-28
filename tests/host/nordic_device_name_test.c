/* A Nordic display has one name, in the advertisement and over the connection: a host that connected
 * once may list the display by the name it read there. */
#include "od_check.h"

#include <stdio.h>
#include <string.h>

#undef __used
#define __used __attribute__((used))

static char s_dev_name[16];
static const char *chip_id;
static void chip_id_hex6(char out[7]) { strcpy(out, chip_id); }

const char *bt_get_name(void);
const char *bt_get_name(void) { return "OpenDisplay"; }   /* CONFIG_BT_DEVICE_NAME */
const char *gap_read_name(void);

#include "nordic_device_name.inc"

int main(void)
{
    static const struct { const char *chip, *name; } displays[] = {
        { "12AB3C", "OD12AB3C" }, { "000000", "OD000000" } };

    CASE("a host reads the advertised name over the connection");
    for (unsigned i = 0u; i < sizeof displays / sizeof displays[0]; ++i) {
        chip_id = displays[i].chip;
        compute_device_name();
        CHECK(strcmp(s_dev_name, displays[i].name) == 0);
        CHECK(strcmp(gap_read_name(), displays[i].name) == 0);
    }

    return OD_CHECK_REPORT("nordic_device_name");
}
