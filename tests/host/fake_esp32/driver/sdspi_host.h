#pragma once
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "sdmmc_cmd.h"

using sdspi_dev_handle_t = int;
struct sdspi_device_config_t {
    spi_host_device_t host_id;
    gpio_num_t gpio_cs, gpio_cd, gpio_wp;
    int8_t wait_for_miso = 0;
};
#define SDSPI_DEVICE_CONFIG_DEFAULT() {SPI2_HOST, 13, -1, -1}
#define SDSPI_HOST_DEFAULT() {SPI2_HOST, nullptr}

esp_err_t sdspi_host_init();
esp_err_t sdspi_host_init_device(const sdspi_device_config_t *, sdspi_dev_handle_t *);
esp_err_t sdspi_host_remove_device(sdspi_dev_handle_t);
esp_err_t sdspi_host_do_transaction(int, sdmmc_command_t *);
