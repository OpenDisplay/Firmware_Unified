#include "factory_config.h"
#include "od_log.h"

#include <stdio.h>
#include <string.h>

#include "od_hal_nvs.h"
#include "od_hal_secret.h"
#include "od_factory_reset.h"
#include "od_config_store.h"
#include "opendisplay_protocol.h"
#include <zephyr/storage/flash_map.h>

#include "opendisplay_config_storage.h"

/*
 * CRC-16/CCITT-FALSE over the outer config packet body with the two length
 * bytes forced to zero — the canonical toolbox config CRC, matching the
 * reference firmware (factory_config.cpp toolboxOuterCrc) and the generator
 * (tools/config_packet.py outer_packet_crc). Kept local so this file has no
 * dependency on the parser's static helper.
 */
static uint16_t factory_outer_crc16(const uint8_t *data, uint32_t body_len)
{
  uint16_t crc = 0xFFFFu;

  for (uint32_t i = 0; i < body_len; i++) {
    const uint8_t b = (i < 2u) ? 0u : data[i];

    crc ^= (uint16_t)((uint16_t)b << 8);
    for (int bit = 0; bit < 8; bit++) {
      if ((crc & 0x8000u) != 0u) {
        crc = (uint16_t)(((uint32_t)crc << 1) ^ 0x1021u);
      } else {
        crc = (uint16_t)((uint32_t)crc << 1);
      }
    }
  }
  return crc;
}

static bool factory_packet_valid(const uint8_t *data, uint32_t len)
{
  if (len < 4u || len > OD_CONFIG_MAX_SIZE) {
    return false;
  }
  const uint16_t declared = (uint16_t)data[0] | ((uint16_t)data[1] << 8);

  if (declared != len) {
    return false;
  }
  const uint16_t calc = factory_outer_crc16(data, len - 2u);
  const uint16_t given = (uint16_t)data[len - 2u] | ((uint16_t)data[len - 1u] << 8);

  return given == calc;
}

#ifdef FACTORY_HAS_EMBED
static bool factory_embed_present(const factory_flash_cfg_t *fc)
{
  if (fc == NULL || fc->magic != FACTORY_CFG_MAGIC) {
    return false;
  }
  if (fc->len < 4u || fc->len > OD_CONFIG_MAX_SIZE) {
    return false;
  }
  return factory_packet_valid(fc->data, fc->len);
}
#endif

bool tryProvisionFactoryEmbed(void)
{
#ifdef FACTORY_HAS_EMBED
  uint32_t len;
  if (!factory_embed_present(&g_factory_embed) || od_hal_nvs_size(&len) != OD_HAL_NVS_ENOENT) {
    return false;
  }

  od_log_info("No stored config; provisioning from factory embed...");
  if (saveConfig((uint8_t *)(void *)g_factory_embed.data, g_factory_embed.len)) {
    od_log_info("Factory config saved to settings");
    return true;
  }

  od_log_error("Factory embed present but saveConfig failed");
#endif
  return false;
}

#ifdef PM_MCUBOOT_SECONDARY_ID
static bool retire_slot(const struct flash_area *fa)
{
  if (flash_area_erase(fa, 0, FACTORY_SLOT_BYTES) == 0) {
    return true;
  }
  /* Clearing the magic's bits needs no erase and is enough to retire the record. */
  const uint32_t retired = 0u;
  od_log_error("Factory slot record erase failed");
  return flash_area_write(fa, 0, &retired, sizeof(retired)) == 0;
}
#endif

bool retireFactorySlot(void)
{
#ifdef PM_MCUBOOT_SECONDARY_ID
  const struct flash_area *fa;
  uint32_t magic;

  if (flash_area_open(PM_MCUBOOT_SECONDARY_ID, &fa) != 0) {
    return false;
  }
  bool ok = flash_area_read(fa, 0, &magic, sizeof(magic)) == 0 &&
            (magic != FACTORY_CFG_MAGIC || retire_slot(fa));
  flash_area_close(fa);
  return ok;
#else
  return true;
#endif
}

bool tryProvisionFactorySlot(void)
{
#ifdef PM_MCUBOOT_SECONDARY_ID
  const struct flash_area *fa;
  struct {
    uint32_t magic;
    uint32_t len;
  } head;
  bool saved = false;

  if (flash_area_open(PM_MCUBOOT_SECONDARY_ID, &fa) != 0) {
    return false;
  }
  if (flash_area_read(fa, 0, &head, sizeof(head)) != 0 || head.magic != FACTORY_CFG_MAGIC) {
    flash_area_close(fa);
    return false;
  }

  uint8_t marker[OD_FR_OS2R_LEN];
  if (od_hal_secret_lookup(OD_HAL_SECRET_MARKER, marker, sizeof(marker)) != OD_SECRET_MISSING) {
    goto cleanup;
  }

  uint32_t cap = 0u;
  /* Read to where the stored record keeps its payload, so the save does not copy it. */
  uint8_t *packet = opendisplay_config_workspace(&cap) + FACTORY_SLOT_PAYLOAD_AT;

  if (head.len < 4u || head.len > OD_CONFIG_MAX_SIZE || head.len + FACTORY_SLOT_PAYLOAD_AT > cap) {
    od_log_error("Invalid factory slot length");
  } else if (flash_area_read(fa, sizeof(head), packet, head.len) != 0) {
    goto cleanup;
  } else if (!factory_packet_valid(packet, head.len)) {
    od_log_error("Factory slot record is not a valid config packet");
  } else if (saveConfig(packet, head.len)) {
    od_log_info("Config imported from the factory slot record");
    saved = true;
  } else {
    od_log_error("Factory slot record present but saveConfig failed");
    const uint8_t error = od_config_store_save_error();
    if (error == OD_ERR_CONFIG_WRITE_FAILED || error == OD_ERR_CONFIG_WRITE_BUSY) {
      goto cleanup;
    }
  }

  (void)retire_slot(fa);
cleanup:
  flash_area_close(fa);
  return saved;
#else
  return false;
#endif
}
