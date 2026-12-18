#ifndef OD_TEST_FAKE_SILABS_NVM3_HAL_FLASH_H
#define OD_TEST_FAKE_SILABS_NVM3_HAL_FLASH_H

#include "sl_status.h"
#include <stddef.h>

typedef struct {
    sl_status_t (*open)(void *, size_t);
    void (*close)(void);
    sl_status_t (*writeWords)(void *, const void *, size_t);
    sl_status_t (*pageErase)(void *);
} nvm3_HalHandle_t;
extern const nvm3_HalHandle_t nvm3_halFlashHandle;

#endif
