#pragma once
#include <stdint.h>

using BYTE = uint8_t;
using WORD = uint16_t;
using DWORD = uint32_t;
using LBA_t = uint32_t;
using FSIZE_t = uint32_t;
using UINT = unsigned;
struct FATFS {
    BYTE fs_type;
    LBA_t volbase, winsect;
    BYTE win[512];
};
struct FF_DIR { bool open; char after[13]; bool root; };
struct FIL { void *entry; FSIZE_t pos, size; bool write; unsigned mount_id; };
struct FILINFO { char fname[13]; BYTE fattrib; FSIZE_t fsize; };
enum FRESULT {
    FR_OK, FR_DISK_ERR, FR_NO_FILESYSTEM, FR_NO_FILE, FR_NO_PATH, FR_EXIST, FR_DENIED
};
enum { FS_FAT12 = 1, FS_FAT16, FS_FAT32 };
enum { FA_READ = 1, FA_WRITE = 2, FA_CREATE_NEW = 4, AM_RDO = 0x01, AM_DIR = 0x10 };

FRESULT f_mount(FATFS *, const char *, BYTE);
FRESULT f_opendir(FF_DIR *, const char *);
FRESULT f_readdir(FF_DIR *, FILINFO *);
FRESULT f_closedir(FF_DIR *);
FRESULT f_stat(const char *, FILINFO *);
FRESULT f_open(FIL *, const char *, BYTE);
FRESULT f_read(FIL *, void *, UINT, UINT *);
FRESULT f_write(FIL *, const void *, UINT, UINT *);
FRESULT f_close(FIL *);
FRESULT f_chmod(const char *, BYTE attr, BYTE mask);
FRESULT f_unlink(const char *);
FRESULT f_mkdir(const char *);
FRESULT f_lseek(FIL *, FSIZE_t);
FRESULT f_sync(FIL *);
inline FSIZE_t f_tell(const FIL *file) { return file->pos; }
inline FSIZE_t f_size(const FIL *file) { return file->size; }
