#ifndef TEST_NORDIC_RECOVERY_ZEPHYR_KERNEL_H
#define TEST_NORDIC_RECOVERY_ZEPHYR_KERNEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/util.h>

typedef const void *k_tid_t;

struct k_mutex {
    k_tid_t owner;
    unsigned count;
};

#define K_MUTEX_DEFINE(name) struct k_mutex name
#define K_NO_WAIT 0

int k_mutex_lock(struct k_mutex *mutex, int timeout);
int k_mutex_unlock(struct k_mutex *mutex);
k_tid_t k_current_get(void);
bool k_is_in_isr(void);
void k_msleep(int32_t ms);

#endif
