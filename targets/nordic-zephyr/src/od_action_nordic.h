/* The loop's calls into the action runner, in the qualified store build
 * (CONFIG_OD_NORDIC_STORE_QUALIFIED). Loop thread only. */
#ifndef OD_ACTION_NORDIC_H
#define OD_ACTION_NORDIC_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* After a config load: reload the action table; at boot also raise BOOT, outside claim mode and not
 * before a power-cycle pattern can no longer continue. */
void od_action_nordic_reload(bool boot);

/* A picture is on the panel: it takes the place of a BOOT that is still held back. */
void od_action_nordic_picture_drawn(void);

/* One runner pass, with the stores' step window open (od_store_nordic_step_window()). */
void od_action_nordic_service(void);

/* The idle wait's next step, shortened to the runner's next deadline. */
uint32_t od_action_nordic_idle_ms(uint32_t step_ms);

#ifdef __cplusplus
}
#endif

#endif
