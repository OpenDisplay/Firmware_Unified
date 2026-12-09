/* See fake_esp32.h. */
#include "fake_esp32.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/task.h"

#include <stdlib.h>
#include <string.h>

#define GUARD 64u
#define GUARD_BYTE 0xA5u
#define MAX_BLOCKS 64u
#define MAX_PINS 64

uint16_t fake_esp32_rx_word;
int fake_esp32_input_level = 1;

static int s_pin[MAX_PINS];
static bool s_pins_init;
static int64_t s_now_us;
static bool s_it_on;

static struct { uint8_t *p; size_t n; } s_blk[MAX_BLOCKS];

static void pins_init(void)
{
    if (!s_pins_init) {
        for (int i = 0; i < MAX_PINS; i++) {
            s_pin[i] = -1;
        }
        s_pins_init = true;
    }
}

int fake_esp32_pin_level(int pin)
{
    pins_init();
    return pin >= 0 && pin < MAX_PINS ? s_pin[pin] : -1;
}

void fake_esp32_reset(void)
{
    s_pins_init = false;
    pins_init();
    fake_esp32_input_level = 1;
    fake_esp32_rx_word = 0u;
    fake_esp32_no_psram = false;
    fake_esp32_log_clear();
    s_it_on = false;
}

void fake_esp32_log_clear(void)
{
    fake_esp32_bulk_bytes = 0u;
    fake_esp32_word_count = 0u;
}

int fake_esp32_last_dpy_mode(void)
{
    const uint32_t n = fake_esp32_word_count < FAKE_ESP32_WORDS_MAX ? fake_esp32_word_count
                                                                     : FAKE_ESP32_WORDS_MAX;
    for (uint32_t i = n; i >= 12u; i--) {
        const uint32_t k = i - 12u;

        if (fake_esp32_words[k] == 0x6000u && fake_esp32_words[k + 1u] == 0x0034u) {
            return fake_esp32_words[k + 11u];
        }
    }
    return -1;
}

/* ------------------------------------------------------------------------- IT8951 model -- */

#define IT_MEM_SIZE (1u << 20)
#define IT_PIX_MAX  (1u << 16)


static int s_it_cs = -1, s_it_en = -1;
static uint16_t s_it_w, s_it_h;
static uint32_t s_it_img, s_it_gap;
static uint8_t s_it_mem[IT_MEM_SIZE];
static uint8_t s_it_glass[IT_PIX_MAX];
static uint32_t s_it_seed = 1u;
unsigned fake_it8951_ghosts, fake_it8951_refreshes, fake_it8951_oob;

static unsigned s_it_word;            /* words since CS went low */
static uint16_t s_it_pre;
static uint16_t s_it_cmd;
static uint16_t s_it_args[8];
static unsigned s_it_nargs, s_it_want;
static uint16_t s_it_rdq[24];
static unsigned s_it_rdn, s_it_rdi;
static uint16_t s_it_regs[0x2000];
static bool s_it_loading;
static uint16_t s_it_lfmt, s_it_lx, s_it_ly, s_it_lw, s_it_lh;
static uint32_t s_it_lpos;            /* pixels loaded */
static uint32_t s_it_bst_addr, s_it_bst_left;
static bool s_it_bst_wr, s_it_bst_rd;

static void it_noise(void)
{
    for (uint32_t i = 0u; i < IT_MEM_SIZE; i++) {
        s_it_seed = s_it_seed * 1103515245u + 12345u;
        s_it_mem[i] = (uint8_t)(s_it_seed >> 16);
    }
}

void fake_it8951_enable(int cs_pin, int en_pin, uint16_t w, uint16_t h, uint32_t img_buf,
                        uint32_t gap)
{
    s_it_on = true;
    s_it_cs = cs_pin;
    s_it_en = en_pin;
    s_it_w = w;
    s_it_h = h;
    s_it_img = img_buf;
    s_it_gap = gap;
    memset(s_it_regs, 0, sizeof s_it_regs);
    memset(s_it_glass, 0xFF, sizeof s_it_glass);
    s_it_loading = s_it_bst_wr = s_it_bst_rd = false;
    s_it_want = s_it_nargs = s_it_rdn = s_it_rdi = 0u;
    fake_it8951_ghosts = fake_it8951_refreshes = fake_it8951_oob = 0u;
    it_noise();
}

void fake_it8951_disable(void) { s_it_on = false; }

