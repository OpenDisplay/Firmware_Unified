#pragma once
#include "fake_esp32.h"

struct sdmmc_host_t { int slot; };
struct sdmmc_card_t { struct { int sector_size; } csd; };
struct sdmmc_command_t {
    unsigned opcode, flags, timeout_ms;
    uint32_t response[4];
};
#define SCF_CMD_BC 0x20u
#define SCF_RSP_R0 0u
#define SCF_RSP_R1 0x1C00u

esp_err_t sdmmc_card_init(const sdmmc_host_t *, sdmmc_card_t *);
esp_err_t sdmmc_read_sectors(sdmmc_card_t *, void *, size_t, size_t);
