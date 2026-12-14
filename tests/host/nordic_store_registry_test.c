/* nordic_store_registry: the nRF52840's two image stores in the shared registry
 * (od_store_nordic.c), over the real legacy store (od_imgstore.c on od_flash_nor.c), the real
 * carrier flash session (od_carrier_nor.c, od_rail.c, od_carrier_pins.c) and two fakes:
 *
 *   - the module flash behind od_hal_spi, decoded per transaction;
 *   - the EN04 rail on P1.11 and U5 on P1.01/03/05/07, decoded from the clock edges.
 *
 * Both fakes count every command that could change the part (anything but wake, reset, identify,
 * status, read and power-down) and keep the bytes, so a case can show discovery wrote nothing. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>

#include "od_board.h"
#include "od_carrier_nor.h"
#include "od_carrier_pins.h"
#include "od_check.h"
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

#define MODULE_SIZE  0x200000u
#define CARRIER_SIZE 0x400000u
#define FRAME        16000u
#define IDENTITY     0x12345678u

enum { MODE_PARKED = 0, MODE_OUT, MODE_IN };

static bool allowed_command(uint8_t c)
{
    return c == 0xABu || c == 0x66u || c == 0x99u || c == 0x9Fu || c == 0x05u || c == 0x03u ||
           c == 0xB9u;
}

/* ---- time --------------------------------------------------------------------------------- */

static uint64_t now_us;

uint32_t od_hal_uptime_ms(void) { return (uint32_t)(now_us / 1000u); }
void od_hal_delay_us(uint32_t us) { now_us += us; }
void od_epd_nordic_delay_ms(uint32_t ms) { now_us += (uint64_t)ms * 1000u; }

/* ---- board, config, display, dispatcher ---------------------------------------------------- */

static const struct od_board_carrier_nor desc = { RAIL, CS, SCK, MISO, MOSI };
static struct od_config cfg;
static unsigned display_parks;
static unsigned invalidations;

const struct od_board_carrier_nor *od_board_carrier_nor(uint16_t manufacturer_id,
                                                        uint8_t board_type)
{
    return manufacturer_id == 1u && board_type == 1u ? &desc : NULL;
}
bool od_board_epd_requires_cold_cycle(void) { return true; }
void od_board_prepare_epd_rail(void) {}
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
    return -1;
}

static void u5_command(uint8_t c)
{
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
static bool mod_open;
static bool mod_fail_reads;
static bool mod_wel;
static bool mod_dpd;
static unsigned mod_mutations;
static unsigned mod_foreign_opens; /* od_hal_spi opened on any pins but the module's */
static uint8_t mod_frame[300];
static size_t mod_frame_n;
static bool mod_in_frame;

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
    case 0x03u:
        for (uint32_t i = 0u; i < rx_n; i++) {
            rx[i] = mod_mem[(a24(&tx[1]) + i) % MODULE_SIZE];
        }
        break;
    case 0x02u:
        if (mod_wel && n >= 4u) {
            /* A part reporting more than the fake holds wraps, as the address lines would. */
            const uint32_t a = a24(&tx[1]) % MODULE_SIZE;
            for (size_t i = 4u; i < n; i++) {
                mod_mem[(a & ~0xFFu) | ((a + i - 4u) & 0xFFu)] &= tx[i];
            }
        }
        mod_wel = false;
        break;
    case 0x20u:
        if (mod_wel && n >= 4u) {
            memset(&mod_mem[(a24(&tx[1]) % MODULE_SIZE) & ~4095u], 0xFF, 4096u);
        }
        mod_wel = false;
        break;
    default: break;
    }
}

int od_hal_spi_open(const od_hal_spi_pins_t *pins)
{
    if (memcmp(pins, &module_pins, sizeof module_pins) != 0) {
        ++mod_foreign_opens;
        return OD_HAL_SPI_ENODEV;
    }
    mod_open = true;
    return OD_HAL_SPI_OK;
}
void od_hal_spi_close(void) { mod_open = false; }
int od_hal_spi_xfer(const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
    if (!mod_open || (mod_fail_reads && tx_len != 0u && tx[0] == 0x03u)) {
        return OD_HAL_SPI_EIO;
    }
    mod_exec(tx, tx_len, rx, rx_len);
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
        mod_exec(mod_frame, mod_frame_n, NULL, 0u);
    }
    mod_in_frame = false;
    return OD_HAL_SPI_OK;
}

