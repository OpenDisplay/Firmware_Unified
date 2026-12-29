#ifndef BOOT_SCREEN_H
#define BOOT_SCREEN_H

struct od_boot_bufs;

/* The row and QR scratch the boot renderer draws through. */
const struct od_boot_bufs *bootScreenBufs(void);
/* Render into the built-in driver's framebuffer (IT8951 / FastEPD parallel panels). */
bool writeBootScreenWithQr();
/* Main loop only. true reads battery and chip temperature now, and the renderer uses these until
 * false: a task that draws must not read the sensors beside the loop. */
void bootScreenHoldReadings(bool hold);

#endif
