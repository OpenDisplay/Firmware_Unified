#include "od_cmd_flash.h"

#include "od_cfg_index.h"
#include "od_color.h"
#include "od_flash_record.h"
#include "od_hal_time.h"
#include "od_imgstore.h"
#include "od_slideshow.h"
#include "opendisplay_ble.h"

#define NOR_CMD_RELEASE_PD 0xABu
#define NOR_CMD_POWER_DOWN 0xB9u

static bool s_awake;

static bool od_imgstore_pins(const struct od_config *cfg, od_hal_spi_pins_t *pins, bool *conflict)
{
  const struct FlashConfig *fc = od_nor_record_select(cfg->flash_configs,
                                                     cfg->flash_config_count, conflict);
  if (fc == NULL) {
    return false;
  }
  *pins = (od_hal_spi_pins_t){
    .mosi = fc->mosi_pin, .miso = fc->miso_pin,
    .sck = fc->sck_pin, .cs = fc->cs_pin,
  };
  return true;
}

void od_flash_store_mount(const struct od_config *cfg)
{
  od_hal_spi_pins_t pins;
  od_color_geometry_t g;
  const struct DisplayConfig *d = &cfg->displays[0];

  if (cfg->display_count > 0u && od_imgstore_pins(cfg, &pins, NULL) &&
      od_color_display_geometry(d, d->color_scheme, &g) == OD_COLOR_OK &&
      !od_imgstore_mount(&pins, od_cfg_frame_identity(d), g.total_bytes)) {
    od_imgstore_unmount();
  }
  /* A mounted part is awake, with the bus open. */
  s_awake = od_imgstore_status()->mounted;
  od_flash_store_sleep();
}

bool opendisplay_ble_erase_images(void)
{
  od_hal_spi_pins_t pins;
  bool conflict;

  od_slideshow_reset();
  if (!od_imgstore_pins(opendisplay_get_global_config(), &pins, &conflict)) {
    return !conflict;
  }
  return od_imgstore_erase_part(&pins);
}

/* The part sleeps with the bus closed between uses: its standby current would drain the battery. */
void od_flash_store_wake(void)
{
  const uint8_t cmd = NOR_CMD_RELEASE_PD;
  od_hal_spi_pins_t pins;

  if (s_awake || !od_imgstore_status()->mounted ||
      !od_imgstore_pins(opendisplay_get_global_config(), &pins, NULL) ||
      od_hal_spi_open(&pins) != OD_HAL_SPI_OK) {
    return;
  }
  (void)od_hal_spi_xfer(&cmd, 1u, NULL, 0u);
  od_hal_delay_us(50u);
  s_awake = true;
}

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
