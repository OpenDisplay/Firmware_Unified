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

#if OD_STORE_LEGACY_OWNER && !OD_CAP_STORE_ADOPT
#include "od_flash_nor.h"
#include "od_module_mark.h"

static od_legacy_mark_t s_module_mark;

/* The module stays fixed. Sample its identity and marks once while mount owns the bus. */
static od_legacy_mark_t module_mark(void)
{
    static uint8_t page[OD_STORE_MARK_PAGE_SIZE];
    const od_flash_nor_info_t *nor = od_flash_nor_info();
    uint8_t ids[3], uid[16], medium[OD_STORE_MARK_ID_SIZE], device[OD_STORE_MARK_ID_SIZE];
    od_store_mark_log_t log;

    if (!nor->present || nor->size_bytes != od_imgstore_status()->capacity ||
        !module_read_ids(ids, uid) || ids[0] != nor->manufacturer || ids[1] != nor->mem_type ||
        ids[2] != nor->capacity_code || !od_flash_nor_read(0u, page, OD_STORE_MARK_PREFIX_SIZE)) {
        return OD_LEGACY_MARK_UNPROVEN;
    }
    const uint32_t bind = od_store_mark_bind_raw(page, 0u, nor->size_bytes);
    od_store_mark_log_init(&log);
    for (uint8_t i = OD_STORE_MARK_PAGE_FIRST; i <= OD_STORE_MARK_PAGE_LAST; ++i) {
        if (!od_flash_nor_read((uint32_t)i * sizeof page, page, sizeof page) ||
            !od_store_mark_log_page(&log, i, page)) {
            return OD_LEGACY_MARK_UNREADABLE;
        }
    }
    medium_of(ids, uid, medium);
    od_store_mark_device(device);
    return od_store_mark_adopted(od_store_mark_log_current(&log), device, medium, bind) != 0u
        ? OD_LEGACY_MARK_ADOPTED : OD_LEGACY_MARK_UNADOPTED;
}

od_legacy_mark_t od_store_adopt_app_legacy_mark(bool erase)
{
    (void)erase;
    return od_imgstore_status()->mounted ? s_module_mark : OD_LEGACY_MARK_UNPROVEN;
}
#endif

#define NOR_CMD_RELEASE_PD 0xABu
#define NOR_CMD_POWER_DOWN 0xB9u

/* Module wiring, used as plain SPI: IO0 P0.20, IO1 P0.24, SCK P0.21, CSN P0.25. */
static const od_hal_spi_pins_t s_pins = { .mosi = 0x14u, .miso = 0x18u, .sck = 0x15u, .cs = 0x19u };

static bool s_awake;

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
#if OD_STORE_LEGACY_OWNER && !OD_CAP_STORE_ADOPT
    s_module_mark = od_imgstore_status()->mounted ? module_mark() : OD_LEGACY_MARK_UNPROVEN;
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
#if OD_RAW_STORE_CONTEXTS
    if (!od_imgstore_written_matches()) {
        od_flash_store_abort();
        return false;
    }
#endif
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
/* The qualified build links the action runner (od_cmd_action.c). */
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
