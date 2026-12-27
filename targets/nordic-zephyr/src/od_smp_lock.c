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
