#ifndef OD_TEST_FAKE_SILABS_POWER_MANAGER_H
#define OD_TEST_FAKE_SILABS_POWER_MANAGER_H

#include <stdbool.h>

typedef enum {
    SL_POWER_MANAGER_IGNORE,
    SL_POWER_MANAGER_WAKEUP,
} sl_power_manager_on_isr_exit_t;

bool app_is_ok_to_sleep(void);
sl_power_manager_on_isr_exit_t app_sleep_on_isr_exit(void);

#endif
