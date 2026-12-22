#ifndef OD_TEST_FAKE_OM66_EVT_TIMER_H
#define OD_TEST_FAKE_OM66_EVT_TIMER_H

#include <stdbool.h>
#include <stdint.h>

typedef struct { void *head; } evt_timer_t;
typedef enum { EVT_TIMER_ONE_SHOT, EVT_TIMER_REPEAT } evt_timer_mode_t;
typedef void (*evt_timer_callback_t)(evt_timer_t *timer, void *param);

bool evt_timer_set(evt_timer_t *timer, uint32_t delay, evt_timer_mode_t mode,
                   evt_timer_callback_t callback, void *param);
void evt_timer_del(evt_timer_t *timer);

#endif
