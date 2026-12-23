#ifndef OD_TEST_FAKE_OM66_OM_DRIVER_H
#define OD_TEST_FAKE_OM66_OM_DRIVER_H

#include "om.h"

typedef struct { uint32_t CTRL, CYCCNT; } fake_dwt_t;
typedef struct { uint32_t DEMCR; } fake_core_debug_t;
extern fake_dwt_t fake_dwt;
extern fake_core_debug_t fake_core_debug;
#define DWT (&fake_dwt)
#define CoreDebug (&fake_core_debug)
#define DWT_CTRL_CYCCNTENA_Msk 1u
#define CoreDebug_DEMCR_TRCENA_Msk 1u

#define OM_CRITICAL_BEGIN() ((void)0)
#define OM_CRITICAL_END() ((void)0)

typedef enum { PMU_PIN_WAKEUP_RISING_FAILING_EDGE, PMU_PIN_WAKEUP_DISABLE } pmu_pin_wakeup_type_t;

void drv_pmu_wakeup_pin_set(uint32_t pin_mask, pmu_pin_wakeup_type_t trigger_type);

#endif
