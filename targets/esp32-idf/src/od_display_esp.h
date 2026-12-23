/* od_display_esp -- the ESP32 side of shared od_display: panel rail and keep-alive, the
 * od_drive_app / od_display_app / od_ident_app seams, CMD_SPI_RAW and the config-driven boot
 * screen. display_service.cpp keeps the od_xfer_app glue, which also routes the panels driven by
 * a built-in controller driver (IT8951, FastEPD parallel). */
#ifndef OD_DISPLAY_ESP_H
#define OD_DISPLAY_ESP_H

#include <stdbool.h>

struct DisplayConfig;

/* Acquire the panel rail after SD hands off the shared bus. On failure the
 * caller has no panel session. Release keeps the rail warm on success and
 * forces everything off otherwise. */
bool displayRailAcquire(void);
void displayRailRelease(bool success);
/* A successful release that keeps the rail warm for at least EPD_KEEPALIVE_MAX_S, whatever
 * screen_timeout_seconds says: after a write whose only purpose is the next frame. */
void displayRailReleaseHold(void);

/* True when the panel is driven by a built-in controller driver rather than drive packets. */
bool displayConfigUsesNativeDriver(const struct DisplayConfig *d);
bool displayUsesNativeDriver(void);

/* Clear any upload in progress (both paths) and resume touch; forceOff also drops the rail. */
void displayXferClear(bool forceOff);

/* The boot screen from drive packets. Skipped, and not latched, while the config has none. */
bool displayBootConfigDriven(void);
/* After a config write: show the boot screen from the loop if neither it nor a picture has been
 * shown yet. */
void displayRequestBootAfterConfigWrite(void);
void displayServiceDeferredBoot(void);
/* A deep-sleep wake keeps the picture on the panel and draws no boot screen. */
void displaySkipBootOnWake(void);

#endif /* OD_DISPLAY_ESP_H */
