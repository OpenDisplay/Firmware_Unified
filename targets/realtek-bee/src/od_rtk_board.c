/* The board's parts this firmware does not use yet, put in their lowest-current state at boot,
 * and the idle pad summary. Pin facts and states from atc1441's ATC_RTL_BLE_OEPL (board.h,
 * eeprom.c, nfc.c), which idles this tag in the low microamps.
 *
 * Every pad is left in software mode, so the state holds through DLPS without the GPIO block. */
#include "od_rtk_target.h"

#include "od_rtk_log.h"

#include "board.h"
#include "platform_utils.h"
#include "rtl876x_gpio.h"
#include "rtl876x_pinmux.h"
#include "rtl876x_rcc.h"

static void nor_out(uint8_t pin, bool high)
{
    GPIO_InitTypeDef g;

    Pad_Config(pin, PAD_PINMUX_MODE, PAD_IS_PWRON, PAD_PULL_NONE, PAD_OUT_ENABLE,
               high ? PAD_OUT_HIGH : PAD_OUT_LOW);
    Pinmux_Config(pin, DWGPIO);
    GPIO_StructInit(&g);
    g.GPIO_Pin = GPIO_GetPin(pin);
    g.GPIO_Mode = GPIO_Mode_OUT;
    GPIO_Init(&g);
    GPIO_WriteBit(GPIO_GetPin(pin), high ? Bit_SET : Bit_RESET);
}

static void nor_byte(uint8_t b)
{
    const uint32_t clk = GPIO_GetPin(OD_RTK_BOARD_NOR_CLK_PIN);
    const uint32_t mosi = GPIO_GetPin(OD_RTK_BOARD_NOR_MOSI_PIN);

    for (unsigned i = 0u; i < 8u; ++i) {
        GPIO_WriteBit(mosi, (b & 0x80u) ? Bit_SET : Bit_RESET);
        GPIO_SetBits(clk);
        b = (uint8_t)(b << 1);
        GPIO_ResetBits(clk);
    }
}

static void nor_cmd(uint8_t c)
{
    const uint32_t cs = GPIO_GetPin(OD_RTK_BOARD_NOR_CS_PIN);

    GPIO_ResetBits(cs);
    nor_byte(c);
    GPIO_SetBits(cs);
}

/* The NOR comes out of power-on in standby (tens of uA); release-from-power-down (0xAB) then
 * deep power-down (0xB9) leaves it at about 1 uA whatever state it was in. Then the pads, as
 * atc1441's DLPS entry latches them: CS driven high (deselected), CLK and MOSI driven low, MISO
 * an input pulled up (the chip leaves it high-impedance in deep power-down). */
static void nor_deep_power_down(void)
{
    RCC_PeriphClockCmd(APBPeriph_GPIO, APBPeriph_GPIO_CLOCK, ENABLE);
    nor_out(OD_RTK_BOARD_NOR_CS_PIN, true);
    nor_out(OD_RTK_BOARD_NOR_CLK_PIN, false);
    nor_out(OD_RTK_BOARD_NOR_MOSI_PIN, false);
    platform_delay_us(100u);
    nor_cmd(0xABu);
    platform_delay_us(1000u);   /* tRES1, typically 3 us */
    nor_cmd(0xB9u);
    platform_delay_us(10u);     /* tDP */
    Pinmux_Config(OD_RTK_BOARD_NOR_CS_PIN, IDLE_MODE);
    Pinmux_Config(OD_RTK_BOARD_NOR_CLK_PIN, IDLE_MODE);
    Pinmux_Config(OD_RTK_BOARD_NOR_MOSI_PIN, IDLE_MODE);
    Pad_Config(OD_RTK_BOARD_NOR_CS_PIN, PAD_SW_MODE, PAD_IS_PWRON, PAD_PULL_NONE,
               PAD_OUT_ENABLE, PAD_OUT_HIGH);
    Pad_Config(OD_RTK_BOARD_NOR_CLK_PIN, PAD_SW_MODE, PAD_IS_PWRON, PAD_PULL_NONE,
               PAD_OUT_ENABLE, PAD_OUT_LOW);
    Pad_Config(OD_RTK_BOARD_NOR_MOSI_PIN, PAD_SW_MODE, PAD_IS_PWRON, PAD_PULL_NONE,
               PAD_OUT_ENABLE, PAD_OUT_LOW);
    Pad_Config(OD_RTK_BOARD_NOR_MISO_PIN, PAD_SW_MODE, PAD_IS_PWRON, PAD_PULL_UP,
               PAD_OUT_DISABLE, PAD_OUT_LOW);
}

/* The NFC tag chip runs from a phone's field and is never powered from here. Measured on this
 * board (pad bisect, 3.0 V): supply, SDA and SCL as inputs with the weak pull-down, field detect
 * as an input without pull, idle 27 uA lower than field detect pulled down with the other three
 * floating. The likely reason is a pull-up on the board on field detect (an open-drain output),
 * which a pull-down here fights; the pull-downs hold the unpowered chip's supply and bus at
 * ground instead of leaving them to float. */
static void nfc_off(void)
{
    Pad_Config(OD_RTK_BOARD_NFC_PWR_PIN, PAD_SW_MODE, PAD_IS_PWRON, PAD_PULL_DOWN,
               PAD_OUT_DISABLE, PAD_OUT_LOW);
    Pad_Config(OD_RTK_BOARD_NFC_SDA_PIN, PAD_SW_MODE, PAD_IS_PWRON, PAD_PULL_DOWN,
               PAD_OUT_DISABLE, PAD_OUT_LOW);
    Pad_Config(OD_RTK_BOARD_NFC_SCL_PIN, PAD_SW_MODE, PAD_IS_PWRON, PAD_PULL_DOWN,
               PAD_OUT_DISABLE, PAD_OUT_LOW);
    Pad_Config(OD_RTK_BOARD_NFC_FD_PIN, PAD_SW_MODE, PAD_IS_PWRON, PAD_PULL_NONE,
               PAD_OUT_DISABLE, PAD_OUT_LOW);
}

void od_rtk_board_idle_init(void)
{
    nor_deep_power_down();
    nfc_off();
    od_rtk_log("od: idle pads: NOR deep power-down (CS hi, CLK/MOSI lo, MISO pu); NFC unpowered "
               "(PWR/SDA/SCL in, pd; FD in, no pull)\n");
    od_rtk_log("od: idle pads: panel lines and BS pd, rail off; LEDs at off level; UART TX hi, "
               "RX pu + wake; other pads at reset default\n");
}