/* od_cmd_flash.c's wake, sleep and mount, over the same calls. */
static bool mod_awake;

void od_flash_store_wake(void)
{
    const uint8_t cmd = 0xABu;

    if (mod_awake || od_hal_spi_open(&module_pins) != OD_HAL_SPI_OK) {
        return;
    }
    (void)od_hal_spi_xfer(&cmd, 1u, NULL, 0u);
    mod_awake = true;
}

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

/* od_flash_store_mount() in the registry build. */
static bool module_mount(uint32_t identity, uint32_t frame)
{
    module_unmount();
    if (!od_store_nordic_mount(&module_pins, identity, frame)) {
        return false;
    }
    mod_awake = true;
    od_flash_store_sleep();
    return true;
}

/* The layout a production build's formatting mount leaves on the module. */
static void module_format(uint32_t identity)
{
    module_unmount();
    (void)od_imgstore_mount(&module_pins, identity, FRAME);
    mod_awake = true;
    module_unmount();
}

/* A legacy upload, as od_flash_store_begin/finish drive it. */
static uint32_t module_upload(uint8_t slot, uint8_t fill)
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

static void u5_slot(uint8_t index, uint8_t state, uint32_t digest, bool good_check)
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

static void fresh_board(bool en04)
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

static bool clean(void)
{
    return v_unadmitted == 0u && v_drop_driven == 0u && u5_mutations == 0u && mod_mutations == 0u &&
           mod_foreign_opens == 0u;
}

/* SLOT_LIST over the hooks as od_cmd_store drives it: snapshot, open, slots, close. */
static uint8_t list(uint8_t id, uint64_t proof, uint8_t start, uint8_t count, od_store_slot_t *out)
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

/* ---- cases -------------------------------------------------------------------------------- */

static void registry_shape(void)
{
    const od_store_registry_t *r = od_store_inventory_app_registry();

    CASE("two stable locations, the module the legacy one");
    CHECK(r != NULL && r->count == 2u && r->legacy_id == OD_STORE_NORDIC_MODULE_ID);
    CHECK(od_store_registry_legacy(r) == binding(OD_STORE_NORDIC_MODULE_ID));
    CHECK(binding(OD_STORE_NORDIC_MODULE_ID)->kind == OD_STORE_KIND_SPI_NOR);
    CHECK(binding(OD_STORE_NORDIC_MODULE_ID)->chip_select == module_pins.cs);
    CHECK(binding(OD_STORE_NORDIC_MODULE_ID)->length == MODULE_SIZE);
    CHECK(binding(OD_STORE_NORDIC_CARRIER_ID)->kind == OD_STORE_KIND_SPI_NOR);
    CHECK(binding(OD_STORE_NORDIC_CARRIER_ID)->chip_select == CS);
    CHECK(binding(OD_STORE_NORDIC_CARRIER_ID)->length == CARRIER_SIZE);
    CHECK(binding(3u) == NULL);
}

