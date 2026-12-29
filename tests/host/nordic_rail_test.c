/* nordic_rail: the panel rail shared by the display and the EN04 carrier flash (od_rail.c), the
 * flash's session control (od_carrier_nor.c) and the board the config declares
 * (od_carrier_pins.c), over a pin-level fake.
 *
 * The fake GPIO models the switched rail on P1.11 and a SPI NOR on P1.01/03/05/07 decoded from
 * the clock edges, in microseconds, and counts every electrical rule break as it happens: a
 * carrier pin touched while the rail is off or up for less than 801 ms, the rail dropped with a
 * carrier pin not parked or with the part busy. Each case then checks what the part saw. */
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
#include "od_gpio.h"
#include "od_hal_time.h"
#include "od_rail.h"
#include "opendisplay_ble.h"
#include "opendisplay_display.h"

#define RAIL 0x2Bu
#define CS   0x21u
#define SCK  0x23u
#define MISO 0x25u
#define MOSI 0x27u

enum { MODE_PARKED = 0, MODE_OUT, MODE_IN };

/* ---- time --------------------------------------------------------------------------------- */

static uint64_t now_us;

uint32_t od_hal_uptime_ms(void) { return (uint32_t)(now_us / 1000u); }
void od_hal_delay_us(uint32_t us) { now_us += us; }
/* Set to make the next millisecond wait return at once, as an early wake would. */
static bool delay_cut_short;
void od_epd_nordic_delay_ms(uint32_t ms)
{
    if (delay_cut_short) {
        delay_cut_short = false;
        return;
    }
    now_us += (uint64_t)ms * 1000u;
}

extern struct k_mutex s_rail_lock;
#define lock_depth (s_rail_lock.depth)

/* ---- board, config, display --------------------------------------------------------------- */

static const struct od_board_carrier_nor desc = { RAIL, CS, SCK, MISO, MOSI };
static unsigned prepare_calls;
static struct od_config cfg;
static unsigned display_parks;
static unsigned display_parks_rail_on;

const struct od_board_carrier_nor *od_board_carrier_nor(uint16_t manufacturer_id,
                                                        uint8_t board_type)
{
    return manufacturer_id == 1u && board_type == 1u ? &desc : NULL;
}
bool od_board_epd_requires_cold_cycle(void) { return true; }
void od_board_prepare_epd_rail(void) { ++prepare_calls; }
const struct od_config *opendisplay_get_global_config(void) { return &cfg; }

/* ---- pins and the part -------------------------------------------------------------------- */

static uint8_t mode[256];
static bool level[256];

static bool rail_active_low;    /* DeviceFlags bit 6 */
static bool rail_on;
static uint64_t rail_on_us;
static unsigned rail_rises;
static unsigned rail_falls;
static uint64_t edge_us[8];
static unsigned edges;

static unsigned v_unadmitted;   /* carrier pin touched while the rail is off or not 801 ms up */
static unsigned v_drop_driven;  /* rail dropped with a carrier pin not parked */
static unsigned v_drop_busy;    /* rail dropped with the part busy */

static bool chip_present = true;
static bool chip_dpd;
static bool chip_wip;
static bool chip_wel;
static bool chip_wip_sticky;    /* WIP survives a reset and a power-up */
static bool chip_wel_sticky;    /* WEL survives a reset and a power-up */
static unsigned chip_clear_after; /* status reads before WIP clears, sticky or not; 0 never */
static bool miso_stuck_low;
static unsigned chip_drop_ab;   /* ABh commands lost on the way */
static bool chip_reset_enabled;
static uint8_t chip_cmd;
static unsigned chip_byte;
static unsigned chip_bit;
static uint8_t chip_in;
static bool chip_selected;
static uint8_t cmd_log[65536]; /* room for every poll of a bounded busy wait */
static unsigned cmd_count;
static uint8_t miso_bit;
static bool miso_driven;
static int cur_reply;

void opendisplay_display_park_pins(void)
{
    ++display_parks;
    if (rail_on) {
        ++display_parks_rail_on;
    }
}

static bool carrier_pin(uint8_t p)
{
    return p == CS || p == SCK || p == MISO || p == MOSI;
}

