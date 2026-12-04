/* See display_it8951.h. The IT8951 runs its own waveforms, so this only moves commands and pixels.
 *
 * Every frame, 1-bit or 16-gray, streams straight into the controller row by row: there is no
 * framebuffer. Frames always load big-endian. On a mirrored panel (ED103TC2 on the E1003) each
 * row is reversed on the way out. On an unmirrored one (ED047TC1 on the M5Paper) gray rows go
 * as-is and every 1-bit byte is bit-reversed, because the IT8951 takes the leftmost pixel from
 * bit 0.
 *
 * THE CONTROLLER'S RECORD OF THE GLASS. Besides the image buffer (8 bpp, gray g stored as g << 4)
 * the controller keeps what the glass shows in a second w * h buffer just below it (g * 0x11, same
 * row order), which every refresh updates and every waveform but INIT and GC16 draws against.
 * Cutting the controller's supply loses it, which is after every refresh unless the keep-alive
 * window holds the rail (od_display_esp.cpp). The driver writes it back from host data: the old
 * plane of a 0x0076 partial, or a whole frame in the load-state drive mode. Its exact offset is
 * not documented, so the first full refresh finds it (state_calibrate) by looking for one row of
 * the frame just drawn; until then, or if no single offset matches, nothing writes it and the
 * waveforms that need it are replaced with GC16.
 */
#include "buzzer_control.h"
#include "display_it8951.h"
#include "native_setup.h"

#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "od_log.h"
#include "od_claim_mode.h"
#include "od_esp_gpio_range.h"

#define CMD_SYS_RUN      0x0001u
#define CMD_STANDBY      0x0002u
#define CMD_SLEEP        0x0003u
#define CMD_REG_RD       0x0010u
#define CMD_REG_WR       0x0011u
#define CMD_LD_IMG_AREA  0x0021u
#define CMD_LD_IMG_END   0x0022u
#define CMD_DPY_AREA     0x0034u
#define CMD_VCOM         0x0039u
#define CMD_TEMP         0x0040u
#define CMD_GET_DEV_INFO 0x0302u
#define CMD_MEM_BST_RD_T 0x0012u
#define CMD_MEM_BST_RD_S 0x0013u
#define CMD_MEM_BST_WR   0x0014u
#define CMD_MEM_BST_END  0x0015u

#define REG_I80CPCR 0x0004u
#define REG_LISAR   0x0208u
#define REG_UP1SR   0x1138u
#define REG_LUTAFSR 0x1224u
#define REG_BGVR    0x1250u

#define PRE_CMD   0x6000u
#define PRE_WRITE 0x0000u
#define PRE_READ  0x1000u

#define FMT_4BPP 2u
#define FMT_8BPP 3u
#define BIG_ENDIAN_LOAD 1u


#define SPI_PROBE_HZ 1000000
#define DPY_SETTLE_MS 50u
#define SPI_RUN_HZ   20000000
#define VCOM_MV      1500u
/* Used when no sensor reading is available. 22 C measured best of 14/22/30 on an ED103TC2. */
#define TEMP_DEFAULT_C 22
#define TEMP_MIN_C     0
#define TEMP_MAX_C     50
/* How far below img_buf - w * h the record of the glass may start; one burst moves at most
 * 4096 bytes (the bus's max_transfer_sz). */
#define STATE_GAP_MAX   32u
#define MEM_BURST_MAX   4096u
#define STATE_WHITE     0xFFu
#define HRDY_TIMEOUT_US 3000000
#define LUT_TIMEOUT_US  30000000


static int8_t s_mosi, s_miso, s_sclk, s_cs, s_busy, s_rst, s_en, s_ite_en;
static uint16_t s_w, s_h;
static bool s_gray16;            /* the depth of legacy frames and the boot screen */
static bool s_mirrored = true;
static uint16_t s_vcom_mv = VCOM_MV;   /* 0 = keep the controller's stored VCOM */

static spi_device_handle_t s_dev;
/* Register answers only. At SPI_RUN_HZ a register sometimes reads as the one accessed before it,
 * and UP1SR written back with such a value draws the frame under streaks. Memory bursts read
 * right at SPI_RUN_HZ. */
static spi_device_handle_t s_read_dev;
static bool s_bus_up;
static bool s_pins_refused;
static bool s_failed;
static bool s_hw_ready;
static bool s_running;
/* A wait ran out during the current frame: the refresh is reported failed and the controller
 * re-initialised before the next one. */
static bool s_timed_out;
/* The setup worker cannot tick main-loop claim state, serve the buzzer or retire on a failed idle
 * read. */
static bool s_setup_worker;
static bool s_setup_fault;
static bool s_draining;

/* Only the final DPY_AREA mode word can launch a waveform. From that
 * transfer until confirmed idle even a failed SPI result requires drain. */
static bool setup_aborted()
{
    return s_setup_worker && !s_draining &&
           (s_setup_fault || s_timed_out || native_setup_stopped());
}

static void transmit(spi_transaction_t *t, spi_device_handle_t dev = s_dev)
{
    if (setup_aborted()) return;
    if (spi_device_polling_transmit(dev, t) != ESP_OK && s_setup_worker) {
        s_setup_fault = true;
    }
}

static uint32_t s_img_buf;
static int s_temp_c = TEMP_DEFAULT_C;

/* One panel row, DMA-capable, sized for 16-gray (the wider of the two depths). A config write
 * changes the geometry without a reboot, so it grows when the width does. */
static uint8_t *s_row;
static size_t s_row_cap;

/* Two panel-width rows, DMA-capable: one memory row as read or written, one as expected. */
static uint8_t *s_wide;
static size_t s_wide_cap;

/* What the open stream fills: the image buffer (a frame to draw), the record of the glass (the
 * load-state mode), or a rectangle (an optional old plane to the record, the new plane to the
 * image buffer, both at 8 bpp). */
enum stream_kind { STREAM_IMAGE, STREAM_STATE, STREAM_PARTIAL };

/* -1 until state_calibrate finds the record's offset below img_buf - w * h; -2 when it cannot. */
static int s_state_gap = -1;
/* The record matches the glass: set by every whole-frame refresh and by a load-state frame,
 * cleared whenever the controller's supply goes off. */
