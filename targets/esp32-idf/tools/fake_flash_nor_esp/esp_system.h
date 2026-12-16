#pragma once

#include <stdlib.h>

using esp_reset_reason_t = int;
inline void esp_restart() { abort(); }
