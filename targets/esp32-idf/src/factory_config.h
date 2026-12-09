#ifndef FACTORY_CONFIG_H
#define FACTORY_CONFIG_H

#include <stdint.h>
#include <stdbool.h>
#include "config_parser.h"

// Optional build-time factory config embed (scripts/factory_config_gen.py).
#define FACTORY_CFG_MAGIC       0xFAC70A5A

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t len;
    uint8_t data[OD_CONFIG_MAX_SIZE];
} factory_flash_cfg_t;

#ifdef FACTORY_HAS_EMBED
extern const factory_flash_cfg_t g_factory_embed;
#endif

bool tryProvisionFactoryEmbed(void);

// Install-time config: the same record (magic, len, outer config packet, all little-endian) at
// offset 0 of this data partition, written by the web installer next to the firmware. A
// partition table without it has no record.
#define FACTORY_PARTITION_NAME    "odfactory"
#define FACTORY_PARTITION_SUBTYPE 0x40

// Consumes the record on the first boot that finds one: saved as the stored config when
// `configStored` is false, dropped otherwise, and the partition is erased either way, so a
// factory reset does not bring the config back and no copy of it stays outside NVS. Returns
// true only if a config was written. Unlike the embed, it does not start claim mode.
bool tryProvisionFactoryPartition(bool configStored);

#endif
