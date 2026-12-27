/* The two parts behind od_store_nordic.c, faked for nordic_store_registry and
 * nordic_store_qualified: the module flash behind od_hal_spi, decoded per transaction, and the
 * EN04 rail and U5 at the pins, decoded from the clock edges, with the board, config, display and
 * clock around them. Both count every command that could change the part. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>

#include "od_board.h"
#include "od_carrier_nor.h"
#include "od_carrier_pins.h"
#if !HISTORICAL
#include "od_check.h"
#endif
#include "od_config.h"
#include "od_epd_nordic.h"
#include "od_flash_app.h"
#include "od_flash_nor.h"
#include "od_gpio.h"
#include "od_hal_spi.h"
#include "od_hal_time.h"
#include "od_imgstore.h"
#include "od_rail.h"
#include "od_store_inventory_app.h"
#include "od_store_nordic.h"
#include "od_store_registry.h"
#include "opendisplay_ble.h"
#include "opendisplay_display.h"
#include "opendisplay_protocol.h"

#define RAIL 0x2Bu
#define CS   0x21u
#define SCK  0x23u
#define MISO 0x25u
#define MOSI 0x27u

#if HISTORICAL
#define MODULE_SIZE  0x400000u /* also used to prepare a 4 MiB legacy image */
#else
#define MODULE_SIZE  0x200000u
#endif
#define CARRIER_SIZE 0x400000u
#define FRAME        16000u
#define IDENTITY     0x12345678u

enum { MODE_PARKED = 0, MODE_OUT, MODE_IN };

/* Helpers one of the two tests does not call. */
#define OD_FAKE_UNUSED __attribute__((unused))

static bool allowed_command(uint8_t c)
{
    return c == 0xABu || c == 0x66u || c == 0x99u || c == 0x9Fu || c == 0x05u || c == 0x03u ||
           c == 0xB9u || c == 0x4Bu;
}

/* ---- time --------------------------------------------------------------------------------- */

static uint64_t now_us;

uint32_t od_hal_uptime_ms(void) { return (uint32_t)(now_us / 1000u); }
void od_hal_delay_us(uint32_t us) { now_us += us; }
void od_epd_nordic_delay_ms(uint32_t ms) { now_us += (uint64_t)ms * 1000u; }

/* ---- board, config, display, dispatcher ---------------------------------------------------- */

static struct od_config cfg;
static unsigned display_parks;
static unsigned invalidations;
static unsigned flash_powerdowns;

void od_board_flash_powerdown(uint8_t mosi_cfg, uint8_t sck_cfg, uint8_t cs_cfg,
                              uint8_t miso_cfg, uint8_t wp_cfg, uint8_t hold_cfg)
{
    ++flash_powerdowns;
    (void)mosi_cfg; (void)sck_cfg; (void)cs_cfg; (void)miso_cfg; (void)wp_cfg; (void)hold_cfg;
}
const struct od_config *opendisplay_get_global_config(void) { return &cfg; }
void opendisplay_display_park_pins(void) { ++display_parks; }
void od_store_inventory_invalidate_bindings(void) { ++invalidations; }

/* ---- the carrier part, at the pins -------------------------------------------------------- */

static uint8_t mode[256];
static bool level[256];
static bool rail_on;
static uint64_t rail_on_us;
static unsigned rail_rises;
static unsigned v_unadmitted;
static unsigned v_drop_driven;

static uint8_t u5_mem[CARRIER_SIZE];
static uint8_t u5_id[3] = { 0x5Eu, 0x40u, 0x16u };
static uint8_t u5_uid[16] = { 0xC5u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u };
static bool u5_present = true;
static bool u5_busy; /* status reads WIP */
static bool u5_dpd;
static bool u5_selected;
static uint8_t u5_cmd;
static unsigned u5_byte;
static unsigned u5_bit;
static uint8_t u5_in;
static uint32_t u5_addr;
static int u5_cur;
static bool u5_miso_driven;
static uint8_t u5_miso_bit;
static unsigned u5_commands;
static unsigned u5_mutations;
static unsigned u5_reads;
static uint8_t u5_last;

