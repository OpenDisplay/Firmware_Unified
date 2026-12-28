#pragma once

#include <stdbool.h>

/* NCS 3.3.1 uses a recursive mutex around settings operations. */
extern void settings_lock_take(void);
extern void settings_lock_release(void);

enum od_settings_status { OD_SETTINGS_UNAVAILABLE, OD_SETTINGS_LOCKED, OD_SETTINGS_READY };
enum od_settings_status od_settings_init(void);
void od_settings_reconcile(void);
bool od_settings_claim_fits(void);