static void check_admitted(uint8_t p)
{
    if (carrier_pin(p) && (!rail_on || now_us - rail_on_us < 801000u)) {
        ++v_unadmitted;
    }
}

static void chip_power(bool on)
{
    if (!on) {
        if (chip_wip) {
            ++v_drop_busy;
        }
        if (mode[CS] != MODE_PARKED || mode[SCK] != MODE_PARKED || mode[MISO] != MODE_PARKED
            || mode[MOSI] != MODE_PARKED) {
            ++v_drop_driven;
        }
    }
    chip_dpd = false;
    miso_driven = false;
    chip_wel = on && chip_wel_sticky;
    chip_wip = on && chip_wip_sticky;
    chip_reset_enabled = false;
    chip_selected = false;
}

static void set_rail(bool high)
{
    if (high == rail_on) {
        return;
    }
    if (edges < 8u) {
        edge_us[edges++] = now_us;
    }
    if (high) {
        ++rail_rises;
        rail_on_us = now_us;
        rail_on = true;
        chip_power(true);
    } else {
        ++rail_falls;
        chip_power(false);
        rail_on = false;
    }
}

static uint8_t chip_status(void)
{
    if (chip_wip && chip_clear_after != 0u && --chip_clear_after == 0u) {
        chip_wip = false;
        chip_wip_sticky = false;
    }
    return (uint8_t)((chip_wip ? 0x01u : 0u) | (chip_wel ? 0x02u : 0u));
}

/* The byte the part drives on SO, or -1 when SO is left undriven: the command byte, deep
 * power-down, and anything that is not a read. */
static int chip_reply(unsigned idx)
{
    static const uint8_t id[3] = { 0x5Eu, 0x40u, 0x16u };

    if (!chip_present || idx == 0u || chip_dpd) {
        return -1;
    }
    if (chip_cmd == 0x9Fu) {
        return idx <= 3u ? id[idx - 1u] : -1;
    }
    if (chip_cmd == 0x05u) {
        return chip_status();
    }
    return -1;
}

static void chip_command(uint8_t c)
{
    if (cmd_count < sizeof cmd_log) {
        cmd_log[cmd_count++] = c;
    }
    if (c == 0xABu && chip_drop_ab != 0u) {
        --chip_drop_ab;
        return;
    }
    if (chip_dpd && c != 0xABu) {
        return;
    }
    switch (c) {
    case 0xABu: chip_dpd = false; break;
    case 0x66u: chip_reset_enabled = true; return;
    case 0x99u:
        if (chip_reset_enabled) {
            chip_wel = chip_wel_sticky;
            if (!chip_wip_sticky) {
                chip_wip = false;
            }
        }
        break;
    case 0xB9u: chip_dpd = true; break;
    default: break;
    }
    chip_reset_enabled = false;
}

static void sck_rise(void)
{
    if (!chip_selected || !chip_present) {
        return;
    }
    if (chip_bit == 0u) {
        cur_reply = chip_reply(chip_byte);
    }
    miso_driven = cur_reply >= 0;
    miso_bit = miso_driven ? (uint8_t)(((unsigned)cur_reply >> (7u - chip_bit)) & 1u) : 0u;
    chip_in = (uint8_t)((chip_in << 1) | (level[MOSI] ? 1u : 0u));
    if (++chip_bit == 8u) {
        if (chip_byte == 0u) {
            chip_cmd = chip_in;
            chip_command(chip_in);
        }
        ++chip_byte;
        chip_bit = 0u;
        chip_in = 0u;
    }
}

