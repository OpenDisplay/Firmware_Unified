/* Pre-included into the SDK's and this target's translation units (never into shared/): the
 * upper-stack feature set and the application's link count. */
#ifndef _APP_FLAGS_H_
#define _APP_FLAGS_H_

#include "upperstack_config.h"

#define APP_MAX_LINKS  1

/* DLPS; src/od_rtk_power.c decides when (CMake option OD_RTK_DLPS). */
#define F_BT_DLPS_EN   1

#endif /* _APP_FLAGS_H_ */
