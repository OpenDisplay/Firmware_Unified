#pragma once
#include "fake_esp32.h"
#include "ff.h"

#define FF_DRV_NOT_USED 0xffu
esp_err_t ff_diskio_get_drive(BYTE *);
void ff_diskio_unregister(BYTE);