uint8_t *fake_it8951_mem(uint32_t addr)
{
    return addr < IT_MEM_SIZE ? &s_it_mem[addr] : NULL;
}

uint8_t fake_it8951_glass(uint16_t x, uint16_t y) { return s_it_glass[(uint32_t)y * s_it_w + x]; }

static void it_store(uint32_t addr, uint8_t v)
{
    if (addr < IT_MEM_SIZE) {
        s_it_mem[addr] = v;
    } else {
        fake_it8951_oob++;
    }
}

static uint8_t it_fetch(uint32_t addr)
{
    if (addr < IT_MEM_SIZE) {
        return s_it_mem[addr];
    }
    fake_it8951_oob++;
    return 0u;
}

static uint32_t it_lisar(void)
{
    return ((uint32_t)s_it_regs[(0x0208u + 2u) / 2u] << 16) | s_it_regs[0x0208u / 2u];
}

static void it_load_byte(uint8_t b)
{
    const unsigned per = s_it_lfmt == 2u ? 2u : 1u;

    for (unsigned k = 0u; k < per; k++) {
        const uint32_t col = s_it_lpos % s_it_lw, row = s_it_lpos / s_it_lw;
        uint8_t v;

        if (row >= s_it_lh) {
            fake_it8951_oob++;
            return;
        }
        v = per == 2u ? (uint8_t)((k == 0u ? (b >> 4) : (b & 0x0Fu)) << 4) : b;
        it_store(it_lisar() + (s_it_ly + row) * (uint32_t)s_it_w + s_it_lx + col, v);
        s_it_lpos++;
    }
}

static void it_display(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t mode)
{
    const bool one_bit = (s_it_regs[(0x1138u + 2u) / 2u] & (1u << 2)) != 0u;
    const uint32_t state = s_it_img - (uint32_t)s_it_w * s_it_h - s_it_gap;
    const bool needs_state = mode != 0u && mode != 2u;
    bool ghost = false;

    fake_it8951_refreshes++;
    for (uint32_t r = y; r < (uint32_t)y + h && r < s_it_h; r++) {
        for (uint32_t c = x; c < (uint32_t)x + w && c < s_it_w; c++) {
            const uint32_t i = r * s_it_w + c;
            uint8_t g;

            if (one_bit) {
                g = ((it_fetch(s_it_img + r * s_it_w + c / 8u) >> (c & 7u)) & 1u) ? 15u : 0u;
            } else {
                g = (uint8_t)(it_fetch(s_it_img + i) >> 4);
            }
            if (needs_state && it_fetch(state + i) != s_it_glass[i]) {
                ghost = true;
            }
            s_it_glass[i] = (uint8_t)(g * 0x11u);
            it_store(state + i, (uint8_t)(g * 0x11u));
        }
    }
    fake_it8951_ghosts += ghost;
}

static void it_command_done(void)
{
    const uint16_t *a = s_it_args;

    switch (s_it_cmd) {
    case 0x0010u:                                       /* REG_RD */
        s_it_rdq[0] = s_it_regs[(a[0] / 2u) % 0x2000u];
        s_it_rdn = 1u;
        s_it_rdi = 0u;
        break;
    case 0x0011u:                                       /* REG_WR */
        s_it_regs[(a[0] / 2u) % 0x2000u] = a[1];
        break;
    case 0x0021u:                                       /* LD_IMG_AREA */
        s_it_lfmt = (uint16_t)((a[0] >> 4) & 3u);
        s_it_lx = a[1];
        s_it_ly = a[2];
        s_it_lw = a[3];
        s_it_lh = a[4];
        s_it_lpos = 0u;
        s_it_loading = true;
        break;
    case 0x0034u:                                       /* DPY_AREA */
        it_display(a[0], a[1], a[2], a[3], a[4]);
        break;
    case 0x0012u:                                       /* MEM_BST_RD_T */
    case 0x0014u:                                       /* MEM_BST_WR */
        s_it_bst_addr = ((uint32_t)a[1] << 16) | a[0];
        s_it_bst_left = (((uint32_t)a[3] << 16) | a[2]) * 2u;
        s_it_bst_wr = s_it_cmd == 0x0014u;
        break;
    default:
        break;
    }
}

