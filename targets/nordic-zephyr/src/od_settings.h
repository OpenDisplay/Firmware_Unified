#pragma once

#include <stdbool.h>

/* NCS 3.3.1 uses a recursive mutex around settings operations. */
extern void settings_lock_take(void);
extern void settings_lock_release(void);

bool od_settings_init(void);
bool od_settings_claim_fits(void);
