/* Compile the production implementation here so the fixture can write corrupt RTC bytes. */
#include "../../../shared/core/od_slideshow.c"

void fake_slideshow_corrupt(unsigned field)
{
    switch (field) {
    case 0: s_depth = sizeof s_history + 1u; break;
    case 1: s_cursor = OD_STORE_SLOT_MAX; break;
    case 2: s_panel_known = 2u; break;
    case 3: s_history[0] = OD_SLIDESHOW_NONE; break;
    case 4: s_history[0] = s_cursor; break;
    case 5: s_cursor = OD_SLIDESHOW_NONE; break;
    }
}
