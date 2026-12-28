/* nordic_crash_test.c -- a Nordic display whose firmware crashes or hangs: it restarts by itself,
 * a crash or a hang at every start ends in safe mode, and the restart is reported as a crash, which
 * is never one of the five restarts that reset a display (claim_mode_test.c). Each start is a
 * process of its own over shared registers and RAM, as the target reads its reset cause once per
 * start. */
#include "od_hal_reset.h"
#include "od_watchdog.h"
#include "opendisplay_sensor_npm1300.h"

#include "fake_chip.h"

#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); failures++; } } while (0)

enum end { HANGS, RESTARTS };

/* The linker's names for the section of the target's __noinit variables. */
extern uint8_t __start_noinit[], __stop_noinit[];
#define RAM_SIZE ((size_t)(__stop_noinit - __start_noinit))

static struct chip {
    bool nrf52840;      /* its watchdog clears the register, the one of the nRF54 does not */
    uint32_t resetreas;
    uint8_t gpregret2;
    uint8_t ram[64];
    uint32_t in_log;    /* the reset that comes while a crash writes its log, 0 for none */
    bool fault_in_log;  /* the log of a crash crashes too */
    struct od_watchdog_boot_report boot;
    uint32_t cause;
} *chip;

const struct device fake_retained;
bool device_is_ready(const struct device *dev) { return dev == &fake_retained; }
uintptr_t fake_gpregret2_addr(void) { return (uintptr_t)&chip->gpregret2; }

int retained_mem_read(const struct device *dev, long offset, uint8_t *buffer, size_t size)
{
    (void)dev;
    (void)offset;
    (void)size;
    *buffer = chip->gpregret2;
    return 0;
}

int retained_mem_write(const struct device *dev, long offset, const uint8_t *buffer, size_t size)
{
    (void)dev;
    (void)offset;
    (void)size;
    chip->gpregret2 = *buffer;
    return 0;
}

int hwinfo_get_reset_cause(uint32_t *cause)
{
    *cause = chip->resetreas;
    return 0;
}

int hwinfo_clear_reset_cause(void)
{
    chip->resetreas = 0u;
    return 0;
}

static void reset(uint32_t cause)
{
    chip->resetreas |= cause;
    if (cause == RESET_WATCHDOG && chip->nrf52840) {
        chip->gpregret2 = 0u;
    }
    memcpy(chip->ram, __start_noinit, RAM_SIZE);
    _exit(RESTARTS);
}

void NVIC_SystemReset(void)
{
    reset(RESET_SOFTWARE);
}

void fake_log_panic(void)
{
    if (chip->fault_in_log) {
        static bool second;

        if (!second) {
            second = true;
            k_sys_fatal_error_handler(0u, NULL);
        }
    }
    if (chip->in_log != 0u) {
        reset(chip->in_log);
    }
}

/* No chip in this test has a charger. */
void opendisplay_sensor_npm1300_release(void) {}

/* The kernel's own handler, which a target replaces: it stops the processor for good. */
__attribute__((weak)) void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
    (void)reason;
    (void)esf;
    _exit(HANGS);
}

static void power_on(void)
{
    chip->resetreas = 0u;
    chip->gpregret2 = 0u;
    memset(chip->ram, 0xA5, sizeof chip->ram);
}

static pid_t next_start(void)
{
    const pid_t pid = fork();

    if (pid == 0) {
        memcpy(__start_noinit, chip->ram, RAM_SIZE);
    }
    return pid;
}

/* One start up to its end, which is a crash in a panel refresh or a planned restart. */
static enum end start(bool crash)
{
    int status = 0;
    const pid_t pid = next_start();

    if (pid == 0) {
        struct od_watchdog wdt;

        od_watchdog_boot_init(&wdt, 0u, &chip->boot);
        chip->cause = od_hal_reset_cause();
        if (crash) {
            od_watchdog_breadcrumb(&wdt, (uint8_t)OD_WDT_PHASE_REFRESH_WAIT);
            k_sys_fatal_error_handler(0u, NULL);
            _exit(HANGS);   /* it came back: the kernel ends only the thread, here the main loop */
        }
        od_hal_reset_reboot();
    }
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    return (enum end)WEXITSTATUS(status);
}

