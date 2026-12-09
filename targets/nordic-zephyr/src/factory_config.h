#ifndef FACTORY_CONFIG_H
#define FACTORY_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#include "od_config_asm.h" /* OD_CONFIG_MAX_SIZE */

/*
 * Optional build-time factory config embed. scripts/factory_config_gen.py runs as
 * a PlatformIO pre-build step and (when OPENDISPLAY_FACTORY_CONFIG_HEX / the
 * custom_factory_config_hex option is set) writes src/generated/factory_config_data.c
 * defining g_factory_embed and adds -DFACTORY_HAS_EMBED. Otherwise it writes a
 * stub and this file's provisioning path compiles to a no-op. Ported from the
 * reference firmware (Firmware/src/factory_config.{h,cpp}); the generator's
 * MAX_PACKET (tools/config_packet.py) equals OD_CONFIG_MAX_SIZE so data[] fits the
 * padded blob exactly.
 */
#define FACTORY_CFG_MAGIC 0xFAC70A5Au

typedef struct __attribute__((packed)) {
  uint32_t magic;
  uint32_t len;
  uint8_t data[OD_CONFIG_MAX_SIZE];
} factory_flash_cfg_t;

#ifdef FACTORY_HAS_EMBED
extern const factory_flash_cfg_t g_factory_embed;
#endif

/*
 * If a valid factory embed is present and no valid config is stored yet, persist
 * the embedded packet to settings/NVS. Returns true only if a config was written.
 */
bool tryProvisionFactoryEmbed(void);

/*
 * Install-time config: the same record (magic, len, outer config packet, all
 * little-endian) at the start of the MCUboot secondary slot, which is empty after
 * a USB install. The installer puts it there with the firmware; MCUboot sees no
 * image in it. Layouts without a secondary slot have no record.
 *
 * Consumes the record on the first boot that finds one: saved as the stored config
 * when `config_stored` is false, dropped otherwise, and its flash is erased either
 * way, so a factory reset does not bring the config back and no copy of it stays
 * outside settings. Returns true only if a config was written. Unlike the embed, it
 * does not start claim mode.
 */
#define FACTORY_SLOT_BYTES 0x2000u    /* whole 4 KiB pages covering the largest record */
#define FACTORY_SLOT_PAYLOAD_AT 16u   /* OD_CONFIG_STORE_HEADER_SIZE */
bool tryProvisionFactorySlot(bool config_stored);

#endif