static void pin_write(uint8_t p, bool high)
{
    const bool was = level[p];

    level[p] = high;
    if (p == RAIL) {
        set_rail(high != rail_active_low);
        return;
    }
    if (p == CS && rail_on) {
        if (was && !high) {
            chip_selected = true;
            chip_byte = 0u;
            chip_bit = 0u;
            chip_in = 0u;
            chip_cmd = 0u;
        } else if (!was && high) {
            chip_selected = false;
            miso_driven = false;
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

/* A pad that is not an output drives nothing. */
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
        if (miso_stuck_low || mode[MISO] != MODE_IN) {
            return 0;
        }
        return miso_driven ? miso_bit : 0;
    }
    return level[p] ? 1 : 0;
}

void od_gpio_park(uint8_t p) { mode[p] = MODE_PARKED; }
void od_gpio_park_hard(uint8_t p) { mode[p] = MODE_PARKED; }

static bool carrier_parked(void)
{
    return mode[CS] == MODE_PARKED && mode[SCK] == MODE_PARKED && mode[MISO] == MODE_PARKED
           && mode[MOSI] == MODE_PARKED;
}

/* Each case starts from a cold board at a fresh time. The rail's conditioning latch and the
 * session's fault latch are per boot and deliberately not reset: case order matters. */
static void reset_bench(void)
{
    memset(mode, 0, sizeof mode);
    memset(level, 0, sizeof level);
    memset(&cfg, 0, sizeof cfg);
    cfg.loaded = true;
    cfg.system_config.pwr_pin = RAIL;
    if (rail_active_low) {
        cfg.system_config.device_flags = OD_DEVICE_FLAG_PWR_PIN_ACTIVE_LOW;
    }
    cfg.manufacturer_data.manufacturer_id = 1u;
    cfg.manufacturer_data.board_type = 1u;
    rail_rises = rail_falls = edges = 0u;
    v_unadmitted = v_drop_driven = v_drop_busy = 0u;
    chip_present = true;
    chip_wip = chip_wel = false;
    chip_wip_sticky = chip_wel_sticky = false;
    chip_clear_after = 0u;
    miso_stuck_low = false;
    chip_drop_ab = 0u;
    cmd_count = 0u;
    display_parks = display_parks_rail_on = 0u;
    now_us = (now_us / 1000000u + 10u) * 1000000u;
}

static unsigned log_count(uint8_t c)
{
    unsigned k = 0u;

    for (unsigned i = 0u; i < cmd_count; i++) {
        k += cmd_log[i] == c;
    }
    return k;
}

static bool clean(void)
{
    return v_unadmitted == 0u && v_drop_driven == 0u && v_drop_busy == 0u && lock_depth == 0;
}

static const uint8_t RESTORE[] = { 0xABu, 0x66u, 0x99u, 0x9Fu, 0x05u };

/* ---- rail and session cases --------------------------------------------------------------- */

static void storage_first_wake(void)
{
    uint8_t id[3];

    CASE("storage-first wake: 50/50 ms cold cycle before admission, restore, close");
    reset_bench();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    CHECK(rail_rises == 2u && rail_falls == 1u && edges == 3u);
    CHECK(edge_us[1] - edge_us[0] >= OD_RAIL_COLD_CYCLE_MS * 1000u);
    CHECK(edge_us[2] - edge_us[1] >= OD_RAIL_COLD_CYCLE_MS * 1000u);
    CHECK(prepare_calls == 1u);
    CHECK(cmd_count >= 5u && memcmp(cmd_log, RESTORE, sizeof RESTORE) == 0);
    CHECK(od_carrier_nor_identity(id) && id[0] == 0x5Eu && id[2] == 0x16u);

    CHECK(od_carrier_nor_close());
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    CHECK(cmd_log[cmd_count - 1u] == 0xB9u);
    CHECK(carrier_parked());
    CHECK(!rail_on && rail_falls == 2u);
    CHECK(display_parks == 1u && display_parks_rail_on == 1u);
    CHECK(clean());

    CASE("a display-only power-up invalidates the cached identity");
    CHECK(od_carrier_nor_identity(id));
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    CHECK(!od_carrier_nor_identity(id));
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(clean());
}

static void display_only_wake(void)
{
    CASE("display-only wake: no second cold cycle, no carrier pin touched");
    reset_bench();
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    CHECK(rail_rises == 1u && rail_falls == 0u);
    CHECK(od_rail_settle_remaining_ms(OD_RAIL_SETTLE_MS) == OD_RAIL_SETTLE_MS);
    CHECK(carrier_parked() && !od_rail_storage_io_allowed());
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(!rail_on && display_parks == 1u);
    CHECK(cmd_count == 0u && clean());

    CASE("display release with nothing held still forces the rail off");
    level[RAIL] = !rail_active_low;
    rail_on = true;
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(!rail_on && mode[RAIL] == MODE_OUT);

    CASE("a pin other than the held one is refused");
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    CHECK(!od_rail_acquire(OD_RAIL_STORAGE, 0x2Cu));
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(clean());
}

static void admission_rounding(void)
{
    CASE("storage joining a rail raised at x.999 ms waits a full 801 ms of real time");
    reset_bench();
    now_us += 999u;
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    /* 800.002 ms later the truncated clock already reads 801 ms elapsed. */
    now_us += 800002u;
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    CHECK(od_carrier_nor_close());
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(!rail_on && clean());
}

static void shared_rail(void)
{
    CASE("a shorter panel wait does not admit storage early");
    reset_bench();
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL) && od_rail_acquire(OD_RAIL_STORAGE, RAIL));
    od_epd_nordic_delay_ms(200u);
    CHECK(od_rail_settle_remaining_ms(200u) == 0u && !od_rail_storage_io_allowed());
    od_rail_release(OD_RAIL_STORAGE, RAIL);
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(!rail_on && clean());

    CASE("display holds, storage joins: no cycle, admission waits out the settle");
    reset_bench();
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    od_epd_nordic_delay_ms(100u);
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    CHECK(rail_rises == 1u && rail_falls == 0u);
    CHECK(memcmp(cmd_log, RESTORE, sizeof RESTORE) == 0);

    CASE("the display releases first: the rail stays up for storage");
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(rail_on && rail_falls == 0u && od_rail_storage_io_allowed());

    CASE("storage releases last: pins parked, then the rail and panel pins go down");
    CHECK(od_carrier_nor_close());
    CHECK(!rail_on && rail_falls == 1u && carrier_parked());
    CHECK(display_parks_rail_on == 1u && clean());

    CASE("storage releases first: pins parked, the rail stays with the display");
    reset_bench();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    CHECK(rail_rises == 1u);
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    CHECK(od_carrier_nor_close());
    CHECK(rail_on && carrier_parked() && !od_rail_storage_io_allowed());
    CHECK(log_count(0xB9u) == 1u && chip_dpd);

    CASE("reopen on the rail the display kept up: AB first, then the full restore");
    cmd_count = 0u;
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    CHECK(memcmp(cmd_log, RESTORE, sizeof RESTORE) == 0 && !chip_dpd);
    CHECK(od_carrier_nor_close());
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(!rail_on && clean());
}

