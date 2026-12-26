/* What targets/nordic-zephyr/src/od_hal_wdt.c needs of Zephyr: the reset cause, the retained
 * register gpregret2 and a restart. The watchdog node is absent, so its code is not compiled. */
#ifndef FAKE_CHIP_H
#define FAKE_CHIP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define __noinit __attribute__((section("noinit")))

struct device {
    int unused;
};
extern const struct device fake_retained;
bool device_is_ready(const struct device *dev);

#define DT_ALIAS(name)                  0
#define DT_NODELABEL(name)              1
#define DT_NODE_HAS_STATUS(node, state) (node)
#define DT_REG_ADDR(node)               fake_gpregret2_addr()
#define DEVICE_DT_GET(node)             (&fake_retained)
uintptr_t fake_gpregret2_addr(void);

int retained_mem_read(const struct device *dev, long offset, uint8_t *buffer, size_t size);
int retained_mem_write(const struct device *dev, long offset, const uint8_t *buffer, size_t size);

#define RESET_PIN            (1u << 0)
#define RESET_SOFTWARE       (1u << 1)
#define RESET_BROWNOUT       (1u << 2)
#define RESET_POR            (1u << 3)
#define RESET_WATCHDOG       (1u << 4)
#define RESET_DEBUG          (1u << 5)
#define RESET_LOW_POWER_WAKE (1u << 7)
#define RESET_CPU_LOCKUP     (1u << 8)
int hwinfo_get_reset_cause(uint32_t *cause);
int hwinfo_clear_reset_cause(void);

void NVIC_SystemReset(void);
void fake_log_panic(void);
#define LOG_PANIC() fake_log_panic()

static inline uint8_t sys_read8(uintptr_t addr)
{
    return *(volatile uint8_t *)addr;
}

static inline void sys_write8(uint8_t data, uintptr_t addr)
{
    *(volatile uint8_t *)addr = data;
}

struct arch_esf;
void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf);

#endif