static bool s_state_valid;
/* The image buffer holds what the glass shows, as an 8 bpp image: set by a completed 16-gray
 * whole-frame refresh (a 1-bit frame stays packed eight pixels to a byte) and by a completed
 * rectangle refresh that started from a valid buffer; cleared when a stream starts writing the
 * buffer and whenever the controller's supply goes off. s_img_was_valid is its value when the
 * open stream started. */
static bool s_img_valid;
static bool s_img_was_valid;
/* What the glass shows at 16 gray, rows as streamed (before mirroring), pitch gray_pitch(), so a
 * controller that lost its image buffer can be reloaded before a rectangle list. It lives in
 * ESP32 RAM and survives the controller's supply going off. 1872 x 1404 takes 1.3 MB, so it is
 * taken from PSRAM only: without PSRAM the allocation fails and the copy is never used. Valid
 * after a completed 16-gray whole-frame refresh and after a completed 16-gray rectangle refresh
 * that started valid; cleared when a stream starts writing the image buffer. s_copy_was_valid is
 * its value when the open stream started. */
static uint8_t *s_copy;
static bool s_copy_valid;
static bool s_copy_was_valid;
/* One non-uniform row of the frame being loaded, as sent, for state_calibrate. */
static uint8_t *s_cal;
static size_t s_cal_cap;
static bool s_cal_have;
static uint16_t s_cal_y;

/* The rectangle, in panel coordinates, and whether its stream starts with an old plane. */
static uint16_t s_px, s_py, s_pw, s_ph;
static bool s_rect_old;
/* The rectangles of a STREAM_PARTIAL stream ({x, y, w, h}; one unless od_it8951_rects_begin)
 * and which of them s_px..s_ph hold: the one whose rows arrive, or the one being drawn. */
static uint16_t s_rects[OD_IT8951_RECTS_MAX][4];
static uint8_t s_rect_n, s_rect_i;

/* The frame being loaded: its kind, depth, row pitch and progress. */
static uint8_t s_kind;
static bool s_streaming;
static bool s_stream_gray16;
static uint16_t s_pitch;
static uint32_t s_row_fill;
static uint32_t s_rows_sent;

static void cs(int level)
{
    gpio_set_level((gpio_num_t)s_cs, level);
}

static void panel_delay_ms(uint32_t ms)
{
    while (ms != 0u) {
        const uint32_t step = ms > 10u ? 10u : ms;
        vTaskDelay(pdMS_TO_TICKS(step));
        ms -= step;
        if (!s_setup_worker) {
            od_claim_mode_tick_wait();
            buzzerService();
        }
    }
}

static void wait_hrdy(void)
{
    const int64_t start = esp_timer_get_time();

    while (gpio_get_level((gpio_num_t)s_busy) == 0) {
        if (setup_aborted()) return;
        if (esp_timer_get_time() - start > HRDY_TIMEOUT_US) {
            od_log_warn("it8951: HRDY timeout");
            s_timed_out = true;
            if (s_draining) {
                while (gpio_get_level((gpio_num_t)s_busy) == 0) vTaskDelay(1);
            }
            return;
        }
        vTaskDelay(1);
        if (!s_setup_worker) {
            od_claim_mode_tick_wait();
            buzzerService();
        }
    }
}

static uint16_t xfer16(uint16_t v, spi_device_handle_t dev = s_dev)
{
    spi_transaction_t t = {};

    t.flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA;
    t.length = 16;
    t.rxlength = 16;
    t.tx_data[0] = (uint8_t)(v >> 8);
    t.tx_data[1] = (uint8_t)v;
    transmit(&t, dev);
    return (uint16_t)((t.rx_data[0] << 8) | t.rx_data[1]);
}

static void write_cmd(uint16_t cmd)
{
    cs(0);
    wait_hrdy();
    (void)xfer16(PRE_CMD);
    wait_hrdy();
    (void)xfer16(cmd);
    cs(1);
}

static void write_data(uint16_t v, bool launches_waveform = false)
{
    cs(0);
    wait_hrdy();
    (void)xfer16(PRE_WRITE);
    wait_hrdy();
    if (launches_waveform && s_setup_worker && !setup_aborted()) s_draining = true;
    (void)xfer16(v);
    cs(1);
}

static uint16_t read_data(void)
{
    uint16_t v;

    cs(0);
    wait_hrdy();
    (void)xfer16(PRE_READ, s_read_dev);
    (void)xfer16(0u, s_read_dev);
    wait_hrdy();
    v = xfer16(0u, s_read_dev);
    cs(1);
    return v;
}

static void read_words(uint16_t *buf, size_t n)
{
    cs(0);
    wait_hrdy();
    (void)xfer16(PRE_READ);
    wait_hrdy();
    (void)xfer16(0u);
    wait_hrdy();
    for (size_t i = 0u; i < n; i++) {
        buf[i] = xfer16(0u);
    }
    cs(1);
}

static void write_reg(uint16_t addr, uint16_t v)
{
    write_cmd(CMD_REG_WR);
    write_data(addr);
    write_data(v);
}

static uint16_t read_reg(uint16_t addr)
{
    write_cmd(CMD_REG_RD);
    write_data(addr);
    return read_data();
}

static void wait_lut(void)
{
    const int64_t start = esp_timer_get_time();

    /* A failed SPI read may look like an idle LUT. Preserve the failure but
     * keep the worker until a complete status transaction confirms idle. */
    if (s_draining) {
        bool failed = s_setup_fault;
        for (;;) {
            s_setup_fault = false;
            const uint16_t busy = read_reg(REG_LUTAFSR);
            failed |= s_setup_fault;
            if (!s_setup_fault && !busy) break;
            if (esp_timer_get_time() - start > LUT_TIMEOUT_US) s_timed_out = true;
            panel_delay_ms(10);
        }
        s_draining = false;
        s_setup_fault = failed;
        return;
    }
    while (!setup_aborted() && read_reg(REG_LUTAFSR) != 0u) {
        if (esp_timer_get_time() - start > LUT_TIMEOUT_US) {
            od_log_warn("it8951: LUT busy timeout");
            s_timed_out = true;
            return;
        }
        panel_delay_ms(100);
    }
}

