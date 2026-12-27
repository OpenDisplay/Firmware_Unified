/* nordic_button: button presses that begin and end while the main loop sleeps or is busy. The real
 * opendisplay_button.c on simulated time: moving a contact raises its pin's interrupt, a due kernel
 * timer runs in between, and the loop passes as often as main.c does. */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>

#include "od_action.h"
#include "od_adv_app.h"
#include "od_check.h"
#include "od_claim_mode.h"
#include "od_gpio.h"
#include "od_runtime_types.h"
#include "od_sec2_app.h"
#include "opendisplay_ble.h"
#include "opendisplay_button.h"
#include "opendisplay_buzzer.h"
#include "opendisplay_config_parser.h"
#include "opendisplay_idle_wake.h"
#include "opendisplay_led.h"
#include "opendisplay_touch.h"

/* The keys of an EN04, active low. Key n is button id n and reports in MSD byte n, or all three in
 * byte 0 as on that board. */
static const uint8_t KEY[3] = { 0x03u, 0x1Cu, 0x04u };
static bool shared_byte;

/* main.c: the idle wait looks once a second and every 5 ms while an MSD update goes on air; a
 * connected loop looks every 10 ms. */
#define PASS_IDLE_MS      1000u
#define PASS_SETTLING_MS  5u
#define PASS_CONNECTED_MS 10u

static struct od_config cfg;
static uint32_t now_ms;
static uint32_t next_pass_ms;
static uint32_t pass_every_ms;
static unsigned settling_passes;
static bool loop_busy;
static bool woken;

static bool closed[256];
static od_gpio_irq_fn isr[256];
static bool no_irq[256];
static int lock_depth;
static bool booting;
static unsigned unlocked_looks; /* another interrupt could come in the middle of these */
static bool glitch_waits;       /* its interrupt, for the end of the lock */
static unsigned glitch_at_lock; /* key 0 moves in the n-th lock from now, before the pin is read */
static struct k_timer *timer;
static uint32_t timer_due_ms;

static bool claim_reserved;
static bool claim_mode;
static uint8_t msd[11];
static unsigned msd_updates;
static uint16_t actions[32];
static unsigned action_count;
static bool seen_down;          /* some MSD said "pressed" while the contact was closed */

const struct od_config *opendisplay_get_global_config(void) { return &cfg; }

void od_gpio_configure_input(uint8_t pin, bool pull_up, bool pull_down)
{
    (void)pull_up;
    (void)pull_down;
    isr[pin] = NULL;            /* configuring a pin again removes its trigger */
}
int od_gpio_read(uint8_t pin)
{
    unlocked_looks += lock_depth == 0 && !booting;
    return closed[pin] ? 0 : 1;
}
int od_gpio_config_irq(uint8_t pin, od_gpio_edge_t edge, od_gpio_irq_fn handler)
{
    if (no_irq[pin]) {
        return -1;
    }
    CHECK(edge == OD_GPIO_EDGE_BOTH);
    isr[pin] = handler;
    return 0;
}
void od_gpio_irq_lock(void)
{
    if (++lock_depth == 1 && glitch_at_lock > 0u && --glitch_at_lock == 0u) {
        closed[KEY[0]] = !closed[KEY[0]];
        glitch_waits = true;
    }
}
void od_gpio_irq_unlock(void)
{
    if (--lock_depth == 0 && glitch_waits) {
        glitch_waits = false;
        isr[KEY[0]]();
    }
}

void k_timer_init(struct k_timer *t, void (*expire)(struct k_timer *), void (*stop)(struct k_timer *))
{
    (void)stop;
    t->expire = expire;
    t->armed = false;
    timer = t;
}
void k_timer_start(struct k_timer *t, uint32_t delay, uint32_t period)
{
    CHECK(period == K_NO_WAIT);
    t->armed = true;
    timer_due_ms = now_ms + delay / K_MSEC(1);
}