static bool carrier_pin(uint8_t p)
{
    return p == CS || p == SCK || p == MISO || p == MOSI;
}

static bool carrier_parked(void)
{
    return mode[CS] == MODE_PARKED && mode[SCK] == MODE_PARKED && mode[MISO] == MODE_PARKED &&
           mode[MOSI] == MODE_PARKED;
}

static void check_admitted(uint8_t p)
{
    if (carrier_pin(p) && (!rail_on || now_us - rail_on_us < 801000u)) {
        ++v_unadmitted;
    }
}

static void set_rail(bool high)
{
    if (high == rail_on) {
        return;
    }
    if (!high && !carrier_parked()) {
        ++v_drop_driven;
    }
    rail_on = high;
    if (high) {
        ++rail_rises;
        rail_on_us = now_us;
    }
    u5_dpd = false;
    u5_selected = false;
    u5_miso_driven = false;
}

static int u5_reply(unsigned idx)
{
    if (!u5_present || idx == 0u || u5_dpd) {
        return -1;
    }
    if (u5_cmd == 0x9Fu) {
        return idx <= 3u ? u5_id[idx - 1u] : -1;
    }
    if (u5_cmd == 0x05u) {
        return u5_busy ? 1 : 0;
    }
    if (u5_cmd == 0x03u && idx >= 4u) {
        return u5_mem[(u5_addr + idx - 4u) % CARRIER_SIZE];
    }
    if (u5_cmd == 0x4Bu && idx >= 5u) {
        return u5_uid[(idx - 5u) % 16u];
    }
    return -1;
}

/* Called for every command U5 takes at the pins, when set. */
static void (*on_u5_pin_command)(void);

static void u5_command(uint8_t c)
{
    if (on_u5_pin_command != NULL) {
        on_u5_pin_command();
    }
    ++u5_commands;
    u5_last = c;
    if (!allowed_command(c)) {
        ++u5_mutations;
    }
    if (c == 0x03u) {
        ++u5_reads;
    }
    if (u5_dpd && c != 0xABu) {
        return;
    }
    if (c == 0xABu) {
        u5_dpd = false;
    } else if (c == 0xB9u) {
        u5_dpd = true;
    }
}

static void sck_rise(void)
{
    if (!u5_selected || !u5_present) {
        return;
    }
    if (u5_bit == 0u) {
        u5_cur = u5_reply(u5_byte);
    }
    u5_miso_driven = u5_cur >= 0;
    u5_miso_bit = u5_miso_driven ? (uint8_t)(((unsigned)u5_cur >> (7u - u5_bit)) & 1u) : 0u;
    u5_in = (uint8_t)((u5_in << 1) | (level[MOSI] ? 1u : 0u));
    if (++u5_bit == 8u) {
        if (u5_byte == 0u) {
            u5_cmd = u5_in;
            u5_command(u5_in);
        } else if (u5_cmd == 0x03u && u5_byte <= 3u) {
            u5_addr = (u5_addr << 8) | u5_in;
        }
        ++u5_byte;
        u5_bit = 0u;
        u5_in = 0u;
    }
}

static void pin_write(uint8_t p, bool high)
{
    const bool was = level[p];

    level[p] = high;
    if (p == RAIL) {
        set_rail(high);
        return;
    }
    if (p == CS && rail_on) {
        if (was && !high) {
            u5_selected = true;
            u5_byte = u5_bit = 0u;
            u5_in = 0u;
            u5_cmd = 0u;
            u5_addr = 0u;
        } else if (!was && high) {
            u5_selected = false;
            u5_miso_driven = false;
        }
    }
    if (p == SCK && !was && high) {
        sck_rise();
    }
}

void od_gpio_configure_output(uint8_t p, bool high)
{
    check_admitted(p);
    mode[p] = MODE_OUT;
    pin_write(p, high);
}