static bool set_clock(spi_device_handle_t *handle, int hz)
{
    spi_device_interface_config_t dev = {};

    if (*handle != NULL) {
        (void)spi_bus_remove_device(*handle);
        *handle = NULL;
    }
    dev.clock_speed_hz = hz;
    dev.mode = 0;
    dev.spics_io_num = -1;
    dev.queue_size = 1;
    return spi_bus_add_device(SPI2_HOST, &dev, handle) == ESP_OK;
}

static bool bus_up(void)
{
    spi_bus_config_t bus = {};
    esp_err_t err;

    if (s_bus_up) {
        return true;
    }
    bus.mosi_io_num = s_mosi;
    bus.miso_io_num = s_miso;
    bus.sclk_io_num = s_sclk;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = 4096;
    err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return false;
    }
    s_bus_up = true;
    return true;
}

/* A negative pin is not wired (a 0xB3 controller description may leave EN/ITE_EN out). */
static void pin_level(int8_t pin, int level)
{
    if (pin >= 0) {
        gpio_set_level((gpio_num_t)pin, level);
    }
}

static void pin_out(int8_t pin, int level)
{
    if (pin < 0) {
        return;
    }
    gpio_reset_pin((gpio_num_t)pin);
    gpio_set_pull_mode((gpio_num_t)pin, GPIO_FLOATING);   /* the reset switches a pull-up on */
    gpio_set_direction((gpio_num_t)pin, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)pin, level);
}

static void set_running(bool on)
{
    if (on != s_running) {
        write_cmd(on ? CMD_SYS_RUN : CMD_STANDBY);
        s_running = on;
    }
}

static bool init_controller(void)
{
    uint16_t info[20] = {};

    pin_out(s_cs, 1);
    pin_out(s_rst, 1);
    pin_out(s_en, 0);
    pin_out(s_ite_en, 0);
    gpio_reset_pin((gpio_num_t)s_busy);
    gpio_set_direction((gpio_num_t)s_busy, GPIO_MODE_INPUT);
    if (!bus_up() || !set_clock(&s_dev, SPI_PROBE_HZ) || !set_clock(&s_read_dev, SPI_PROBE_HZ)) {
        return false;
    }
    panel_delay_ms(100);
    pin_level(s_en, 1);
    pin_level(s_ite_en, 1);
    panel_delay_ms(100);
    gpio_set_level((gpio_num_t)s_rst, 0);
    panel_delay_ms(10);
    gpio_set_level((gpio_num_t)s_rst, 1);
    panel_delay_ms(50);
    wait_hrdy();

    write_cmd(CMD_SYS_RUN);
    s_running = true;
    vTaskDelay(1);
    write_cmd(CMD_GET_DEV_INFO);
    read_words(info, 20u);
    if (info[0] == 0u || info[0] >= 10000u || info[1] == 0u || info[1] >= 10000u) {
        od_log_error("it8951: no device info (%u x %u)", info[0], info[1]);
        return false;
    }
    s_img_buf = ((uint32_t)info[3] << 16) | info[2];

    if (s_vcom_mv != 0u) {
        write_cmd(CMD_VCOM);
        write_data(0x0001u);
        write_data(s_vcom_mv);
    }
    write_reg(REG_I80CPCR, 0x0001u);
    return set_clock(&s_dev, SPI_RUN_HZ);
}

static uint16_t gray_pitch(void) { return (uint16_t)((s_w + 1u) / 2u); }
static uint16_t mono_pitch(void) { return (uint16_t)((s_w + 7u) / 8u); }