void opendisplay_idle_wake(void) { woken = true; }
void opendisplay_ble_set_dynamic_byte(uint8_t index, uint8_t value) { msd[index] = value; }
void opendisplay_ble_update_msd(bool force)
{
    (void)force;
    ++msd_updates;
    settling_passes = 3u;
    for (unsigned i = 0u; i < 3u; ++i) {
        seen_down = seen_down || ((msd[i] & 0x80u) != 0u && closed[KEY[i]]);
    }
}
void od_adv_app_boost(void) {}
bool opendisplay_ble_claim_reserved(void)
{
    unlocked_looks += lock_depth == 0;
    return claim_reserved;
}
bool od_claim_mode_active(void) { return claim_mode; }
void od_action_trigger(uint8_t trigger, uint16_t arg)
{
    CHECK(trigger == OD_TRIG_BUTTON_PRESS);
    if (action_count < 32u) {
        actions[action_count++] = arg;
    }
}

bool opendisplay_touch_gpio_is_touch_int(uint8_t pin) { (void)pin; return false; }
bool od_sec2_app_display_busy(void) { return false; }
bool opendisplay_led_running(void) { return false; }
bool opendisplay_buzzer_running(void) { return false; }

static void wait_ms(uint32_t ms)
{
    while (ms-- > 0u) {
        ++now_ms;
        if (timer != NULL && timer->armed && now_ms >= timer_due_ms) {
            timer->armed = false;
            timer->expire(timer);
        }
        /* A claim keeps the loop running, but opendisplay_ble_process() leaves the buttons out. */
        if (loop_busy || claim_reserved || (!woken && now_ms < next_pass_ms)) {
            continue;
        }
        woken = false;
        opendisplay_button_process();
        next_pass_ms = now_ms + pass_every_ms;
        if (settling_passes > 0u) {
            --settling_passes;
            next_pass_ms = now_ms + PASS_SETTLING_MS;
        }
    }
}

static void move(uint8_t key, bool close)
{
    const uint8_t pin = KEY[key];

    if (closed[pin] != close) {
        closed[pin] = close;
        if (isr[pin] != NULL) {
            isr[pin]();
        }
    }
}

static void tap(uint8_t key, uint32_t ms)
{
    move(key, true);
    wait_ms(ms);
    move(key, false);
}

static uint8_t report(uint8_t key, unsigned count, bool pressed)
{
    return (uint8_t)(key | ((count & 0x0Fu) << 3) | (pressed ? 0x80u : 0u));
}

static void boot(uint32_t every_ms)
{
    struct BinaryInputs *in = cfg.binary_inputs;

    memset(&cfg, 0, sizeof(cfg));
    cfg.loaded = true;
    cfg.binary_input_count = 3u;
    for (uint8_t i = 0u; i < 3u; ++i) {
        memset(&in[i], 0, sizeof(in[i]));
        in[i].input_type = 1u;
        in[i].pins_used = in[i].invert = (uint8_t)(1u << i);
        in[i].input_pin_1 = KEY[0];
        in[i].input_pin_2 = KEY[1];
        in[i].input_pin_3 = KEY[2];
        in[i].button_data_byte_index = shared_byte ? 0u : i;
    }
    pass_every_ms = every_ms;
    next_pass_ms = now_ms;
    settling_passes = 0u;
    loop_busy = claim_reserved = claim_mode = woken = seen_down = false;
    action_count = 0u;
    memset(msd, 0, sizeof(msd));
    booting = true;
    opendisplay_button_init();
    booting = false;
    wait_ms(1u);
    CHECK(action_count == 0u);
}

/* Every press counts once, whenever it falls between two passes and however short it is. */
static void short_presses(uint32_t every_ms)
{
    unsigned count = 0u;

    boot(every_ms);
    for (uint32_t ms = 30u; ms <= 1500u; ms += 70u) {
        action_count = 0u;
        msd_updates = 0u;
        seen_down = false;
        wait_ms(137u);
        tap(0u, ms);
        wait_ms(2500u);
        ++count;
        CHECK(msd[0] == report(0u, count, false));
        CHECK(action_count == 1u && actions[0] == 1u << 0);
        CHECK(seen_down);       /* reported before the finger is off it, not at the next look */
        CHECK(msd_updates == 2u);
    }
}