static void it_command(uint16_t cmd)
{
    s_it_cmd = cmd;
    s_it_nargs = 0u;
    switch (cmd) {
    case 0x0010u: s_it_want = 1u; break;
    case 0x0011u: case 0x0039u: case 0x0040u: s_it_want = 2u; break;
    case 0x0012u: case 0x0014u: s_it_want = 4u; break;
    case 0x0021u: case 0x0034u: s_it_want = 5u; break;
    case 0x0013u: s_it_want = 0u; s_it_bst_rd = true; break;
    case 0x0015u: s_it_want = 0u; s_it_bst_rd = s_it_bst_wr = false; break;
    case 0x0022u: s_it_want = 0u; s_it_loading = false; break;
    case 0x0302u: {                                     /* GET_DEV_INFO */
        memset(s_it_rdq, 0, sizeof s_it_rdq);
        s_it_rdq[0] = s_it_w;
        s_it_rdq[1] = s_it_h;
        s_it_rdq[2] = (uint16_t)s_it_img;
        s_it_rdq[3] = (uint16_t)(s_it_img >> 16);
        s_it_rdn = 20u;
        s_it_rdi = 0u;
        s_it_want = 0u;
        break;
    }
    default: s_it_want = 0u; break;
    }
    if (s_it_want == 0u) {
        it_command_done();
    }
}

static uint16_t it_word(uint16_t w)
{
    const unsigned i = s_it_word++;

    if (i == 0u) {
        s_it_pre = w;
        return 0u;
    }
    if (s_it_pre == 0x6000u) {
        if (i == 1u) {
            it_command(w);
        }
    } else if (s_it_pre == 0x0000u) {
        if (s_it_loading) {
            it_load_byte((uint8_t)(w >> 8));
            it_load_byte((uint8_t)w);
        } else if (s_it_nargs < s_it_want) {
            s_it_args[s_it_nargs++] = w;
            if (s_it_nargs == s_it_want) {
                it_command_done();
            }
        }
    } else if (s_it_pre == 0x1000u && i >= 2u) {
        return s_it_rdi < s_it_rdn ? s_it_rdq[s_it_rdi++] : 0u;
    }
    return 0u;
}

static void it_bulk_tx(const uint8_t *b, uint32_t n)
{
    for (uint32_t k = 0u; k < n; k++) {
        if (s_it_pre != 0x0000u) {
            fake_it8951_oob++;
        } else if (s_it_loading) {
            it_load_byte(b[k]);
        } else if (s_it_bst_wr && s_it_bst_left > 0u) {
            it_store(s_it_bst_addr++ ^ 1u, b[k]);   /* word high byte first */
            s_it_bst_left--;
        } else {
            fake_it8951_oob++;
        }
    }
}

static void it_bulk_rx(uint8_t *b, uint32_t n)
{
    for (uint32_t k = 0u; k < n; k++) {
        if (s_it_pre == 0x1000u && s_it_bst_rd && s_it_bst_left > 0u) {
            b[k] = it_fetch(s_it_bst_addr++ ^ 1u);
            s_it_bst_left--;
        } else {
            b[k] = 0u;
            fake_it8951_oob++;
        }
    }
}

esp_err_t gpio_reset_pin(gpio_num_t pin) { (void)pin; return ESP_OK; }
esp_err_t gpio_set_direction(gpio_num_t pin, gpio_mode_t mode) { (void)pin; (void)mode; return ESP_OK; }

esp_err_t gpio_set_level(gpio_num_t pin, uint32_t level)
{
    pins_init();
    if (pin >= 0 && pin < MAX_PINS) {
        s_pin[pin] = level ? 1 : 0;
    }
    if (s_it_on && pin == s_it_cs && level == 0u) {
        s_it_word = 0u;
    }
    if (s_it_on && pin == s_it_en && level == 0u) {
        it_noise();
    }
    return ESP_OK;
}

int gpio_get_level(gpio_num_t pin) { (void)pin; return fake_esp32_input_level; }

static int s_dev_token;

esp_err_t spi_bus_initialize(spi_host_device_t h, const spi_bus_config_t *c, int d)
{
    (void)h; (void)c; (void)d;
    return ESP_OK;
}
esp_err_t spi_bus_free(spi_host_device_t h) { (void)h; return ESP_OK; }

esp_err_t spi_bus_add_device(spi_host_device_t h, const spi_device_interface_config_t *c,
                             spi_device_handle_t *out)
{
    (void)h; (void)c;
    *out = (spi_device_handle_t)&s_dev_token;
    return ESP_OK;
}
esp_err_t spi_bus_remove_device(spi_device_handle_t d) { (void)d; return ESP_OK; }