static void identities_and_capacities(void)
{
    od_store_inventory_snapshot_t m, c;
    uint8_t jedec[3];
    uint32_t capacity = 0u;

    CASE("module: the legacy mount's JEDEC and 2 MiB, read-only with SLOT_LIST");
    fresh_board(true);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(m.location == OD_STORE_LOCATION_MODULE && m.state == OD_STORE_STATE_READ_ONLY);
    CHECK(m.proof != 0u && m.flags == OD_STORE_FLAG_SLOT_LIST);
    CHECK(m.frame_bytes == FRAME && m.region_bytes == MODULE_SIZE && m.erase_bytes == 4096u);
    CHECK(m.slot_count == od_store_status()->slot_count && m.stride_bytes == 16384u);
    CHECK(od_store_nordic_identity(OD_STORE_NORDIC_MODULE_ID, jedec, &capacity));
    CHECK(memcmp(jedec, mod_id, 3u) == 0 && capacity == MODULE_SIZE);
    CHECK(u5_commands == 0u && rail_rises == 0u);

    CASE("carrier: U5's JEDEC and 4 MiB through one session, then B9 and the rail released");
    CHECK(!od_store_nordic_identity(OD_STORE_NORDIC_CARRIER_ID, jedec, &capacity));
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    CHECK(c.location == OD_STORE_LOCATION_CARRIER && c.state == OD_STORE_STATE_READ_ONLY);
    CHECK(c.proof != 0u && c.proof != m.proof && c.flags == OD_STORE_FLAG_SLOT_LIST);
    CHECK(c.frame_bytes == FRAME && c.region_bytes == CARRIER_SIZE && c.erase_bytes == 4096u);
    CHECK(c.slot_count == u5_geometry().slot_count && c.stride_bytes == 16384u);
    CHECK(od_store_nordic_identity(OD_STORE_NORDIC_CARRIER_ID, jedec, &capacity));
    CHECK(jedec[0] == 0x5Eu && jedec[1] == 0x40u && jedec[2] == 0x16u && capacity == CARRIER_SIZE);
    CHECK(u5_last == 0xB9u && !rail_on && carrier_parked());
    CHECK(rail_rises >= 1u && clean());

    CASE("the carrier's evidence is cached: a second INFO touches nothing");
    reset_counts();
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_READ_ONLY);
    CHECK(u5_commands == 0u && rail_rises == 0u);
}

static void slot_lists(void)
{
    od_store_inventory_snapshot_t m, c;
    od_store_slot_t s[4];
    uint32_t d0, d2;

    CASE("module images uploaded the legacy way are listed with their digests");
    fresh_board(true);
    d0 = module_upload(0u, 0x11u);
    d2 = module_upload(2u, 0x22u);
    reset_counts();
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 4u, s) == 0u);
    CHECK(s[0].state == OD_SLOT_VALID && s[0].digest == d0);
    CHECK(s[1].state == OD_SLOT_FREE);
    CHECK(s[2].state == OD_SLOT_VALID && s[2].digest == d2);
    CHECK(s[3].state == OD_SLOT_FREE);
    CHECK(mod_dpd && !mod_awake && u5_commands == 0u && clean());

    CASE("the external decode reads a module header exactly as the legacy store does");
    {
        const od_imgstore_info_t *g = od_store_status();
        od_store_slot_t legacy, decoded;
        const uint32_t at = od_imgstore_slot_address(g, 2u);

        od_flash_store_wake();
        CHECK(od_imgstore_slot(2u, &legacy));
        od_flash_store_sleep();
        CHECK(od_imgstore_decode_slot(g, od_span_make(&mod_mem[at], OD_IMGSTORE_SLOT_HEADER_SIZE),
                                      &decoded));
        CHECK(memcmp(&legacy, &decoded, sizeof legacy) == 0);
        memset(&decoded, 0xA5, sizeof decoded);
        CHECK(od_imgstore_decode_slot(g, od_span_make(&mod_mem[od_imgstore_slot_address(g, 1u)],
                                                      OD_IMGSTORE_SLOT_HEADER_SIZE), &decoded));
        CHECK(decoded.state == OD_SLOT_FREE && decoded.digest == 0u && decoded.width == 0u &&
              decoded.payload_len == 0u);
        CHECK(!od_imgstore_decode_slot(g, od_span_make(&mod_mem[at], OD_IMGSTORE_SLOT_HEADER_SIZE - 1u),
                                       &decoded));
    }

    CASE("carrier slots decode VALID, FREE, WRITING and a torn header as BAD");
    u5_slot(0u, OD_SLOT_VALID, 0xA1B2C3D4u, true);
    u5_slot(1u, OD_SLOT_WRITING, 0x01020304u, true);
    u5_slot(3u, OD_SLOT_VALID, 0x55667788u, false);
    reset_counts();
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_READ_ONLY);
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 4u, s) == 0u);
    CHECK(s[0].state == OD_SLOT_VALID && s[0].digest == 0xA1B2C3D4u && s[0].payload_len == FRAME);
    CHECK(s[0].width == 296u && s[0].height == 152u);
    CHECK(s[1].state == OD_SLOT_WRITING && s[1].digest == UINT32_MAX);
    CHECK(s[2].state == OD_SLOT_FREE);
    CHECK(s[3].state == OD_SLOT_BAD);
    CHECK(u5_last == 0xB9u && !rail_on && carrier_parked() && clean());

    CASE("a slot beyond the layout is a read failure, not a page");
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, (uint8_t)(c.slot_count - 1u), 2u, s) ==
          OD_ERR_STORE_IO);
    CHECK(!rail_on && carrier_parked());
}