static void bouncing_contact(uint32_t every_ms)
{
    boot(every_ms);
    wait_ms(300u);
    for (unsigned n = 1u; n <= 3u; ++n) {
        action_count = 0u;
        for (unsigned bounce = 0u; bounce < 4u; ++bounce) {
            tap(0u, 1u);
            wait_ms(1u);
        }
        tap(0u, 90u);
        for (unsigned bounce = 0u; bounce < 6u; ++bounce) {
            wait_ms(1u);
            tap(0u, 1u);
        }
        wait_ms(1500u);
        CHECK(msd[0] == report(0u, n, false));
        CHECK(action_count == 1u);
    }

    action_count = 0u;
    tap(0u, 2u);                /* nothing but a glitch on the line */
    wait_ms(1500u);
    CHECK(msd[0] == report(0u, 3u, false));
    CHECK(action_count == 0u);
}

static void loop_is_busy(void)
{
    CASE("a press that is over before the loop returns");
    boot(PASS_IDLE_MS);
    loop_busy = true;
    wait_ms(500u);
    tap(0u, 80u);
    wait_ms(2000u);
    CHECK(action_count == 0u);
    loop_busy = false;
    wait_ms(1500u);
    CHECK(msd[0] == report(0u, 1u, false));
    CHECK(action_count == 1u && actions[0] == 1u << 0);

    CASE("the next press begins while the loop draws what the last one asked for");
    action_count = 0u;
    move(0u, true);
    wait_ms(40u);
    CHECK(action_count == 1u);
    loop_busy = true;
    wait_ms(60u);
    move(0u, false);
    wait_ms(400u);
    tap(0u, 80u);
    wait_ms(2000u);
    loop_busy = false;
    wait_ms(1500u);
    CHECK(msd[0] == report(0u, 3u, false));
    CHECK(action_count == 2u);

    CASE("two buttons: the action runner holds one event, so only the newest press asks for one");
    action_count = 0u;
    loop_busy = true;
    tap(1u, 80u);
    wait_ms(100u);
    tap(0u, 80u);
    wait_ms(1000u);
    loop_busy = false;
    wait_ms(1500u);
    CHECK(msd[0] == report(0u, 4u, false));
    CHECK(msd[1] == report(1u, 1u, false));
    CHECK(action_count == 1u && actions[0] == 1u << 0);

    action_count = 0u;
    loop_busy = true;
    tap(0u, 80u);
    wait_ms(100u);
    tap(1u, 80u);
    wait_ms(1000u);
    loop_busy = false;
    wait_ms(1500u);
    CHECK(action_count == 1u && actions[0] == 1u << 1);

    action_count = 0u;
    loop_busy = true;
    move(0u, true);
    wait_ms(100u);
    tap(1u, 80u);
    wait_ms(100u);
    move(0u, false);            /* the newest change, but not the newest press */
    wait_ms(1000u);
    loop_busy = false;
    wait_ms(1500u);
    CHECK(msd[0] == report(0u, 6u, false));
    CHECK(action_count == 1u && actions[0] == 1u << 1);

    CASE("two presses close together: the newest asks last, also if the older contact bounces");
    for (uint32_t apart = 1u; apart <= 25u; ++apart) {
        for (unsigned variant = 0u; variant < 8u; ++variant) {
            const uint8_t older = variant & 1u;
            const uint8_t newer = older ^ 1u;

            boot(PASS_IDLE_MS);
            loop_busy = (variant & 2u) != 0u;
            move(older, true);
            wait_ms(apart);
            move(newer, true);
            if ((variant & 4u) != 0u) {
                wait_ms(1u);
                move(older, false);
                wait_ms(1u);
                move(older, true);
            }
            wait_ms(40u);
            move(older, false);
            move(newer, false);
            wait_ms(40u);
            if (loop_busy) {
                loop_busy = false;
                wait_ms(1500u);
                CHECK(action_count == 1u);
            }
            CHECK(action_count > 0u && actions[action_count - 1u] == 1u << newer);
        }
    }
}

/* The buttons share one timer, so it can fire right after another one began to move. */
static void glitch_next_to_a_press(void)
{
    CASE("a glitch on one button while another one is pressed is no press");
    for (uint32_t at = 1u; at <= 40u; ++at) {
        for (uint32_t ms = 1u; ms <= 9u; ++ms) {
            boot(PASS_IDLE_MS);
            move(0u, true);
            wait_ms(at);
            tap(1u, ms);
            wait_ms(100u);
            move(0u, false);
            wait_ms(1500u);
            CHECK(msd[0] == report(0u, 1u, false));
            CHECK(msd[1] == 0u);
            CHECK(action_count == 1u && actions[0] == 1u << 0);
        }
    }
}