/* One start that crashes before it counts the strikes. */
static void crash_before_the_count(void)
{
    int status = 0;
    const pid_t pid = next_start();

    if (pid == 0) {
        k_sys_fatal_error_handler(0u, NULL);
        _exit(HANGS);
    }
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == RESTARTS);
}

/* One start that hangs in a panel refresh until the watchdog ends it. */
static void hang(void)
{
    int status = 0;
    const pid_t pid = next_start();

    if (pid == 0) {
        struct od_watchdog wdt;

        od_watchdog_boot_init(&wdt, 0u, &chip->boot);
        od_watchdog_breadcrumb(&wdt, (uint8_t)OD_WDT_PHASE_REFRESH_WAIT);
        reset(RESET_WATCHDOG);
    }
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status));
}

static void a_crash_restarts_the_display(void)
{
    power_on();
    CHECK(start(true) == RESTARTS);
    CHECK(chip->cause == OD_HAL_RESET_POWER_ON_OR_BROWNOUT);

    (void)start(false);
    CHECK(chip->boot.breadcrumb_valid);
    CHECK(chip->boot.prev_phase == (uint8_t)OD_WDT_PHASE_REFRESH_WAIT);
    CHECK(chip->boot.strikes == 1u);
    CHECK(!chip->boot.safe_mode);
    CHECK(chip->cause == (OD_HAL_RESET_SOFTWARE | OD_HAL_RESET_LOCKUP));
}

static void a_crash_at_every_start_ends_in_safe_mode(void)
{
    power_on();
    (void)start(true);
    (void)start(true);
    (void)start(true);
    CHECK(!chip->boot.safe_mode);

    (void)start(false);
    CHECK(chip->boot.strikes == 3u);
    CHECK(chip->boot.safe_mode);

    (void)start(false);
    CHECK(chip->boot.strikes == 0u);
    CHECK(!chip->boot.safe_mode);
    CHECK(chip->cause == OD_HAL_RESET_SOFTWARE);
}

static void a_crash_counts_too_if_the_watchdog_or_a_second_fault_ends_it(void)
{
    static const struct { bool nrf52840; uint32_t reset; } ends[] = {
        { false, RESET_WATCHDOG }, { true, RESET_WATCHDOG }, { false, RESET_CPU_LOCKUP },
    };

    for (size_t i = 0u; i < sizeof ends / sizeof ends[0]; i++) {
        power_on();
        chip->nrf52840 = ends[i].nrf52840;
        chip->in_log = ends[i].reset;
        (void)start(true);
        (void)start(true);
        (void)start(true);
        chip->in_log = 0u;

        (void)start(false);
        CHECK(chip->boot.prev_phase == (uint8_t)OD_WDT_PHASE_REFRESH_WAIT);
        CHECK(chip->boot.strikes == 3u);
        CHECK(chip->boot.safe_mode);
        CHECK((chip->cause & OD_HAL_RESET_LOCKUP) != 0u);
    }
    chip->nrf52840 = false;
}

static void a_hang_at_every_start_ends_in_safe_mode(void)
{
    static const bool nrf52840[] = { false, true };

    for (size_t i = 0u; i < sizeof nrf52840 / sizeof nrf52840[0]; i++) {
        power_on();
        chip->nrf52840 = nrf52840[i];
        hang();
        hang();
        hang();
        CHECK(chip->boot.strikes == 2u);
        CHECK(!chip->boot.safe_mode);

        (void)start(false);
        CHECK(chip->boot.breadcrumb_valid);
        CHECK(chip->boot.prev_phase == (uint8_t)OD_WDT_PHASE_REFRESH_WAIT);
        CHECK(chip->boot.strikes == 3u);
        CHECK(chip->boot.safe_mode);
        CHECK(chip->cause == OD_HAL_RESET_WATCHDOG);
    }
    chip->nrf52840 = false;
}

