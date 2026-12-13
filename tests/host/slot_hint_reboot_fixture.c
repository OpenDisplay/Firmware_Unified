/* Compile the hint core in this fixture so a reboot can reset its RAM independently of NVS. */
#include "../../shared/core/od_slot_hint.c"

void od_test_slot_hint_reboot(void)
{
    memset(&s_hints, 0, sizeof s_hints);
}