static void restore_cases(void)
{
    uint8_t id[3];

    CASE("every power restore repeats the restore");
    reset_bench();
    for (unsigned i = 0u; i < 3u; i++) {
        cmd_count = 0u;
        CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
        CHECK(memcmp(cmd_log, RESTORE, sizeof RESTORE) == 0);
        CHECK(od_carrier_nor_close());
        CHECK(!rail_on);
    }
    CHECK(rail_rises == 3u && clean());

    CASE("WIP that a reset does not clear: polled until it does, then admitted");
    reset_bench();
    chip_wip_sticky = true;
    chip_clear_after = 3u;
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    CHECK(log_count(0x05u) >= 4u);
    CHECK(od_carrier_nor_close() && clean());

    CASE("WIP never clears after reset: refused, the rail held, nothing put to sleep");
    reset_bench();
    chip_wip_sticky = true;
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_RECOVERY);
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY);
    CHECK(rail_on && !od_carrier_nor_identity(id) && log_count(0xB9u) == 0u);
    chip_wip_sticky = false;
    chip_wip = false;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on);
    /* No successful restore: no deep power-down either. */
    CHECK(log_count(0xB9u) == 0u);
    CHECK(clean());

    CASE("WEL set with WIP confirmed clear: open refused, parked, released, no B9h");
    reset_bench();
    chip_wel_sticky = true;
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_STATE);
    CHECK(!od_carrier_nor_identity(id));
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    CHECK(memcmp(cmd_log, RESTORE, sizeof RESTORE) == 0);
    CHECK(log_count(0xB9u) == 0u);
    CHECK(!rail_on && carrier_parked() && clean());

    CASE("no answer at restore: pins parked, the rail HELD in recovery, no B9");
    reset_bench();
    chip_present = false;
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_NO_ANSWER);
    CHECK(!od_carrier_nor_identity(id));
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY);
    CHECK(rail_on && carrier_parked() && log_count(0xB9u) == 0u);
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_RECOVERY);

    CASE("recovery after no answer: the part that answers is confirmed idle, released, no B9");
    chip_present = true;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on);
    CHECK(log_count(0xB9u) == 0u && clean());

    CASE("busy part behind a MISO stuck low reads no answer: the rail is not dropped busy");
    reset_bench();
    chip_wip_sticky = true;
    miso_stuck_low = true;
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_NO_ANSWER);
    CHECK(rail_on && chip_wip && carrier_parked());
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY && rail_on);
    miso_stuck_low = false;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY && rail_on);
    chip_clear_after = 1u;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on && clean());
}