static bool grow(uint8_t **buf, size_t *cap, size_t need)
{
    if (*buf == NULL || *cap < need) {
        heap_caps_free(*buf);
        *buf = (uint8_t *)heap_caps_malloc(need, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        *cap = *buf != NULL ? need : 0u;
    }
    return *buf != NULL;
}

static bool ensure_row(void)
{
    return grow(&s_row, &s_row_cap, gray_pitch()) && grow(&s_wide, &s_wide_cap, 2u * s_w + 2u) &&
           grow(&s_cal, &s_cal_cap, gray_pitch());
}

/* A controller without its supply draws current through the lines that are still high: 23 mA on the
 * reTerminal E1003. After a failed init nothing else switches the supplies off: power_down() needs a
 * ready controller, and the callers only mark the hardware uninitialised. */
static void supplies_off(void)
{
    const bool switched = s_en >= 0 || s_ite_en >= 0;

    pin_level(s_en, 0);
    pin_level(s_ite_en, 0);
    pin_level(s_cs, switched ? 0 : 1);
    if (switched) {
        pin_level(s_rst, 0);
    }
}

static bool hw_ready(void)
{
    if (s_pins_refused) {
        return false;
    }
    if (!s_hw_ready) {
        s_state_valid = false;
        s_img_valid = false;
        s_failed = !init_controller() || !ensure_row();
        s_hw_ready = !s_failed;
    } else if (!ensure_row()) {
        s_failed = true;
        s_hw_ready = false;
    }
    if (s_failed) {
        supplies_off();
    }
    return s_hw_ready;
}

/* Raw pixel words; the caller holds CS low across the whole image. */
static void send_row_bytes(const uint8_t *p, size_t n)
{
    spi_transaction_t t = {};

    t.length = n * 8u;
    t.tx_buffer = p;
    transmit(&t);
}

/* Controller memory, n bytes (even, at most MEM_BURST_MAX) at an even address. Memory holds each
 * 16-bit word low byte first and the bus carries it high byte first; loads correct for that
 * through their big-endian flag, bursts do not, so both directions swap each byte pair. */
static void mem_burst(uint16_t cmd, uint32_t addr, uint32_t n)
{
    write_cmd(cmd);
    write_data((uint16_t)addr);
    write_data((uint16_t)(addr >> 16));
    write_data((uint16_t)(n / 2u));
    write_data((uint16_t)((n / 2u) >> 16));
}

static void swap_pairs(uint8_t *buf, uint32_t n)
{
    for (uint32_t i = 0u; i + 1u < n; i += 2u) {
        const uint8_t x = buf[i];

        buf[i] = buf[i + 1u];
        buf[i + 1u] = x;
    }
}

static void mem_read(uint32_t addr, uint8_t *buf, uint32_t n)
{
    spi_transaction_t t = {};

    mem_burst(CMD_MEM_BST_RD_T, addr, n);
    write_cmd(CMD_MEM_BST_RD_S);
    cs(0);
    wait_hrdy();
    (void)xfer16(PRE_READ);
    wait_hrdy();
    (void)xfer16(0u);
    wait_hrdy();
    t.length = n * 8u;
    t.rxlength = n * 8u;
    t.rx_buffer = buf;
    transmit(&t);
    cs(1);
    write_cmd(CMD_MEM_BST_END);
    swap_pairs(buf, n);
}

/* Swaps buf in place: it is the caller's scratch row. */
static void mem_write(uint32_t addr, uint8_t *buf, uint32_t n)
{
    spi_transaction_t t = {};

    swap_pairs(buf, n);
    mem_burst(CMD_MEM_BST_WR, addr, n);
    cs(0);
    wait_hrdy();
    (void)xfer16(PRE_WRITE);
    wait_hrdy();
    t.length = n * 8u;
    t.tx_buffer = buf;
    transmit(&t);
    cs(1);
    write_cmd(CMD_MEM_BST_END);
}

static uint32_t state_base(void)
{
    return s_img_buf - (uint32_t)s_w * s_h - (uint32_t)s_state_gap;
}

/* A row as sent to the image buffer (memory order: 16-gray high nibble first, 1-bit LSB first)
 * as the controller stores it, one byte per pixel of gray g * scale. */
static void expand_row(const uint8_t *row, bool gray16, uint8_t *out, uint8_t scale)
{
    for (uint32_t i = 0u; i < s_w; i++) {
        uint8_t g;

        if (gray16) {
            g = (i & 1u) != 0u ? (uint8_t)(row[i / 2u] & 0x0Fu) : (uint8_t)(row[i / 2u] >> 4);
        } else {
            g = ((row[i / 8u] >> (i & 7u)) & 1u) != 0u ? 15u : 0u;
        }
        out[i] = (uint8_t)(g * scale);
    }
}

/* After a whole-frame refresh the record holds that frame: look for the remembered row at each
 * offset below img_buf - w * h. Exactly one match fixes the offset; none means this controller
 * keeps its record elsewhere (or not at all), and the driver stops looking. */
static void state_calibrate(bool gray16)
{
    const uint32_t frame = (uint32_t)s_w * s_h;
    uint8_t *got = s_wide;
    uint8_t *want = s_wide + s_w + 2u;
    int found = -1;
    unsigned matches = 0u;
    uint32_t best_g = 0u, best_bad = UINT32_MAX, best_at = 0u;

    if (s_state_gap != -1 || !s_cal_have) {
        return;
    }
    /* Rows are moved in word bursts of at most MEM_BURST_MAX bytes from even addresses. */
    if (s_img_buf < frame + STATE_GAP_MAX || s_w + 2u > MEM_BURST_MAX || (s_w & 1u) != 0u) {
        s_state_gap = -2;
        return;
    }
    expand_row(s_cal, gray16, want, 0x11u);
    for (uint32_t g = 0u; g < STATE_GAP_MAX; g++) {
        const uint32_t addr = s_img_buf - frame - g + (uint32_t)s_cal_y * s_w;
        const uint32_t lead = addr & 1u;

        mem_read(addr - lead, got, ((s_w + lead + 1u) & ~1u));
        if (memcmp(got + lead, want, s_w) == 0) {
            found = (int)g;
            matches++;
        } else {
            uint32_t bad = 0u, at = 0u;

            for (uint32_t i = 0u; i < s_w; i++) {
                if (got[lead + i] != want[i] && bad++ == 0u) {
                    at = i;
                }
            }
            if (bad < best_bad) {
                best_bad = bad;
                best_g = g;
                best_at = at;
            }
        }
    }
    if (matches == 1u && (found & 1) == 0) {
        s_state_gap = found;
        od_log_info("it8951: record of the glass at img_buf - w*h - %d", found);
    } else if (matches == 0u || matches == 1u) {
        s_state_gap = -2;
        od_log_warn("it8951: no usable record of the glass found (%u matches, gap %d)",
                    matches, found);
        if (matches == 0u) {
            /* The nearest offset, for a controller whose record is laid out differently. */
            const uint32_t addr = s_img_buf - frame - best_g + (uint32_t)s_cal_y * s_w;
            const uint32_t at = best_at & ~7u;
            const uint32_t lead = addr & 1u;

            mem_read(addr - lead, got, ((s_w + lead + 1u) & ~1u));
            od_log_warn("it8951: nearest gap %u, row %u: %u of %u bytes differ from x %u",
                        (unsigned)best_g, (unsigned)s_cal_y, (unsigned)best_bad,
                        (unsigned)s_w, (unsigned)best_at);
            for (uint32_t k = 0u; k < 2u; k++) {
                const uint8_t *b = k == 0u ? got + lead + at : want + at;

                od_log_warn("it8951: %s @%u %02x%02x%02x%02x%02x%02x%02x%02x"
                            "%02x%02x%02x%02x%02x%02x%02x%02x", k == 0u ? "read" : "want",
                            (unsigned)at, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8],
                            b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
            }
        }
    }
}

static void load_begin(uint16_t fmt, uint16_t w, uint16_t h)
{
    set_running(true);
    wait_lut();
    write_reg(REG_LISAR + 2u, (uint16_t)(s_img_buf >> 16));
    write_reg(REG_LISAR, (uint16_t)s_img_buf);
    if (fmt == FMT_4BPP) {
        write_reg(REG_UP1SR + 2u, (uint16_t)(read_reg(REG_UP1SR + 2u) & ~(1u << 2)));
    }
    write_cmd(CMD_LD_IMG_AREA);
    write_data((uint16_t)((BIG_ENDIAN_LOAD << 8) | (fmt << 4)));
    write_data(0u);
    write_data(0u);
    write_data(w);
    write_data(h);
    cs(0);
    wait_hrdy();
    (void)xfer16(PRE_WRITE);
    wait_hrdy();
}

static void load_end(void)
{
    cs(1);
    write_cmd(CMD_LD_IMG_END);
}

/* A streamed 16-gray row as the controller loads it: reversed with each byte's nibbles swapped
 * on a mirrored panel, as-is otherwise. */
static void gray_row_order(uint8_t *row, uint32_t pitch)
{
    for (uint32_t a = 0u, b = pitch - 1u; s_mirrored && a <= b && b < pitch; a++, b--) {
        const uint8_t x = (uint8_t)((row[a] >> 4) | (row[a] << 4));

        row[a] = (uint8_t)((row[b] >> 4) | (row[b] << 4));
        row[b] = x;
        if (a == b) {
            break;
        }
    }
}

/* The whole image buffer from s_copy, loaded as a 16-gray frame is. */
static void copy_reload(void)
{
    const uint32_t pitch = gray_pitch();
    const int64_t start = esp_timer_get_time();

    load_begin(FMT_4BPP, s_w, s_h);
    for (uint32_t y = 0u; y < s_h; y++) {
        memcpy(s_row, s_copy + y * pitch, pitch);
        gray_row_order(s_row, pitch);
        send_row_bytes(s_row, pitch);
        if ((y & 7u) == 7u) {
            taskYIELD();
        }
    }
    load_end();
    od_log_info("it8951: image buffer reloaded from the copy of the glass in %u ms",
                (unsigned)((esp_timer_get_time() - start) / 1000));
}

static void display_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t mode)
{
    write_cmd(CMD_DPY_AREA);
    write_data(x);
    write_data(y);
    write_data(w);
    write_data(h);
    write_data(mode, true);
}

