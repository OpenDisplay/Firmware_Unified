/* Debug log on UART0 (config/board.h pins, 115200 8N1), polled, no newlib stdio. */
#ifndef OD_RTK_LOG_H
#define OD_RTK_LOG_H

#include <stdbool.h>

void od_rtk_log_init(void);
void od_rtk_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#if OD_RTK_UART_DOWNLOAD
/* The UART has received the line "ODDL\n": the caller restarts into the ROM's UART download
 * mode (od_rtk_log_enter_download()), so the tag can be flashed without the DL pin. */
bool od_rtk_log_download_requested(void);
/* A byte of the download line arrived since the last call. */
bool od_rtk_log_rx_seen(void);
/* Clear UART error state, stray bytes and the line matcher. */
void od_rtk_log_rx_reset(void);
/* After DLPS: the UART block was powered off; arm the RX interrupt again. */
void od_rtk_log_dlps_exit(void);
void od_rtk_log_enter_download(void);
#endif

#endif /* OD_RTK_LOG_H */