static void discovery_writes_nothing(void)
{
    static uint8_t mod_before[MODULE_SIZE];
    static uint8_t u5_before[CARRIER_SIZE];
    od_store_inventory_snapshot_t m, c;
    od_store_slot_t s[8];

    CASE("mount, discovery, INFO and SLOT_LIST on both stores: no program, erase or config write");
    fresh_board(true);
    (void)module_upload(1u, 0x33u);
    u5_slot(0u, OD_SLOT_VALID, 0x0BADF00Du, true);
    module_unmount();
    memcpy(mod_before, mod_mem, sizeof mod_before);
    memcpy(u5_before, u5_mem, sizeof u5_before);
    reset_counts();
    CHECK(module_mount(IDENTITY, FRAME));
    for (int round = 0; round < 3; round++) {
        CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
        CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
        CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 8u, s) == 0u);
        CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 8u, s) == 0u);
        CHECK(!od_store_inventory_app_detail(0u, (uint8_t[OD_STORE_INDEX_DETAIL_SIZE]){ 0 }));
    }
    CHECK(u5_mutations == 0u && mod_mutations == 0u && u5_reads != 0u);
    CHECK(memcmp(mod_before, mod_mem, sizeof mod_before) == 0);
    CHECK(memcmp(u5_before, u5_mem, sizeof u5_before) == 0);
    CHECK(clean());

    CASE("a foreign or incompatible carrier is described from its prefix and never written");
    reset_counts();
    CHECK(module_mount(IDENTITY, FRAME));
    u5_mem[0] = 0x42u;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_FOREIGN);
    CHECK(c.proof == 0u && c.region_bytes == CARRIER_SIZE && c.erase_bytes == 4096u);
    u5_format(IDENTITY ^ 1u);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_INCOMPATIBLE);
    CHECK(c.proof == 0u);
    CHECK(u5_mutations == 0u && clean());

    CASE("a factory-erased U5 is UNKNOWN, with its verified identity and capacity");
    memset(u5_mem, 0xFF, sizeof u5_mem);
    reset_counts();
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c.proof == 0u && c.flags == 0u && c.slot_count == 0u && c.stride_bytes == 0u);
    CHECK(c.region_bytes == CARRIER_SIZE && c.erase_bytes == 4096u);
    {
        uint8_t jedec[3];
        uint32_t capacity = 0u;

        CHECK(od_store_nordic_identity(OD_STORE_NORDIC_CARRIER_ID, jedec, &capacity));
        CHECK(memcmp(jedec, u5_id, 3u) == 0 && capacity == CARRIER_SIZE);
    }
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), 1u) == OD_ERR_STORE_STALE);
    CHECK(u5_reads != 0u && !rail_on && clean());

    CASE("once it stops answering, neither capacity nor identity is reported");
    u5_present = false;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c.region_bytes == 0u && c.erase_bytes == 0u);
    CHECK(!od_store_nordic_identity(OD_STORE_NORDIC_CARRIER_ID, (uint8_t[3]){ 0 }, &(uint32_t){ 0 }));
    u5_present = true;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on && clean());
}

