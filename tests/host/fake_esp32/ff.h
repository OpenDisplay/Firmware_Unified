#pragma once
#include <stdint.h>

using BYTE = uint8_t;
struct FATFS {
    BYTE fs_type;
    BYTE win[512];
};
struct FF_DIR { bool open; };
struct FILINFO { char fname[13]; };
enum FRESULT { FR_OK, FR_DISK_ERR, FR_NO_FILESYSTEM };
enum { FS_FAT12 = 1, FS_FAT16, FS_FAT32 };

FRESULT f_mount(FATFS *, const char *, BYTE);
FRESULT f_opendir(FF_DIR *, const char *);
FRESULT f_readdir(FF_DIR *, FILINFO *);
FRESULT f_closedir(FF_DIR *);
