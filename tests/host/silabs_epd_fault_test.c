#include "drive_fixture.h"
#include "od_check.h"

#include "em_cmu.h"
#include "em_gpio.h"
#include "od_epd_io_silabs.h"
#include "od_epd_shim.h"
#include "opendisplay_ble.h"
#include "sl_sleeptimer.h"
#include "sl_udelay.h"

enum { RST = 1, BUSY, DC, CS, MOSI, SCK };

static struct GlobalConfig s_config;
static fx_cfg_t s_blob;
static struct fake_silabs_gpio_regs s_gpio;
struct fake_silabs_gpio_regs *GPIO = &s_gpio;
static fake_silabs_usart_regs_t s_usart = { .TXDATA = UINT32_MAX };
static unsigned s_txbl_limit, s_tx_count, s_cs_assertions, s_sw_clocks, s_claim_ticks;
static bool s_stall_txc, s_cs_high;
static uint32_t s_busy_ms;       /* the panel still refreshes for this long */
static uint8_t s_tx[32];
static const uint8_t PIXELS[] = { 0x91, 0x82, 0x73 };

const struct GlobalConfig *opendisplay_get_global_config(void) { return &s_config; }

/* Capture TXDATA on the next register access (or CS release), before supplying the next status. */
static void capture_tx(void)
{
    if (s_usart.TXDATA != UINT32_MAX) {
        CHECK(!s_cs_high && s_usart.EN != 0u && s_gpio.USARTROUTE[1].ROUTEEN != 0u);
        if (s_tx_count < sizeof s_tx) {
            s_tx[s_tx_count] = (uint8_t)s_usart.TXDATA;
        }
        ++s_tx_count;
        s_usart.TXDATA = UINT32_MAX;
    }
}

fake_silabs_usart_regs_t *fake_silabs_epd_usart(void)
{
    capture_tx();
    s_usart.STATUS = (s_tx_count < s_txbl_limit ? USART_STATUS_TXBL : 0u) |
                     (s_stall_txc ? 0u : USART_STATUS_TXC);
    return &s_usart;
}

void CMU_ClockEnable(CMU_Clock_TypeDef clock, bool enable) { (void)clock; (void)enable; }
uint32_t CMU_ClockFreqGet(CMU_Clock_TypeDef clock) { (void)clock; return 38000000u; }

void GPIO_PinModeSet(GPIO_Port_TypeDef port, uint8_t pin, GPIO_Mode_TypeDef mode, unsigned out)
{
    (void)port;
    (void)mode;
    if (pin == CS) {
        s_cs_high = out != 0u;
    }
}

void GPIO_PinOutSet(GPIO_Port_TypeDef port, uint8_t pin)
{
    (void)port;
    if (pin == CS) {
        capture_tx();
        s_cs_high = true;
    } else if (pin == SCK) {
        ++s_sw_clocks;
    }
}

void GPIO_PinOutClear(GPIO_Port_TypeDef port, uint8_t pin)
{
    (void)port;
    if (pin == CS) {
        s_cs_high = false;
        ++s_cs_assertions;
    }
}

unsigned GPIO_PinInGet(GPIO_Port_TypeDef port, uint8_t pin)
{
    (void)port;
    return pin != BUSY || s_busy_ms == 0u;
}
uint32_t sl_sleeptimer_get_tick_count(void) { return 0u; }
uint32_t sl_sleeptimer_tick_to_ms(uint32_t ticks) { return ticks; }
void sl_sleeptimer_delay_millisecond(uint16_t ms) { s_busy_ms -= ms < s_busy_ms ? ms : s_busy_ms; }
void sl_udelay_wait(uint32_t us) { (void)us; }
void od_claim_mode_tick_wait(void) { ++s_claim_ticks; }

