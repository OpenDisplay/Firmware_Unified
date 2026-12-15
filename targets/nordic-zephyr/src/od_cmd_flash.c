/* SPI NOR power and mount on the XIAO module, and unsupported action commands. */
#include "od_cmd_flash.h"

#include "od_cmd_app.h"
#include "od_cfg_index.h"
#include "od_color.h"
#include "od_hal_spi.h"
#include "od_hal_time.h"
#include "od_imgstore.h"
#include "od_log.h"
#include "od_reply.h"
#include "opendisplay_ble.h"
#include "opendisplay_config_parser.h"
#include "opendisplay_protocol.h"

#ifdef CONFIG_OD_NORDIC_STORE_REGISTRY
#include "od_store_nordic.h"
#endif

#ifdef CONFIG_OD_NORDIC_RAW_RECOVERY_ADAPTER_TEST
#include <hal/nrf_qspi.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/kernel.h>

#include "od_raw_nor_nrf52840.h"
#include "od_watchdog_app.h"
#endif

#define NOR_CMD_RELEASE_PD 0xABu
#define NOR_CMD_POWER_DOWN 0xB9u

/* Module wiring, used as plain SPI: IO0 P0.20, IO1 P0.24, SCK P0.21, CSN P0.25. */
static const od_hal_spi_pins_t s_pins = { .mosi = 0x14u, .miso = 0x18u, .sck = 0x15u, .cs = 0x19u };

static bool s_awake;
#ifdef CONFIG_OD_NORDIC_RAW_RECOVERY_ADAPTER_TEST
static k_tid_t s_loop_thread;

void od_nrf52840_nor_bind_loop_thread(void)
{
    s_loop_thread = k_current_get();
}

const od_hal_spi_pins_t *od_nrf52840_nor_claim(void)
{
    /* Config changes and direct GPIO flash power-down run on the main thread. */
    if (IS_ENABLED(CONFIG_NORDIC_QSPI_NOR) ||
        NRF_QSPI->ENABLE != (QSPI_ENABLE_ENABLE_Disabled << QSPI_ENABLE_ENABLE_Pos) ||
        k_is_in_isr() || k_current_get() != s_loop_thread || !od_nrf52840_nor_bus_acquire()) {
        return NULL;
    }
    if (s_awake || od_imgstore_status()->mounted) {
        od_nrf52840_nor_bus_release();
        return NULL;
    }
    return &s_pins;
}

bool od_nrf52840_nor_board_id(uint8_t id[8])
{
    return hwinfo_get_device_id(id, 8u) == 8;
}

void od_nrf52840_nor_yield(void)
{
    od_watchdog_app_service();
    k_msleep(1);
}
#endif

void od_flash_store_wake(void)
{
    const uint8_t cmd = NOR_CMD_RELEASE_PD;

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
    /* Parked while U5 was driven: the restore probes the part, leaving it awake. */
    if (!s_awake && od_store_nordic_module_parked()) {
        s_awake = od_store_nordic_module_unpark();
        return;
    }
#endif
    if (s_awake || od_hal_spi_open(&s_pins) != OD_HAL_SPI_OK) {
        return;
    }
    (void)od_hal_spi_xfer(&cmd, 1u, NULL, 0u);
    od_hal_delay_us(50u);
    s_awake = true;
}

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
bool od_flash_store_awake(void)
{
    return s_awake;
}

void od_flash_store_unmount(void)
{
    if (od_store_status()->mounted) {
        od_flash_store_wake();
        od_imgstore_unmount();
        s_awake = false;
    }
}

void od_flash_store_mounted(void)
{
    s_awake = true;
    od_flash_store_sleep();
}
#endif

void od_flash_store_sleep(void)
{
    const uint8_t cmd = NOR_CMD_POWER_DOWN;

    if (!s_awake) {
        return;
    }
    (void)od_hal_spi_xfer(&cmd, 1u, NULL, 0u);
    od_hal_spi_close();
    s_awake = false;
}

void od_flash_store_mount(void)
{
    const struct od_config *cfg = opendisplay_get_global_config();
    const struct DisplayConfig *d;
    od_color_geometry_t g;

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
    /* A config write that keeps the mounted layout keeps the stores' proofs, and with them the
     * ordered slideshow's position. */
    if (cfg != NULL && cfg->loaded && cfg->display_count != 0u &&
        od_color_display_geometry(&cfg->displays[0], cfg->displays[0].color_scheme, &g) ==
            OD_COLOR_OK &&
        od_store_nordic_keep(od_cfg_frame_identity(&cfg->displays[0]), g.total_bytes)) {
        return;
    }
#endif
    if (od_store_status()->mounted) {
        od_flash_store_wake();
        od_imgstore_unmount();
        s_awake = false;
    }
    if (cfg == NULL || !cfg->loaded || cfg->display_count == 0u) {
#ifdef CONFIG_OD_NORDIC_STORE_REGISTRY
        od_store_nordic_reload(0u, 0u);
#endif
        return;
    }
    d = &cfg->displays[0];
    if (od_color_display_geometry(d, d->color_scheme, &g) !=
        OD_COLOR_OK) {
#ifdef CONFIG_OD_NORDIC_STORE_REGISTRY
        od_store_nordic_reload(0u, 0u);
#endif
        return;
    }
#ifdef CONFIG_OD_NORDIC_STORE_REGISTRY
    if (!od_store_nordic_mount(&s_pins, od_cfg_frame_identity(d), g.total_bytes)) {
        od_log_warn("flash: image store not available");
        return;
    }
#else
    /* mount wakes the part itself and leaves the bus open. */
    if (!od_imgstore_mount(&s_pins, od_cfg_frame_identity(d), g.total_bytes)) {
        od_log_warn("flash: image store not available");
    }
#endif
    s_awake = true;
    od_flash_store_sleep();
}

bool od_flash_store_erase_part(void)
{
    const bool ok = od_imgstore_erase_part(&s_pins);

    s_awake = false;
#ifdef CONFIG_OD_NORDIC_STORE_REGISTRY
    od_store_nordic_reload(0u, 0u);
#endif
    return ok;
}

bool od_flash_store_begin(uint8_t slot, uint16_t w, uint16_t h, uint8_t scheme, uint32_t len)
{
    od_flash_store_wake();
    const bool ok = od_store_begin(slot, w, h, scheme, 1u, len);
    if (!ok) {
        od_flash_store_sleep();
    }
    return ok;
}

bool od_flash_store_finish(void)
{
    uint32_t digest = 0u;
    const bool ok = od_store_finish(&digest);

    od_flash_store_sleep();
    return ok;
}

void od_flash_store_abort(void)
{
    od_store_abort();
    od_flash_store_sleep();
}

#ifndef CONFIG_OD_NORDIC_STORE_QUALIFIED
/* The qualified test build links the action runner (od_cmd_action.c). */
static od_cmd_result_t nack(const od_cmd_ctx_t *ctx, uint16_t op)
{
    const uint8_t r[2] = { RESP_NACK, (uint8_t)op };

    (void)od_reply(ctx->r, &ctx->rp, r, sizeof r);
    return OD_CMD_NACK;
}

od_cmd_result_t od_cmd_app_action_info(const od_cmd_ctx_t *ctx, od_span_t body)
{
    (void)body;
    return nack(ctx, CMD_ACTION_INFO);
}

od_cmd_result_t od_cmd_app_action_fire(const od_cmd_ctx_t *ctx, od_span_t body)
{
    (void)body;
    return nack(ctx, CMD_ACTION_FIRE);
}
#endif
