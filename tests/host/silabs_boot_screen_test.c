/* The start picture of a BG22 tag on a battery that can carry the radio but not a refresh. The
 * picture is drawn before the tag advertises, so a start that ends in the refresh is never seen. */
#include "od_check.h"

#include "od_claim_mode.h"
#include "od_hal_reset.h"
#include "opendisplay_display.h"

#include <setjmp.h>

static uint32_t cause;
static bool claim_mode, deferred, weak_battery;
static bool rail_off;
static unsigned pictures;
static jmp_buf reset;

static bool s_boot_screen_deferred;

uint32_t od_hal_reset_cause(void) { return cause; }
bool od_claim_mode_active(void) { return claim_mode; }
bool od_claim_mode_defer_boot_screen(void) { return deferred; }
void opendisplay_display_power_off(void) { rail_off = true; }

void opendisplay_display_boot_apply(void)
{
    ++pictures;
    if (weak_battery) {
        cause = OD_HAL_RESET_BROWNOUT;
        longjmp(reset, 1);
    }
    rail_off = true;
}

#include "silabs_boot_screen.inc"

/* Starts the tag and returns how many restarts it takes until it advertises, 10 at most. */
static unsigned start(uint32_t reset_cause)
{
    volatile unsigned restarts = 0u;

    cause = reset_cause;
    pictures = 0u;
    if (setjmp(reset) != 0) {
        if (++restarts == 10u) {
            return restarts;
        }
    }
    rail_off = false;       /* the chip lets go of its pins when it resets */
    s_boot_screen_deferred = false;
    boot_screen();
    return restarts;
}

int main(void)
{
    static const uint32_t causes[] = {
        OD_HAL_RESET_POWER_ON, OD_HAL_RESET_PIN, OD_HAL_RESET_SOFTWARE, OD_HAL_RESET_WATCHDOG,
        OD_HAL_RESET_SLEEP_WAKE, OD_HAL_RESET_OTHER,
    };

    CASE("a good battery: the start picture is drawn before the tag advertises");
    for (unsigned i = 0u; i < sizeof causes / sizeof causes[0]; ++i) {
        CHECK(start(causes[i]) == 0u && pictures == 1u && !s_boot_screen_deferred);
    }

    CASE("a refresh that the battery cannot carry: the next start advertises");
    weak_battery = true;
    for (unsigned i = 0u; i < sizeof causes / sizeof causes[0]; ++i) {
        CHECK(start(causes[i]) == 1u && pictures == 1u);
        CHECK(rail_off && !s_boot_screen_deferred);
    }

    CASE("a restart from an upload's refresh leaves the picture alone, whatever else is reported");
    CHECK(start(OD_HAL_RESET_BROWNOUT) == 0u && pictures == 0u && rail_off);
    CHECK(start(OD_HAL_RESET_BROWNOUT | OD_HAL_RESET_PIN) == 0u && pictures == 0u && rail_off);
    weak_battery = false;

    CASE("claim mode draws its own screen, a counted start draws later");
    claim_mode = true;
    CHECK(start(OD_HAL_RESET_POWER_ON) == 0u && pictures == 0u && !s_boot_screen_deferred);
    claim_mode = false;
    deferred = true;
    CHECK(start(OD_HAL_RESET_POWER_ON) == 0u && pictures == 0u && s_boot_screen_deferred);

    return OD_CHECK_REPORT("silabs_boot_screen");
}