/* The copy in RAM counts only if it is whole and the register is empty. */
static void a_doubtful_copy_is_not_used(void)
{
    unsigned lost = 0u;

    chip->nrf52840 = true;
    for (size_t bit = 0u; bit < RAM_SIZE * 8u; bit++) {
        power_on();
        hang();
        hang();
        chip->ram[bit / 8u] ^= (uint8_t)(1u << (bit % 8u));
        (void)start(false);
        CHECK(chip->boot.strikes == 1u || chip->boot.strikes == 2u);
        lost += chip->boot.strikes == 1u;
    }
    CHECK(lost == 32u);     /* the bits of the copy, the others belong to another record */

    chip->nrf52840 = false;
    power_on();
    hang();
    hang();
    chip->gpregret2 = OD_WDT_RETAINED_TAG_VALUE;    /* by other firmware, which wrote no copy */
    (void)start(false);
    CHECK(chip->boot.strikes == 1u);
}

static void crashes_before_the_count_are_strikes_too(void)
{
    static const struct { bool refresh; unsigned early; uint8_t strikes; } series[] = {
        { false, 1u, 1u }, { false, 2u, 2u }, { false, 3u, 3u }, { false, 6u, 3u },
        { true, 1u, 2u }, { true, 2u, 3u },
    };

    for (size_t i = 0u; i < sizeof series / sizeof series[0]; i++) {
        power_on();
        if (series[i].refresh) {
            (void)start(true);
        }
        for (unsigned n = 0u; n < series[i].early; n++) {
            crash_before_the_count();
        }
        (void)start(false);
        CHECK(chip->boot.strikes == series[i].strikes);
        CHECK(chip->boot.safe_mode == (series[i].strikes == 3u));
        CHECK(!series[i].refresh || chip->boot.prev_phase == (uint8_t)OD_WDT_PHASE_REFRESH_WAIT);
    }
}

static void a_crash_before_the_count_keeps_the_hangs(void)
{
    for (unsigned i = 0u; i < 4u; i++) {
        const unsigned hangs = 1u + i / 2u;

        power_on();
        chip->nrf52840 = i % 2u != 0u;
        for (unsigned n = 0u; n < hangs; n++) {
            hang();
        }
        crash_before_the_count();
        (void)start(false);
        CHECK(chip->boot.strikes == hangs + 1u);
        CHECK(chip->boot.safe_mode == (hangs == 2u));
        CHECK(chip->boot.prev_phase == (uint8_t)OD_WDT_PHASE_REFRESH_WAIT);
    }
    chip->nrf52840 = false;
}

static void a_crash_in_the_log_of_a_crash_is_no_second_strike(void)
{
    chip->fault_in_log = true;
    power_on();
    crash_before_the_count();
    (void)start(true);
    CHECK(chip->boot.strikes == 1u);
    (void)start(false);
    CHECK(chip->boot.strikes == 2u);
    chip->fault_in_log = false;
}

static void what_other_firmware_left_is_no_crash(void)
{
    static const struct { uint32_t reset; uint8_t left; uint32_t cause; } starts[] = {
        { RESET_PIN, 0xF6u, OD_HAL_RESET_PIN },
        { RESET_SOFTWARE, 0xFFu, OD_HAL_RESET_SOFTWARE },
    };

    for (size_t i = 0u; i < sizeof starts / sizeof starts[0]; i++) {
        chip->resetreas = starts[i].reset;
        chip->gpregret2 = starts[i].left;
        (void)start(false);
        CHECK(chip->boot.strikes == 0u);
        CHECK(!chip->boot.safe_mode);
        CHECK(chip->cause == starts[i].cause);
    }
}

int main(void)
{
    chip = mmap(NULL, sizeof *chip, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (chip == MAP_FAILED || RAM_SIZE > sizeof chip->ram) {
        return 1;
    }
    a_crash_restarts_the_display();
    a_crash_at_every_start_ends_in_safe_mode();
    a_crash_counts_too_if_the_watchdog_or_a_second_fault_ends_it();
    a_hang_at_every_start_ends_in_safe_mode();
    a_doubtful_copy_is_not_used();
    crashes_before_the_count_are_strikes_too();
    a_crash_before_the_count_keeps_the_hangs();
    a_crash_in_the_log_of_a_crash_is_no_second_strike();
    what_other_firmware_left_is_no_crash();
    return failures != 0;
}
