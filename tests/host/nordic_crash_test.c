/* nordic_crash_test.c -- a Nordic display whose firmware crashes: it restarts by itself, a crash
 * at every start ends in safe mode, and the restart is reported as a crash, which is never one of
 * the five restarts that reset a display (claim_mode_test.c). Each start is a process of its own
 * over shared registers, as the target reads its reset cause once per start. */
#include "od_hal_reset.h"
#include "od_watchdog.h"

#include "fake_chip.h"

#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); failures++; } } while (0)

enum end { HANGS, RESTARTS };

static struct chip {
    uint32_t resetreas;
    uint8_t gpregret2;
    uint32_t in_log;    /* the reset that comes while a crash writes its log, 0 for none */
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

void NVIC_SystemReset(void)
{
    chip->resetreas |= RESET_SOFTWARE;
    _exit(RESTARTS);
}

void fake_log_panic(void)
{
    if (chip->in_log != 0u) {
        chip->resetreas |= chip->in_log;
        _exit(RESTARTS);
    }
}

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
}

/* One start up to its end, which is a crash in a panel refresh or a planned restart. */
static enum end start(bool crash)
{
    int status = 0;
    const pid_t pid = fork();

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
    static const uint32_t resets[] = { RESET_WATCHDOG, RESET_CPU_LOCKUP };

    for (size_t i = 0u; i < sizeof resets / sizeof resets[0]; i++) {
        power_on();
        chip->in_log = resets[i];
        (void)start(true);
        (void)start(true);
        (void)start(true);
        chip->in_log = 0u;

        (void)start(false);
        CHECK(chip->boot.prev_phase == (uint8_t)OD_WDT_PHASE_REFRESH_WAIT);
        CHECK(chip->boot.strikes == 3u);
        CHECK(chip->boot.safe_mode);
    }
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
    if (chip == MAP_FAILED) {
        return 1;
    }
    a_crash_restarts_the_display();
    a_crash_at_every_start_ends_in_safe_mode();
    a_crash_counts_too_if_the_watchdog_or_a_second_fault_ends_it();
    what_other_firmware_left_is_no_crash();
    return failures != 0;
}