/* From before the mount: the registry build's mount never formats, whatever the module holds. */
static void mount_writes_nothing(void)
{
    static uint8_t mod_before[MODULE_SIZE];
    od_store_inventory_snapshot_t m;
    od_store_slot_t s[2];
    uint8_t jedec[3];
    uint32_t capacity = 0u;
    uint32_t d1;

    CASE("a boot with a changed display identity leaves the module untouched, INCOMPATIBLE");
    fresh_board(true);
    d1 = module_upload(1u, 0x5Au);
    module_unmount();
    memcpy(mod_before, mod_mem, sizeof mod_before);
    reset_counts();
    CHECK(!module_mount(IDENTITY ^ 0x10u, FRAME));
    CHECK(!od_store_status()->mounted && !mod_open && mod_dpd);
    CHECK(mod_mutations == 0u && memcmp(mod_before, mod_mem, sizeof mod_before) == 0);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_INCOMPATIBLE);
    CHECK(m.proof == 0u && m.slot_count == 0u && m.region_bytes == MODULE_SIZE);
    CHECK(m.erase_bytes == 4096u);
    CHECK(od_store_nordic_identity(OD_STORE_NORDIC_MODULE_ID, jedec, &capacity));
    CHECK(memcmp(jedec, mod_id, 3u) == 0 && capacity == MODULE_SIZE);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), 1u) == OD_ERR_STORE_STALE);

    CASE("a changed frame size leaves it untouched too");
    CHECK(!module_mount(IDENTITY, FRAME * 2u));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_INCOMPATIBLE);
    CHECK(mod_mutations == 0u && memcmp(mod_before, mod_mem, sizeof mod_before) == 0);

    CASE("the original display mounts it again with its images intact");
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_READ_ONLY);
    CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 2u, s) == 0u);
    CHECK(s[1].state == OD_SLOT_VALID && s[1].digest == d1);
    CHECK(mod_mutations == 0u && memcmp(mod_before, mod_mem, sizeof mod_before) == 0);

    CASE("a foreign module is FOREIGN, an erased one UNKNOWN, and neither is formatted");
    module_unmount();
    mod_mem[0] = 0x42u;
    memcpy(mod_before, mod_mem, sizeof mod_before);
    CHECK(!module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_FOREIGN);
    CHECK(m.region_bytes == MODULE_SIZE);
    memset(mod_mem, 0xFF, sizeof mod_mem);
    memcpy(mod_before, mod_mem, sizeof mod_before);
    CHECK(!module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_UNKNOWN);
    CHECK(m.proof == 0u && m.region_bytes == MODULE_SIZE && m.erase_bytes == 4096u);
    CHECK(mod_mutations == 0u && memcmp(mod_before, mod_mem, sizeof mod_before) == 0);
    CHECK(u5_commands == 0u && clean());

    CASE("a module whose prefix cannot be read: UNKNOWN, no capacity, no identity");
    mod_fail_reads = true;
    CHECK(!module_mount(IDENTITY, FRAME));
    mod_fail_reads = false;
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_UNKNOWN);
    CHECK(m.region_bytes == 0u && m.erase_bytes == 0u);
    CHECK(!od_store_nordic_identity(OD_STORE_NORDIC_MODULE_ID, jedec, &capacity));
    CHECK(mod_mutations == 0u);

    CASE("no answer from the module: UNKNOWN, no capacity, no identity");
    memcpy(mod_id, (const uint8_t[]){ 0xFFu, 0xFFu, 0xFFu }, 3u);
    CHECK(!module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_UNKNOWN);
    CHECK(m.region_bytes == 0u && m.erase_bytes == 0u);
    CHECK(!od_store_nordic_identity(OD_STORE_NORDIC_MODULE_ID, jedec, &capacity));
    memcpy(mod_id, (const uint8_t[]){ 0x85u, 0x60u, 0x15u }, 3u);
    module_format(IDENTITY);
    CHECK(module_mount(IDENTITY, FRAME));
}

