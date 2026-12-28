#pragma once

#include <stdlib.h>

using esp_reset_reason_t = int;
inline unsigned restarts;
inline void esp_restart() { ++restarts; }