static void store_panel(uint16_t busy_timeout_ms)
{
    const uint8_t panel[] = {
        0, 1, 1, (uint8_t)busy_timeout_ms, (uint8_t)(busy_timeout_ms >> 8), 0, 0, 0, 1, 3, 2, 1, 7,
        0, 1, 2, 0x10, 0x01, 0, 0, /* Sleep, once the panel is at rest */
    };
    const uint8_t seq[] = {
        2, 0x24, 0x55, 0, 3,       /* First plane */
        2, 0x26, 0x66, 0, 3,       /* Second plane */
        2, 0x22, 0xf7, 1, 0x20, 0, 0, /* Refresh */
    };
    uint8_t mode[37 + sizeof seq] = {
        [14] = 0xff, [15] = 1, [16] = 0x80, [17] = 0x7f,
        [19] = 0xff, [35] = sizeof seq,
    };
    memcpy(&mode[37], seq, sizeof seq);
    s_config.display_count = 1u;
    s_config.displays[0] = fx_display(0u, 8u, 3u, OD_COLOR_SCHEME_BWR);
    fx_cfg_begin(&s_blob, 1u);
    fx_cfg_legacy_head(&s_blob, &s_config.displays[0]);
    fx_cfg_ext(&s_blob, 0xb1, panel, sizeof panel);
    fx_cfg_ext(&s_blob, 0xae, mode, sizeof mode);
    fx_cfg_finish(&s_blob);
    fx_cfg_store(&s_blob);
}

static enum od_config_store_result save_panel(void)
{
    uint8_t workspace[OD_CONFIG_STORE_HEADER_SIZE + 512];
    return od_config_store_save(workspace, sizeof workspace, s_blob.b, s_blob.n);
}

static void start_usart_session(void)
{
    s_tx_count = 0u;
    s_cs_assertions = 0u;
    s_sw_clocks = 0u;
    s_txbl_limit = UINT32_MAX;
    s_stall_txc = false;
    CHECK(od_epd_shim_raw_begin(0u, 0u, DC, RST, BUSY, CS, MOSI, SCK, false));
    /* Select the existing USART path explicitly. The production shim requests speed 0. */
    od_epd_io_silabs_setup(DC, RST, BUSY, CS, MOSI, SCK, 1000000u, true);
    CHECK(s_usart.EN == USART_EN_EN && s_gpio.USARTROUTE[1].ROUTEEN != 0u);
    CHECK(!od_epd_io_silabs()->faulted());
}

static void check_fault_stays_latched(void)
{
    uint8_t readback;
    const unsigned tx_count = s_tx_count;
    const unsigned cs_assertions = s_cs_assertions;

    CHECK(od_epd_io_silabs()->faulted());
    CHECK(s_usart.EN == 0u && s_gpio.USARTROUTE[1].ROUTEEN == 0u);
    CHECK((s_usart.CMD & USART_CMD_CLEARTX) != 0u);
    CHECK(s_cs_high && s_sw_clocks == 0u);
    CHECK(save_panel() == OD_CONFIG_STORE_OK);   /* The failed pass released its config hold. */

    s_txbl_limit = UINT32_MAX;
    s_stall_txc = false;
    CHECK(!od_epd_shim_write(PIXELS, sizeof PIXELS));
    CHECK(!od_epd_shim_next_plane());
    CHECK(!od_epd_shim_finish());
    od_epd_shim_sleep();
    CHECK(!od_epd_shim_begin_pass(0u));
    CHECK(od_epd_shim_last_rc() == OD_EPD_RC_IO);
    od_epd_shim_raw_cmd(0xff, PIXELS, sizeof PIXELS);
    CHECK(!od_epd_io_silabs_read(MOSI, &readback, 1u));
    CHECK(s_tx_count == tx_count && s_cs_assertions == cs_assertions && s_sw_clocks == 0u);
}