static void absent_carrier_is_isolated(void)
{
    od_store_inventory_snapshot_t m, c;
    od_store_slot_t s[2];
    uint32_t d0;

    CASE("no EN04 in the config: ABSENT, no pin, no rail, the module untouched");
    fresh_board(false);
    d0 = module_upload(0u, 0x44u);
    reset_counts();
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    CHECK(c.state == OD_STORE_STATE_ABSENT && c.location == OD_STORE_LOCATION_CARRIER);
    CHECK(c.proof == 0u && c.region_bytes == 0u && c.slot_count == 0u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), 1u) == OD_ERR_STORE_STALE);
    CHECK(rail_rises == 0u && u5_commands == 0u && v_unadmitted == 0u);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_READ_ONLY);
    CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 1u, s) == 0u && s[0].digest == d0);
    CHECK(od_store_registry_legacy(od_store_inventory_app_registry())->id ==
          OD_STORE_NORDIC_MODULE_ID);

    CASE("U5 not answering: UNKNOWN, no proof, nothing but restore commands");
    fresh_board(true);
    u5_present = false;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c.proof == 0u);
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY);
    CASE("while U5 recovers its rail stays up, INFO is BUSY, the module still lists");
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == OD_ERR_STORE_BUSY);
    CHECK(!od_carrier_nor_close() && rail_on);   /* what deep sleep checks before hibernating */
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 1u, s) == 0u);
    CHECK(u5_mutations == 0u && mod_mutations == 0u && mod_foreign_opens == 0u);
    u5_present = true;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_READ_ONLY);

    CASE("a part of another size is not the approved region: UNKNOWN, no read");
    fresh_board(true);
    u5_id[2] = 0x15u;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c.proof == 0u && c.region_bytes == 0u && u5_reads == 0u && !rail_on && clean());
    CHECK(!od_store_nordic_identity(OD_STORE_NORDIC_CARRIER_ID, (uint8_t[3]){ 0 }, &(uint32_t){ 0 }));

    CASE("no display layout: the carrier is not opened");
    fresh_board(true);
    od_store_nordic_reload(0u, 0u);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(u5_commands == 0u && rail_rises == 0u);
}

static void independent_sleep(void)
{
    od_store_inventory_snapshot_t m, c;
    od_store_slot_t s[2];

    CASE("the module wakes and sleeps without touching the carrier's pins or the rail");
    fresh_board(true);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    reset_counts();
    CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 2u, s) == 0u);
    CHECK(mod_dpd && u5_commands == 0u && rail_rises == 0u && carrier_parked());

    CASE("the carrier's session leaves the module asleep");
    CHECK(mod_dpd);
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 2u, s) == 0u);
    CHECK(mod_dpd && !mod_awake && !mod_open);
    CHECK(u5_last == 0xB9u && !rail_on && carrier_parked() && clean());

    CASE("with the display holding the rail, U5 still gets B9 and its pins parked; the rail stays");
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    now_us += 900000u;
    reset_counts();
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 2u, s) == 0u);
    CHECK(rail_on && rail_rises == 0u && u5_dpd && carrier_parked());
    CHECK(display_parks == 0u && mod_dpd && clean());

    CASE("a display-only rail cycle keeps the soldered part's proof; it is re-read on open");
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(!rail_on);
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    reset_counts();
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 2u, s) == 0u);
    CHECK(rail_rises == 1u && u5_reads >= 3u && !rail_on && clean());

    CASE("the module mid-upload refuses inventory as BUSY and the carrier still lists");
    od_flash_store_wake();
    CHECK(od_imgstore_begin(4u, 296u, 152u, 1u, 1u, FRAME));
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), m.proof) ==
          OD_ERR_STORE_BUSY);
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 2u, s) == 0u);
    CHECK(mod_awake && mod_open);
    od_imgstore_abort();
    od_flash_store_sleep();
}

