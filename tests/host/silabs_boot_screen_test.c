/* The start of a BG22 tag on a battery that can carry the radio but not a refresh, and on one whose
 * contact breaks while it is put in. The start picture is drawn before the tag advertises and the
 * picture of a BOOT action right after it, so a start that ends in one of them is hardly ever seen. */
#include "od_check.h"

#include "od_action.h"
#include "od_claim_mode.h"
#include "od_config.h"
#include "od_hal_reset.h"
#include "od_net_a.h"
#include "od_net_g.h"
#include "opendisplay_ble.h"
#include "opendisplay_display.h"

#include <setjmp.h>

static uint32_t cause;
static bool claim_mode, deferred, weak_battery;
static unsigned breaks;     /* how often the contact breaks during a refresh */
static unsigned early;      /* how often it breaks before the start decides whether to draw */
static unsigned late;       /* how often it breaks between that and the refresh */
static bool forgets;        /* the register does not survive a brown-out */
static bool no_screen;      /* no start picture for this panel */
static bool boot_action;    /* the settings show a stored picture at every start */
static bool action_due;
static bool skipped;
static unsigned trackers;   /* adverts of the finding networks started during the start */
static unsigned pictures;
static jmp_buf reset;
static struct { struct { uint32_t REG; } RET[32]; } buram;

static bool s_boot_screen_deferred;
static struct od_config s_od_global_config;

uint32_t od_hal_reset_cause(void) { return cause; }
bool od_claim_mode_active(void) { return claim_mode; }
bool od_claim_mode_defer_boot_screen(void) { return deferred; }
void opendisplay_display_boot_skip(void) { skipped = true; }
const struct FindMyConfig *od_config_findmy(const struct od_config *cfg) { (void)cfg; return NULL; }
void od_net_a_sync(const struct FindMyConfig *cfg) { (void)cfg; ++trackers; }
void od_net_g_sync(const struct FindMyConfig *cfg) { (void)cfg; ++trackers; }

void od_action_trigger(uint8_t trigger, uint16_t arg)
{
    (void)arg;
    action_due = boot_action && trigger == OD_TRIG_BOOT;
}

static void brown_out(unsigned *count)
{
    *count -= *count != 0u;
    cause = OD_HAL_RESET_BROWNOUT;
    if (forgets) {
        buram.RET[27].REG = 0x5AA5F00Fu;
    }
    longjmp(reset, 1);
}

static void refresh(void)
{
    if (late != 0u) {
        brown_out(&late);
    }
    opendisplay_ble_boot_screen_try();
    ++pictures;
    if (weak_battery || breaks != 0u) {
        brown_out(&breaks);
    }
}

/* The start reads the settings and the stored pictures before it decides. */
static void settings_read(void)
{
    if (early != 0u) {
        brown_out(&early);
    }
}

#define BURAM (&buram)
#define CMU_ClockEnable(clock, enable) ((void)0)
#include "silabs_boot_screen.inc"

void opendisplay_display_boot_apply(void)
{
    if (!no_screen) {
        refresh();
        opendisplay_ble_boot_screen_due(false);
    }
}

/* Starts the tag and returns how many restarts it takes until it stays on the air, 10 at most. */
static unsigned start(uint32_t reset_cause)
{
    volatile unsigned restarts = 0u;

    cause = reset_cause;
    if (cause == OD_HAL_RESET_POWER_ON) {
        buram.RET[27].REG = 0x5AA5F00Fu;
    }
    pictures = 0u;
    if (setjmp(reset) != 0) {
        if (++restarts == 10u) {
            return restarts;
        }
    }
    skipped = s_boot_screen_deferred = false;
    action_due = false;
    trackers = 0u;
    boot();
    if (action_due) {       /* the first loop pass runs it */
        refresh();
    }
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
        CHECK(trackers == 2u);
    }
    boot_action = true;
    for (unsigned i = 0u; i < sizeof causes / sizeof causes[0]; ++i) {
        CHECK(start(causes[i]) == 0u && pictures == 2u);
    }

    CASE("a restart from an upload's refresh leaves the picture alone, whatever else is reported");
    CHECK(start(OD_HAL_RESET_BROWNOUT) == 0u && pictures == 0u && skipped);
    CHECK(start(OD_HAL_RESET_BROWNOUT | OD_HAL_RESET_PIN) == 0u && pictures == 0u && skipped);

    CASE("a claim code or an old key on the panel does not stay there after a brown-out");
    opendisplay_ble_boot_screen_due(true);
    CHECK(start(OD_HAL_RESET_BROWNOUT) == 0u && pictures == 2u && !skipped);
    CHECK(start(OD_HAL_RESET_BROWNOUT) == 0u && pictures == 0u && skipped);

    CASE("the contact breaks while the battery is put in: the start picture comes all the same");
    early = late = 4u;          /* only a start that gets as far as a refresh counts */
    CHECK(start(OD_HAL_RESET_POWER_ON) == 8u && pictures == 2u && !skipped);
    for (unsigned n = 1u; n <= 2u; ++n) {
        breaks = n;
        CHECK(start(OD_HAL_RESET_POWER_ON) == n && pictures == n + 2u && !skipped);
    }

    CASE("a refresh that the battery cannot carry: after three of them the tag advertises");
    weak_battery = true;
    for (unsigned screen = 2u; screen-- > 0u;) {
        no_screen = screen == 0u;
        for (unsigned i = 0u; i < sizeof causes / sizeof causes[0]; ++i) {
            CHECK(start(causes[i]) == 3u && pictures == 3u);
            CHECK(skipped && !s_boot_screen_deferred);
            CHECK(trackers == 0u);  /* the loop starts them once the supply has recovered */
            CHECK(start(OD_HAL_RESET_BROWNOUT) == 0u && pictures == 0u && skipped);
        }
    }
    no_screen = false;

    CASE("a register that a brown-out clears: the tag advertises after the first refresh");
    forgets = true;
    for (unsigned i = 0u; i < sizeof causes / sizeof causes[0]; ++i) {
        CHECK(start(causes[i]) == 1u && pictures == 1u && skipped);
    }
    weak_battery = forgets = false;

    CASE("claim mode draws its own screen, a counted start draws later");
    claim_mode = true;
    CHECK(start(OD_HAL_RESET_POWER_ON) == 0u && pictures == 0u && !s_boot_screen_deferred);
    claim_mode = boot_action = false;
    deferred = true;
    CHECK(start(OD_HAL_RESET_POWER_ON) == 0u && pictures == 0u && s_boot_screen_deferred);

    CASE("a brown-out draws nothing later either, also when the count of starts cannot be cleared");
    opendisplay_ble_boot_screen_due(false);
    CHECK(start(OD_HAL_RESET_BROWNOUT) == 0u && pictures == 0u);
    CHECK(skipped && !s_boot_screen_deferred);

    return OD_CHECK_REPORT("silabs_boot_screen");
}
