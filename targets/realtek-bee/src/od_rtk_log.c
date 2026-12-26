#include "od_rtk_log.h"
#include "od_rtk_target.h"

#include "board.h"
#include "rtl876x_nvic.h"
#include "rtl876x_pinmux.h"
#include "rtl876x_rcc.h"
#include "rtl876x_uart.h"
#if OD_RTK_UART_DOWNLOAD
#include "test_mode.h"
#include "vector_table.h"
#endif

#include <stdarg.h>
#include <stdio.h>

/* 40 MHz UART clock: divisor 0x30, oversampling 2, adjust 0x003 is 115200 baud. */
#define UART_DIV_115200  0x30u
#define UART_OVSR_115200 0x02u
#define UART_ADJ_115200  0x003u

#if OD_RTK_UART_DOWNLOAD
static void download_rx_init(void);
#endif

/* About 1 ms of polling at 40 MHz; one byte takes 87 us at 115200. A gated clock drops the byte
 * instead of hanging the caller. */
#define TX_SPIN 10000u

void od_rtk_log_init(void)
{
    UART_InitTypeDef init;

    RCC_PeriphClockCmd(APBPeriph_UART0, APBPeriph_UART0_CLOCK, ENABLE);
    Pad_Config(UART_TX_PIN, PAD_PINMUX_MODE, PAD_IS_PWRON, PAD_PULL_NONE, PAD_OUT_ENABLE, PAD_OUT_HIGH);
    Pad_Config(UART_RX_PIN, PAD_PINMUX_MODE, PAD_IS_PWRON, PAD_PULL_UP, PAD_OUT_DISABLE, PAD_OUT_LOW);
    Pinmux_Config(UART_TX_PIN, UART0_TX);
    Pinmux_Config(UART_RX_PIN, UART0_RX);

    UART_StructInit(&init);
    init.UART_Div = UART_DIV_115200;
    init.UART_Ovsr = UART_OVSR_115200;
    init.UART_OvsrAdj = UART_ADJ_115200;
    init.UART_WordLen = UART_WORD_LENGTH_8BIT;
    init.UART_StopBits = UART_STOP_BITS_1;
    init.UART_Parity = UART_PARITY_NO_PARTY;
#if OD_RTK_UART_DOWNLOAD
    init.UART_RxThdLevel = 1u;
#endif
    UART_Init(UART0, &init);
#if OD_RTK_UART_DOWNLOAD
    download_rx_init();
#endif
}

static void put_byte(char c)
{
    volatile uint32_t t = TX_SPIN;

    while ((UART0->LSR & (1u << 5)) == 0u && --t) {
    }
    UART0->RB_THR = (uint8_t)c;
}

void od_rtk_log(const char *fmt, ...)
{
    char buf[192];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    for (const char *s = buf; *s != '\0'; ++s) {
        if (*s == '\n') {
            put_byte('\r');
        }
        put_byte(*s);
    }
}

#if OD_RTK_UART_DOWNLOAD
/* RX is interrupt driven: one IRQ per received byte, nothing runs while the line is quiet. The
 * ISR only matches the five bytes and sets a flag; the app task logs and resets. In DLPS the RX
 * pad is a wake source (od_rtk_power.c) and the tag then stays awake long enough for the line
 * to be sent again. */
static const char s_download_cmd[] = "ODDL\n";
static uint8_t s_match;
static volatile bool s_download_req;
static volatile bool s_rx_seen;   /* a byte of the download line arrived */
static IRQ_Fun s_rom_uart0_isr;
static IRQ_Fun s_rom_system_isr;

static void uart0_isr(void)
{
    uint16_t iid = UART_GetIID(UART0);

    (void)iid;
    (void)UART0->LSR; /* clears a line-status interrupt */
    while (UART_GetRxFIFODataLen(UART0) != 0u) {
        const char c = (char)UART_ReceiveByte(UART0);

        if (c == s_download_cmd[0] || (s_match != 0u && c == s_download_cmd[s_match])) {
            s_rx_seen = true;
        }
        if (c == s_download_cmd[s_match]) {
            if (++s_match == sizeof s_download_cmd - 1u) {
                s_match = 0u;
                s_download_req = true;
                od_rtk_app_kick();
            }
        } else {
            s_match = c == s_download_cmd[0] ? 1u : 0u;
        }
    }
}

static void download_rx_init(void)
{
    NVIC_InitTypeDef nvic;

    /* The ROM keeps using this RAM vector table after switch_to_hci_mode(), whose reset leaves RAM
     * alone, so the ROM's own UART handler is kept to be put back before that reset. */
    s_rom_uart0_isr = ((IRQ_Fun *)SCB->VTOR)[UART0_VECTORn];
    /* od_rtk_power.c installs the pad-wake handler later; this runs first, so this is the ROM's. */
    s_rom_system_isr = ((IRQ_Fun *)SCB->VTOR)[System_VECTORn];
    (void)RamVectorTableUpdate(UART0_VECTORn, uart0_isr);
    UART_INTConfig(UART0, UART_INT_RD_AVA, ENABLE);
    nvic.NVIC_IRQChannel = UART0_IRQn;
    nvic.NVIC_IRQChannelPriority = 3;
    nvic.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&nvic);
}

void od_rtk_log_dlps_exit(void)
{
    NVIC_InitTypeDef nvic;

    UART_INTConfig(UART0, UART_INT_RD_AVA, ENABLE);
    nvic.NVIC_IRQChannel = UART0_IRQn;
    nvic.NVIC_IRQChannelPriority = 3;
    nvic.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&nvic);
}

bool od_rtk_log_rx_seen(void)
{
    const bool seen = s_rx_seen;

    s_rx_seen = false;
    return seen;
}

/* Error flags, stray bytes and a half-matched line go: what is left of a disturbed line (a
 * cable pulled, a break) must not carry into the next window. */
void od_rtk_log_rx_reset(void)
{
    (void)UART0->LSR;
    while (UART_GetRxFIFODataLen(UART0) != 0u) {
        (void)UART_ReceiveByte(UART0);
    }
    (void)UART0->LSR;
    s_match = 0u;
    s_rx_seen = false;
}

bool od_rtk_log_download_requested(void)
{
    return s_download_req;
}

void od_rtk_log_enter_download(void)
{
    od_rtk_log("od: entering download mode\n");
    /* Let the line leave the FIFO before the reset cuts it off. */
    for (volatile uint32_t t = TX_SPIN * 4u; t != 0u && (UART0->LSR & (1u << 6)) == 0u; --t) {
    }
    /* Hand the UART back as the ROM left it: the download loader runs over this RAM, and an
     * interrupt into this image's handler would land in overwritten code. */
    __disable_irq();
    UART_INTConfig(UART0, UART_INT_RD_AVA, DISABLE);
    NVIC_DisableIRQ(UART0_IRQn);
    if (s_rom_uart0_isr != NULL) {
        (void)RamVectorTableUpdate(UART0_VECTORn, s_rom_uart0_isr);
    }
    if (s_rom_system_isr != NULL) {
        (void)RamVectorTableUpdate(System_VECTORn, s_rom_system_isr);
    }
    switch_to_hci_mode();
}
#endif