void od_gpio_configure_input(uint8_t p, bool pull_up, bool pull_down)
{
    (void)pull_up;
    (void)pull_down;
    check_admitted(p);
    mode[p] = MODE_IN;
}

void od_gpio_write(uint8_t p, bool high)
{
    check_admitted(p);
    if (mode[p] == MODE_OUT) {
        pin_write(p, high);
    }
}

int od_gpio_read(uint8_t p)
{
    check_admitted(p);
    if (p == MISO) {
        return mode[MISO] == MODE_IN && u5_miso_driven ? u5_miso_bit : 0;
    }
    return level[p] ? 1 : 0;
}

void od_gpio_park(uint8_t p) { mode[p] = MODE_PARKED; }
void od_gpio_park_hard(uint8_t p) { mode[p] = MODE_PARKED; }

/* ---- the module part, per od_hal_spi transaction ------------------------------------------ */

static const od_hal_spi_pins_t module_pins = { .mosi = 0x14u, .miso = 0x18u, .sck = 0x15u, .cs = 0x19u };
static uint8_t mod_mem[MODULE_SIZE];
static uint8_t mod_id[3] = { 0x85u, 0x60u, 0x15u };
static uint8_t mod_uid[16] = { 0x3Du, 9u, 8u, 7u, 6u, 5u, 4u, 3u, 2u, 1u, 0u, 1u, 2u, 3u, 4u, 5u };
static bool mod_open;
static bool mod_fail_reads;
static bool mod_fail_prefix_after_mark;
static bool fail_mark_reads;
static bool mod_ignore_program; /* program and erase accepted on the bus but not done */
static bool mod_wel;
static bool mod_dpd;
static unsigned mod_mutations;
static unsigned mod_foreign_opens; /* od_hal_spi opened on any pins but the module's */
static uint8_t mod_frame[300];
static size_t mod_frame_n;
static bool mod_in_frame;
/* Called before either part takes a program or erase command, when set. */
static void (*on_media_write)(void);
/* Every sector erase either part carried out, in order: 'M' or 'U' and the sector address. */
typedef struct {
    char part;
    uint32_t addr;
} erase_entry_t;
static erase_entry_t erase_log[(MODULE_SIZE + CARRIER_SIZE) / 4096u];
static size_t erase_log_n;

static void erase_logged(char part, uint32_t addr)
{
    if (erase_log_n < sizeof erase_log / sizeof erase_log[0]) {
        erase_log[erase_log_n++] = (erase_entry_t){ part, addr & ~4095u };
    }
}
/* While set, a sector erase leaves byte 4000 of the sector at 00; counted in erase_residues. */
static bool erase_residue;
static unsigned erase_residues;