static void proofs_retire(void)
{
    od_store_inventory_snapshot_t m, c, c2;
    od_store_slot_t s[1];
    unsigned before;

    CASE("a carrier whose layout bytes changed between sessions is STALE, then re-proven anew");
    fresh_board(true);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.proof != 0u);
    u5_mem[13] ^= 0x01u;
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);
    CHECK(!rail_on && carrier_parked() && od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    u5_mem[13] ^= 0x01u;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c2) == 0u && c2.proof != 0u && c2.proof != c.proof);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);

    CASE("a different JEDEC at the same location is STALE");
    u5_id[1] = 0x60u;
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c2.proof) ==
          OD_ERR_STORE_STALE);
    u5_id[1] = 0x40u;
    CHECK(!rail_on && clean());

    CASE("a carrier that stops answering at open is STALE, not read");
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    u5_present = false;
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);
    u5_present = true;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c2) == 0u && c2.proof != 0u && c2.proof != c.proof);

    CASE("a config reload retires both proofs and every issued binding");
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    before = invalidations;
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(invalidations == before + 1u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), m.proof) ==
          OD_ERR_STORE_STALE);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &c2) == 0u && c2.proof != m.proof && c2.proof != 0u);

    CASE("dropping the EN04 from the config retires the carrier");
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.proof != 0u);
    declare_en04(false);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c2) == 0u && c2.state == OD_STORE_STATE_ABSENT);
    declare_en04(true);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);

    CASE("an unmounted module is UNKNOWN even before the reload hook runs");
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.proof != 0u);
    od_flash_store_wake();
    od_imgstore_unmount();
    mod_awake = false;
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &c2) == 0u && c2.state == OD_STORE_STATE_UNKNOWN);
    CHECK(module_mount(IDENTITY, FRAME));

    CASE("an erased module is UNKNOWN until it is mounted again");
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.proof != 0u);
    od_flash_store_wake();
    od_imgstore_unmount();
    mod_awake = false;
    od_store_nordic_reload(0u, 0u);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &c2) == 0u && c2.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c2.proof == 0u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), m.proof) ==
          OD_ERR_STORE_STALE);
    CHECK(module_mount(IDENTITY, FRAME));

    CASE("one store open at a time");
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), m.proof) == 0u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_BUSY);
    CHECK(od_store_inventory_app_slot(0u, s));
    CHECK(od_store_inventory_app_close() == 0u);
    CHECK(!od_store_inventory_app_slot(0u, s));
}

static void busy_parts(void)
{
    od_store_inventory_snapshot_t c, c2;
    od_store_slot_t s[1];
    uint8_t b[4];

    CASE("U5 busy at the end of a listing: IO, the rail held in recovery, the proof retired");
    fresh_board(true);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.proof != 0u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) == 0u);
    u5_busy = true;
    CHECK(!od_store_inventory_app_slot(0u, s));
    CHECK(!od_carrier_nor_read(0u, b, sizeof b));
    CHECK(od_store_inventory_app_close() == OD_ERR_STORE_IO);
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY && rail_on);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c2) == OD_ERR_STORE_BUSY);
    u5_busy = false;
    CHECK(!od_carrier_nor_read(0u, b, sizeof b));
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c2) == 0u && c2.proof != 0u && c2.proof != c.proof);
    CHECK(clean());

    CASE("a module part other than the approved 2 MiB gives no proof and no capacity");
    mod_id[2] = 0x16u;
    CHECK(!module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c.proof == 0u && c.region_bytes == 0u && mod_mutations == 0u);
    mod_id[2] = 0x15u;
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &c) == 0u && c.state == OD_STORE_STATE_READ_ONLY);
}

static void carrier_read_guards(void)
{
    uint8_t b[4];

    CASE("od_carrier_nor_read: only in an open, restored session, within the part");
    fresh_board(true);
    CHECK(!od_carrier_nor_read(0u, b, sizeof b));
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    CHECK(od_carrier_nor_read(0u, b, sizeof b) && memcmp(b, u5_mem, sizeof b) == 0);
    CHECK(od_carrier_nor_read(CARRIER_SIZE - 4u, b, sizeof b));
    CHECK(!od_carrier_nor_read(CARRIER_SIZE - 3u, b, sizeof b));
    CHECK(!od_carrier_nor_read(CARRIER_SIZE, b, 1u));
    CHECK(!od_carrier_nor_read(0u, b, 0u));
    CHECK(!od_carrier_nor_read(0u, NULL, 1u));
    od_carrier_nor_request_abort();
    reset_counts();
    CHECK(!od_carrier_nor_read(0u, b, sizeof b) && u5_commands == 0u);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on && clean());
}

int main(void)
{
    registry_shape();
    identities_and_capacities();
    slot_lists();
    discovery_writes_nothing();
    mount_writes_nothing();
    absent_carrier_is_isolated();
    independent_sleep();
    proofs_retire();
    busy_parts();
    carrier_read_guards();
    return OD_CHECK_REPORT("nordic_store_registry");
}