static void claim(void)
{
    CASE("a press made during a claim starts nothing after it");
    boot(PASS_CONNECTED_MS);
    claim_reserved = true;
    tap(0u, 80u);
    wait_ms(3000u);
    claim_reserved = false;
    wait_ms(1500u);
    CHECK(action_count == 0u);
    tap(0u, 80u);
    wait_ms(1500u);
    CHECK(action_count == 1u);

    CASE("a press made just before the claim ends or begins starts nothing after it");
    for (uint32_t before_ms = 1u; before_ms <= 15u; ++before_ms) {
        action_count = 0u;
        claim_reserved = true;
        wait_ms(500u);
        move(0u, true);
        wait_ms(before_ms);
        claim_reserved = false;
        wait_ms(80u);
        move(0u, false);
        wait_ms(1500u);
        CHECK(action_count == 0u);

        move(0u, true);
        wait_ms(before_ms);
        claim_reserved = true;
        wait_ms(80u);
        move(0u, false);
        wait_ms(500u);
        claim_reserved = false;
        wait_ms(1500u);
        CHECK(action_count == 0u);
    }
    tap(0u, 80u);
    wait_ms(1500u);
    CHECK(action_count == 1u);

    CASE("a press made during a claim stays one when a contact moves right after the claim");
    for (uint32_t ms = 1u; ms <= 15u; ++ms) {
        boot(PASS_CONNECTED_MS);
        claim_reserved = true;
        move(0u, true);
        wait_ms(ms);
        claim_reserved = false;
        tap(1u, 2u);
        wait_ms(100u);
        CHECK(msd[0] == report(0u, 1u, true));
        CHECK(action_count == 0u);
        move(0u, false);
        wait_ms(1500u);

        claim_reserved = true;
        tap(1u, 2u);            /* starts the timer that the buttons share */
        wait_ms(ms);
        tap(0u, 1u);
        claim_reserved = false;
        wait_ms(1u);
        tap(0u, 80u);           /* the same press, after a bounce */
        wait_ms(1500u);
        CHECK(msd[0] == report(0u, 2u, false));
        CHECK(action_count == 0u);
    }

    CASE("claim mode reads the buttons itself");
    claim_mode = true;
    action_count = 0u;
    tap(0u, 80u);
    wait_ms(1500u);
    CHECK(action_count == 0u);
}

static void glitch_while_the_loop_looks(void)
{
    CASE("a glitch in the moment the loop looks is no press, and no release of a held button");
    for (unsigned nth = 1u; nth <= 4u; ++nth) {
        for (unsigned held = 0u; held < 2u; ++held) {
            boot(PASS_CONNECTED_MS);
            move(0u, held != 0u);
            wait_ms(1500u);
            CHECK(action_count == held);
            glitch_at_lock = nth;
            for (unsigned ms = 0u; ms < 1500u && glitch_at_lock > 0u; ++ms) {
                wait_ms(1u);
            }
            CHECK(glitch_at_lock == 0u);
            wait_ms(1u);
            move(0u, held != 0u);
            wait_ms(1500u);
            CHECK(msd[0] == (held != 0u ? report(0u, 1u, true) : 0u));
            CHECK(action_count == held);
            move(0u, false);
            wait_ms(1500u);
        }
    }
}

static void held_since_boot(void)
{
    CASE("a button held since before the boot is no press");
    closed[KEY[0]] = true;
    boot(PASS_IDLE_MS);
    wait_ms(1500u);
    move(0u, false);
    wait_ms(1500u);
    CHECK(msd[0] == 0u || msd[0] == report(0u, 0u, false));
    CHECK(action_count == 0u);
}