/* A rectangle row in wire order (1-bit: MSB the leftmost pixel, 1 white; 16-gray: high nibble
 * first) as the controller stores it, one byte per pixel, mirrored like every other row: gray g
 * is g << 4 in the image buffer and g * 0x11 in the record. */
static void expand_rect_row(const uint8_t *row, uint8_t *out, bool record)
{
    for (uint32_t gx = 0u; gx < s_pw; gx++) {
        uint8_t g;

        if (s_stream_gray16) {
            g = (gx & 1u) != 0u ? (uint8_t)(row[gx >> 1] & 0x0Fu) : (uint8_t)(row[gx >> 1] >> 4);
        } else {
            g = ((row[gx >> 3] >> (7u - (gx & 7u))) & 1u) != 0u ? 15u : 0u;
        }
        out[s_mirrored ? s_pw - 1u - gx : gx] = record ? (uint8_t)(g * 0x11u) : (uint8_t)(g << 4);
    }
}

static uint16_t rect_mem_x(void)
{
    return s_mirrored ? (uint16_t)(s_w - s_px - s_pw) : s_px;
}

static uint32_t stream_rows(void)
{
    return s_kind == STREAM_PARTIAL ? (s_rect_old ? 2u : 1u) * (uint32_t)s_ph : s_h;
}

static void rect_select(uint8_t i)
{
    s_rect_i = i;
    s_px = s_rects[i][0];
    s_py = s_rects[i][1];
    s_pw = s_rects[i][2];
    s_ph = s_rects[i][3];
}

/* s_px..s_ph become the bounding box of the stream's rectangles. */
static void rect_select_bounds(void)
{
    uint32_t x1 = 0u, y1 = 0u;

    s_px = s_py = UINT16_MAX;
    for (uint8_t i = 0u; i < s_rect_n; i++) {
        const uint16_t *r = s_rects[i];

        s_px = r[0] < s_px ? r[0] : s_px;
        s_py = r[1] < s_py ? r[1] : s_py;
        x1 = (uint32_t)r[0] + r[2] > x1 ? (uint32_t)r[0] + r[2] : x1;
        y1 = (uint32_t)r[1] + r[3] > y1 ? (uint32_t)r[1] + r[3] : y1;
    }
    s_pw = (uint16_t)(x1 - s_px);
    s_ph = (uint16_t)(y1 - s_py);
}

static uint16_t rect_pitch(uint16_t w)
{
    return (uint16_t)(s_stream_gray16 ? w / 2u : w / 8u);
}

/* Bytes the open stream still takes: the rest of this rectangle or frame, then the rectangles
 * after it. */
static uint32_t stream_left(void)
{
    uint32_t n = (stream_rows() - s_rows_sent) * s_pitch - s_row_fill;

    for (uint32_t i = s_rect_i + 1u; s_kind == STREAM_PARTIAL && i < s_rect_n; i++) {
        n += (uint32_t)s_rects[i][3] * rect_pitch(s_rects[i][2]);
    }
    return n;
}

/* Waveforms are chosen by temperature, so this is sent before every refresh. */
static void apply_temperature(void)
{
    write_cmd(CMD_TEMP);
    write_data(0x0001u);
    write_data((uint16_t)s_temp_c);
}

/* Mirrored (ED103TC2): the row is reversed, nibble pairs swapped for 16-gray. Unmirrored
 * (ED047TC1): 16-gray goes as-is and each 1-bit byte is bit-reversed, because the IT8951 takes
 * the leftmost pixel from bit 0. */
