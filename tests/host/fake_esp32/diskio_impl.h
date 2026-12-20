#pragma once
#include "fake_esp32.h"
#include "ff.h"

#define FF_DRV_NOT_USED 0xffu
enum { STA_NOINIT = 1, CTRL_SYNC = 0, GET_SECTOR_COUNT = 1, GET_SECTOR_SIZE = 2 };
using DSTATUS = BYTE;
enum DRESULT { RES_OK, RES_ERROR, RES_PARERR };
struct ff_diskio_impl_t {
    DSTATUS (*init)(BYTE);
    DSTATUS (*status)(BYTE);
    DRESULT (*read)(BYTE, BYTE *, DWORD, UINT);
    DRESULT (*write)(BYTE, const BYTE *, DWORD, UINT);
    DRESULT (*ioctl)(BYTE, BYTE, void *);
};
esp_err_t ff_diskio_get_drive(BYTE *);
void ff_diskio_register(BYTE, const ff_diskio_impl_t *);
#define ff_diskio_unregister(disk) ff_diskio_register(disk, nullptr)
