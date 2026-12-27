#include "od_ble_claim.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "claim failure %s\n", #x); exit(1); } } while (0)

int main(void)
{
    struct od_bc_snapshot s = {.configured = true, .drawable = true};
    struct od_bc_link link = {7, 5};
    for (unsigned late = 0; late <= 1; ++late) {
        struct od_bc_controller c = {0};
        const uint64_t times[] = {0, 200000, 590000};
        const uint64_t failures[] = {60000, 260000, late ? 620000 : 595000};
        for (unsigned i = 0; i < 3; ++i) {
            CHECK(od_bc_start(&c, s, link, times[i]).reason == OD_BC_ELIGIBLE);
            CHECK(od_bc_holds_link(&c, 7, 5, times[i] + 179999));
            CHECK(!od_bc_holds_link(&c, 7, 5, times[i] + 180000));
            CHECK(!od_bc_holds_link(&c, 7, 6, times[i]));
            CHECK(od_bc_resolve(&c.budget, false, failures[i]));
            CHECK(!od_bc_resolve(&c.budget, false, 900000));
            c.active = false;
        }
        if (!late) CHECK(od_bc_wait(&c.budget, 601000).seconds == 594);
        CHECK(od_bc_wait(&c.budget, 620000).seconds == (late ? 0 : 575));
        CHECK(od_bc_wait(&c.budget, 1194999).seconds == (late ? 0 : 1));
        CHECK(!od_bc_wait(&c.budget, 1195000).seconds);
    }
    struct od_bc_controller c = {0};
    s.key_gen = UINT16_MAX;
    s.busy = true;
    CHECK(od_bc_start(&c, s, link, 0).reason == OD_BC_EXHAUSTED);
    s.claimed = true;
    CHECK(od_bc_start(&c, s, link, 0).reason == OD_BC_CLAIMED);
    s.locked = s.recovering = true;
    CHECK(od_bc_start(&c, s, link, 0).reason == OD_BC_CHECKING);
    CHECK(!c.budget.count);
    return 0;
}