static void flush_row(void)
{
    if (s_kind == STREAM_PARTIAL) {
        const bool old = s_rect_old && s_rows_sent < s_ph;
        const uint32_t y = s_py + (s_rect_old && !old ? s_rows_sent - s_ph : s_rows_sent);

        if (!old && s_stream_gray16 && s_copy != NULL) {
            memcpy(s_copy + y * gray_pitch() + s_px / 2u, s_row, s_pw / 2u);
        }
        if (!old || s_state_gap >= 0) {
            expand_rect_row(s_row, s_wide, old);
            mem_write((old ? state_base() : s_img_buf) + y * s_w + rect_mem_x(), s_wide, s_pw);
        }
        s_rows_sent++;
        s_row_fill = 0u;
        if (s_rows_sent == stream_rows() && s_rect_i + 1u < s_rect_n) {
            rect_select((uint8_t)(s_rect_i + 1u));
            s_pitch = rect_pitch(s_pw);
            s_rows_sent = 0u;
        }
        return;
    }
    if (s_kind == STREAM_IMAGE && s_stream_gray16 && s_copy != NULL) {
        memcpy(s_copy + s_rows_sent * gray_pitch(), s_row, s_pitch);
    }
    if (s_stream_gray16) {
        gray_row_order(s_row, s_pitch);
    } else if (s_mirrored) {
        for (uint32_t a = 0u, b = s_pitch - 1u; a < b; a++, b--) {
            const uint8_t x = s_row[a];

            s_row[a] = s_row[b];
            s_row[b] = x;
        }
    } else {
        for (uint32_t i = 0u; i < s_pitch; i++) {
            uint8_t v = s_row[i];

            v = (uint8_t)((v >> 4) | (v << 4));
            v = (uint8_t)(((v & 0xCCu) >> 2) | ((v & 0x33u) << 2));
            s_row[i] = (uint8_t)(((v & 0xAAu) >> 1) | ((v & 0x55u) << 1));
        }
    }
    if (s_kind == STREAM_STATE) {
        expand_row(s_row, s_stream_gray16, s_wide, 0x11u);
        mem_write(state_base() + s_rows_sent * s_w, s_wide, s_w);
    } else {
        if (!s_setup_worker && !s_cal_have && s_state_gap == -1) {
            for (uint32_t i = 1u; i < s_pitch; i++) {
                if (s_row[i] != s_row[0]) {
                    memcpy(s_cal, s_row, s_pitch);
                    s_cal_y = (uint16_t)s_rows_sent;
                    s_cal_have = true;
                    break;
                }
            }
        }
        send_row_bytes(s_row, s_pitch);
    }
    s_rows_sent++;
    s_row_fill = 0u;
    if ((s_rows_sent & 7u) == 0u) {
        taskYIELD();
    }
}

/* Rows the stream did not deliver load white: 0xFF is white at both depths. */
static void stream_close(void)
{
    if (s_streaming && s_kind != STREAM_PARTIAL) {
        if (s_row_fill > 0u) {
            memset(s_row + s_row_fill, 0xFF, s_pitch - s_row_fill);
            flush_row();
        }
        while (s_rows_sent < s_h) {
            if (s_kind == STREAM_STATE) {
                memset(s_wide, STATE_WHITE, s_w);
                mem_write(state_base() + s_rows_sent * s_w, s_wide, s_w);
            } else {
                memset(s_row, 0xFF, s_pitch);
                if (s_stream_gray16 && s_copy != NULL) {
                    memset(s_copy + s_rows_sent * gray_pitch(), 0xFF, s_pitch);
                }
                send_row_bytes(s_row, s_pitch);
            }
            s_rows_sent++;
        }
        if (s_kind == STREAM_IMAGE) {
            load_end();
        }
    }
    s_streaming = false;
    s_row_fill = 0u;
}

/* 1-bit loads as 8bpp at a width of s_w / 8, one byte carrying eight pixels; the 1bpp bit in
 * UP1SR, set before the refresh, makes the controller read it that way. */
static void stream_open(uint8_t kind, bool gray16)
{
    stream_close();
    if (!s_setup_worker) s_timed_out = false;
    s_kind = kind;
    s_stream_gray16 = gray16;
    s_cal_have = false;
    s_img_was_valid = s_img_valid;
    s_copy_was_valid = s_copy_valid;
    if (kind != STREAM_STATE) {
        s_img_valid = false;
        s_copy_valid = false;
    }
    if (kind == STREAM_IMAGE && gray16 && s_copy == NULL) {
        s_copy = (uint8_t *)heap_caps_malloc((size_t)gray_pitch() * s_h, MALLOC_CAP_SPIRAM);
    }
    /* Only a list gains from a valid image buffer (rect_refresh). */
    if (kind == STREAM_PARTIAL && gray16 && s_rect_n > 1u && !s_img_was_valid &&
        s_copy_was_valid) {
        copy_reload();
        s_img_was_valid = !s_timed_out;
    }
    if (kind == STREAM_PARTIAL) {
        s_pitch = rect_pitch(s_pw);
        set_running(true);
        wait_lut();
    } else {
        s_pitch = gray16 ? gray_pitch() : mono_pitch();
        if (kind == STREAM_IMAGE) {
            load_begin(gray16 ? FMT_4BPP : FMT_8BPP, gray16 ? s_w : (uint16_t)(s_w / 8u), s_h);
        } else {
            set_running(true);
            wait_lut();
        }
    }
    s_rows_sent = 0u;
    s_row_fill = 0u;
    s_streaming = true;
}

static void stream_append(const uint8_t *data, uint32_t len)
{
    while (len > 0u && s_rows_sent < stream_rows()) {
        uint32_t n = s_pitch - s_row_fill;

        if (n > len) {
            n = len;
        }
        memcpy(s_row + s_row_fill, data, n);
        s_row_fill += n;
        data += n;
        len -= n;
        if (s_row_fill == s_pitch) {
            flush_row();
        }
    }
}

/* The streamed rectangle, refreshed alone. The record under it follows the glass, so its
 * validity is unchanged. */
/* Draws the loaded image in the rectangle with `waveform`, then with `then` unless it is
 * OD_IT8951_WAVE_NONE: the image buffer still holds the frame. */
static void draw_area(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t waveform,
                      uint8_t then)
{
    if (s_setup_worker && (s_timed_out || s_setup_fault || native_setup_stopped())) {
        s_setup_fault = true;
        return;
    }
    display_rect(x, y, w, h, waveform);
    wait_hrdy();
    wait_lut();
    if (then != OD_IT8951_WAVE_NONE && !s_timed_out) {
        display_rect(x, y, w, h, then);
        wait_hrdy();
        wait_lut();
    }
}

