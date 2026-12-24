/* The image store and the action runner on the OM6626, as on BG22: fixed slots (od_imgstore) in
 * the SPI NOR the config's flash record names, the FLASH_* slot commands (od_cmd_flash.c) and the
 * 0xB2 action table with the local slideshow (od_action.c, od_slideshow.c). No store registry.
 *
 * The SlideTag's flash (JEDEC 5E 60 14, 1 MiB) is on GPIO0..3. It spends the idle time in deep
 * power-down: every command bracket and upload wakes it (0xAB) and puts it back (0xB9), with the
 * bus parked in between (od_om66_spi.c).
 *
 * The queue that turns a slot into a refresh is in od_om66_display.c, which owns the panel:
 * od_display_from_slot_arm(), od_action_app_display_busy() and od_action_app_invalidate(). */
#include "od_om66_sdk.h"

#include "od_om66_target.h"

#include "od_action.h"
#include "od_action_app.h"
#include "od_cfg_index.h"
#include "od_claim_app.h"
#include "od_claim_mode.h"
#include "od_color.h"
#include "od_config.h"
#include "od_flash_app.h"
#include "od_flash_record.h"
#include "od_hal_spi.h"
#include "od_hal_time.h"
#include "od_imgstore.h"
#include "od_led.h"
#include "od_log.h"
#include "od_slideshow.h"
#include "od_xfer.h"

#include <limits.h>

#define NOR_CMD_RELEASE_PD 0xABu
#define NOR_CMD_POWER_DOWN 0xB9u

static od_hal_spi_pins_t s_pins;
static bool s_have_pins;
static bool s_awake;

static bool flash_pins(od_hal_spi_pins_t *pins, bool *conflict)
{
    const struct od_config *cfg = od_om66_config();
    const struct FlashConfig *fc;

    *conflict = false;
    if (!od_om66_config_loaded()) {
        return false;
    }
    fc = od_nor_record_select(cfg->flash_configs, cfg->flash_config_count, conflict);
    if (fc == NULL) {
        return false;
    }
    *pins = (od_hal_spi_pins_t){
        .mosi = fc->mosi_pin, .miso = fc->miso_pin, .sck = fc->sck_pin, .cs = fc->cs_pin,
    };
    return true;
}

void od_flash_store_wake(void)
{
    const uint8_t cmd = NOR_CMD_RELEASE_PD;

    if (s_awake || !s_have_pins || od_hal_spi_open(&s_pins) != OD_HAL_SPI_OK) {
        return;
    }
    (void)od_hal_spi_xfer(&cmd, 1u, NULL, 0u);
    od_hal_delay_us(50u);
    s_awake = true;
}

void od_flash_store_sleep(void)
{
    const uint8_t cmd = NOR_CMD_POWER_DOWN;

    /* An upload in progress keeps the part awake between its chunks. */
    if (!s_awake || od_imgstore_storing()) {
        return;
    }
    (void)od_hal_spi_xfer(&cmd, 1u, NULL, 0u);
    od_hal_spi_close();
    s_awake = false;
}

/* Mounted for the first display's frame: a slot holds one full 0x0070 frame for that panel.
 * A config without a flash record or a display leaves the store unmounted, and the slot
 * commands answer as on a device without one. */
void od_om66_imgstore_mount(void)
{
    const struct od_config *cfg = od_om66_config();
    const struct DisplayConfig *d;
    od_color_geometry_t g;
    bool conflict;

    if (od_imgstore_status()->mounted) {
        od_flash_store_wake();
        od_imgstore_unmount();
        s_awake = true;
        od_flash_store_sleep();
    }
    s_have_pins = flash_pins(&s_pins, &conflict);
    if (!s_have_pins || cfg->display_count == 0u) {
        return;
    }
    d = &cfg->displays[0];
    if (od_color_display_geometry(d, d->color_scheme, &g) != OD_COLOR_OK) {
        return;
    }
    /* Mount wakes the part and leaves the bus open. */
    if (!od_imgstore_mount(&s_pins, od_cfg_frame_identity(d), g.total_bytes)) {
        od_log_warn("flash: image store not available");
    } else {
        od_log_info("flash: %u slots", (unsigned)od_imgstore_status()->slot_count);
    }
    s_awake = true;
    od_flash_store_sleep();
}

/* Claim and factory reset: every slot goes, mounted or not. No flash record is not a failure;
 * an ambiguous one is. */
bool od_claim_app_erase_images(void)
{
    od_hal_spi_pins_t pins;
    bool conflict;
    bool ok;

    od_slideshow_reset();
    if (!flash_pins(&pins, &conflict)) {
        return !conflict;
    }
    ok = od_imgstore_erase_part(&pins);
    s_awake = false;
    od_om66_imgstore_mount();
    return ok;
}

/* ---- the action runner ---- */

/* BOOT can draw a slot, so like the boot screen it waits until this start can no longer be a step of
 * the power-cycle pattern, and does not follow a render that reset the chip. */
static bool s_boot_trigger;

/* The table is read through od_cfg_index, built for the config in use before the reload
 * validates the table against it. Claim mode runs none of the device's own content. */
void od_om66_action_reload(bool boot)
{
    if (!od_cfg_index_current()) {
        (void)od_cfg_index_build();
    }
    od_action_reload(od_hal_uptime_ms());
    s_boot_trigger = boot && !od_claim_mode_active() && !od_om66_render_died();
}

void od_om66_action_service(void)
{
    /* Not while a picture is on its way or a button waits: BOOT would draw over the one and take
     * the place of the other. */
    if (s_boot_trigger && !od_claim_mode_defer_boot_screen() && !od_xfer_active() &&
        !od_action_busy()) {
        s_boot_trigger = false;
        od_action_trigger(OD_TRIG_BOOT, 0u);
    }
    if (od_cfg_index_current()) {
        (void)od_action_service(od_hal_uptime_ms());
    }
}

void od_om66_action_picture_drawn(void)
{
    s_boot_trigger = false;
}

/* One flash of the first LED: mode "run" with brightness - 1 above it, one loop, one group. */
void od_action_app_led(uint8_t colour, uint8_t brightness)
{
    const uint8_t b = brightness == 0u ? 1u : brightness > 16u ? 16u : brightness;
    const uint8_t pattern[OD_LED_PATTERN_LEN] = {
        [0] = (uint8_t)(0x01u | ((uint8_t)(b - 1u) << 4)), [1] = colour, [2] = 0x11u, [3] = 0x02u,
    };

    (void)od_om66_led_activate(0u, pattern, sizeof pattern);
}

void od_action_app_led_stop(void)
{
    (void)od_om66_led_stop(0u, true);
}

bool od_action_app_display_slot(uint8_t slot)
{
    return od_display_from_slot_arm(slot);
}

uint32_t od_action_app_lock(void)
{
    const uint32_t primask = __get_PRIMASK();

    __disable_irq();
    return primask;
}

void od_action_app_unlock(uint32_t key)
{
    if (key == 0u) {
        __enable_irq();
    }
}

void od_action_app_buzzer(uint8_t melody)
{
    (void)melody; /* unreachable: has_buzzer() is false */
}

/* The buzzer plays CMD_BUZZER melodies; the action table's melody ids are not mapped yet. */
bool od_action_app_has_buzzer(void)
{
    return false;
}

bool od_action_app_has_nfc_field(void)
{
    return false;
}

int8_t od_action_app_temperature_c(void)
{
    const float c = od_om66_chip_temperature_c();

    if (c < -128.0f || c > 127.0f) {
        return INT8_MIN;
    }
    return (int8_t)c;
}
