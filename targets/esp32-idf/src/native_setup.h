#pragma once

#include "od_claim_app.h"

enum native_setup_result {
    NATIVE_SETUP_IDLE,
    NATIVE_SETUP_PENDING,
    NATIVE_SETUP_COMPLETE,
    NATIVE_SETUP_FAILED
};

/* Single service-loop owner. Reserve the native panel, acquire its rail and suspend touch
 * before start. Keep config, buses, renderer buffers, rail and sleep exclusively reserved
 * until poll consumes the terminal result. Cancel and deadline expiry suppress success but
 * cannot interrupt a waveform. A stuck controller may remain pending indefinitely. */
bool native_setup_start(enum od_setup_screen kind, uint32_t code, unsigned timeout_ms);
void native_setup_cancel(void);
native_setup_result native_setup_poll(void);

/* Worker only, before committing to a waveform. */
bool native_setup_stopped(void);