/* draw_area as the first DPY_AREA after a load: it waits for HRDY and DPY_SETTLE_MS more, because
 * issued straight after the load and the TEMP command it can draw noise or nothing on the
 * E1003's controller. */
static void draw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t waveform,
                      uint8_t then)
{
    wait_hrdy();
    panel_delay_ms(DPY_SETTLE_MS);
    draw_area(x, y, w, h, waveform, then);
}

/* Each rectangle of the stream, in table order; only the first follows the load directly. The
 * controller runs one DPY_AREA after another, so when the rest of the image buffer holds the
 * glass, several rectangles are drawn as one DPY_AREA over their bounding box instead. */
static bool rect_refresh(uint8_t waveform, uint8_t then)
{
    if (!s_streaming || s_kind != STREAM_PARTIAL || s_row_fill != 0u ||
        s_rows_sent != stream_rows()) {
        return false;
    }
    s_streaming = false;
    /* The rectangle sits in the image buffer at 8 bpp: the 1-bit read mode must be off. */
    write_reg(REG_UP1SR + 2u, (uint16_t)(read_reg(REG_UP1SR + 2u) & ~(1u << 2)));
    apply_temperature();
    if (s_img_was_valid && s_rect_n > 1u) {
        rect_select_bounds();
        draw_rect(rect_mem_x(), s_py, s_pw, s_ph, waveform, then);
    } else {
        for (uint8_t i = 0u; i < s_rect_n && !s_timed_out && !s_setup_fault; i++) {
            rect_select(i);
            if (i == 0u) {
                draw_rect(rect_mem_x(), s_py, s_pw, s_ph, waveform, then);
            } else {
                draw_area(rect_mem_x(), s_py, s_pw, s_ph, waveform, then);
            }
        }
    }
    s_img_valid = s_img_was_valid && !s_timed_out && !s_setup_fault;
    s_copy_valid = s_copy_was_valid && s_stream_gray16 && !s_timed_out && !s_setup_fault;
    return !s_timed_out;
}

static void refresh(uint8_t waveform, uint8_t then)
{
    const bool gray16 = s_stream_gray16;

    if (s_streaming && s_kind == STREAM_PARTIAL) {
        (void)rect_refresh(waveform, then);
        return;
    }
    if (!s_streaming || s_kind != STREAM_IMAGE) {
        return;
    }
    stream_close();
    if (!gray16) {
        write_reg(REG_UP1SR + 2u, (uint16_t)(read_reg(REG_UP1SR + 2u) | (1u << 2)));
        write_reg(REG_BGVR, 0x00FFu);
    }
    apply_temperature();
    draw_rect(0u, 0u, s_w, s_h, waveform, then);
    if (!s_timed_out && !s_setup_fault) {
        s_img_valid = gray16;
        s_copy_valid = gray16 && s_copy != NULL;
        s_state_valid = true;
        if (!s_setup_worker) state_calibrate(gray16);
    }
}

extern "C" void od_it8951_set_panel(int mosi, int miso, int sclk, int cs_pin,
                                    int busy, int rst, int en, int ite_en,
                                    uint16_t width, uint16_t height, bool gray16)
{
    s_pins_refused = !od_esp_gpio_in_range(mosi) || !od_esp_gpio_in_range(miso) ||
                     !od_esp_gpio_in_range(sclk) || !od_esp_gpio_in_range(cs_pin) ||
                     !od_esp_gpio_in_range(busy) || !od_esp_gpio_in_range(rst);
    if (s_pins_refused) {
        od_it8951_sleep();
        od_it8951_mark_hw_deinitialized();
        s_failed = true;
        od_log_warn("it8951: unusable GPIO in panel wiring");
        return;
    }
    s_mosi = mosi;
    s_miso = miso;
    s_sclk = sclk;
    s_cs = cs_pin;
    s_busy = busy;
    s_rst = rst;
    s_en = od_esp_gpio_in_range(en) ? en : -1;
    s_ite_en = od_esp_gpio_in_range(ite_en) ? ite_en : -1;
    if (width != s_w || height != s_h) {
        /* A stream opened for the old geometry cannot be finished with the new one, and the
         * record's offset was found for the old one. */
        s_streaming = false;
        s_row_fill = 0u;
        s_state_gap = -1;
        s_state_valid = false;
        s_img_valid = false;
        s_copy_valid = false;
        heap_caps_free(s_copy);
        s_copy = NULL;
    }
    s_w = width;
    s_h = height;
    s_gray16 = gray16;
}

extern "C" void od_it8951_set_layout(bool mirrored, uint16_t vcom_mv)
{
    s_mirrored = mirrored;
    s_vcom_mv = vcom_mv;
}

extern "C" void od_it8951_set_temperature(bool valid, int temp_c)
{
    int t = valid ? temp_c : TEMP_DEFAULT_C;

    if (t < TEMP_MIN_C) {
        t = TEMP_MIN_C;
    } else if (t > TEMP_MAX_C) {
        t = TEMP_MAX_C;
    }
    s_temp_c = t;
    od_log_info("it8951: refresh at %d C (%s)", t, valid ? "sensor" : "default");
}

extern "C" bool od_it8951_init_failed(void) { return s_failed; }

extern "C" bool od_it8951_accepts(bool gray16, uint8_t waveform)
{
    return !s_pins_refused && waveform <= OD_IT8951_WAVE_MAX && (gray16 || (s_w % 8u) == 0u);
}

extern "C" void od_it8951_epaper_begin(void)
{
    s_hw_ready = false;
    (void)hw_ready();
}

static void power_down(void);

extern "C" bool od_it8951_wait_refresh(int timeout_sec)
{
    (void)timeout_sec;
    if (s_timed_out) {
        power_down();
        return false;
    }
    return !s_failed;
}

static void power_down(void)
{
    if (!s_hw_ready) {
        return;
    }
    stream_close();
    set_running(false);
    write_cmd(CMD_SLEEP);
    supplies_off();
    s_hw_ready = false;
    s_state_valid = false;
    s_img_valid = false;
}

extern "C" void od_it8951_sleep(void) { power_down(); }