uint32_t fake_esp32_bulk_bytes;
uint8_t fake_esp32_bulk_first[FAKE_ESP32_BULK_KEEP];
uint16_t fake_esp32_words[FAKE_ESP32_WORDS_MAX];
uint32_t fake_esp32_word_count;

esp_err_t spi_device_polling_transmit(spi_device_handle_t d, spi_transaction_t *t)
{
    (void)d;
    if (s_it_on) {
        if ((t->flags & SPI_TRANS_USE_TXDATA) != 0u) {
            const uint16_t r = it_word((uint16_t)((t->tx_data[0] << 8) | t->tx_data[1]));

            if ((t->flags & SPI_TRANS_USE_RXDATA) != 0u) {
                t->rx_data[0] = (uint8_t)(r >> 8);
                t->rx_data[1] = (uint8_t)r;
            }
        } else if (t->tx_buffer != NULL) {
            it_bulk_tx((const uint8_t *)t->tx_buffer, (uint32_t)(t->length / 8u));
        } else if (t->rx_buffer != NULL) {
            it_bulk_rx((uint8_t *)t->rx_buffer, (uint32_t)(t->rxlength / 8u));
        }
    }
    if ((t->flags & SPI_TRANS_USE_TXDATA) != 0u) {
        if (fake_esp32_word_count < FAKE_ESP32_WORDS_MAX) {
            fake_esp32_words[fake_esp32_word_count] =
                (uint16_t)((t->tx_data[0] << 8) | t->tx_data[1]);
        }
        fake_esp32_word_count++;
    } else if (t->tx_buffer != NULL) {
        const uint8_t *b = (const uint8_t *)t->tx_buffer;
        const uint32_t n = (uint32_t)(t->length / 8u);

        for (uint32_t i = 0u; i < n; i++) {
            if (fake_esp32_bulk_bytes + i < FAKE_ESP32_BULK_KEEP) {
                fake_esp32_bulk_first[fake_esp32_bulk_bytes + i] = b[i];
            }
        }
        fake_esp32_bulk_bytes += n;
    }
    if (!s_it_on && (t->flags & SPI_TRANS_USE_RXDATA) != 0u) {
        t->rx_data[0] = (uint8_t)(fake_esp32_rx_word >> 8);
        t->rx_data[1] = (uint8_t)fake_esp32_rx_word;
    } else if (!s_it_on && (t->flags & SPI_TRANS_USE_TXDATA) == 0u && t->tx_buffer == NULL &&
               t->rx_buffer != NULL) {
        memset(t->rx_buffer, (uint8_t)fake_esp32_rx_word, t->rxlength / 8u);
    }
    return ESP_OK;
}

bool fake_esp32_no_psram;

void *heap_caps_malloc(size_t size, uint32_t caps)
{
    if (fake_esp32_no_psram && (caps & MALLOC_CAP_SPIRAM) != 0u) {
        return NULL;
    }
    for (unsigned i = 0; i < MAX_BLOCKS; i++) {
        if (s_blk[i].p == NULL) {
            uint8_t *p = (uint8_t *)malloc(size + GUARD);

            if (p == NULL) {
                return NULL;
            }
            memset(p + size, GUARD_BYTE, GUARD);
            s_blk[i].p = p;
            s_blk[i].n = size;
            return p;
        }
    }
    return NULL;
}

void *heap_caps_aligned_alloc(size_t align, size_t size, uint32_t caps)
{
    (void)align;
    return heap_caps_malloc(size, caps);
}

void heap_caps_free(void *p)
{
    for (unsigned i = 0; p != NULL && i < MAX_BLOCKS; i++) {
        if (s_blk[i].p == p) {
            free(p);
            s_blk[i].p = NULL;
            return;
        }
    }
}

size_t fake_esp32_live_blocks(void)
{
    size_t n = 0u;

    for (unsigned i = 0; i < MAX_BLOCKS; i++) {
        n += s_blk[i].p != NULL;
    }
    return n;
}

bool fake_esp32_guards_intact(void)
{
    for (unsigned i = 0; i < MAX_BLOCKS; i++) {
        for (unsigned k = 0; s_blk[i].p != NULL && k < GUARD; k++) {
            if (s_blk[i].p[s_blk[i].n + k] != GUARD_BYTE) {
                return false;
            }
        }
    }
    return true;
}

int64_t esp_timer_get_time(void)
{
    s_now_us += 1000;
    return s_now_us;
}

void vTaskDelay(TickType_t ticks) { s_now_us += (int64_t)ticks * 1000; }
