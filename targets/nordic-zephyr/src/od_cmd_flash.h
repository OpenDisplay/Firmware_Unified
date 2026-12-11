/* Image store on the XIAO nRF52840 module's flash: mount and upload lifetime. */
#ifndef OD_CMD_FLASH_H
#define OD_CMD_FLASH_H

#include <stdbool.h>
#include <stdint.h>

#include "od_flash_app.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Mount for the configured panel, then put the flash back into deep power-down. */
void od_flash_store_mount(void);
bool od_flash_store_erase_part(void);

/* The flash is awake from a successful begin until finish or abort. */
bool od_flash_store_begin(uint8_t slot, uint16_t w, uint16_t h, uint8_t scheme, uint32_t len);
bool od_flash_store_finish(void);
void od_flash_store_abort(void);

#ifdef __cplusplus
}
#endif

#endif /* OD_CMD_FLASH_H */
