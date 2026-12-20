#include "od_om66_sdk.h"
#include "od_om66_target.h"
#include "od_om66_layout.h"
#include "ota12.h"
#include "od_ota_identity.h"
#include "uECC.h"
#include "read.h"
#include "od_hal_log.h"

_Static_assert(LOW == OD_OM66_APP_BASE && LIMIT == OD_OM66_APP_MAX && LOW + LIMIT <= HIGH &&
                   HIGH + LIMIT <= OD_OM66_NVDS_BASE,
               "OTA outside application slots");
bool geometry(void) {
    return drv_sfs_located() == DRV_SFS_IFLASH && drv_sfs_capacity() == 0x100000 &&
           drv_sfs_is_present() && (drv_sfs_id() & 255) == 20;
}
const uint8_t *mapped(void) { return (const uint8_t *)LINK; }
bool mapping_ok(void) { return drv_sfs_cur_obj()->TRANS_REMAP_REG == 0 && SCB->VTOR == LINK; }
#ifdef OD_OM66_OTA_SIGNED
bool ota_signed_hash(const uint8_t *hash, const uint8_t *sig) {
    uint32_t point[16], h[8], rs[16];
    for (unsigned i = 0; i < 32; i++) {
        ((uint8_t *)point)[i] = sign_pub[31 - i];
        ((uint8_t *)point)[32 + i] = sign_pub[63 - i];
        ((uint8_t *)h)[i] = hash[31 - i];
    }
    memcpy(rs, sig, 64);
    return om_uecc_verify((uint8_t *)point, (uint8_t *)h, 32, (uint8_t *)rs, om_uecc_secp256r1()) ==
           1;
}
#endif
