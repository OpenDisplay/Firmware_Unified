/* Board header the Realtek SDK sources include by name (system_rtl876x.c, rtl876x_io_dlps.c):
 * the debug UART, the panel's bus-select pad and the DLPS register save set for the Solum
 * ELM35R3C4C. */
#ifndef _BOARD_H_
#define _BOARD_H_

#include "rtl876x_pinmux.h"

#define UART_TX_PIN     P3_0
#define UART_RX_PIN     P3_1
#define UART_BAUDRATE   115200

/* The panel's BS (bus select) input, held low (4-wire SPI) whenever the panel rail is up and
 * parked with the other panel lines otherwise (src/od_rtk_display.c). Every other panel, rail
 * and LED pin comes from the device config. */
#define OD_RTK_BOARD_PANEL_BS_PIN  P3_2

/* Parts on the board this firmware does not use yet; src/od_rtk_board.c puts them in their
 * lowest-current state at boot. */
#define OD_RTK_BOARD_NOR_CS_PIN    P4_2   /* external SPI NOR, bit-banged */
#define OD_RTK_BOARD_NOR_CLK_PIN   P4_0
#define OD_RTK_BOARD_NOR_MOSI_PIN  P4_1
#define OD_RTK_BOARD_NOR_MISO_PIN  P4_3
#define OD_RTK_BOARD_NFC_PWR_PIN   P5_1   /* NFC tag chip supply */
#define OD_RTK_BOARD_NFC_SDA_PIN   P2_3
#define OD_RTK_BOARD_NFC_SCL_PIN   P2_4
#define OD_RTK_BOARD_NFC_FD_PIN    P2_2   /* field detect, driven by the chip */

/* DLPS register save set (rtl876x_io_dlps.c) and the user enter/exit hooks src/od_rtk_power.c
 * registers for the UART pads and the RX wake. */
#define DLPS_EN                         1

#define USE_USER_DEFINE_DLPS_ENTER_CB   1
#define USE_USER_DEFINE_DLPS_EXIT_CB    1

#define USE_ADC_DLPS                    1
#define USE_CODEC_DLPS                  0
#define USE_GPIO_DLPS                   1
#define USE_I2C0_DLPS                   0
#define USE_I2C1_DLPS                   0
#define USE_I2S0_DLPS                   0
#define USE_IR_DLPS                     0
#define USE_KEYSCAN_DLPS                0
#define USE_QDECODER_DLPS               0
#define USE_SPI0_DLPS                   0
#define USE_SPI1_DLPS                   0
#define USE_SPI2W_DLPS                  0
#define USE_TIM_DLPS                    0
#define USE_ENHTIM_DLPS                 0
#define USE_UART0_DLPS                  1
#define USE_UART1_DLPS                  0
#define USE_CTC_DLPS                    0

/* The SDK's name for "any of the above". */
#define USE_IO_DRIVER_DLPS             ( USE_ADC_DLPS     | USE_CODEC_DLPS | USE_GPIO_DLPS  | USE_I2C0_DLPS   \
                                         | USE_I2C1_DLPS    | USE_I2S0_DLPS  | USE_IR_DLPS    | USE_KEYSCAN_DLPS\
                                         | USE_QDECODER_DLPS| USE_SPI0_DLPS  | USE_SPI1_DLPS  | USE_SPI2W_DLPS  \
                                         | USE_TIM_DLPS     | USE_ENHTIM_DLPS| USE_UART0_DLPS | USE_UART1_DLPS  \
                                         | USE_CTC_DLPS\
                                         | USE_USER_DEFINE_DLPS_ENTER_CB\
                                         | USE_USER_DEFINE_DLPS_EXIT_CB)

#endif /* _BOARD_H_ */