static uint32_t a24(const uint8_t *p)
{
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

static void mod_exec(const uint8_t *tx, size_t n, uint8_t *rx, uint32_t rx_n)
{
    if (n == 0u) {
        return;
    }
    if (!allowed_command(tx[0])) {
        ++mod_mutations;
    }
    if (mod_dpd && tx[0] != 0xABu) {
        if (rx != NULL) {
            memset(rx, 0xFF, rx_n);
        }
        return;
    }
    switch (tx[0]) {
    case 0x06u: mod_wel = true; break;
    case 0x05u: if (rx != NULL) { memset(rx, 0, rx_n); } break;
    case 0x9Fu:
        for (uint32_t i = 0u; rx != NULL && i < rx_n; i++) {
            rx[i] = i < 3u ? mod_id[i] : 0xFFu;
        }
        break;
    case 0xB9u: mod_dpd = true; break;
    case 0xABu: mod_dpd = false; break;
    case 0x4Bu:
        for (uint32_t i = 0u; rx != NULL && i < rx_n; i++) {
            rx[i] = mod_uid[i % 16u];
        }
        break;
    case 0x03u:
        for (uint32_t i = 0u; i < rx_n; i++) {
            rx[i] = mod_mem[(a24(&tx[1]) + i) % MODULE_SIZE];
        }
        break;
    case 0x02u:
        if (on_media_write != NULL) {
            on_media_write();
        }
#ifdef OD_COMPAT_PROGRAM
        OD_COMPAT_PROGRAM(0, a24(tx + 1), n - 4);
#endif
        if (mod_wel && n >= 4u && !mod_ignore_program) {
            /* A part reporting more than the fake holds wraps, as the address lines would. */
            const uint32_t a = a24(&tx[1]) % MODULE_SIZE;
            for (size_t i = 4u; i < n; i++) {
                mod_mem[(a & ~0xFFu) | ((a + i - 4u) & 0xFFu)] &= tx[i];
            }
        }
        mod_wel = false;
        break;
    case 0x20u:
        if (on_media_write != NULL) {
            on_media_write();
        }
        if (mod_wel && n >= 4u && !mod_ignore_program) {
            erase_logged('M', a24(&tx[1]) % MODULE_SIZE);
            memset(&mod_mem[(a24(&tx[1]) % MODULE_SIZE) & ~4095u], 0xFF, 4096u);
            if (erase_residue) {
                mod_mem[((a24(&tx[1]) % MODULE_SIZE) & ~4095u) + 4000u] = 0x00u;
                ++erase_residues;
            }
        }
        mod_wel = false;
        break;
    default: break;
    }
}

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
/* U5 driven through od_hal_spi on its own pins, as od_store_nordic.c programs it. */
static const od_hal_spi_pins_t u5_pins = { .mosi = MOSI, .miso = MISO, .sck = SCK, .cs = CS };
static bool spi_u5;           /* the open bus is U5's */
static bool u5_wel;
static bool u5_ignore_program; /* program and erase accepted on the bus but not done */
static bool u5_spi_mute;        /* U5 answers the bit-banged restore but not od_hal_spi */
static unsigned u5_spi_programs;
static unsigned u5_spi_erases;
static unsigned v_cs_overlap;  /* a transaction on one part while the other was selected */
static unsigned v_u5_unpowered; /* od_hal_spi drove U5 without an admitted rail */

static void u5_exec(const uint8_t *tx, size_t n, uint8_t *rx, uint32_t rx_n)
{
    if (!rail_on || now_us - rail_on_us < 801000u) {
        ++v_u5_unpowered;
    }
    if (n == 0u || !u5_present || !rail_on || u5_spi_mute) {
        if (rx != NULL) {
            memset(rx, 0, rx_n);
        }
        return;
    }
    ++u5_commands;
    if (rx != NULL) {
        memset(rx, 0xFF, rx_n);
    }
    if (u5_dpd && tx[0] != 0xABu) {
        return;
    }
    switch (tx[0]) {
    case 0xABu: u5_dpd = false; break;
    case 0xB9u: u5_dpd = true; break;
    case 0x06u: u5_wel = true; break;
    case 0x04u: u5_wel = false; break;
    case 0x05u: if (rx != NULL) { memset(rx, u5_busy ? 1 : 0, rx_n); } break;
    case 0x9Fu:
        for (uint32_t i = 0u; rx != NULL && i < rx_n; i++) {
            rx[i] = i < 3u ? u5_id[i] : 0xFFu;
        }
        break;
    case 0x4Bu:
        for (uint32_t i = 0u; rx != NULL && i < rx_n; i++) {
            rx[i] = u5_uid[i % 16u];
        }
        break;
    case 0x03u:
        ++u5_reads;
        for (uint32_t i = 0u; rx != NULL && i < rx_n; i++) {
            rx[i] = u5_mem[(a24(&tx[1]) + i) % CARRIER_SIZE];
        }
        break;
    case 0x02u:
        if (on_media_write != NULL) {
            on_media_write();
        }
        ++u5_spi_programs;
#ifdef OD_COMPAT_PROGRAM
        OD_COMPAT_PROGRAM(1, a24(tx + 1), n - 4);
#endif
        if (u5_wel && n >= 4u && !u5_ignore_program) {
            const uint32_t a = a24(&tx[1]) % CARRIER_SIZE;
            for (size_t i = 4u; i < n; i++) {
                u5_mem[(a & ~0xFFu) | ((a + i - 4u) & 0xFFu)] &= tx[i];
            }
        }
        u5_wel = false;
        break;
    case 0x20u:
        if (on_media_write != NULL) {
            on_media_write();
        }
        ++u5_spi_erases;
        if (u5_wel && n >= 4u && !u5_ignore_program) {
            erase_logged('U', a24(&tx[1]) % CARRIER_SIZE);
            memset(&u5_mem[(a24(&tx[1]) % CARRIER_SIZE) & ~4095u], 0xFF, 4096u);
            if (erase_residue) {
                u5_mem[((a24(&tx[1]) % CARRIER_SIZE) & ~4095u) + 4000u] = 0x00u;
                ++erase_residues;
            }
        }
        u5_wel = false;
        break;
    default: break;
    }
}
#endif

static void spi_exec(const uint8_t *tx, size_t n, uint8_t *rx, uint32_t rx_n)
{
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
    if (spi_u5) {
        u5_exec(tx, n, rx, rx_n);
        return;
    }
    if (u5_selected) {
        ++v_cs_overlap;
    }
#endif
    mod_exec(tx, n, rx, rx_n);
}

int od_hal_spi_open(const od_hal_spi_pins_t *pins)
{
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
    if (memcmp(pins, &u5_pins, sizeof u5_pins) == 0) {
        /* As the bit-banged HAL does: CS high and the clock low, driven. */
        mode[CS] = mode[SCK] = mode[MOSI] = MODE_OUT;
        mode[MISO] = MODE_IN;
        level[CS] = true;
        spi_u5 = true;
        mod_open = true;
        return OD_HAL_SPI_OK;
    }
    spi_u5 = false;
#endif
    if (memcmp(pins, &module_pins, sizeof module_pins) != 0) {
        ++mod_foreign_opens;
        return OD_HAL_SPI_ENODEV;
    }
    mod_open = true;
    return OD_HAL_SPI_OK;
}
void od_hal_spi_close(void) { mod_open = false; }
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
static uint32_t fail_erase_at, fail_read_at, dirty_erase_at, busy_erase_at;
static bool stuck_busy;
#endif

int od_hal_spi_xfer(const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
    if (!mod_open || (mod_fail_reads && tx_len != 0u && tx[0] == 0x03u) ||
        (mod_fail_prefix_after_mark && tx_len >= 4u && tx[0] == 0x03u &&
         a24(tx + 1u) == 0u && mod_mem[256u] != 0xFFu) ||
        (fail_mark_reads && tx_len >= 4u && tx[0] == 0x03u &&
         a24(tx + 1u) >= 256u && a24(tx + 1u) < 4096u)) {
        return OD_HAL_SPI_EIO;
    }
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
    const uint32_t addr = tx_len == 4u ? a24(tx + 1u) : 0u;
    if (addr != 0u && ((tx[0] == 0x20u && addr == fail_erase_at) ||
                       (tx[0] == 0x03u && addr == fail_read_at))) {
        return OD_HAL_SPI_EIO;
    }
#endif
    spi_exec(tx, tx_len, rx, rx_len);
#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
    if (addr != 0u && tx[0] == 0x20u) {
        if (addr == dirty_erase_at) {
            (spi_u5 ? u5_mem : mod_mem)[addr] = 0u;
        }
        stuck_busy = addr == busy_erase_at;
    }
    if (stuck_busy && tx_len == 1u && tx[0] == 0x05u && rx_len == 1u) {
        rx[0] |= 1u;
    }
#endif
    return OD_HAL_SPI_OK;
}
int od_hal_spi_begin(void)
{
    if (!mod_open) {
        return OD_HAL_SPI_EIO;
    }
    mod_in_frame = true;
    mod_frame_n = 0u;
    return OD_HAL_SPI_OK;
}
int od_hal_spi_cont(const uint8_t *tx, uint32_t len)
{
    if (!mod_in_frame || mod_frame_n + len > sizeof mod_frame) {
        return OD_HAL_SPI_EIO;
    }
    memcpy(&mod_frame[mod_frame_n], tx, len);
    mod_frame_n += len;
    return OD_HAL_SPI_OK;
}
int od_hal_spi_end(void)
{
    if (mod_in_frame) {
        spi_exec(mod_frame, mod_frame_n, NULL, 0u);
    }
    mod_in_frame = false;
    return OD_HAL_SPI_OK;
}

#if !HISTORICAL
#ifdef CONFIG_OD_NORDIC_STORE_REGISTRY
#include "od_cmd_flash.h"

static void module_unmount(void)
{
    const bool loaded = cfg.loaded;
    cfg.loaded = false;
    od_flash_store_mount();
    cfg.loaded = loaded;
}
#else
/* od_cmd_flash.c's wake, sleep and mount, over the same calls. */
static bool mod_awake;

void od_flash_store_wake(void)
{
    const uint8_t cmd = 0xABu;

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
    if (!mod_awake && od_store_nordic_module_parked()) {
        mod_awake = od_store_nordic_module_unpark();
        return;
    }
#endif
    if (mod_awake || od_hal_spi_open(&module_pins) != OD_HAL_SPI_OK) {
        return;
    }
    (void)od_hal_spi_xfer(&cmd, 1u, NULL, 0u);
    mod_awake = true;
}

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
bool od_flash_store_awake(void) { return mod_awake; }
#endif

void od_flash_store_sleep(void)
{
    const uint8_t cmd = 0xB9u;

    if (!mod_awake) {
        return;
    }
    (void)od_hal_spi_xfer(&cmd, 1u, NULL, 0u);
    od_hal_spi_close();
    mod_awake = false;
}

static void module_unmount(void)
{
    if (od_store_status()->mounted) {
        od_flash_store_wake();
        od_imgstore_unmount();
        mod_awake = false;
    }
}

void od_flash_store_mounted(void)
{
    mod_awake = true;
    od_flash_store_sleep();
}
#endif

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
/* The SEC2 device UID a mark names, as od_store_mark_device() reads it. */
static uint8_t dev_uid[8] = { 0xD0u, 0x0Du, 1u, 2u, 3u, 4u, 5u, 6u };
void od_sec2_app_uid(uint8_t uid[8]) { memcpy(uid, dev_uid, 8u); }
#endif

/* od_flash_store_mount() in the registry build. */
static bool module_mount(uint32_t identity, uint32_t frame)
{
    module_unmount();
    if (!od_store_nordic_mount(&module_pins, identity, frame)) {
        return false;
    }
    od_flash_store_mounted();
    return true;
}

/* The layout a production build's formatting mount leaves on the module. */
static void module_format(uint32_t identity)
{
    module_unmount();
    (void)od_imgstore_mount(&module_pins, identity, FRAME);
    od_flash_store_mounted();
    module_unmount();
}

/* A legacy upload, as od_flash_store_begin/finish drive it. */
OD_FAKE_UNUSED static uint32_t module_upload(uint8_t slot, uint8_t fill)
{
    static uint8_t chunk[1000];
    uint32_t digest = 0u;

    memset(chunk, fill, sizeof chunk);
    od_flash_store_wake();
    CHECK(od_imgstore_begin(slot, 296u, 152u, 1u, 1u, FRAME));
    for (uint32_t off = 0u; off < FRAME; off += sizeof chunk) {
        CHECK(od_imgstore_write(chunk, sizeof chunk));
    }
    CHECK(od_imgstore_finish(&digest));
    od_flash_store_sleep();
    return digest;
}

/* ---- U5 contents -------------------------------------------------------------------------- */

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static od_imgstore_info_t u5_geometry(void)
{
    const uint8_t erased[OD_IMGSTORE_PREFIX_SIZE] = { 0 };
    od_imgstore_info_t g;

    (void)od_imgstore_decode_prefix(od_span_make(erased, sizeof erased), CARRIER_SIZE, IDENTITY,
                                    FRAME, &g);
    return g;
}

/* The layout the legacy mount would write for this display on a 4 MiB part. */
static void u5_format(uint32_t identity)
{
    const od_imgstore_info_t g = u5_geometry();

    memset(u5_mem, 0xFF, sizeof u5_mem);
    memset(u5_mem, 0, 32u);
    put32(&u5_mem[0], 0x53494449u);
    u5_mem[4] = 2u;
    u5_mem[5] = g.slot_count;
    put32(&u5_mem[8], g.slot_stride);
    put32(&u5_mem[12], identity);
}

OD_FAKE_UNUSED static void u5_slot(uint8_t index, uint8_t state, uint32_t digest, bool good_check)
{
    const od_imgstore_info_t g = u5_geometry();
    uint8_t *h = &u5_mem[od_imgstore_slot_address(&g, index)];

    memset(h, 0xFF, 256u);
    put32(&h[0], 0x4C53444Fu);
    h[4] = state;
    h[5] = 1u;
    h[6] = 1u;
    h[7] = 0u;
    h[8] = 0x28u; h[9] = 0x01u;
    h[10] = 0x98u; h[11] = 0x00u;
    put32(&h[12], FRAME);
    put32(&h[16], digest);
    put32(&h[20], od_imgstore_crc32(0u, h, 20u) ^ (good_check ? 0u : 1u));
}

/* ---- bench -------------------------------------------------------------------------------- */

static void declare_en04(bool en04)
{
    memset(&cfg, 0, sizeof cfg);
    cfg.loaded = true;
    cfg.system_config.pwr_pin = RAIL;
    cfg.manufacturer_data.manufacturer_id = en04 ? 1u : 0u;
    cfg.manufacturer_data.board_type = en04 ? 1u : 0u;
}

static void reset_counts(void)
{
    v_unadmitted = v_drop_driven = 0u;
    u5_commands = u5_mutations = u5_reads = 0u;
    mod_mutations = mod_foreign_opens = 0u;
    rail_rises = 0u;
    display_parks = 0u;
}

OD_FAKE_UNUSED static void fresh_board(bool en04)
{
    (void)od_carrier_nor_close();
    declare_en04(en04);
    u5_present = true;
    u5_busy = false;
    memcpy(u5_id, (const uint8_t[]){ 0x5Eu, 0x40u, 0x16u }, 3u);
    u5_format(IDENTITY);
    now_us = (now_us / 1000000u + 10u) * 1000000u;
    module_format(IDENTITY);
    CHECK(module_mount(IDENTITY, FRAME));
    reset_counts();
}

static const od_store_binding_t *binding(uint8_t id)
{
    return od_store_registry_find(od_store_inventory_app_registry(), id);
}

static uint8_t snap(uint8_t id, od_store_inventory_snapshot_t *s)
{
    return od_store_inventory_app_snapshot(binding(id), s);
}

OD_FAKE_UNUSED static bool clean(void)
{
    return v_unadmitted == 0u && v_drop_driven == 0u && u5_mutations == 0u && mod_mutations == 0u &&
           mod_foreign_opens == 0u;
}

/* SLOT_LIST over the hooks as od_cmd_store drives it: snapshot, open, slots, close. */
OD_FAKE_UNUSED static uint8_t list(uint8_t id, uint64_t proof, uint8_t start, uint8_t count, od_store_slot_t *out)
{
    od_store_inventory_snapshot_t s;
    uint8_t err = snap(id, &s);

    if (err != 0u) {
        return err;
    }
    if (s.proof != proof) {
        return OD_ERR_STORE_STALE;
    }
    err = od_store_inventory_app_open(binding(id), proof);
    if (err != 0u) {
        return err;
    }
    for (uint8_t i = 0u; i < count; i++) {
        if (!od_store_inventory_app_slot((uint8_t)(start + i), &out[i])) {
            err = OD_ERR_STORE_IO;
            break;
        }
    }
    const uint8_t close_err = od_store_inventory_app_close();
    return err != 0u ? err : close_err;
}
#endif