static void lost_wake(void)
{
    CASE("ABh lost on a display-held rail: the sleeping part reads no answer, rail held");
    reset_bench();
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    CHECK(od_carrier_nor_close() && chip_dpd);
    chip_drop_ab = 1u;
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_NO_ANSWER);
    CHECK(chip_dpd && rail_on && od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY);

    CASE("recovery resends ABh: the healthy part wakes, is confirmed idle and released");
    od_carrier_nor_service();
    CHECK(!chip_dpd && od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    CHECK(rail_on && carrier_parked());
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(!rail_on && clean());
}

static void unconfirmed_idle(void)
{
    CASE("busy at close: the rail and pins stay up, no B9h");
    reset_bench();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    chip_wip = true;
    CHECK(!od_carrier_nor_close());
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY);
    CHECK(rail_on && log_count(0xB9u) == 0u);
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_RECOVERY);

    CASE("a display release during recovery does not drop the rail");
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(rail_on && rail_falls == 0u);

    CASE("recovery confirms the part idle: B9h, park, release");
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY);
    chip_clear_after = 2u;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    CHECK(log_count(0xB9u) == 1u && !rail_on && carrier_parked() && clean());

    CASE("MISO stuck low reads status 00: not taken for idle, no B9h, rail held");
    reset_bench();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    miso_stuck_low = true;
    cmd_count = 0u;
    CHECK(!od_carrier_nor_close());
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY);
    CHECK(rail_on && log_count(0xB9u) == 0u);
    miso_stuck_low = false;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && log_count(0xB9u) == 1u);
    CHECK(!rail_on && clean());

    CASE("config reload while busy: the reload parks the pins, recovery re-drives them");
    reset_bench();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    chip_wip = true;
    od_carrier_nor_abort();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY && rail_on);
    od_rail_park_carrier_pins();
    CHECK(carrier_parked());
    chip_wip = false;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on && clean());

    CASE("recovery past its bound: one reset clears a WIP that a reset can clear");
    reset_bench();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    chip_wip = true;
    CHECK(!od_carrier_nor_close());
    cmd_count = 0u;
    od_epd_nordic_delay_ms(OD_CARRIER_NOR_RECOVERY_MS);
    od_carrier_nor_service();
    CHECK(log_count(0x66u) == 1u && log_count(0x99u) == 1u);
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    CHECK(!rail_on && log_count(0xB9u) == 1u && clean());

    CASE("an admission wait cut short: every transaction refuses, no carrier pin driven");
    reset_bench();
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    delay_cut_short = true;
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_RAIL);
    CHECK(cmd_count == 0u && carrier_parked());
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(!rail_on && clean());
}