extern "C" bool od_it8951_stream_begin(bool gray16)
{
    if (!hw_ready()) {
        return false;
    }
    if (!od_it8951_accepts(gray16, 0u)) {
        od_log_error("it8951: 1-bit needs a width that is a multiple of 8 (%u)", (unsigned)s_w);
        return false;
    }
    stream_open(STREAM_IMAGE, gray16);
    return true;
}

extern "C" bool od_it8951_stream_write(const uint8_t *data, uint32_t len)
{
    if (data == NULL || len == 0u) {
        return true;
    }
    if (!s_hw_ready || !s_streaming || len > stream_left()) {
        return false;
    }
    stream_append(data, len);
    return true;
}

extern "C" void od_it8951_refresh(uint8_t waveform)
{
    od_it8951_refresh_then(waveform, OD_IT8951_WAVE_NONE);
}

extern "C" void od_it8951_refresh_then(uint8_t waveform, uint8_t then)
{
    if (s_hw_ready) {
        refresh(waveform, then);
    }
}

extern "C" void od_it8951_boot_write_row(uint16_t y, const uint8_t *row, unsigned pitch)
{
    const unsigned need = s_gray16 ? gray_pitch() : mono_pitch();

    if (setup_aborted() || !s_hw_ready || row == NULL || pitch < need || y >= s_h) {
        return;
    }
    /* The renderer emits every row once, top to bottom. */
    if (!s_streaming) {
        if (y != 0u || !od_it8951_stream_begin(s_gray16)) {
            return;
        }
    }
    if (y == s_rows_sent && s_row_fill == 0u) {
        stream_append(row, need);
    }
}

extern "C" void od_it8951_setup_worker(bool active)
{
    if (!active && s_hw_ready && (s_streaming || setup_aborted())) {
        /* Polling SPI has returned. Reset discards a partial LD_IMG_AREA
         * without clocking padding or relying on a responsive controller. */
        cs(1);
        pin_level(s_rst, 0);
        supplies_off();
        od_it8951_mark_hw_deinitialized();
    }
    s_setup_worker = active;
    s_setup_fault = false;
    if (active) s_timed_out = false;
}

extern "C" bool od_it8951_setup_refresh(void)
{
    if (!s_hw_ready || s_setup_fault || s_timed_out || !s_streaming || s_kind != STREAM_IMAGE ||
        s_rows_sent != s_h || s_row_fill != 0u) return false;
    od_it8951_full_update();
    if (!s_timed_out && !s_setup_fault) return true;

    s_state_valid = false;
    return false;
}

extern "C" void od_it8951_full_update(void)
{
    od_it8951_refresh(OD_IT8951_WAVE_GC16);
}

extern "C" void od_it8951_mark_hw_deinitialized(void)
{
    s_hw_ready = false;
    s_streaming = false;
    s_running = false;
    s_state_valid = false;
    s_img_valid = false;
}

extern "C" bool od_it8951_state_known(void) { return s_state_gap >= 0; }

extern "C" bool od_it8951_state_valid(void) { return s_hw_ready && s_state_valid; }

extern "C" bool od_it8951_state_begin(bool gray16)
{
    if (!hw_ready() || s_state_gap < 0 || !od_it8951_accepts(gray16, 0u)) {
        return false;
    }
    stream_open(STREAM_STATE, gray16);
    return true;
}

extern "C" bool od_it8951_state_commit(void)
{
    if (!s_hw_ready || !s_streaming || s_kind != STREAM_STATE) {
        return false;
    }
    stream_close();
    s_state_valid = !s_timed_out;
    return s_state_valid;
}

/* Memory bursts move 16-bit words, so the rectangle's memory columns must be even: x and w
 * multiples of the depth's pixels per byte, and even (mirroring keeps that on an even panel). */
static bool rect_ok(const uint16_t r[4], bool gray16)
{
    const uint16_t align = gray16 ? 2u : 8u;
    const uint16_t x = r[0], y = r[1], w = r[2], h = r[3];

    return w != 0u && h != 0u && (x % align) == 0u && (w % align) == 0u &&
           (uint32_t)x + w <= s_w && (uint32_t)y + h <= s_h &&
           !(s_mirrored && ((s_w - x - w) & 1u) != 0u);
}

extern "C" bool od_it8951_rect_begin(uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool gray16,
                                     bool with_old)
{
    const uint16_t r[4] = { x, y, w, h };

    if (!rect_ok(r, gray16) || !hw_ready()) {
        return false;
    }
    memcpy(s_rects[0], r, sizeof r);
    s_rect_n = 1u;
    rect_select(0u);
    s_rect_old = with_old;
    stream_open(STREAM_PARTIAL, gray16);
    return true;
}

extern "C" bool od_it8951_rects_begin(const uint16_t (*rects)[4], uint8_t count, bool gray16)
{
    if (rects == NULL || count == 0u || count > OD_IT8951_RECTS_MAX) {
        return false;
    }
    for (uint8_t i = 0u; i < count; i++) {
        if (!rect_ok(rects[i], gray16)) {
            return false;
        }
    }
    if (!hw_ready()) {
        return false;
    }
    memcpy(s_rects, rects, (size_t)count * sizeof rects[0]);
    s_rect_n = count;
    rect_select(0u);
    s_rect_old = false;
    stream_open(STREAM_PARTIAL, gray16);
    return true;
}

extern "C" bool od_it8951_partial_begin(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    return od_it8951_rect_begin(x, y, w, h, false, true);
}

extern "C" bool od_it8951_partial_refresh(void)
{
    return s_hw_ready &&
           rect_refresh(s_state_gap >= 0 ? OD_IT8951_WAVE_DU : OD_IT8951_WAVE_GC16,
                        OD_IT8951_WAVE_NONE);
}

extern "C" void od_it8951_release_bus(void)
{
    if (s_dev != NULL) {
        (void)spi_bus_remove_device(s_dev);
        s_dev = NULL;
    }
    if (s_read_dev != NULL) {
        (void)spi_bus_remove_device(s_read_dev);
        s_read_dev = NULL;
    }
    if (s_bus_up) {
        (void)spi_bus_free(SPI2_HOST);
        s_bus_up = false;
    }
}
