#pragma once

#include "esp_system.h"

// Validate before loading config. Restore after config identifies the latch and action table.
bool slideshowRetainedAtBoot(esp_reset_reason_t reset);
void slideshowRestoreCursorIfLost(bool retained);
bool slideshowSaveCursor();