/* nRF54L port 2 has no interrupts: a press the loop or the timer can see is still reported. */
static void pin_without_interrupt(void)
{
    CASE("a pin without an interrupt is still looked at");
    no_irq[KEY[0]] = true;
    boot(PASS_CONNECTED_MS);
    tap(0u, 80u);
    wait_ms(1500u);
    CHECK(msd[0] == report(0u, 1u, false));
    CHECK(action_count == 1u);
    no_irq[KEY[0]] = false;

    /* A tap on another key starts the timer, which finds key 1 down after 8 ms. */
    no_irq[KEY[1]] = true;
    for (uint32_t ms = 8u; ms <= 40u; ++ms) {
        CASE("a press that the timer finds during a claim starts nothing after it");
        boot(PASS_CONNECTED_MS);
        claim_reserved = true;
        tap(0u, 2u);
        move(1u, true);
        wait_ms(ms);
        claim_reserved = false;
        wait_ms(80u);
        CHECK(msd[1] == report(1u, 1u, true));
        CHECK(action_count == 0u);
        move(1u, false);
        wait_ms(1500u);

        CASE("a press that the timer finds is older than the next one on another key");
        boot(PASS_CONNECTED_MS);
        loop_busy = true;
        tap(2u, 2u);
        move(1u, true);
        wait_ms(ms);
        move(0u, true);
        wait_ms(80u);
        loop_busy = false;
        wait_ms(80u);
        CHECK(action_count == 1u && actions[0] == 1u << 0);
        move(0u, false);
        move(1u, false);
        wait_ms(1500u);
    }

    CASE("a glitch that the loop sees there is no press while the timer reads the buttons");
    for (uint32_t at = 1u; at <= 17u; ++at) {
        boot(PASS_CONNECTED_MS);
        move(0u, true);
        wait_ms(at);
        tap(1u, 2u);
        wait_ms(100u);
        CHECK(msd[1] == 0u);
        move(0u, false);
        wait_ms(1500u);
    }
    no_irq[KEY[1]] = false;

    CASE("a press that nobody has seen yet is older than the next one on another key");
    for (uint8_t older = 0u; older < 2u; ++older) {
        const uint8_t newer = older ^ 1u;

        no_irq[KEY[older]] = true;
        boot(PASS_CONNECTED_MS);
        loop_busy = true;
        move(older, true);
        wait_ms(50u);
        move(newer, true);
        wait_ms(80u);
        loop_busy = false;
        wait_ms(80u);
        CHECK(msd[older] == report(older, 1u, true));
        CHECK(action_count == 1u && actions[0] == 1u << newer);
        move(older, false);
        move(newer, false);
        wait_ms(1500u);
        no_irq[KEY[older]] = false;
    }
}

static void one_byte_for_all(void)
{
    CASE("buttons that share a byte: the newest change stays in it, whoever saw it first");
    shared_byte = true;
    for (unsigned variant = 0u; variant < 18u; ++variant) {
        const uint8_t older = (uint8_t)(variant % 3u);
        const uint8_t newer = (uint8_t)(variant / 3u % 3u);

        if (older == newer) {
            continue;
        }
        no_irq[KEY[newer]] = variant >= 9u;     /* only the loop sees it */
        boot(PASS_CONNECTED_MS);
        loop_busy = true;
        tap(older, 80u);
        wait_ms(100u);
        move(newer, true);
        wait_ms(50u);
        loop_busy = false;
        wait_ms(80u);
        CHECK(msd[0] == report(newer, 1u, true));
        move(newer, false);
        wait_ms(1500u);
        CHECK(msd[0] == report(newer, 1u, false));
        no_irq[KEY[newer]] = false;
    }
    shared_byte = false;
}

int main(void)
{
    CASE("short presses while nothing is connected");
    short_presses(PASS_IDLE_MS);
    CASE("short presses while connected");
    short_presses(PASS_CONNECTED_MS);
    CASE("a bouncing contact while nothing is connected");
    bouncing_contact(PASS_IDLE_MS);
    CASE("a bouncing contact while connected");
    bouncing_contact(PASS_CONNECTED_MS);
    loop_is_busy();
    glitch_next_to_a_press();
    glitch_while_the_loop_looks();
    claim();
    held_since_boot();
    pin_without_interrupt();
    one_byte_for_all();
    CHECK(lock_depth == 0);
    CASE("no interrupt comes in the middle of a look at a pin");
    CHECK(unlocked_looks == 0u);
    return OD_CHECK_REPORT("nordic_button");
}
