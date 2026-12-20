/* zephyr/kernel.h -- host stand-in, the sliver of it the PIPE-write module uses.
 *
 * Two primitives, between the two Nordic sources tests/host compiles. k_msleep() is the 20 ms
 * the shared PIPE path waits for a queued END ack to reach the air before a refresh blocks
 * the thread -- on the host a counter, so a test can assert the barrier happened without spending
 * the time. k_uptime_get_32() is settable, so a timestamp can be pinned rather than raced.
 */

#ifndef OD_TEST_FAKE_ZEPHYR_KERNEL_H
#define OD_TEST_FAKE_ZEPHYR_KERNEL_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(CONFIG_OD_NORDIC_STORE_QUALIFIED) && OD_EPD_WITH_ASYNC
#define ARG_UNUSED(arg) ((void)(arg))
#define K_MSEC(ms) ((ms) * 1000u)
#define K_USEC(us) (us)
#define K_NO_WAIT 0
struct k_timer {
    void (*expire)(struct k_timer *);
    bool armed;
};
void k_timer_init(struct k_timer *timer, void (*expire)(struct k_timer *), void (*stop)(struct k_timer *));
void k_timer_start(struct k_timer *timer, uint32_t delay, uint32_t period);
void k_timer_stop(struct k_timer *timer);
#endif

#ifdef OD_TEST_NORDIC_RADIO
#define CONFIG_MP_MAX_NUM_CPUS 1
#define CONFIG_NUM_METAIRQ_PRIORITIES 0
#define CONFIG_SYSTEM_WORKQUEUE_PRIORITY (-1)
#define CONFIG_MAIN_THREAD_PRIORITY 0
#define BUILD_ASSERT(x) _Static_assert(x, #x)
#define IS_ENABLED(x) 0
struct k_work { void (*run)(struct k_work *); };
#define K_WORK_DEFINE(name, func) struct k_work name = {func}
int k_work_submit(struct k_work *job);
void k_sched_lock(void);
void k_sched_unlock(void);
#endif

/* Connection generation and deferred-close flag in the single-threaded transport test. */
typedef int32_t atomic_t;
static inline atomic_t atomic_get(const atomic_t *value) { return *value; }
static inline void atomic_set(atomic_t *value, atomic_t next) { *value = next; }
static inline void atomic_inc(atomic_t *value) { ++*value; }
static inline bool atomic_cas(atomic_t *value, atomic_t expected, atomic_t next)
{
    if (*value != expected) {
        return false;
    }
    *value = next;
    return true;
}

/* Total milliseconds asked for since the last fake_zephyr_reset(). */
extern uint32_t fake_k_sleep_ms;
void fake_zephyr_reset(void);

void k_msleep(int32_t ms);

typedef void *k_tid_t;
k_tid_t k_current_get(void);

/* Busy-wait, for the bit-banged I2C engine. The suite that uses it checks EDGE ORDER, not
 * timing, so an implementation may discard the argument -- but it must exist, or the engine
 * compiles with an implicit declaration and the delays vanish silently. */
void k_busy_wait(uint32_t us);

/* Milliseconds since boot. Settable, so a test can pin a timestamp rather than race one. */
extern uint32_t fake_k_uptime_ms;
uint32_t k_uptime_get_32(void);

/* The rail lock (od_rail.c). Depth-counted so a suite can see it balanced. */
struct k_mutex {
    int depth;
};
#define K_MUTEX_DEFINE(name) struct k_mutex name
#define K_FOREVER (-1)
static inline int k_mutex_lock(struct k_mutex *mutex, int timeout)
{
    (void)timeout;
    ++mutex->depth;
    return 0;
}
static inline int k_mutex_unlock(struct k_mutex *mutex)
{
    --mutex->depth;
    return 0;
}

/* CMSIS, not the kernel -- but it reaches a target source through this header, so the stand-in
 * lives here too. Counted rather than performed, obviously. */
extern unsigned fake_nvic_resets;
void NVIC_SystemReset(void);

#ifdef __cplusplus
}
#endif

#endif /* OD_TEST_FAKE_ZEPHYR_KERNEL_H */
