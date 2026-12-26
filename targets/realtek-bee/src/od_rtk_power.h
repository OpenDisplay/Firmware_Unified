/* DLPS (deep low-power sleep between radio events), as atc1441's pwr_mgr_init sets it up on this
 * tag. The app task decides when sleep is allowed (od_rtk_power_allow()); the power manager asks
 * from the idle task before every sleep. */
#ifndef OD_RTK_POWER_H
#define OD_RTK_POWER_H

#include <stdbool.h>
#include <stdint.h>

void od_rtk_power_init(void);
/* DLPS exits since boot. */
uint32_t od_rtk_power_wakes(void);
/* Set from the app task: true only while it blocks with nothing to do. */
void od_rtk_power_allow(bool allow);
/* The debug UART must stay heard: the window after boot and after a byte woke the chip. */
bool od_rtk_power_uart_window(uint32_t now_ms);
/* ms until the UART window closes (the app task re-evaluates sleep then), or 0xFFFFFFFF. */
uint32_t od_rtk_power_uart_wait(uint32_t now_ms);
/* From the app task: the first DLPS entry and the wake count every 10 minutes. */
void od_rtk_power_log(uint32_t now_ms);

#endif /* OD_RTK_POWER_H */