int main(void)
{
    store_panel(1000u);

    CASE("TXBL stalls partway through pixel data");
    start_usart_session();
    CHECK(od_epd_shim_begin_pass(0u));
    CHECK(save_panel() == OD_CONFIG_STORE_BUSY);
    s_txbl_limit = s_tx_count + 1u;
    CHECK(!od_epd_shim_write(PIXELS, sizeof PIXELS));
    CHECK(s_tx_count == 3u && s_tx[2] == PIXELS[0]);
    check_fault_stays_latched();

    CASE("TXC stalls after queuing all pixel bytes");
    start_usart_session();
    CHECK(od_epd_shim_begin_pass(0u));
    s_stall_txc = true;
    CHECK(!od_epd_shim_write(PIXELS, sizeof PIXELS));
    CHECK(s_tx_count == 5u && memcmp(&s_tx[2], PIXELS, sizeof PIXELS) == 0);
    check_fault_stays_latched();

    CASE("TXBL stalls before the first init command");
    start_usart_session();
    s_txbl_limit = 0u;
    CHECK(!od_epd_shim_begin_pass(0u));
    CHECK(od_epd_shim_last_rc() == OD_EPD_RC_IO && s_tx_count == 0u);
    check_fault_stays_latched();

    CASE("TXC stalls on the second plane command");
    start_usart_session();
    CHECK(od_epd_shim_begin_pass(0u));
    CHECK(od_epd_shim_write(PIXELS, sizeof PIXELS));
    s_stall_txc = true;
    CHECK(!od_epd_shim_next_plane());
    CHECK(s_tx_count == 6u && s_tx[5] == 0x26u);
    check_fault_stays_latched();

    CASE("TXBL stalls on refresh setup data");
    start_usart_session();
    CHECK(od_epd_shim_begin_pass(0u));
    CHECK(od_epd_shim_write(PIXELS, sizeof PIXELS));
    CHECK(od_epd_shim_next_plane());
    CHECK(od_epd_shim_write(PIXELS, sizeof PIXELS));
    s_txbl_limit = s_tx_count + 1u;
    CHECK(!od_epd_shim_finish());
    CHECK(s_tx_count == 11u && s_tx[10] == 0x22u);
    check_fault_stays_latched();

    CASE("A new USART session completes both planes, refresh and sleep");
    start_usart_session();
    CHECK(od_epd_shim_begin_pass(0u));
    CHECK(od_epd_shim_write(PIXELS, sizeof PIXELS));
    CHECK(od_epd_shim_next_plane());
    CHECK(od_epd_shim_write(PIXELS, sizeof PIXELS));
    CHECK(od_epd_shim_finish());
    od_epd_shim_sleep();
    const uint8_t expected[] = {
        0x24, 0x55, 0x91, 0x82, 0x73, 0x26, 0x66, 0x91, 0x82, 0x73,
        0x22, 0xf7, 0x20, 0x10, 0x01,
    };
    CHECK(s_tx_count == sizeof expected && memcmp(s_tx, expected, sizeof expected) == 0);
    CHECK(s_cs_high && s_sw_clocks == 0u && s_claim_ticks > 0u);

    CASE("The next bit-bang session owns the pins");
    CHECK(od_epd_shim_begin(0u, 0u, 0u, DC, RST, BUSY, CS, MOSI, SCK));
    CHECK(od_epd_shim_write(PIXELS, sizeof PIXELS));
    CHECK(od_epd_shim_next_plane());
    CHECK(od_epd_shim_write(PIXELS, sizeof PIXELS));
    CHECK(od_epd_shim_finish());
    od_epd_shim_sleep();
    CHECK(s_usart.EN == 0u && s_gpio.USARTROUTE[1].ROUTEEN == 0u);
    CHECK(s_sw_clocks == 8u * sizeof expected && s_cs_high);

    CASE("A raw session closed during the refresh its host has started: sleep comes after that");
    store_panel(40000u);
    CHECK(od_epd_shim_raw_begin(0u, 0u, DC, RST, BUSY, CS, MOSI, SCK, true));
    od_epd_shim_raw_cmd(0x20u, NULL, 0u);
    s_busy_ms = 25000u;
    s_sw_clocks = 0u;
    od_epd_shim_sleep();
    CHECK(s_busy_ms == 0u && s_sw_clocks == 8u * 2u);
    return OD_CHECK_REPORT("silabs_epd_fault");
}