static void lifecycle(void)
{
    CASE("failed display / disconnect / transfer abort: a requested abort closes on the loop");
    reset_bench();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    od_carrier_nor_request_abort();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_OPEN && rail_on);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on);
    CHECK(log_count(0xB9u) == 1u && clean());

    CASE("a requested abort with the part busy holds the rail in recovery");
    reset_bench();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    chip_wip = true;
    od_carrier_nor_request_abort();
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY && rail_on);
    chip_wip = false;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on && clean());

    CASE("an abort requested with no session open does not cancel the next session");
    reset_bench();
    od_carrier_nor_request_abort();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_OPEN);

    CASE("an abort for a session closed before the loop ran does not cancel its successor");
    od_carrier_nor_request_abort();
    CHECK(od_carrier_nor_close());
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_OPEN && rail_on);

    CASE("an earlier session's request does not swallow a valid abort for the current one");
    od_carrier_nor_request_abort();
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    od_carrier_nor_request_abort();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    od_carrier_nor_request_abort();
    od_carrier_nor_request_abort();
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_OPEN);

    CASE("a display that powers down normally leaves the session open");
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_OPEN && rail_on);
    CHECK(od_carrier_nor_close() && !rail_on && clean());

    CASE("timeout: an idle open session is closed, an active one is not");
    reset_bench();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    od_epd_nordic_delay_ms(OD_CARRIER_NOR_IDLE_CLOSE_MS - 10u);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_OPEN);
    od_epd_nordic_delay_ms(10u);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on && clean());

    CASE("config reload: abort closes the session admitted against the old config");
    reset_bench();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    od_carrier_nor_abort();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on && carrier_parked());
    CHECK(clean());

    CASE("config pwr_pin that is not the part's rail: refused, nothing driven");
    reset_bench();
    cfg.system_config.pwr_pin = 0x2Cu;
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_RAIL);
    CHECK(rail_rises == 0u && cmd_count == 0u);

    CASE("a config that names another board: absent");
    reset_bench();
    cfg.manufacturer_data.board_type = 7u;
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_ABSENT);
    CHECK(rail_rises == 0u && cmd_count == 0u);
}

/* Last: the fault latch lasts until reboot. */
static void stuck_busy_fault(void)
{
    CASE("stuck past reset: fault latched, pins parked, the rail HELD, no B9h");
    reset_bench();
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    chip_wip_sticky = true;
    chip_wip = true;
    CHECK(!od_carrier_nor_close());
    /* Short of the bound by a whole millisecond of bit-bang time. */
    od_epd_nordic_delay_ms(OD_CARRIER_NOR_RECOVERY_MS - 2u);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY && rail_on);
    od_epd_nordic_delay_ms(2u);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_FAULTED);
    CHECK(log_count(0xB9u) == 0u);
    CHECK(rail_on && rail_falls == 0u && carrier_parked());
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_FAULT);
    CHECK(!od_carrier_nor_close());

    CASE("a display cycle after the fault leaves the rail up");
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    od_carrier_nor_service();
    CHECK(rail_on && rail_falls == 0u && clean());
}

/* ---- declared board ----------------------------------------------------------------------- */

static void declared_board(void)
{
    CASE("the carrier flash comes from the config's ManufacturerData; parking follows it");
    reset_bench();
    CHECK(od_carrier_pins_declared(&cfg) == &desc);
    cfg.manufacturer_data.manufacturer_id = 2u;
    CHECK(od_carrier_pins_declared(&cfg) == NULL);
    CHECK(od_carrier_pins_declared(NULL) == NULL);
    mode[CS] = mode[SCK] = mode[MISO] = mode[MOSI] = MODE_OUT;
    od_rail_park_carrier_pins();
    CHECK(!carrier_parked());
    cfg.manufacturer_data.manufacturer_id = 1u;
    od_rail_park_carrier_pins();
    CHECK(carrier_parked());

    CASE("a config that did not load declares nothing, even with EN04 ManufacturerData");
    cfg.loaded = false;
    CHECK(od_carrier_pins_declared(&cfg) == NULL);
    mode[CS] = mode[SCK] = mode[MISO] = mode[MOSI] = MODE_OUT;
    od_rail_park_carrier_pins();
    CHECK(!carrier_parked());
}

int main(int argc, char **argv)
{
    (void)argv;
    rail_active_low = argc > 1;
    /* First power-up of the boot: the conditioning latch is per boot, so this runs first. */
    storage_first_wake();
    display_only_wake();
    admission_rounding();
    shared_rail();
    restore_cases();
    unconfirmed_idle();
    lost_wake();
    lifecycle();
    declared_board();
    stuck_busy_fault(); /* ends with the fault latched, which only a reboot clears */
    return OD_CHECK_REPORT("nordic_rail");
}
