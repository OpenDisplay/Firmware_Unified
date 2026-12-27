#pragma once
#include "fake_esp32.h"

struct sdmmc_command_t;
struct sdmmc_host_t { int slot; esp_err_t (*do_transaction)(int, sdmmc_command_t *); };
struct sdmmc_card_t {
    struct { int sector_size; uint32_t capacity; } csd;
    struct { int mfg_id, oem_id; char name[8]; int revision, serial, date; } cid;
};
struct sdmmc_command_t {
    unsigned opcode, flags, timeout_ms;
    void *data;
    size_t datalen;
    uint32_t response[4];
};
#define SCF_CMD_BC 0x20u
#define SCF_CMD_READ 0x10u
#define SCF_CMD_ADTC 0x0u
#define SCF_RSP_R0 0u
#define SCF_RSP_PRESENT 0x1000u
#define SCF_RSP_R1 0x1C00u

esp_err_t sdmmc_card_init(const sdmmc_host_t *, sdmmc_card_t *);
esp_err_t sdmmc_read_sectors(sdmmc_card_t *, void *, size_t, size_t);
esp_err_t sdmmc_write_sectors(sdmmc_card_t *, const void *, size_t, size_t);
esp_err_t sdmmc_get_status(sdmmc_card_t *);
