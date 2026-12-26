/* od_smp_lock.c -- see od_smp_lock.h. */
#include "od_smp_lock.h"

static enum od_smp_owner owner;

bool od_smp_transition(enum od_smp_owner from, enum od_smp_owner to)
{
    return __atomic_compare_exchange_n(&owner, &from, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

bool od_smp_pending(void)
{
    enum od_smp_owner current = __atomic_load_n(&owner, __ATOMIC_ACQUIRE);
    return current == OD_SMP_COMMAND || current == OD_SMP_RESET;
}

/* The time of the last SMP command, odd. 0 = there was none, or it is long ago. */
static uint32_t command_ms;

void od_smp_command_seen(uint32_t now_ms)
{
    __atomic_store_n(&command_ms, now_ms | 1u, __ATOMIC_RELEASE);
}

bool od_smp_update_running(uint32_t now_ms)
{
    uint32_t last = __atomic_load_n(&command_ms, __ATOMIC_ACQUIRE);

    if (last == 0u) {
        return false;
    }
    /* Signed: a command may have come since the caller read the clock. */
    if ((int32_t)(now_ms - last) < (int32_t)OD_SMP_QUIET_MS) {
        return true;
    }
    /* Forgotten, or the clock would come round to it. This fails when another command has just come. */
    return !__atomic_compare_exchange_n(&command_ms, &last, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

void od_smp_lock_unlock(struct od_smp_lock *l, uint32_t opens, uint32_t now_ms)
{
    l->unlocked = true;
    l->opens_at_unlock = opens;
    l->unlock_ms = now_ms;
}

bool od_smp_lock_step(struct od_smp_lock *l, uint32_t opens, uint32_t closes, uint32_t now_ms)
{
    bool session_opened;
    bool session_closed;

    if (!l->unlocked) {
        return false;
    }
    session_opened = (int32_t)(opens - l->opens_at_unlock) > 0;
    session_closed = (int32_t)(closes - l->opens_at_unlock) > 0;
    if (session_closed ||
        (!session_opened && (uint32_t)(now_ms - l->unlock_ms) >= OD_SMP_UNLOCK_CONNECT_MS)) {
        l->unlocked = false;
        return true;
    }
    return false;
}
