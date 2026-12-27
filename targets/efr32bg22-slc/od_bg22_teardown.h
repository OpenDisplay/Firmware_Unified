#ifndef OD_BG22_TEARDOWN_H
#define OD_BG22_TEARDOWN_H

#include <stdbool.h>

struct od_bc_controller;

/* The superloop serializes admission with requests to close the current link. */
static inline bool od_bg22_teardown_pending(bool dfu, bool sleep, bool closing)
{
    return dfu || sleep || closing;
}

static inline bool od_bg22_may_teardown(bool dfu, bool sleep, const struct od_bc_controller *reserved)
{
    return (dfu || sleep) && !reserved;
}

#endif
